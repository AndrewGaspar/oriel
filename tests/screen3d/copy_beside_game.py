# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
"""Does a queue with a high priority get a copy past the game? Runs copy_priority beside a game that loads the NVIDIA GPU.

    S3D_GAME_GPU=nvidia container.sh python3 copy_beside_game.py LOAD CAP WIDTHxHEIGHT FRAMES QUEUE:PRIORITY...

LOAD is SD_LOAD of HypXRland's second-device.exe (0: no game), CAP its frames per second (0: no limit), and the size is
per eye. S3D_COPY is the built copy_priority.
"""

import os
import re
import subprocess
import sys
import time

import rig
from rig import nested

LOAD, CAP, SIZE, FRAMES, *CONFIGS = sys.argv[1:]
WIDTH, HEIGHT = SIZE.split("x")
GAME = rig.pathlib.Path(os.environ["S3D_CACHE"]) / "proton/second-window/second-device.exe"
PROTON = rig.pathlib.Path(os.environ["PROTON"])


def clocks():
    return subprocess.run(["nvidia-smi", "--format=csv,noheader", "--query-gpu=pstate,clocks.gr,utilization.gpu,power.draw"], capture_output=True, text=True).stdout.strip()


def copies():
    env = {**os.environ, "VK_LOADER_DRIVERS_SELECT": "*radeon*,*nvidia*"}
    p = subprocess.Popen([os.environ["S3D_COPY"], "NVIDIA", "AMD", WIDTH, HEIGHT, "16667", FRAMES, *CONFIGS], env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    time.sleep(4)
    state = clocks()
    print(p.communicate(timeout=300)[0].strip(), f"\n  the GPU meanwhile: {state}", flush=True)
    return p.returncode


print(f"##### game's load {LOAD}, cap {CAP}", flush=True)
if LOAD == "0":
    sys.exit(copies())
with rig.Rig(hz=165) as n:
    prefix, stub = rig.WORK / "prefix-copy", rig.WORK / "steam-stub"
    for d in (prefix, stub):
        d.mkdir(exist_ok=True)
    log, stop = n.logs / "game.log", n.logs / "game.stop"
    for f in (log, stop):
        f.unlink(missing_ok=True)
    game = n.spawn("wine", ["/usr/bin/python3", PROTON / "proton", "run", GAME], {
        **nested.APP_GPU, "DISPLAY": n.display(), "STEAM_COMPAT_DATA_PATH": str(prefix), "WINEPREFIX": str(prefix), "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(stub),
        "STEAM_COMPAT_APP_ID": "0", "SteamAppId": "0", "SteamGameId": "0", "SD_LOG": f"Z:{log}", "SD_STOP": f"Z:{stop}", "SD_LOAD": LOAD, "SD_FPS": CAP, "SD_SECONDS": "900"})
    fps = lambda: [float(x) for x in re.findall(r"game,([\d.]+)", log.read_text())]
    n.wait("the game", lambda: log.exists() and len(fps()) > 6, 90)
    alone, start = fps()[-4:], len(fps())
    print("the game alone:", alone, "fps", flush=True)
    code = copies()
    beside = sorted(fps()[start + 1:])
    print(f"the game beside the copies: {beside[len(beside) // 2]} fps in the middle, {beside[0]} at least; device lost: {'lost,' in log.read_text()}", flush=True)
    stop.touch()
    game.wait(20)
sys.exit(code)
