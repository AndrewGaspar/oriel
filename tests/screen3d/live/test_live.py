# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
"""live.py in the nested compositor, with simulated eyes: what it shows, when it refuses, and that nothing is left.

    test_live.sh            all
    test_live.sh ends       one, see the test_ functions

Runs in container.sh only. S3D_INSTALL is what install.sh made.
"""

import contextlib
import fcntl
import json
import math
import os
import pathlib
import pty
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import termios
import threading
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))

import rig  # noqa: E402 first, it adds the path of the next two

import nested  # noqa: E402
import numpy as np  # noqa: E402
import test_nested  # noqa: E402
from PIL import Image  # noqa: E402
from rig import check  # noqa: E402

INSTALL = pathlib.Path(os.environ["S3D_INSTALL"])
STUBS = pathlib.Path("/tmp/stubs")
KIT = pathlib.Path("/tmp/kit")  # a copy of INSTALL that a test may break
PANEL = nested.PANEL_NAME


def stub(name, text):
    """A program that live.py asks. Written anew for each test."""
    STUBS.mkdir(exist_ok=True)
    path = STUBS / f".{name}.new"
    path.write_text("#!/bin/sh\n" + text + "\n")
    path.chmod(0o755)
    path.rename(STUBS / name)


def stubs():
    stub("quiver", "echo 'nothing playing'")
    stub("systemctl", "echo active")
    stub("podman", f"exec python3 {HERE}/podman_outside.py \"$@\"")


class Desktop(rig.Rig):
    """The nested compositor without the rules that rig.py has for our window, and with settings like a real desktop's."""

    def _start(self):
        super(rig.Rig, self)._start()
        self.lua("hl.config({ decoration = { rounding = 12, depth_focused = 0.6, depth_unfocused = 0.2, dim_inactive = true, active_opacity = 0.9, inactive_opacity = 0.8, blur = { enabled = true }, shadow = { enabled = true } },"
                 " general = { border_size = 6, gaps_in = 20, gaps_out = 40 }, misc = { focus_on_activate = true } })")
        self.lua("hl.window_rule({ match = { class = '.*' }, opacity = '0.97 0.9' })")
        self.lua("hl.dispatch(hl.dsp.cursor.move({ x = 200, y = 200 }))")
        time.sleep(0.5)
        self.ctl("dismissnotify")
        self.errors = self.ctl("configerrors")


class Live:
    """live.py in a terminal."""

    def __init__(self, n, *args, kit=INSTALL, source="sway", env=None, seconds=60):
        self.n, self.text, self.kit = n, "", kit
        self.master, slave = pty.openpty()
        self.slave = slave
        self.before = termios.tcgetattr(slave)
        argv = [sys.executable, "-B", str(kit / "live.py"), *args, "--panel", PANEL, "--source", source, "--seconds", str(seconds)]
        full = {**n.env, "PATH": f"{STUBS}:/usr/bin", "TERM": "xterm", **({"DISPLAY": n.display()} if n.xwayland else {}), **(env or {})}

        def terminal():
            os.setsid()
            fcntl.ioctl(0, termios.TIOCSCTTY, 0)

        self.proc = subprocess.Popen(argv, env={k: v for k, v in full.items() if v is not None}, stdin=slave, stdout=slave, stderr=slave, preexec_fn=terminal)
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        with contextlib.suppress(OSError):
            while data := os.read(self.master, 4096):
                self.text += data.decode(errors="replace").replace("\r\n", "\n")

    def until(self, text, timeout=60):
        self.n.wait(f"'{text}' from live.py", lambda: text in self.text or self.proc.poll() is not None, timeout)
        if text not in self.text:
            raise RuntimeError(f"live.py ended with {self.proc.poll()}:\n{self.text}")
        return self

    def running(self, seconds=2.0):
        self.until("To end: q or Ctrl-C", 150)
        time.sleep(seconds)
        return self

    def janitor(self):
        return next(pid for pid, argv in processes() if "--janitor" in argv)

    def program(self, name):
        return next(pid for pid, argv in processes() if argv[0].endswith("/" + name))

    def end(self, timeout=40):
        """Waits for the script and for the janitor, which may live longer."""
        self.proc.wait(timeout)
        self.n.wait("the janitor", lambda: not any("--janitor" in argv for _, argv in processes()), timeout)
        time.sleep(0.1)
        return self.proc.returncode

    def close(self):
        for fd in (self.master, self.slave):
            with contextlib.suppress(OSError):
                os.close(fd)


def processes():
    out = []
    for p in pathlib.Path("/proc").glob("[0-9]*"):
        with contextlib.suppress(OSError):
            argv = (p / "cmdline").read_bytes().decode(errors="replace").split("\0")
            if any(a.startswith((str(INSTALL), str(KIT))) for a in argv) and p.name != str(os.getpid()):
                out.append((int(p.name), argv))
    return out


def leftovers(n, desktop=True):
    """What a run must not leave behind."""
    out = [" ".join(argv) for _, argv in processes()]
    out += [str(p) for p in n.rt.iterdir() if p.name.startswith("oriel") or p.name == "hypxr-eyes"]
    out += [str(p) for p in n.home.rglob("*") if p.is_file() and ".local/state/oriel-screen3d" not in str(p) and "oriel" in str(p)]
    if desktop:
        out += [f"variable {v}" for v in ("oriel_live_window", "oriel_live_app") if n.ctl(f"eval assert({v} == nil)") != "ok"]
        out += [f"window {c['class']} {c['title']}" for c in n.query("clients") if c["class"] == "oriel-screen3d" or c["title"] == "Mod sample"]
        if (now := n.ctl("configerrors")) != n.errors:
            out.append(f"errors of the configuration: {now}")
    return out


def results(n):
    return sorted((n.home / ".local/state/oriel-screen3d").glob("*.txt"))


def latest(n):
    return results(n)[-1].read_text()


def halves(n, name):
    image = np.asarray(Image.open(n.grim(n.logs / f"{name}.png")).convert("RGB")).astype(int)
    shutil.copy(n.logs / f"{name}.png", rig.KEPT)
    return image[:, : image.shape[1] // 2], image[:, image.shape[1] // 2 :]


def seen(half, color):
    """Bounding box of about this color, in fractions of the glass from the left and the top."""
    rows, columns = np.nonzero(abs(half - color).sum(axis=2) < 30)
    if len(rows) < 50:
        return None
    h, w = half.shape[:2]
    return columns.min() / w, rows.min() / h, (columns.max() + 1) / w, (rows.max() + 1) / h


def srgb(linear):
    return tuple(round(255 * (1.055 * v ** (1 / 2.4) - 0.055)) for v in linear)


def on_glass(point, eye, size=nested.PANEL_M):
    t = eye[2] / (eye[2] - point[2])
    x, y = (e + (p - e) * t for p, e in zip(point[:2], eye))
    return x / size[0] + 0.5, 0.5 - y / size[1]


def same_eyes(n):
    """Where the page has the viewer."""
    v = struct.unpack_from("<IIIIq6f", (n.rt / "hypxr-eyes").read_bytes())
    return v[5:8], v[8:11]


def test_scene():
    """The picture is where the eyes and the places in scene.frag put it, whatever the desktop does to other windows."""
    with Desktop(xwayland=False) as n:
        run = Live(n, "scene", source="fixed").running(2)
        w = n.output()
        check("covers the panel", (w["at"], w["size"], w["pinned"], w["floating"]) == ([2048, 0], [2560, 1440], True, True), f"{w['at']} {w['size']}")
        check("3D is on", n.panel()["srWeaving"] is True)
        check("the monitor stays awake", w["inhibitingIdle"] is True)
        left, right = halves(n, "scene")
        for half, eye, name in zip((left, right), same_eyes(n), ("left", "right")):
            # FRONT's face is in front of everything.
            box = seen(half, srgb((1.0, 0.35, 0.05)))
            a, b = on_glass((-0.120, -0.015, 0.085), eye), on_glass((-0.070, -0.065, 0.085), eye)
            off = max(abs(x - y) for x, y in zip(box, (*a, *b)))
            check(f"FRONT for the {name} eye", off < 0.0015, f"off by {off * 597:.2f} mm")
            box = seen(half, srgb((0.15, 0.35, 1.0)))
            b = on_glass((0.140, -0.080, -0.095), eye)
            off = max(abs(box[2] - b[0]), abs(box[3] - b[1]))
            check(f"BACK for the {name} eye", off < 0.0015, f"off by {off * 597:.2f} mm")
        h, w = left.shape[:2]
        top = slice(int(h * 0.06), int(h * 0.22))
        fields = [(half[top, int(w * a) : int(w * b)] > 200).all(axis=2).sum() for half in (left, right) for a, b in ((0.44, 0.50), (0.50, 0.56))]
        check("only the left eye sees the L, only the right one the R", fields[0] > 500 and fields[3] > 500 and fields[1] == fields[2] == 0, str(fields))
        # Nothing of the desktop's: no round corners, border, shadow, dimming.
        corner = left[:40, :40]
        check("no frame or round corner", (corner.max(axis=2) > 25).all() and corner.std() < 40, f"{corner.min()} {corner.std():.1f}")
        check("light", seen(left, srgb((0.0, 0.7, 0.1))) is not None)
        os.write(run.master, b"q")
        code = run.end()
        check("ended", code == 0 and "you pressed q" in run.text, run.text[-300:])
        check("nothing left", not leftovers(n), str(leftovers(n)))
        print(latest(n))


def test_glass():
    """The chart is the same for both eyes, and stays where it is while the viewer moves."""
    with Desktop(xwayland=False) as n:
        for eye in ("1920x2160", "3840x2160"):
            run = Live(n, "glass", "--eye", eye, "--horizon", "60").running(1)
            pictures = []
            for i in range(4):
                pictures += halves(n, f"glass-{eye}-{i}")
                time.sleep(0.6)
            h, w = pictures[0].shape[:2]
            chart = (slice(int(h * 0.14), int(h * 0.86)), slice(int(w * 0.15), int(w * 0.85)))
            field = (slice(int(h * 0.10), int(h * 0.35)), slice(int(w * 0.68), int(w * 0.86)))  # L and R
            cut = []
            for p in pictures:
                p = p.copy()
                p[field] = 0
                cut.append(p[chart])
            differ = [max((abs(a - b).max(axis=2) > 40).mean() for b in cut) for a in cut[:1]][0]
            around = max((abs(pictures[0][:, : int(w * 0.13)] - p[:, : int(w * 0.13)]).max(axis=2) > 40).mean() for p in pictures)
            check(f"{eye}: the chart is the same in all pictures", differ < 0.0005, f"{differ:.5f} of it differs")
            check(f"{eye}: the grid around it is not", around > 0.01, f"{around:.3f} differs")
            sized = next(line for line in (find_run(n) / "program.log").read_text().splitlines() if line.startswith("size,"))
            check(f"{eye}: size", sized == "size," + eye.replace("x", ","), sized)
            os.write(run.master, b"q")
            check("ended", run.end() == 0 and not leftovers(n), run.text[-300:] + str(leftovers(n)))
            print(latest(n))


def find_run(n):
    return next(n.rt.glob("oriel-live-*"))


def test_focus():
    """In a real terminal, on the panel itself or on the other monitor: it keeps the keyboard, and one q ends it."""
    soft = {"LIBGL_ALWAYS_SOFTWARE": "1", "GALLIUM_DRIVER": "llvmpipe"}
    with Desktop(xwayland=False) as n:
        for where, x in (("the other monitor", 300), ("the panel", 2700)):
            n.lua(f"hl.dispatch(hl.dsp.cursor.move({{ x = {x}, y = 500 }}))")
            n.lua(f"hl.dispatch(hl.dsp.focus({{ monitor = '{PANEL if x > 2048 else 'WAYLAND-1'}' }}))")
            n.lua(f"hl.dispatch(hl.dsp.cursor.move({{ x = {x}, y = 500 }}))")
            out, script = n.logs / f"typed{x}", n.logs / "run.sh"
            script.write_text(f"PATH={STUBS}:/usr/bin python3 -B {INSTALL}/live.py scene --panel {PANEL} --source sway 2>&1 | tee {out}.txt; echo done >{out}; cat >>{out}")
            term = n.spawn("kitty", ["/usr/bin/kitty", "--config", "NONE", "sh", script], soft)
            focus = lambda: (n.query("activewindow").get("class"), n.query("cursorpos")["x"])
            n.wait("the terminal", lambda: focus()[0] == "kitty", 30)
            before = focus()
            text = pathlib.Path(f"{out}.txt")
            n.wait("the window", lambda: n.output() or out.exists(), 60)
            check("it started", n.output() is not None, text.read_text() if n.output() is None else "")
            time.sleep(2)
            at = n.clients()["kitty"]["monitor"]
            check("the picture is over everything", n.panel()["srWeaving"] and all(seen(half, srgb((1.0, 0.35, 0.05))) for half in halves(n, "focus")))
            check(f"terminal on {where}: keeps the keyboard, and the mouse its place", focus() == before and at == (x > 2048), f"{before} {focus()}, monitor {at}")
            if x > 2048:
                n.lua("hl.dispatch(hl.dsp.cursor.move({ x = 3000, y = 700 }))")
                mouse = n.pointer()
                for down in (1, 0):
                    mouse.button(down)
                time.sleep(0.3)
                check("also after a click into the picture", focus()[0] == "kitty", str(focus()))
            keyboard = n.keyboard()
            time.sleep(0.3)
            keyboard.key(16)  # q
            n.wait("the end", out.exists, 30)
            time.sleep(0.3)
            check("q ended it", "you pressed q" in text.read_text() and out.read_text() == "done\n", text.read_text()[-200:])
            check("the terminal still has the keyboard", focus()[0] == "kitty", str(focus()))
            check("nothing left", not leftovers(n), str(leftovers(n)))
            n.end(term)
        # A window that looks like ours is an ordinary one now.
        n.spawn("other", ["/usr/bin/kitty", "--config", "NONE", "--class", "oriel-screen3d", "sleep", "60"], soft)
        w = n.wait("a window", n.output, 30)
        check("the rule has no effect any more", not w["floating"] and not w["pinned"], f"{w['floating']} {w['pinned']}")


def kill(pid, sig=signal.SIGKILL):
    os.kill(pid, sig)


def ends(n):
    """name, how to end it, the reason in the result, exit code."""
    set_panel = lambda **kw: n.lua("hl.monitor({ %s })" % ", ".join(f"{k} = '{v}'" for k, v in {"output": PANEL, "mode": "3840x2160@60", "position": "2048x0", "scale": "1.5", "stereo": "sr", **kw}.items()))
    headset = n.home / ".config/openxr/1/active_runtime.json"

    def put_on():
        headset.parent.mkdir(parents=True, exist_ok=True)
        headset.write_text("{}")

    def hang_up(r):
        os.close(r.master)

    return [
        ("q", lambda r: os.write(r.master, b"q"), "you pressed q", 0, None),
        ("Ctrl-C", lambda r: os.write(r.master, b"\x03"), "you pressed Ctrl-C", 0, None),
        ("Ctrl-C three times", lambda r: [(os.write(r.master, b"\x03"), time.sleep(0.05)) for _ in range(3)], "you pressed Ctrl-C", 0, None),
        ("SIGTERM", lambda r: r.proc.terminate(), "told to stop", 1, None),
        ("closed terminal", hang_up, "terminal was closed", 1, None),
        ("SIGKILL", lambda r: r.proc.kill(), "the script itself was killed", -9, None),
        ("time", None, "are over", 0, None),
        ("the program dies", lambda r: kill(r.program("scene")), "program ended by itself with -9", 1, None),
        ("the service dies", lambda r: kill(r.program("oriel-screen3d-service")), "ended by itself with", 1, None),
        ("the service hangs", lambda r: (kill(r.program("oriel-screen3d-service"), signal.SIGSTOP), os.write(r.master, b"q")), "you pressed q", 0, None),
        ("the eyes die", lambda r: kill(r.program("hypxr-eyes")), "eyes ended by itself", 1, None),
        ("the janitor dies", lambda r: kill(r.janitor()), "cleans up was killed", 1, None),
        ("the panel goes to sleep", lambda r: n.lua(f"hl.dispatch(hl.dsp.dpms({{ action = 'off', monitor = '{PANEL}' }}))"), "is asleep", 1, lambda: n.lua(f"hl.dispatch(hl.dsp.dpms({{ action = 'on', monitor = '{PANEL}' }}))")),
        ("120 Hz", lambda r: set_panel(mode="3840x2160@120"), "runs at 120 Hz", 1, set_panel),
        ("3D off", lambda r: set_panel(stereo="off"), "not in 3D mode", 1, set_panel),
        ("a game starts", lambda r: stub("quiver", "echo 'Some Game (steam)'"), "a game is running", 1, stubs),
        ("a headset", lambda r: put_on(), "a headset is in use", 1, headset.unlink),
    ]


def test_ends():
    """Every way to end takes everything back."""
    only = os.environ.get("S3D_END")
    with Desktop(xwayland=False) as n:
        for name, act, reason, code, restore in ends(n):
            if only and only != name:
                continue
            stubs()
            count = len(results(n))
            run = Live(n, "scene", seconds=60 if act else 4).running(0 if act is None else 2.5)
            kept = run.before
            if act:
                act(run)
            got = run.end()
            check(f"{name}: exit code", got == code, str(got))
            text = latest(n) if len(results(n)) > count else "no result"
            check(f"{name}: reason and numbers in the result", reason in text and re.search(r"window: \d+\.\d pictures/s", text) is not None, text)
            if name != "closed terminal":
                check(f"{name}: the terminal is as before", termios.tcgetattr(run.slave) == kept)
            run.close()
            if restore:
                restore()
                n.wait("the panel", lambda: n.panel().get("srHelper") == "ready" and n.panel()["dpmsStatus"], 20)
            check(f"{name}: nothing left", not leftovers(n), str(leftovers(n)))

        if only:
            return
        stubs()
        # Both killed: the programs end, the files stay, and the next run says so.
        run = Live(n, "scene").running()
        kill(run.janitor())
        run.proc.kill()
        run.proc.wait()
        n.wait("the programs to end", lambda: not processes(), 10)
        again = Live(n, "scene")
        check("script and janitor killed: the next run refuses", again.end() == 1 and "left by an earlier" in again.text and "rm /" in again.text, again.text)
        for path in re.findall(r"rm (/\S+)", again.text):
            os.unlink(path)
        for p in n.rt.glob("oriel*"):
            shutil.rmtree(p) if p.is_dir() else p.unlink()
        run = Live(n, "scene").running()
        os.write(run.master, b"q")
        check("and works after what it says", run.end() == 0 and not leftovers(n), str(leftovers(n)))


def test_early():
    """Ended before it was up."""
    with Desktop(xwayland=False) as n:
        for delay in (0.15, 0.3, 0.5, 0.8, 1.1, 1.5, 2.0):
            for sig in (signal.SIGINT, signal.SIGKILL):
                run = Live(n, "scene")
                time.sleep(delay)
                run.proc.send_signal(sig)
                run.end()
                run.close()
                left = leftovers(n)
                check(f"{sig.name} after {delay} s: nothing left", not left, f"{left}\n{run.text}")


def test_reload():
    """A reload of the configuration takes the rule away, and live.py puts it back."""
    with Desktop(xwayland=False) as n:
        run = Live(n, "scene").running()
        for _ in range(3):
            n.ctl("reload")
            time.sleep(2.5)
        w = n.output()
        check("still over the panel", (w["at"], w["size"], w["pinned"]) == ([2048, 0], [2560, 1440], True), f"{w['at']} {w['size']} {w['pinned']}")
        check("still 3D", n.panel()["srWeaving"] is True)
        check("the rule is there", n.ctl("eval assert(oriel_live_window:is_enabled())") == "ok")
        check("still running", run.proc.poll() is None, run.text[-500:])
        os.write(run.master, b"q")
        n.errors = n.ctl("configerrors")
        check("nothing left", run.end() == 0 and not leftovers(n), str(leftovers(n)))
        run = Live(n, "scene").running()
        run.proc.kill()
        n.ctl("reload")
        run.end()
        check("reload and SIGKILL: nothing left", not leftovers(n), str(leftovers(n)))


def test_xr():
    """The desktop looks for headsets, and must not take this service for one."""
    with Desktop(xwayland=False) as n:
        n.lua("hl.config({ openxr = { enabled = true } })")
        state = lambda: n.query("openxr")["state"]
        n.wait("the desktop to look for a headset", lambda: state() == "unavailable", 10)
        log = lambda: "".join(p.read_text(errors="replace") for p in n.rt.glob("hypr/*/hyprland.log"))
        before = len(log())
        run = Live(n, "scene").running()
        seen_states = set()
        for _ in range(50):
            seen_states.add(state())
            time.sleep(0.1)
        names = [(pathlib.Path(f"/proc/{pid}/comm").read_text().strip()) for pid, _ in processes()]
        check("no XR session", seen_states == {"unavailable"}, str(seen_states))
        check("nothing of Monado's names", not (n.rt / "monado_comp_ipc").exists() and not (n.rt / "monado.pid").exists() and not any("monado" in x for x in names), str(names))
        os.write(run.master, b"q")
        check("nothing left", run.end() == 0 and not leftovers(n) and state() == "unavailable", str(leftovers(n)))
        print("  the desktop's log of XR meanwhile:", [line for line in log()[before:].splitlines() if "xr" in line.lower() and "oriel" not in line.lower()][:10])


def test_desktop_dies():
    with Desktop(xwayland=False) as n:
        run = Live(n, "scene").running()
        kill(n.hyprland.pid)
        code = run.end()
        check("the compositor dies: it ends", code == 1, run.text[-500:])
        check("nothing left", not leftovers(n, desktop=False), str(leftovers(n, desktop=False)))


class Relay:
    """The compositor's socket with some answers replaced."""

    def __init__(self, n, **answers):
        self.n, self.answers = n, answers
        self.dir = n.rt / "hypr/relay"
        self.dir.mkdir()
        shutil.copy(n.instance / "hyprland.lock", self.dir)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.bind(str(self.dir / ".socket.sock"))
        self.sock.listen()
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        with contextlib.suppress(OSError):
            while True:
                with self.sock.accept()[0] as s:
                    request = s.recv(65536).decode()
                    s.sendall((self.answers.get(request.split("/", 1)[1]) or self.n._request(request)).encode())

    def close(self):
        self.sock.shutdown(socket.SHUT_RDWR)
        self.sock.close()
        shutil.rmtree(self.dir)


def test_refusals():
    """Each says what is wrong, and changes nothing."""
    with Desktop(xwayland=False) as n:
        def refused(name, says, *args, **kw):
            files = sorted(str(p) for p in n.rt.iterdir())
            count = len(results(n))
            run = Live(n, *(args or ("scene",)), **kw)
            code = run.end()
            lines = [line for line in run.text.splitlines() if line.strip()]
            check(f"{name}: refused", code == 1 and says in run.text and "nothing was changed" in run.text, run.text)
            check(f"{name}: says only that", len(lines) == 2, run.text)
            check(f"{name}: nothing changed", sorted(str(p) for p in n.rt.iterdir()) == files and len(results(n)) == count and not processes() and n.output() is None
                  and n.ctl("eval assert(oriel_live_window == nil)") == "ok")
            run.close()

        monitor = lambda **kw: (n.lua("hl.monitor({ %s })" % ", ".join(f"{k} = {v!r}" for k, v in {"output": PANEL, "mode": "3840x2160@60", "position": "2048x0", "scale": "1.5", "stereo": "sr", **kw}.items())), time.sleep(1))
        ok = Live(n, "--check")
        check("--check says it is ready", ok.end() == 0 and "Ready" in ok.text and not leftovers(n), ok.text)

        refused("no session", "not a terminal on a HypXRland desktop", env={"HYPRLAND_INSTANCE_SIGNATURE": None})
        refused("another session", "doesn't answer", env={"HYPRLAND_INSTANCE_SIGNATURE": "gone"})

        relay = Relay(n, monitors=None)
        relay.answers["monitors all"] = json.dumps([m for m in n.query("monitors all") if m["name"] != PANEL])
        refused("no panel", "no monitor whose description has", env={"HYPRLAND_INSTANCE_SIGNATURE": "relay"})
        relay.answers = {"monitors all": json.dumps([{**m, "description": "Samsung Electric Company Odyssey G90XF X1"} if m["name"] == PANEL else {**m, "name": "DP-9"} for m in n.query("monitors all")])}
        run = subprocess.run([sys.executable, "-B", str(INSTALL / "live.py"), "--check", "--source", "fixed"], env={**n.env, "PATH": f"{STUBS}:/usr/bin", "HYPRLAND_INSTANCE_SIGNATURE": "relay"}, capture_output=True, text=True)
        check("found by its description", run.returncode == 0 and "Odyssey G90XF" in run.stdout, run.stdout + run.stderr)
        relay.answers = {"locked": "true"}
        refused("locked", "the screen is locked", env={"HYPRLAND_INSTANCE_SIGNATURE": "relay"})
        relay.answers = {"openxr": '{"state": "focused"}'}
        refused("an XR session", "the desktop has an XR session", env={"HYPRLAND_INSTANCE_SIGNATURE": "relay"})
        relay.answers = {"monitors all": json.dumps([{**m, "srHelper": "failed: no lens"} if m["name"] == PANEL else m for m in n.query("monitors all")])}
        refused("no weaving", "failed: no lens", env={"HYPRLAND_INSTANCE_SIGNATURE": "relay"})
        relay.close()

        n.lua(f"hl.dispatch(hl.dsp.dpms({{ action = 'off', monitor = '{PANEL}' }}))")
        time.sleep(0.5)
        refused("asleep", "is asleep")
        n.lua(f"hl.dispatch(hl.dsp.dpms({{ action = 'on', monitor = '{PANEL}' }}))")
        for name, change, says in (("no 3D", {"stereo": "off"}, "not in 3D mode"), ("120 Hz", {"mode": "3840x2160@120"}, "runs at 120 Hz"), ("rotated", {"transform": 2}, "is rotated")):
            monitor(**change)
            refused(name, says)
            monitor(**({"transform": 0} if name == "rotated" else {}))
        n.wait("the panel", lambda: n.panel().get("srHelper") == "ready", 20)

        stub("quiver", "echo 'Some Game (steam)'")
        refused("a game", "a game is running (Quiver: Some Game")
        stub("quiver", "echo 'no daemon'; exit 1")
        refused("no Quiver", "can't tell if a game is running")
        stub("quiver", "sleep 30")
        refused("Quiver hangs", "can't tell if a game is running")
        (STUBS / "quiver").unlink()
        refused("no quiver at all", "can't tell if a game is running")
        stubs()

        soft = {"LIBGL_ALWAYS_SOFTWARE": "1", "GALLIUM_DRIVER": "llvmpipe"}
        game = n.spawn("game", ["/usr/bin/kitty", "--config", "NONE", "--class", "steam_app_1234", "sleep", "60"], soft)
        n.wait("a window", lambda: "steam_app_1234" in n.clients(), 30)
        refused("a game's window", "a game's window is open")
        n.end(game)
        n.lua(f"hl.dispatch(hl.dsp.focus({{ monitor = '{PANEL}' }}))")
        film = n.spawn("film", ["/usr/bin/kitty", "--config", "NONE", "--class", "film", "sleep", "60"], soft)
        n.wait("a window", lambda: "film" in n.clients(), 30)
        time.sleep(1)
        n.lua("hl.dispatch(hl.dsp.window.fullscreen({ mode = 'fullscreen', action = 'set' }))")
        n.wait("fullscreen", lambda: n.clients()["film"]["fullscreen"] == 2, 5)
        refused("a fullscreen window", "a fullscreen window is on the 3D monitor")
        n.end(film)

        active = n.home / ".config/openxr/1/active_runtime.json"
        active.parent.mkdir(parents=True)
        active.symlink_to("/gone.json")
        refused("a headset", "a headset is in use")
        active.unlink()
        (n.rt / "monado_comp_ipc").touch()
        refused("another service", "monado_comp_ipc exists")
        (n.rt / "monado_comp_ipc").unlink()

        for name in ("oriel_screen3d_ipc", "oriel_screen3d.pid", "hypxr-eyes"):
            (n.rt / name).touch()
            refused(f"{name} left over", f"rm {n.rt / name}")
            (n.rt / name).unlink()
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.bind(str(n.rt / "oriel_screen3d_ipc"))
            s.listen()
            refused("a service that runs", "already runs, for something else")
        (n.rt / "oriel_screen3d_ipc").unlink()
        eyes = n.eyes()
        refused("a hypxr-eyes that runs", "hypxr-eyes already runs")
        n.end(eyes)
        (n.rt / "hypxr-eyes").unlink()

        stub("systemctl", "echo inactive; exit 3")
        refused("no tracker", "leiasr.service is inactive", source="leia")
        stubs()
        refused("the camera is not there", "camera and lens are not on USB", source="leia")

        proton = ("windows", "--proton", os.environ["PROTON"])
        refused("windows without Xwayland", "no Xwayland", *proton)
        stub("podman", "exit 1")
        refused("no container image", "is not there", *proton, env={"DISPLAY": ":0"})
        refused("no Proton", "no Proton in /nowhere", "windows", "--proton", "/nowhere")
        shutil.copytree(INSTALL, KIT)
        (KIT / "bin/scene").unlink()
        refused("something is missing", f"missing: {KIT}/bin/scene", kit=KIT)
        shutil.copy(INSTALL / "bin/scene", KIT / "bin/scene")
        stubs()

        # These are seen only after the start, so they also have to clean up.
        def fails(name, says, *args, **kw):
            run = Live(n, *(args or ("scene",)), kit=KIT, **kw)
            code = run.end()
            check(f"{name}: says so", code == 1 and says in run.text, run.text)
            check(f"{name}: nothing left", not leftovers(n), str(leftovers(n)))
            run.close()

        page = "import os,struct,sys,time\nf=open(os.environ['XDG_RUNTIME_DIR']+'/hypxr-eyes','wb',0)\nwhile 1:\n f.seek(0);f.write(struct.pack('<IIIIq6f64s',0x53455948,1,2,%s,time.monotonic_ns(),-.03,0,.6,.03,0,.6,b'x'));time.sleep(.01)\n"
        for name, flags in (("nobody there", "0"), ("only now and then", "int(time.time()*5)%2")):
            (KIT / "bin/hypxr-eyes").write_text("#!/usr/bin/python3\n" + page % flags)
            fails(name, "the eye tracker saw nobody within 3 s", "scene", "--wait", "3")
        (KIT / "bin/hypxr-eyes").write_text("#!/bin/sh\necho hypxr-eyes: srCreateInstance failed; exit 1\n")
        fails("no eyes", "srCreateInstance failed")
        shutil.copy(INSTALL / "bin/hypxr-eyes", KIT / "bin/hypxr-eyes")
        (KIT / "bin/oriel-screen3d-service").write_text("#!/bin/sh\necho no Vulkan; exit 1\n")
        fails("the service doesn't start", "no Vulkan")
        shutil.copy(INSTALL / "bin/oriel-screen3d-service", KIT / "bin/oriel-screen3d-service")
        (KIT / "bin/scene").write_text("#!/bin/sh\necho failed,xrCreateInstance; exit 3\n")
        fails("the program doesn't start", "failed,xrCreateInstance")


def test_windows():
    """The Windows program in the container that live.py asks for, started by test_live.sh outside of this one."""
    with Desktop() as n:
        for api in ("d3d11", "d3d12"):
            run = Live(n, "windows", "--api", api, "--proton", os.environ["PROTON"], "--keep-logs", seconds=60).running(3)
            check(f"{api}: 3D is on", n.panel()["srWeaving"] is True)
            left, right = halves(n, f"windows-{api}")
            # Red is on the glass, cyan in front of it, white behind.
            red, cyan = [[seen(h, c) for h in (left, right)] for c in ((255, 0, 0), (0, 255, 255))]
            shift = lambda pair: (pair[0][0] - pair[1][0]) * nested.PANEL_M[0] * 1000 if all(pair) else math.nan
            check(f"{api}: red is on the glass", abs(shift(red)) < 1.0, f"{shift(red):.2f} mm")
            check(f"{api}: cyan is in front of it", shift(cyan) > 3, f"{shift(cyan):.2f} mm")
            check(f"{api}: focus and errors", n.ctl("configerrors") == n.errors)
            if api == "d3d11":
                os.write(run.master, b"q")
                check(f"{api}: ended", run.end() == 0, run.text[-500:])
            else:
                run.proc.kill()
                run.end()
            check(f"{api}: nothing left", not leftovers(n), str(leftovers(n)))
            check(f"{api}: no container left", not re.search(r"^oriel-live-\d+-disp$", outside("ps", "-a", "--format", "{{.Names}}"), re.M))
            print(latest(n))


def outside(*args):
    return subprocess.run([str(STUBS / "podman"), *args], capture_output=True, text=True).stdout


def test_nvidia():
    """Only what live.py would start. The NVIDIA GPU is not touched."""
    sys.path.insert(0, str(INSTALL))
    import live
    os.environ |= {"DISPLAY": ":0", "XDG_RUNTIME_DIR": "/tmp"}
    pathlib.Path("/tmp/.X11-unix").mkdir(exist_ok=True)
    pathlib.Path("/tmp/.X11-unix/X0").touch()
    r = live.Run.__new__(live.Run)
    r.runtime, r.dir = pathlib.Path("/tmp"), pathlib.Path("/tmp/x")
    argv = {}
    for gpu in ("amd", "nvidia"):
        r.args = type("Args", (), {"gpu": gpu, "api": "d3d11", "proton": pathlib.Path("/opt/p")})
        argv[gpu] = r.container("name")
    check("the program gets the NVIDIA GPU only when asked", "nvidia.com/gpu=all" in argv["nvidia"] and not any("nvidia" in a for a in argv["amd"]))
    check("and its driver", "VK_LOADER_DRIVERS_SELECT=*nvidia*" in argv["nvidia"])
    check("both GPUs are found by their drivers", live.render_node("amdgpu") and live.render_node("nvidia"), f"{live.render_node('amdgpu')} {live.render_node('nvidia')}")
    os.unlink("/tmp/.X11-unix/X0")


def main():
    tests = {k.removeprefix("test_"): v for k, v in globals().items() if k.startswith("test_") and callable(v)}
    for name in sys.argv[1:] or tests:
        print(f"== {name}", flush=True)
        stubs()
        shutil.rmtree(KIT, ignore_errors=True)
        try:
            tests[name]()
        except Exception as e:  # noqa: BLE001 the other tests still count
            check(name, False, f"{type(e).__name__}: {e}")
    print(f"{len(test_nested.FAILED)} failed: {test_nested.FAILED}" if test_nested.FAILED else "all passed")
    return bool(test_nested.FAILED)


if __name__ == "__main__":
    sys.exit(main())
