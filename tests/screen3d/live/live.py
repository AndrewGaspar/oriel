#!/usr/bin/env python3
# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
"""OpenXR on the real 3D monitor, with the real eye tracker (doc/screen3d.md, "On the real monitor").

    live.py scene      things in front of, on and behind the glass; the program is a small one of ours
    live.py glass      a chart that lies exactly on the glass and must not move or double
    live.py windows    a Windows program under Proton, in a container (--gpu nvidia: on the other GPU)
    live.py --check    only look whether everything is there; changes nothing

Run it from a terminal on the HypXRland desktop. The picture covers the 3D monitor, but takes neither the mouse nor
the keyboard: the terminal keeps them. Press q there, or Ctrl-C, to end. It ends by itself after ten minutes.

It writes no configuration. One rule for its window is added to the running compositor. However this script ends, a
second process that it starts first takes back the rule and the files and stops the programs, and only those.
"""

import argparse
import contextlib
import ctypes
import fcntl
import json
import math
import mmap
import os
import pathlib
import re
import select
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import termios
import threading
import time
import tty

import metrics

HERE = pathlib.Path(__file__).resolve().parent
SERVICE, SCENE, EYES = HERE / "bin/oriel-screen3d-service", HERE / "bin/scene", HERE / "bin/hypxr-eyes"
MANIFEST, SAMPLE = "openxr_oriel_screen3d.json", "sample/mod-sample.exe"
IMAGE = "localhost/oriel-screen3d-app:1"
PROTON = pathlib.Path.home() / ".local/share/Steam/compatibilitytools.d/GE-Proton11-12-x86_64"
RESULTS = pathlib.Path(os.environ.get("XDG_STATE_HOME") or pathlib.Path.home() / ".local/state") / "oriel-screen3d"
SOCKET, PID_FILE, PAGE = "oriel_screen3d_ipc", "oriel_screen3d.pid", "hypxr-eyes"
GLASSES = "3318"  # USB vendor of XREAL glasses
# These have the NVIDIA GPU open all the time and don't mind another program there.
KNOWN_ON_NVIDIA = ("steamwebhelper",)

LOOK = {
    "scene": """What to look at. Close one eye and then the other, and move your head slowly to the left and right:
  - The box on the top with an L and an R: the left eye alone sees the L, the right eye alone the R.
    The other way round means the eyes are swapped.
  - FRONT (orange) floats 6 cm in front of the glass, BACK (blue) stands 13 cm behind it, GLASS lies on it.
  - Move your head to the right: FRONT goes to the left over what is behind it, BACK to the right.
    You see more of the left wall of the box. GLASS stays where it is.
  - The yellow ball goes round in a circle, 5 cm to you and 5 cm away from you.
  - The small light near the top right corner is green while the tracker sees you, and red when it doesn't.""",
    "glass": """What to look at. This white chart lies exactly on the glass, like a sticker:
  - Close one eye and then the other: the letters must stay in the same place. They must not double.
  - Move your head: the chart must not move against the monitor's frame. The grid behind it must.
  - Note the smallest letters and the thinnest lines you can read, and whether there are coloured or grey ghosts.
  - The left eye alone sees the L, the right eye alone the R.""",
    "windows": """What to look at. The same path as a game: a Windows program, Proton, and OpenXR of this service:
  - A yellow frame of a door, a floor of dots, and three small boxes.
  - Red is on the glass, cyan (above) in front of it and white (below) behind it.
  - Move your head: cyan goes the other way, white goes with you, red stays. Nothing should tremble or smear.""",
}


class Refused(Exception):
    """Not possible now, and nothing was changed."""


class Ended(Exception):
    """It ran, and has to stop."""


# --- the compositor -------------------------------------------------------------------------------------------------


class Session:
    """The compositor this script runs under."""

    def __init__(self, directory):
        self.dir = pathlib.Path(directory)

    @staticmethod
    def here():
        signature, runtime = os.environ.get("HYPRLAND_INSTANCE_SIGNATURE"), os.environ.get("XDG_RUNTIME_DIR")
        if not signature or not runtime or not os.environ.get("WAYLAND_DISPLAY"):
            raise Refused("this is not a terminal on a HypXRland desktop (no HYPRLAND_INSTANCE_SIGNATURE or WAYLAND_DISPLAY)")
        session = Session(pathlib.Path(runtime) / "hypr" / signature)
        try:
            session.query("version")
        except (OSError, ValueError) as e:
            raise Refused(f"the compositor of this terminal doesn't answer: {e}") from e
        return session

    def ctl(self, request):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(5)
            s.connect(str(self.dir / ".socket.sock"))
            s.sendall(request.encode())
            data = b""
            while chunk := s.recv(65536):
                data += chunk
        return data.decode().strip()

    def query(self, request):
        return json.loads(self.ctl("j/" + request))

    def lua(self, code):
        if (reply := self.ctl("/eval " + code)) != "ok":
            raise RuntimeError(f"the compositor refused `{code}`: {reply}")

    def true(self, code):
        return self.ctl(f"/eval assert({code})") == "ok"

    def pid(self):
        return int((self.dir / "hyprland.lock").read_text().split()[0])


# The names of our rules are also those of the Lua variables with their handles.
WINDOW_RULE, APP_RULE = "oriel_live_window", "oriel_live_app"


def rules(panel, windows):
    """What our windows need. Without a `stereo` rule the tag of the service's window is ignored."""
    size = [round(panel[k] / panel["scale"]) for k in ("width", "height")]
    # silent: otherwise the focus and the mouse move to that monitor, away from the terminal.
    monitor = f"monitor = '{panel['name']} silent', float = true, no_focus = true, no_initial_focus = true, no_anim = true"
    # Everything else is there because a rule or setting of the desktop could draw over or shift the picture.
    plain = "border_size = 0, rounding = 0, no_blur = true, no_shadow = true, no_dim = true, opacity = '1 override 1 override 1 override', opaque = true"
    out = {WINDOW_RULE: f"match = {{ class = '^oriel-screen3d$' }}, {monitor}, {plain}, stereo = 'auto', depth = 0, pin = true, "
                        f"size = {{ {size[0]}, {size[1]} }}, move = {{ 0, 0 }}, idle_inhibit = 'always'"}
    if windows:
        out[APP_RULE] = f"match = {{ title = '^Mod sample$' }}, {monitor}, stereo = 'off'"
    return {name: f"{name} = hl.window_rule({{ name = '{name}', {rule} }})" for name, rule in out.items()}


def remove_rule(session, name):
    # After a reload of the configuration neither the rule nor the variable is there.
    session.lua(f"if {name} then {name}:set_enabled(false) {name} = nil end")


# --- what can be in the way -----------------------------------------------------------------------------------------


def panel_problem(m, panel_text):
    if m is None:
        return f"no monitor whose description has '{panel_text}': connect it and switch it on (or choose with --panel)"
    name = f"{m['description']} ({m['name']})"
    if m.get("disabled") or not m.get("dpmsStatus"):
        return f"{name} is asleep: wake it with the mouse or a key"
    if m.get("mirrorOf", "none") != "none":
        return f"{name} mirrors another monitor"
    if m["transform"] != 0:
        return f"{name} is rotated"
    if m.get("stereo") != "sr":
        return f"{name} is not in 3D mode: its monitor rule needs stereo = 'sr' (it is {m.get('stereo') or 'off'})"
    if m.get("srHelper") != "ready":
        return f"the program that makes the 3D picture for {name} is not ready, it says: {m.get('srHelper')}"
    if abs(m["refreshRate"] - 60) > 1:
        return f"{name} runs at {m['refreshRate']:.0f} Hz and needs 60 (at 120 Hz over HDMI the eyes see each other's picture)"
    return None


def find_panel(session, text):
    return next((m for m in session.query("monitors all") if text.lower() in m["description"].lower() or text == m["name"]), None)


def desktop_problem(session, panel):
    if session.ctl("/locked") == "true":
        return "the screen is locked"
    shown = {panel["activeWorkspace"]["id"], panel["specialWorkspace"].get("id", 0)}
    for c in session.query("clients"):
        if re.match(r"^(steam_app_|gamescope)", c["class"]) and c["title"] != "Mod sample":
            return f"a game's window is open: {c['title'] or c['class']}"
        if c["fullscreen"] & 2 and c["workspace"]["id"] in shown:
            # 1 is maximized, and our window shows above that.
            return f"a fullscreen window is on the 3D monitor: {c['title'] or c['class']}"
    return None


def headset_problem(session):
    active = pathlib.Path.home() / ".config/openxr/1/active_runtime.json"
    if os.path.lexists(active):
        return f"a headset is in use ({active} exists)"
    if (pathlib.Path(os.environ["XDG_RUNTIME_DIR"]) / "monado_comp_ipc").exists():
        return "another OpenXR service runs (monado_comp_ipc exists)"
    try:
        state = session.query("openxr").get("state", "none")
    except ValueError:
        return None  # a compositor without XR
    return None if state in ("none", "disabled", "unavailable") else f"the desktop has an XR session (state: {state})"


def quiver():
    """Asks the game launcher. --no-start: without it this would start its daemon."""
    try:
        return subprocess.Popen(["quiver", "playing", "--no-start"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    except OSError:
        return None


def quiver_problem(asked, timeout=10):
    try:
        answer = asked.communicate(timeout=timeout)[0].strip() if asked else ""
    except subprocess.TimeoutExpired:
        asked.kill()
        asked.stdout.close()
        answer = ""
    first = answer.split("\n")[0]
    if asked and asked.returncode == 0 and first == "nothing playing":
        return None
    if asked and asked.returncode == 0 and first:
        return f"a game is running (Quiver: {first})"
    return "can't tell if a game is running, Quiver doesn't answer" + (f" ({first})" if first else "") + ": run `quiver playing` once, then try again"


def nvidia_problem(session):
    for vendor in pathlib.Path("/sys/bus/usb/devices").glob("*/idVendor"):
        with contextlib.suppress(OSError):
            if vendor.read_text().strip() == GLASSES:
                return "XREAL glasses are plugged in, and waking the NVIDIA GPU resets them: unplug them"
    node = render_node("nvidia")
    if node is None:
        return "no NVIDIA GPU with its driver"
    devices = {f"/dev/dri/{d.name}" for d in pathlib.Path(f"/sys/class/drm/{node}/device/drm").glob("*")}
    strangers = {}
    for fd in pathlib.Path("/proc").glob("[0-9]*/fd"):
        pid = int(fd.parent.name)
        with contextlib.suppress(OSError):
            for f in fd.iterdir():
                with contextlib.suppress(OSError):
                    target = os.readlink(f)
                    if target in devices or re.match(r"/dev/nvidia(\d+|-uvm)$", target):
                        strangers[pid] = os.path.basename(os.path.realpath(fd.parent / "exe"))
                        break
    strangers.pop(session.pid(), None)
    others = {pid: exe for pid, exe in strangers.items() if exe not in KNOWN_ON_NVIDIA and not in_our_container(pid)}
    if others:
        return "other programs use the NVIDIA GPU: " + ", ".join(f"{exe} ({pid})" for pid, exe in sorted(others.items()))
    return None


OUR_PIDS, OUR_CONTAINER = set(), []


def in_our_container(pid):
    """Our service, or something in the container that we started."""
    if pid in OUR_PIDS:
        return True
    with contextlib.suppress(OSError):
        cgroup = pathlib.Path(f"/proc/{pid}/cgroup").read_text()
        return any(i in cgroup for i in OUR_CONTAINER)
    return False


def leftover_problem(runtime):
    page = runtime / PAGE
    if page.exists():
        with open(page, "rb") as f:
            try:
                fcntl.flock(f, fcntl.LOCK_SH | fcntl.LOCK_NB)
            except OSError:
                return f"hypxr-eyes already runs, for something else ({page} is in use): end that first"
        return f"{page} is there already, left by an earlier hypxr-eyes. Nothing holds it now. If no 3D program runs, remove it: rm {page}"
    service = runtime / SOCKET
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s, contextlib.suppress(OSError):
        s.connect(str(service))
        return f"Oriel's service for 3D monitors already runs, for something else ({service} answers): end that first"
    for path in (service, runtime / PID_FILE):
        if path.exists():
            return f"{path} is there already, left by an earlier run. Nothing answers there. Remove it: rm {path}"
    return None


def tracker_problem():
    for unit in ("leiasr.service", "leiasr-eyetracker.service"):
        state = subprocess.run(["systemctl", "is-active", unit], capture_output=True, text=True).stdout.strip()
        if state != "active":
            return f"the eye tracker's {unit} is {state or 'not there'}: sudo systemctl start {unit}"
    if not pathlib.Path("/dev/leiasr-fpc").exists():
        return "the monitor's camera and lens are not on USB: they are off while the monitor sleeps, so wake it. If it is on, check its USB cable"
    return None


def missing_problem(args):
    wanted = [SERVICE, EYES, HERE / MANIFEST, HERE / "lib/libopenxr_oriel_screen3d.so"]
    wanted += [HERE / SAMPLE] if args.mode == "windows" else [SCENE]
    if gone := [str(p) for p in wanted if not p.is_file()]:
        return f"missing: {', '.join(gone)} (tests/screen3d/live/install.sh makes them)"
    if render_node("amdgpu") is None:
        return "no AMD GPU"
    if args.mode == "windows":
        if not (args.proton / "proton").is_file():
            return f"no Proton in {args.proton}: choose one with --proton"
        if shutil.which("podman") is None:
            return "podman is not installed"
        if subprocess.run(["podman", "image", "exists", IMAGE], stdin=subprocess.DEVNULL, capture_output=True).returncode != 0:
            return f"the container image {IMAGE} is not there (tests/screen3d/live/install.sh makes it)"
        if x_socket() is None:
            return "no Xwayland on this desktop (DISPLAY is not set)"
    return None


def render_node(driver):
    """By the kernel's names, which wakes no GPU."""
    for d in sorted(pathlib.Path("/sys/class/drm").glob("renderD*/device/driver")):
        if os.path.basename(os.path.realpath(d)) == driver:
            return d.parent.parent.name
    return None


def x_socket():
    m = re.match(r"^:(\d+)(\.\d+)?$", os.environ.get("DISPLAY", ""))
    path = pathlib.Path(f"/tmp/.X11-unix/X{m[1]}") if m else None
    return path if path and path.exists() else None


def preflight(session, args):
    """Returns the monitor and everything that is in the way."""
    runtime = pathlib.Path(os.environ["XDG_RUNTIME_DIR"])
    asked = quiver()
    panel = find_panel(session, args.panel)
    problems = [missing_problem(args), panel_problem(panel, args.panel)]
    if panel and not panel.get("disabled"):
        problems.append(desktop_problem(session, panel))
    problems += [quiver_problem(asked), headset_problem(session), leftover_problem(runtime)]
    if args.source == "leia":
        problems.append(tracker_problem())
    if args.gpu == "nvidia":
        problems.append(nvidia_problem(session))
    return panel, [p for p in problems if p]


# --- the janitor: a process that only cleans up ---------------------------------------------------------------------


def started_at(pid):
    """Together with the number this names a process for good."""
    try:
        return int(pathlib.Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[19])
    except (OSError, IndexError):
        return None


def stop_process(pid, start, name, patience):
    try:
        fd = os.pidfd_open(pid)
    except OSError:
        return None
    try:
        if started_at(pid) != start:
            return None  # another program has that number now
        gone = select.poll()
        gone.register(fd, select.POLLIN)
        for sig, seconds in ((signal.SIGTERM, patience), (signal.SIGKILL, 5)):
            with contextlib.suppress(OSError):
                signal.pidfd_send_signal(fd, sig)
            if gone.poll(seconds * 1000):
                return f"{name} had to be killed" if sig == signal.SIGKILL else None
        return f"{name} ({pid}) does not end"
    finally:
        os.close(fd)


def janitor(pipe):
    """Reads what the script is about to do, until the script closes the pipe or dies. Then takes it all back."""
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGPIPE):
        signal.signal(sig, signal.SIG_IGN)
    notes = []
    for line in os.fdopen(pipe):
        with contextlib.suppress(ValueError):  # a line cut short by the script's death
            notes.append(json.loads(line))
    clean(notes)


def clean(notes):
    def of(kind):
        return [n[kind] for n in notes if kind in n]

    info = {k: v for n in of("info") for k, v in n.items()}
    trouble = []

    def attempt(what, f, *args):
        try:
            if problem := f(*args):
                trouble.append(problem)
        except Exception as e:  # noqa: BLE001 whatever it is, the rest has to be cleaned up too
            trouble.append(f"{what}: {e}")

    for attributes in of("tty"):
        with contextlib.suppress(OSError, termios.error):
            attributes[6] = [bytes([c]) for c in attributes[6]]
            termios.tcsetattr(0, termios.TCSANOW, attributes)
    for name in of("container"):
        # -t: how long the programs in it get before they are killed. An unknown name is no error.
        attempt("container", lambda n=name: subprocess.run(["podman", "stop", "--ignore", "-t", "3", n], stdin=subprocess.DEVNULL, capture_output=True, timeout=60) and None)
        attempt("container", lambda n=name: subprocess.run(["podman", "rm", "--force", "--ignore", "-t", "0", n], stdin=subprocess.DEVNULL, capture_output=True, timeout=60) and None)
    for p in reversed(of("process")):
        attempt(p["name"], stop_process, p["pid"], p["start"], p["name"], 5)
    session = Session(info["session"]) if "session" in info else None
    for name in of("rule"):
        try:
            remove_rule(session, name)
        except (ConnectionRefusedError, FileNotFoundError):
            pass  # the desktop is gone, and the rule with it
        except (OSError, RuntimeError) as e:
            trouble.append(f"rule {name}: {e}")
    for path in of("file"):
        attempt(path, lambda p=path: pathlib.Path(p).unlink(missing_ok=True))
    if session and "xr" in info:
        with contextlib.suppress(OSError, ValueError):
            if (now := session.query("openxr").get("state")) != info["xr"]:
                trouble.append(f"the desktop's XR state went from {info['xr']} to {now}")

    run = info.get("run")
    if run and pathlib.Path(run).is_dir():
        if info.get("began"):
            attempt("the result", write_result, info, trouble)
        elif info.get("failed"):
            attempt("the logs", keep_logs, pathlib.Path(run), pathlib.Path(info["result"]).with_suffix(".logs"))
        attempt(run, shutil.rmtree, run)
    for t in trouble:
        say(f"while cleaning up: {t}")
    say("Cleaned up: the programs, the window rule, the socket and the page with the eyes." if not trouble else "Cleaned up, except for the above.")


def say(text, end="\n"):
    try:
        print(text, end=end, flush=True)
    except OSError:  # the terminal is gone
        sys.stdout = open(os.devnull, "w")


def keep_logs(run, to):
    limit = 1 << 20
    to.mkdir(parents=True, exist_ok=True)
    for f in run.rglob("*.log"):
        data = f.read_bytes()
        if len(data) > 2 * limit:
            data = data[:limit] + b"\n[...]\n" + data[-limit:]
        (to / f.name).write_bytes(data)
    say(f"The logs are in {to}")


# --- the result -----------------------------------------------------------------------------------------------------


def write_result(info, trouble):
    run, path = pathlib.Path(info["run"]), pathlib.Path(info["result"])
    lines = [f"Oriel on the 3D monitor: {info['command']}", f"{info['when']}, version {info['version']}", f"monitor: {info['monitor']}",
             f"ended: {info.get('ended', 'the script itself was killed')}", ""]
    for part in (window_part, app_part, tracker_part):
        try:
            lines += part(run)
        except Exception as e:  # noqa: BLE001 the rest is still of use
            lines.append(f"({part.__name__}: {type(e).__name__}: {e})")
    lines += ["", *[f"while cleaning up: {t}" for t in trouble]] if trouble else []
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n")
    say("\n" + "\n".join(lines[3:]) + f"\n\nThis is also in {path}")
    if info.get("failed") or info.get("keep"):
        keep_logs(run, path.with_suffix(".logs"))


def window_part(run):
    """How evenly the pictures came to the screen, without the first two seconds."""
    frames = metrics.window_frames(run / "frames.csv") if (run / "frames.csv").exists() else []
    frames = [f for f in frames if f[2] > frames[0][2] + 2e9] if frames else []
    shown = [f for f in frames if f[3]]
    if len(shown) < 10:
        return [f"window: only {len(shown)} frames were shown"]
    refresh = statistics.median(f[4] for f in shown)
    steps = [(b[3] - a[3]) / refresh for a, b in zip(shown, shown[1:])]
    seconds = (shown[-1][3] - shown[0][3]) / 1e9
    pictures = len({f[1] for f in shown})
    repeated = sum(a[1] == b[1] for a, b in zip(shown, shown[1:]))
    return [
        f"window: {pictures / seconds:.1f} pictures/s of {1e9 / refresh:.1f} Hz for {seconds:.0f} s",
        f"  late: {sum(s > 1.5 for s in steps)} of {len(shown)} frames came one refresh or more too late (longest gap {max(steps) * refresh / 1e6:.0f} ms)",
        f"  never shown: {len(frames) - len(shown)} frames",
        f"  same picture again, because the program had no new one: {repeated}",
        f"  handed over before it was on the screen, ms: {metrics.percentiles([(f[3] - f[2]) / 1e6 for f in shown])}",
    ]


def app_part(run):
    frames = [f for f in (metrics.session_frames(run / "metrics.bin") if (run / "metrics.bin").exists() else []) if f.get("display") and f.get("woke")]
    frames = [f for f in frames if f["woke"] > frames[0]["woke"] + 2e9] if frames else []
    if not frames:
        return ["program: no frames"]
    out = [f"program: {len(frames)} frames, {sum(bool(f.get('discarded')) for f in frames)} not used",
           f"  lead, from xrWaitFrame to the screen, ms: {metrics.percentiles([(f['display'] - f['woke']) / 1e6 for f in frames])}"]
    if done := [(f["display"] - f["gpu_done"]) / 1e6 for f in frames if f.get("gpu_done")]:
        out.append(f"  drawn before it was on the screen, ms: {metrics.percentiles(done)}")
    past = [int(m) / 1e6 for m in re.findall(r"Eyes at \d+ are (-?\d+) ns beyond the newest", (run / "service.log").read_text(errors="replace"))]
    past = [p for p in past if p > 0]
    out.append(f"  eyes later than the tracker's newest: {len(past)} times" + (f", by ms: {metrics.percentiles(past)}" if past else ""))
    return out


def tracker_part(run):
    rows = [[float(v) for v in line.split(",")] for line in (run / "eyes.csv").read_text().splitlines() if line.count(",") == 7]
    if len(rows) < 10:
        return ["tracker: no samples"]
    lost, since, seen = [], None, []
    for r in rows:
        if r[1]:
            if since is not None:
                lost.append((r[0] - since) / 1e9)
            since = None
            seen.append(r)
        elif since is None:
            since = r[0]
    if since is not None:
        lost.append((rows[-1][0] - since) / 1e9)
    seconds = (rows[-1][0] - rows[0][0]) / 1e9
    out = [f"tracker: {len(rows) / seconds:.0f} samples/s, lost you {len(lost)} times" + (f", {sum(lost):.1f} s together, longest {max(lost):.1f} s" if lost else "")]
    if len(seen) < 10:
        return out
    middle = [[(r[2 + i] + r[5 + i]) * 500 for r in seen] for i in range(3)]
    out.append("  between the eyes, mm: " + ", ".join(f"{n} {min(v):+.0f} to {max(v):+.0f}" for n, v in zip(("x", "y", "z"), middle)))
    out.append(f"  distance of the eyes, mm: {metrics.percentiles([1000 * math.dist(r[2:5], r[5:8]) for r in seen])}")
    # Of three samples in a row, how far the middle one is off the line between the others.
    rough = [[abs(b[i] - (a[i] + c[i]) / 2) * 1000 for a, b, c in zip(seen, seen[1:], seen[2:]) if c[0] - a[0] < 30e6] for i in (2, 4)]
    for name, v in zip(("sideways", "to and fro"), rough):
        if v:
            out.append(f"  trembling {name}, mm: {metrics.percentiles(v)}")
    return out


# --- the run --------------------------------------------------------------------------------------------------------


class Page:
    """hypxr-eyes' shared memory: magic, version, sequence, flags, time, left xyz, right xyz (EyePage.h)."""

    LAYOUT = struct.Struct("<IIIIq6f")

    def __init__(self, path):
        with open(path, "rb") as f:
            self.map = mmap.mmap(f.fileno(), self.LAYOUT.size, prot=mmap.PROT_READ)

    def read(self):
        """(time, tracking, six coordinates), or None before the first eyes."""
        for _ in range(100):
            a = self.LAYOUT.unpack_from(self.map)
            b = self.LAYOUT.unpack_from(self.map)
            if a == b and a[2] % 2 == 0:
                return (a[4], bool(a[3] & 1), a[5:]) if a[0] == 0x53455948 else None
        return None


def die_with_parent():
    """If the script and the janitor are both killed, the kernel still ends the programs."""
    ctypes.CDLL(None).prctl(1, signal.SIGTERM)  # PR_SET_PDEATHSIG


class Run:
    def __init__(self, session, panel, args):
        self.session, self.panel, self.args = session, panel, args
        self.runtime = pathlib.Path(os.environ["XDG_RUNTIME_DIR"])
        self.procs = {}
        self.tty = None
        self.notes = []
        read, self.pipe = os.pipe()
        # Before anything else. In its own session, so that Ctrl-C and a closed terminal don't reach it.
        self.janitor = subprocess.Popen([sys.executable, "-B", str(HERE / "live.py"), "--janitor", str(read)], pass_fds=[read], start_new_session=True)
        os.close(read)
        self.dir = self.runtime / f"oriel-live-{os.getpid()}-{time.time_ns()}"
        self.tell(info={
            "session": str(session.dir), "run": str(self.dir), "command": "live.py " + " ".join(sys.argv[1:] or [args.mode]), "keep": args.keep_logs,
            "when": time.strftime("%Y-%m-%d %H:%M:%S"), "result": str(RESULTS / f"{time.strftime('%Y%m%d-%H%M%S')}-{args.mode}{'-nvidia' if args.gpu == 'nvidia' else ''}.txt"),
            "version": version(), "monitor": f"{panel['description']}, {panel['width']}x{panel['height']} at {panel['refreshRate']:.2f} Hz, scale {panel['scale']}"})
        self.dir.mkdir(mode=0o700)
        with contextlib.suppress(ValueError):
            self.tell(info={"xr": session.query("openxr").get("state")})

    def tell(self, **note):
        """The janitor has to know of a thing before it exists."""
        self.notes.append(note)
        os.write(self.pipe, (json.dumps(note) + "\n").encode())

    def log(self, name):
        path = self.dir / f"{name}.log"
        return path.read_text(errors="replace") if path.exists() else ""

    def spawn(self, name, argv, env):
        with open(self.dir / f"{name}.log", "wb") as log:
            proc = subprocess.Popen([str(a) for a in argv], env={k: str(v) for k, v in env.items()}, stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                                    cwd=self.dir, start_new_session=True, preexec_fn=die_with_parent)
        self.tell(process={"name": name, "pid": proc.pid, "start": started_at(proc.pid)})
        self.procs[name] = proc
        OUR_PIDS.add(proc.pid)
        return proc

    def env(self):
        """For our own programs: nothing of the desktop's but the display."""
        for d in ("home", "app"):
            (self.dir / d).mkdir(exist_ok=True)
        return {
            "PATH": "/usr/bin", "LANG": "C.UTF-8", "HOME": self.dir / "home", "XDG_CONFIG_HOME": self.dir / "home", "XDG_CACHE_HOME": self.dir / "home",
            "XDG_RUNTIME_DIR": self.runtime, "WAYLAND_DISPLAY": os.environ["WAYLAND_DISPLAY"],
            # Only to list the devices of the NVIDIA driver would wake that GPU.
            "VK_LOADER_DRIVERS_SELECT": "*radeon*", "__EGL_VENDOR_LIBRARY_FILENAMES": "/usr/share/glvnd/egl_vendor.d/50_mesa.json",
        }

    def wait(self, what, check, timeout, *names):
        """Everything that already runs has to stay alive meanwhile."""
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if value := check():
                return value
            self.alive()
            self.key(0.1)
        tail = "\n".join(f"    {line}" for n in names for line in self.log(n).splitlines()[-6:])
        raise RuntimeError(f"{what} did not come up within {timeout} s" + (f". The end of its log:\n{tail}" if tail else ""))

    def alive(self):
        if self.janitor.poll() is not None:
            raise RuntimeError("the process that cleans up was killed")
        for name, proc in self.procs.items():
            if proc.poll() is not None:
                tail = "\n".join(f"    {line}" for line in self.log(name).splitlines()[-6:])
                raise RuntimeError(f"{name} ended by itself with {proc.returncode}. The end of its log:\n{tail}")

    def key(self, seconds):
        """Waits, and ends the run if q is pressed."""
        if self.tty is None:
            time.sleep(seconds)
            return
        if select.select([self.tty], [], [], seconds)[0]:
            data = os.read(self.tty, 64)
            if not data:  # the terminal is gone
                raise Ended("the terminal was closed")
            if b"q" in data.lower():
                raise Ended("you pressed q")

    def start(self):
        args = self.args
        if sys.stdin.isatty():
            old = termios.tcgetattr(0)
            self.tell(tty=[*old[:6], [c if isinstance(c, int) else c[0] for c in old[6]]])
            self.tty = 0
            tty.setcbreak(0)  # Ctrl-C still works
        self.start_eyes()

        self.rules = rules(self.panel, args.mode == "windows")
        for name in self.rules:
            self.tell(rule=name)
        self.keep_rules()

        self.start_service()
        self.tell(info={"began": True})
        if args.mode == "windows":
            self.start_windows()
        else:
            env = {**self.env(), "XR_RUNTIME_JSON": HERE / MANIFEST}
            self.spawn("program", [SCENE, "chart" if args.mode == "glass" else "scene"], env)
            self.wait("the program", lambda: "\nbegun" in self.log("program"), 20, "program", "service")
        self.wait("the window", self.window, 10, "service")

    def start_eyes(self):
        args, page = self.args, self.runtime / PAGE
        self.tell(file=str(page))
        self.spawn("eyes", [EYES, "--source", args.source, "--horizon", args.horizon], os.environ)
        say("Looking for your eyes: sit in front of the monitor, with its camera uncovered." if args.source == "leia" else "Simulated eyes.")
        self.wait("the page with the eyes", page.exists, 10, "eyes")
        self.wait("the page with the eyes", lambda: page.stat().st_size >= Page.LAYOUT.size, 5, "eyes")
        self.page = Page(page)

        # A viewer, and not only for a moment.
        since, end = None, time.monotonic() + args.wait
        while since is None or time.monotonic() - since < 0.5:
            eyes = self.page.read()
            since = (since or time.monotonic()) if eyes and eyes[1] else None
            self.alive()
            if since is None and time.monotonic() > end:
                raise RuntimeError(f"the eye tracker saw nobody within {args.wait:.0f} s. Sit about 60 cm in front of the middle of the monitor, with some light on your face, and check that nothing covers its camera")
            self.key(0.05)
        threading.Thread(target=self.record_eyes, daemon=True).start()

    def record_eyes(self):
        last = 0
        with open(self.dir / "eyes.csv", "w", buffering=1) as f:
            while True:
                eyes = self.page.read()
                if eyes and eyes[0] != last:
                    last = eyes[0]
                    f.write(",".join([str(last), str(int(eyes[1])), *(f"{v:.6f}" for v in eyes[2])]) + "\n")
                time.sleep(0.003)

    def start_service(self):
        args = self.args
        env = {
            **self.env(), "SCREEN3D_ENABLE": "1", "SCREEN3D_VIEW_PX": args.eye, "SCREEN3D_FRAME_LOG": self.dir / "frames.csv", "SCREEN3D_LOG": "debug",
            "SCREEN3D_PHYSICAL": "0" if args.mode == "windows" else "1", "XRT_METRICS_FILE": self.dir / "metrics.bin", "XRT_METRICS_EARLY_FLUSH": "1", "XRT_NO_STDIN": "1",
            "XRT_COMPOSITOR_LOG": "info", "XRT_COMPOSITOR_GPU": render_node("amdgpu"),
        }
        if args.gpu == "nvidia":
            # NVIDIA's Vulkan driver doesn't load if EGL may only use Mesa and there is no X display.
            env |= {"XRT_COMPOSITOR_CLIENT_GPU": render_node("nvidia"), "VK_LOADER_DRIVERS_SELECT": "*radeon*,*nvidia*"}
            del env["__EGL_VENDOR_LIBRARY_FILENAMES"]
        for name in (SOCKET, PID_FILE):
            self.tell(file=str(self.runtime / name))
        self.spawn("service", [SERVICE], env)
        self.wait("the service", (self.runtime / SOCKET).exists, 30, "service")

    def start_windows(self):
        say("Starting the Windows program. Wine sets itself up anew, which takes a while.")
        name = f"oriel-live-{os.getpid()}-disp"
        self.tell(container=name)
        self.spawn("container", self.container(name), {**os.environ})
        OUR_CONTAINER.append(name)
        log = self.dir / "app/sample.log"

        def drawn():
            text = log.read_text(errors="replace") if log.exists() else ""
            if fatal := re.search(r"^fatal,.*$", text, re.M):
                raise RuntimeError(f"the Windows program gave up: {fatal[0]}")
            return "endframe,0,layers,1" in text

        self.wait("the Windows program", drawn, 120, "container", "service")
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            i = subprocess.run(["podman", "inspect", "-f", "{{.Id}}", name], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=10).stdout.strip()
            OUR_CONTAINER[:] = [i] if i else [name]

    def container(self, name):
        """No network, no home, none of the desktop's buses. Wine's files go to memory and are gone with it."""
        args, inside, x = self.args, f"/run/user/{os.getuid()}", x_socket()
        gpu = ["--device", f"/dev/dri/{render_node('amdgpu')}"]
        drivers = "*radeon*"
        if args.gpu == "nvidia":
            gpu += ["--device", "nvidia.com/gpu=all"]
            drivers = "*nvidia*"
        env = {
            "HOME": "/tmp/home", "XDG_RUNTIME_DIR": inside, "DISPLAY": f":{x.name[1:]}", "XR_RUNTIME_JSON": f"/opt/oriel-screen3d/{MANIFEST}", "VK_LOADER_DRIVERS_SELECT": drivers,
            "STEAM_COMPAT_DATA_PATH": "/tmp/prefix", "WINEPREFIX": "/tmp/prefix", "STEAM_COMPAT_CLIENT_INSTALL_PATH": "/tmp/steam", "STEAM_COMPAT_APP_ID": "0",
            "SteamAppId": "0", "SteamGameId": "0", "PROTON_ENABLE_WAYLAND": "0", "MOD_LOG": "Z:/live/sample.log", "MOD_API": args.api, "MOD_SPACE": "local",
        }
        return [
            "podman", "run", "--rm", "--init", "--pull", "never", "--name", name, "--network", "none", "--userns=keep-id", "--security-opt", "label=disable",
            "--ulimit", "core=0", "--shm-size", "2g", "--entrypoint", "", *gpu, "--tmpfs", f"{inside}:mode=1777", "--tmpfs", "/tmp:mode=1777",
            "-v", f"{HERE}:/opt/oriel-screen3d:ro", "-v", f"{args.proton.resolve()}:/opt/proton:O", "-v", f"{self.dir / 'app'}:/live",
            "-v", f"{self.runtime / SOCKET}:{inside}/{SOCKET}", "-v", f"{x}:/tmp/.X11-unix/{x.name}",
            *[a for k, v in env.items() for a in ("-e", f"{k}={v}")], IMAGE,
            "sh", "-c", f"mkdir -p /tmp/home /tmp/prefix /tmp/steam && exec python3 /opt/proton/proton run /opt/oriel-screen3d/{SAMPLE}",
        ]

    def keep_rules(self):
        """A reload of the configuration takes the rules away."""
        for name, code in self.rules.items():
            if not self.session.true(f"{name} and {name}:is_enabled()"):
                self.session.lua(code)

    def window(self):
        return next((c for c in self.session.query("clients") if c["class"] == "oriel-screen3d" and c["mapped"]), None)

    def watch(self):
        """What would have been a reason not to start is one to end."""
        now = find_panel(self.session, self.args.panel)
        if problem := panel_problem(now, self.args.panel):
            raise Ended(problem)
        if any(now[k] != self.panel[k] for k in ("name", "width", "height", "scale", "x", "y")):
            raise Ended("the monitor's mode or place changed")
        if problem := desktop_problem(self.session, now) or headset_problem(self.session):
            raise Ended(problem)
        if self.args.gpu == "nvidia" and (problem := nvidia_problem(self.session)):
            raise Ended(problem)
        return now

    def loop(self):
        say(f"\n{LOOK[self.args.mode]}\n\nThe desktop's bar and dock stay above the picture.\n\nTo end: q or Ctrl-C in this terminal.")
        begun, asked, asked_at = time.monotonic(), None, 0
        while True:
            if (passed := time.monotonic() - begun) > self.args.seconds:
                raise Ended(f"{self.args.seconds:.0f} s are over")
            self.alive()
            panel = self.watch()
            self.keep_rules()
            if asked is None and time.monotonic() > asked_at + 5:
                asked, asked_at = quiver(), time.monotonic()
            if asked and asked.poll() is not None:
                problem, asked = quiver_problem(asked), None
                if problem and problem.startswith("a game"):
                    raise Ended(problem)
            self.status(passed, panel)
            self.key(1)

    def status(self, passed, panel):
        if not sys.stdout.isatty():
            return
        eyes = self.page.read()
        where = "sees you, {:.0f} cm away".format(100 * (eyes[2][2] + eyes[2][5]) / 2) if eyes and eyes[1] else "DOES NOT SEE YOU"
        say(f"\r\x1b[K  {int(passed) // 60}:{int(passed) % 60:02}  monitor {'3D' if panel.get('srWeaving') else 'FLAT'}, tracker {where}", end="")

    def finish(self, **info):
        """Hands over to the janitor and waits until it is done."""
        with contextlib.suppress(OSError):
            self.tell(info=info)
        os.close(self.pipe)
        if self.janitor.wait() != 0:
            clean(self.notes)


def version():
    try:
        return (HERE / "VERSION").read_text().strip()
    except OSError:
        return "unknown"


def main():
    if sys.argv[1:2] == ["--janitor"]:
        return janitor(int(sys.argv[2]))

    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("mode", choices=("scene", "glass", "windows"), nargs="?", default="scene", help="default scene")
    p.add_argument("--check", action="store_true", help="only check, change nothing")
    p.add_argument("--gpu", choices=("amd", "nvidia"), default="amd", help="where the Windows program runs (default amd); nvidia only with windows")
    p.add_argument("--horizon", type=int, choices=(40, 60, 80), default=40, help="how many ms ahead the tracker predicts your eyes (default 40)")
    p.add_argument("--eye", choices=("1920x2160", "3840x2160"), default="1920x2160", help="size of the picture for each eye (default 1920x2160)")
    p.add_argument("--api", choices=("d3d11", "d3d12"), default="d3d11", help="of the Windows program (default d3d11)")
    p.add_argument("--source", choices=("leia", "sway", "fixed"), default="leia", help="the tracker, or simulated eyes (default leia)")
    p.add_argument("--seconds", type=float, default=600, help="end by itself after this long (default 600)")
    p.add_argument("--wait", type=float, default=15, help="how long to look for a viewer (default 15 s)")
    p.add_argument("--panel", default="Odyssey G90XF", help="part of the monitor's description, or its port (default 'Odyssey G90XF')")
    p.add_argument("--proton", type=pathlib.Path, default=PROTON, help=f"the Proton directory (default {PROTON.name})")
    p.add_argument("--keep-logs", action="store_true", help="keep the logs beside the result, also if nothing went wrong")
    args = p.parse_args()
    if args.gpu == "nvidia" and args.mode != "windows":
        p.error("--gpu nvidia is only for windows")

    try:
        session = Session.here()
        panel, problems = preflight(session, args)
    except Refused as e:
        problems = [str(e)]
    if problems:
        print("Not now, and nothing was changed:", *[f"  - {x}" for x in problems], sep="\n")
        return 1
    if args.check:
        print(f"Ready: {panel['description']} ({panel['name']}), 3D, {panel['refreshRate']:.0f} Hz. The eyes are only looked for in a real run.")
        return 0

    # Until the janitor has everything it needs, a signal waits.
    signals = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)
    signal.pthread_sigmask(signal.SIG_BLOCK, signals)
    names = {signal.SIGINT: "you pressed Ctrl-C", signal.SIGTERM: "the script was told to stop", signal.SIGHUP: "the terminal was closed"}

    def interrupted(number, _):
        for s in signals:
            signal.signal(s, signal.SIG_IGN)  # once is enough, the rest is the janitor's
        raise Ended(names[number])

    for s in signals:
        signal.signal(s, interrupted)
    run = Run(session, panel, args)
    code, info = 0, {}
    try:
        signal.pthread_sigmask(signal.SIG_UNBLOCK, signals)
        run.start()
        run.loop()
    except Ended as e:
        info = {"ended": str(e)}
        code = 0 if str(e).startswith(("you pressed", f"{args.seconds:.0f} s")) else 1
    except Exception as e:  # noqa: BLE001 it is said below, after which everything is taken back
        info, code = {"ended": str(e) or type(e).__name__, "failed": True}, 1
    for s in signals:
        signal.signal(s, signal.SIG_IGN)
    say(f"\nEnding: {info['ended']}")
    run.finish(**info)
    return code


if __name__ == "__main__":
    sys.exit(main())
