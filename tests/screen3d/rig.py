# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
"""The service of the 3D screen in HypXRland's nested test compositor, and a game under Proton that uses it.

Runs in container.sh only. nested.py and test_proton.py are HypXRland's, from tools/displayxr.
"""

import atexit
import csv
import math
import os
import pathlib
import shutil
import signal
import sys
import time

assert pathlib.Path("/run/.containerenv").exists(), "only in container.sh"
sys.path.insert(0, os.environ["S3D_TOOLS"])

import nested  # noqa: E402
import test_nested  # noqa: E402
import test_proton  # noqa: E402
from test_nested import check  # noqa: E402, F401

BUILD = pathlib.Path(os.environ["S3D_BUILD"])
WORK = pathlib.Path(os.environ["S3D_WORK"])
SERVICE = BUILD / "src/xrt/targets/service/monado-service"
MANIFEST = next(BUILD.glob("openxr_*-dev.json"))
SOCKET, OTHER_SOCKETS = "oriel_screen3d_ipc", ("monado_comp_ipc", "wivrn")
NVIDIA = os.environ.get("S3D_GAME_GPU") == "nvidia"
NVIDIA_NODE = os.environ.get("S3D_NVIDIA_NODE", "renderD128")
FULL = (0, 0, *nested.PANEL_PX)

LOGS, KEPT = pathlib.Path(os.environ["DXR_LOGS"]), pathlib.Path(os.environ["S3D_LOGS"])


def keep_logs(always=False):
    """Logs are in memory while a test runs, see container.sh. Those of a run that passed are of no use later."""
    if LOGS != KEPT and LOGS.is_dir() and (always or test_nested.FAILED or os.environ.get("S3D_KEEP")):
        shutil.copytree(LOGS, KEPT, dirs_exist_ok=True)


def stopped(*_):
    keep_logs(always=True)
    os._exit(1)


atexit.register(keep_logs)
signal.signal(signal.SIGTERM, stopped)

test_proton.WORK = WORK
if "S3D_SAMPLE" in os.environ:
    test_proton.SAMPLE = pathlib.Path(os.environ["S3D_SAMPLE"])
# To 1e-5 it matters that the angle is 36 degrees and not a rounded tangent.
HALF_TAN = math.tan(math.radians(18))
_game_view = test_nested.game_view


def game_view(rect, eye, half_fov=HALF_TAN, **kw):
    return _game_view(rect, eye, half_fov, **kw)


test_nested.game_view = test_proton.game_view = game_view


class Rig(nested.Nested):
    """The compositor. The runtime's window lies over the whole panel, wherever the game's is."""

    RULE = "monitor = '%s', stereo = 'auto', depth = 0, no_anim = true, no_focus = true, border_size = 0, float = true, pin = true, size = { %d, %d }, move = { 0, 0 }"

    made = 0

    def __init__(self, scale=1.5, xwayland=True, **kw):
        Rig.made += 1
        super().__init__(scale=scale, xwayland=xwayland, plugin=False, log_dir=LOGS / str(Rig.made), **kw)
        self.services = 0

    @staticmethod
    def commit():
        return "none"

    def _start(self):
        super()._start()
        size = tuple(round(v / self.scale) for v in nested.PANEL_PX)
        self.lua("hl.window_rule({ match = { class = '^oriel-screen3d$' }, %s })" % (self.RULE % (nested.PANEL_NAME, *size)))
        self.lua("hl.window_rule({ match = { title = '^Mod sample' }, stereo = 'off' })")

    def service(self, wait=True, **env):
        """The runtime's process."""
        self.services += 1
        self.frames = self.logs / f"frames{self.services}.csv"
        self.metrics = self.logs / f"metrics{self.services}.bin"
        for f in (self.frames, self.metrics):
            f.unlink(missing_ok=True)
        gpu = {"XRT_COMPOSITOR_GPU": os.path.basename(nested.RENDER_NODE)}
        if NVIDIA:
            gpu |= {"XRT_COMPOSITOR_CLIENT_GPU": NVIDIA_NODE, "VK_LOADER_DRIVERS_SELECT": "*radeon*,*nvidia*", **all_egl()}
        proc = self.spawn(f"service{self.services}", [SERVICE], {
            "SCREEN3D_ENABLE": "1", "SCREEN3D_FRAME_LOG": self.frames, "XRT_METRICS_FILE": self.metrics, "XRT_METRICS_EARLY_FLUSH": "1",
            "XRT_NO_STDIN": "1", "XRT_COMPOSITOR_LOG": "info", "SCREEN3D_LOG": "info",
            **gpu, **{k: v for k, v in os.environ.items() if k.startswith(("SCREEN3D_", "XRT_", "U_PACING_"))}, **{k: str(v) for k, v in env.items()}})
        if wait:
            self.wait("the service", lambda: proc.poll() is not None or (self.rt / SOCKET).exists(), 30)
            if proc.poll() is not None:
                raise RuntimeError(f"the service ended with {proc.returncode} (log: {self.logs}/service{self.services}.log)")
        return proc

    def xr_env(self, csv=None):
        return {"XR_RUNTIME_JSON": str(MANIFEST), "MOD_SPACE": "local", **nested.APP_GPU}

    def output(self):
        return next((c for c in self.query("clients") if c["class"] == "oriel-screen3d"), None)

    def game(self, *args, **kw):
        self.lua(f"hl.dispatch(hl.dsp.focus({{ monitor = '{nested.PANEL_NAME}' }}))")
        s = Game(self, *args, **kw)
        self.wait("the runtime's window", self.output)
        return s

    def presented(self):
        """The output's frames: number, picture, committed, presented, refresh."""
        with open(self.frames) as f:
            return [[int(v) for v in line] for line in csv.reader(f) if len(line) == 5 and line[0].isdigit() and line[4]]


def all_egl():
    """NVIDIA's Vulkan driver doesn't load if EGL may only use Mesa and there is no X display."""
    files = [str(f) for d in ("/etc/glvnd/egl_vendor.d", "/usr/share/glvnd/egl_vendor.d") for f in sorted(pathlib.Path(d).glob("*.json"))]
    return {"__EGL_VENDOR_LIBRARY_FILENAMES": ":".join(files)}


def session_frames(path):
    """The service's records of the apps' frames (monado_metrics.pb.h), as dictionaries."""
    names = {1: "session", 2: "id", 4: "wake", 5: "gpu_wanted", 6: "display", 7: "period", 9: "predicted", 10: "woke", 11: "begin", 12: "delivered", 13: "gpu_done", 14: "discarded"}
    data, at, out = pathlib.Path(path).read_bytes(), 0, []

    def number(at):
        value = shift = 0
        while True:
            byte = data[at]
            value, shift, at = value | (byte & 127) << shift, shift + 7, at + 1
            if byte < 128:
                return value, at

    def fields(at, end):
        while at < end:
            key, at = number(at)
            kind = key & 7
            if kind == 0:
                value, at = number(at)
            elif kind == 2:
                size, at = number(at)
                value, at = (at, at + size), at + size
            else:
                size = {1: 8, 5: 4}[kind]
                value, at = None, at + size
            yield key >> 3, value

    try:
        while at < len(data):
            size, at = number(at)
            for tag, value in fields(at, at + size):
                if tag == 2:
                    out.append({names[t]: v for t, v in fields(*value) if t in names})
            at += size
    except IndexError:
        pass  # the record being written
    return out


class Game(test_proton.Sample):
    def rect(self):
        # The picture always covers the whole screen, the game's window doesn't matter.
        return FULL

    def seconds(self):
        return [dict(zip(line[1::2], line[2::2])) for line in self.all("second")]


def settle(n, seconds=1.0):
    n.ctl("dismissnotify")
    n.lua("hl.dispatch(hl.dsp.cursor.move({ x = 200, y = 200 }))")
    time.sleep(seconds)


def percentiles(values):
    v = sorted(values)
    at = lambda p: v[min(len(v) - 1, math.ceil(p * len(v)) - 1)]
    return f"p50 {at(0.5):.2f}, p95 {at(0.95):.2f}, p99 {at(0.99):.2f}, max {v[-1]:.2f}, n {len(v)}"
