#!/usr/bin/env python3
# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
"""End to end checks of the 3D screen, see doc/screen3d.md. Runs in container.sh only.

Expected values are worked out here and in test_nested.py from the layout and the physics, not read back from the
runtime.
"""

import itertools
import math
import os
import pathlib
import re
import subprocess
import sys
import threading
import time
from collections import Counter

import numpy as np
from PIL import Image

import rig
from rig import FULL, Rig, check, game_view, nested, percentiles, session_frames, settle
from test_proton import MARKERS, check_picture, eye_pair, game_pixels, look, view_error

HERE = pathlib.Path(__file__).resolve().parent
BACKGROUND = (64, 64, 137)  # (0.05, 0.05, 0.25) in sRGB


def picture(n, s, name, at, ipd=0.063):
    eyes = eye_pair(at, ipd)
    error = view_error(s.view(), FULL, eyes)
    check(f"{name}: views", error < 1e-5, f"largest error {error:.1e}")
    panes = look(n, n.logs / f"{name.replace(' ', '-')}.png", FULL)
    check_picture(name, panes, FULL, eyes)
    share = game_pixels(panes)
    check(f"{name}: nothing of the game's own picture", share == 0, f"{share:.4f}")


def test_views():
    for api in ("d3d11", "d3d12"):
        print(f"views: {api}")
        with Rig() as n:
            n.service()
            eyes = n.eyes("--at", "0,0.12,0.65")
            s = n.game(MOD_API=api)
            settle(n)
            for c in n.query("clients"):
                print("      window", c["class"], c["title"], c["at"], c["size"], "xwayland", c["xwayland"], "pinned", c["pinned"])
            print("      panel: weaving", n.panel().get("srWeaving"), "| recommended", s.all("recommended")[-1][2:4], "| flags", s.all("locate_result")[-1][3])
            told = (n.logs / "service1.log").read_text() + (n.logs / "mod.log").read_text()
            check(f"{api}: the game is on the GPU that the service names", "matches 0" not in told and "Did not find the runtime suggested GPU" not in told)
            check(f"{api}: the output's window is one half per eye, by its tag", bool(n.panel().get("srWeaving")))
            picture(n, s, f"{api} still", (0, 0.12, 0.65))
            n.end(eyes)
            n.eyes("--at", "-0.15,-0.05,0.8", "--ipd", "0.07")
            time.sleep(1.5)
            picture(n, s, f"{api} viewer moved", (-0.15, -0.05, 0.8), 0.07)
            print("     ", s.seconds()[-1])
            s.close()


def views_and_times(s):
    """What each frame was told: display time, view."""
    out, last = [], None
    for line in s.lines():
        f = line.split(",")
        if f[0] == "views" and len(f) == 24:
            v = [float(x) for x in f[2:]]
            last = {"fov": (v[0:4], v[11:15]), "pose": (v[4:7], v[15:18]), "orientation": (v[7:11], v[18:22])}
        elif f[0] == "frame" and len(f) == 9 and last:
            out.append((int(f[1]), last))
    return out


def find_markers(panes):
    """Where the markers are in each eye's half, in pixels of the whole screen."""
    found = []
    for pane in panes:
        for color, _ in MARKERS.values():
            lines, cols = np.nonzero(abs(pane - color).sum(axis=2) < 30)
            found.append(((cols.min() + cols.max() + 1) + 4, (lines.min() + lines.max() + 1) / 2 + 3) if len(cols) else (1e9, 1e9))
    return found


def marker_error(found, view):
    """How far the markers of both eyes are from where this one view puts them, in pixels."""
    want = []
    for fov, pos in zip(view["fov"], view["pose"]):
        left, right, up, down = (math.tan(a) for a in fov)
        for _, point in MARKERS.values():
            d = [p - q for p, q in zip(point, pos)]
            want.append(((d[0] / -d[2] - left) / (right - left) * FULL[2], (up - d[1] / -d[2]) / (up - down) * FULL[3]))
    return max(abs(a - b) for g, w in zip(found, want) for a, b in zip(g, w))


class Sway:
    """The viewer of `hypxr-eyes --source sway`, whose phase is that of the monotonic clock."""

    def __init__(self, at, amplitude, period):
        self.at, self.amplitude, self.period = at, amplitude, period
        self.speed = 2 * math.pi / period * amplitude
        self.acceleration = 2 * math.pi / period * self.speed

    def eyes(self, time_ns):
        angle = 2 * math.pi * (time_ns % round(self.period * 1e9)) / 1e9 / self.period
        return eye_pair((self.at[0] + self.amplitude * math.sin(angle), *self.at[1:]))

    def limit(self, beyond_ns, base=0.03, longest=0.02):
        """How wrong the driver may be that long after the tracker's newest sample, in metres: the eyes go on along a line
        through two samples that are at most `base` apart, and stay where they are after `longest`."""
        ahead = min(beyond_ns / 1e9, longest)
        return self.acceleration * ahead * (ahead + base) / 2 + self.speed * (beyond_ns / 1e9 - ahead) + 1e-6


def clock_offset(told, metrics):
    """From the app's clock to the monotonic one. All frames have to agree on it, to the nanosecond."""
    shown = {f["display"] for f in session_frames(metrics) if f.get("display")}
    offsets = Counter(d - t for t, _ in told[len(told) // 2 :][:3] for d in shown)
    best = max(offsets, key=lambda o: sum(t + o in shown for t, _ in told))
    return best, sum(t + best in shown for t, _ in told)


def test_moving():
    viewer = Sway((0, 0.12, 0.65), 0.1, 4)
    # How much further ahead pictures are asked for than usual, and how far the tracker predicts, 40 by default. In the
    # last case nearly all pictures are for a time after the tracker's newest sample.
    for api, layout, late, horizon in (("d3d11", "sbs", 0, 40), ("d3d12", "two", 0, 40), ("d3d11", "sbs", 30, 100), ("d3d11", "sbs", 30, 40)):
        name = f"{api}, {layout}" + (f", {late} ms further ahead, tracker {horizon} ms" if late else "")
        print(f"moving: {name}")
        with Rig() as n:
            n.service(SCREEN3D_LOG="debug", **({"SCREEN3D_COMP_TIME_MS": 6 + late} if late else {}))
            n.eyes("--horizon", str(horizon), "--source", "sway", "--amplitude", f"{viewer.amplitude},0,0", "--period", str(viewer.period), "--at", ",".join(map(str, viewer.at)))
            s = n.game(MOD_API=api, MOD_LAYOUT=layout, MOD_FRAMES=1)
            settle(n, 2)
            pictures = [find_markers(look(n, n.logs / f"moving-{api}-{late}-{horizon}-{i}.png", FULL)) for i in range(8)]
            time.sleep(0.5)
            told = views_and_times(s)[60:]
            offset, same = clock_offset(told, n.metrics)
            check(f"{name}: the app's clock keeps its distance from ours", same >= len(told) - 1, f"for {same} of {len(told)} frames")

            # By the driver's own account, there is no other way to know which sample had arrived when it was asked.
            beyond = {}
            for at, by in re.findall(r"Eyes at (\d+) are (\d+) ns beyond", (n.logs / "service1.log").read_text()):
                beyond.setdefault(int(at), int(by))

            inside, after = [], []
            for i, (t, view) in enumerate(told):
                eyes, by = viewer.eyes(t + offset), beyond.get(t + offset, 0)
                off = max(math.dist(p, game_view(FULL, e)[1]) for p, e in zip(view["pose"], eyes))
                if by == 0:
                    inside.append((view_error(view, FULL, eyes), off, i))
                else:
                    # Right for the eyes that it was made for, and those not too far from the real ones.
                    x = (view["pose"][0][0] + view["pose"][1][0]) / 2
                    after.append((view_error(view, FULL, eye_pair((x, *viewer.at[1:]))), off, i, by, viewer.limit(by)))

            if late > 0 and horizon <= 40:
                check(f"{name}: most pictures are for after the tracker's newest sample", len(after) > len(told) / 2, f"{len(after)} of {len(told)}")
            else:
                worst = max(inside, default=(1, 0, 0))
                check(f"{name}: views at the time they are for", worst[0] < 1e-5, f"largest error {worst[0]:.1e}, {len(inside)} frames")
            if inside:
                print("      eyes from where they really are, µm:", percentiles([1e6 * f[1] for f in inside]))
            if after:
                worst, closest = max(after), max(after, key=lambda f: f[1] / f[4])
                check(f"{name}: after the newest sample: views are right for their eyes", worst[0] < 1e-5, f"largest error {worst[0]:.1e}, {len(after)} frames")
                check(f"{name}: after the newest sample: and the eyes go on as they moved", closest[1] <= closest[4],
                      f"closest to its limit: {1e3 * closest[1]:.3f} of {1e3 * closest[4]:.3f} mm, {closest[3] / 1e6:.1f} ms after")
                print("      after the newest sample by, ms:", percentiles([f[3] / 1e6 for f in after]), "| more than 20:", sum(f[3] > 20e6 for f in after))
                print("      eyes from where they really are, µm:", percentiles([1e6 * f[1] for f in after]))

            errors = [min(marker_error(p, v) for _, v in told) for p in pictures]
            leads = [(f["display"] - f["woke"]) / 1e6 for f in session_frames(n.metrics) if f.get("display") and f.get("woke")][60:]
            print("      from xrWaitFrame's return to the time it predicts, ms:", percentiles(leads))
            check(f"{name}, moving viewer: both eyes' pixels belong to one frame's views", max(errors) <= 4, f"at most {max(errors):.1f} px off in {len(pictures)} pictures")
            s.close()


def test_screen():
    print("screen: what XR_ORIELX_fixed_screen says, and the viewer's leaving")
    with Rig() as n:
        n.service()
        eyes = n.eyes("--at", "0.1,0.12,0.65")
        s = n.game(MOD_SCREEN=1)
        settle(n)
        line = s.all("screen")[-1]
        height = 2 * 2.0 * rig.HALF_TAN
        want = [1, 1, 0, 0, -2, height * nested.PANEL_M[0] / nested.PANEL_M[1], height, *nested.PANEL_M, *FULL, *nested.PANEL_PX]
        off = max(abs(float(a) - b) for a, b in zip(line[1:], want))
        check("the screen's place and size through Proton", off < 1e-5, ",".join(line))
        flags = lambda: int(s.all("locate_result")[-1][3])
        check("flags: both valid, only the position tracked", flags() == 1 | 2 | 8, str(flags()))
        view = s.view()
        n.end(eyes)
        time.sleep(1)
        check("viewer gone: valid, nothing tracked", flags() == 1 | 2 and s.all("screen")[-1][2] == "0", str(flags()))
        same = view_error(s.view(), FULL, eye_pair((0.1, 0.12, 0.65)))
        check("viewer gone: the views stay", same < 1e-5 and s.view()["pose"] == view["pose"], f"{same:.1e}")
        n.eyes("--at", "-0.1,0.1,0.7")
        time.sleep(1)
        back = view_error(s.view(), FULL, eye_pair((-0.1, 0.1, 0.7)))
        check("viewer back: tracked, used at once", flags() == 1 | 2 | 8 and back < 1e-5, f"{back:.1e}")
        s.close()


def test_quads():
    print("quads: one for each eye over the picture")
    with Rig() as n:
        n.service()
        at = (0.1, 0.12, 0.65)
        n.eyes("--at", ",".join(map(str, at)))
        s = n.game(wait="endframe,0,layers,4", MOD_LAYOUT="sbs", MOD_QUADS=1)
        settle(n)
        panes = look(n, n.logs / "quads.png", FULL)
        colors = ((255, 188, 0), (0, 188, 255))
        for i, (pane, eye) in enumerate(zip(panes, eye_pair(at))):
            mine, other = (abs(pane - c).sum(axis=2) < 40 for c in (colors[i], colors[1 - i]))
            lines, cols = np.nonzero(mine)
            name = ("left", "right")[i]
            if not len(cols):
                check(f"{name} eye: its quad", False, "missing")
                continue
            check(f"{name} eye: not the other's quad", not other.any(), f"{other.sum()} px")
            (left, right, up, down), pos = game_view(FULL, eye)
            corners = [((x - pos[0]) / (pos[2] + 2.5), (y - pos[1]) / (pos[2] + 2.5)) for x, y in ((0.4, 0.55), (0.8, 0.35))]
            want = [((x - left) / (right - left) * FULL[2], (up - y) / (up - down) * FULL[3]) for x, y in corners]
            got = [(cols.min() * 2 + 4, lines.min() + 3), ((cols.max() + 1) * 2 + 4, lines.max() + 1 + 3)]
            off = max(abs(a - b) for g, w in zip(got, want) for a, b in zip(g, w))
            check(f"{name} eye: its quad is where it should be", off <= 4, f"at most {off:.1f} px off")
        s.close()


def test_scale():
    for scale in (1, 1.5, 2):
        print(f"scale: {scale}")
        with Rig(scale=scale) as n:
            n.service()
            n.eyes("--at", "0,0.12,0.65")
            s = n.game()
            settle(n)
            picture(n, s, f"scale {scale}", (0, 0.12, 0.65))
            image = np.asarray(Image.open(n.logs / f"scale-{scale}.png").convert("RGB")).astype(int)
            half = FULL[2] // 2
            corners = [image[y, e * half + x] for e in (0, 1) for x in (0, half - 1) for y in (0, FULL[3] - 1)]
            check(f"scale {scale}: the picture reaches every corner", all(abs(c - BACKGROUND).sum() < 12 for c in corners), str([tuple(int(v) for v in c) for c in corners]))
            s.close()


def click_and_key(n, s, name):
    before = len(s.all("window", "click")), len(s.all("window", "key", "87"))
    n.lua("hl.dispatch(hl.dsp.cursor.move({ x = 2500, y = 500 }))")
    mouse, keyboard = n.pointer(), n.keyboard()
    for _ in range(20):
        mouse.motion(2, 1)
        time.sleep(0.01)
    mouse.button(1)
    mouse.button(0)
    time.sleep(0.5)
    keyboard.key(17)  # W
    time.sleep(1.5)
    clicks = s.all("window", "click")
    c = s.client()
    want = (round((2540 - c["at"][0]) * n.scale), round((520 - c["at"][1]) * n.scale))
    check(f"{name}: a click reaches the game, at the right place", len(clicks) == before[0] + 1 and all(abs(int(a) - b) <= 3 for a, b in zip(clicks[-1][2:], want)), f"{clicks[-1:]} want {want}")
    check(f"{name}: a key reaches the game", len(s.all("window", "key", "87")) == before[1] + 1)
    check(f"{name}: the game stays the active window", n.query("activewindow").get("title") == "Mod sample" and s.all("window", "active")[-1][2] != "0")


def test_input():
    print("input: the game has one window, and gets the mouse and the keyboard")
    with Rig() as n:
        n.service()
        n.eyes("--at", "0,0.12,0.65")
        n.lua(f"hl.dispatch(hl.dsp.focus({{ monitor = '{nested.PANEL_NAME}' }}))")
        s = rig.Game(n, wait="second,", MOD_START=300)  # plays without OpenXR first

        def windows():
            tree = subprocess.run(["xwininfo", "-tree", "-name", "Mod sample"], env={**n.env, "DISPLAY": n.display()}, capture_output=True, text=True).stdout
            return next((line.strip() for line in tree.splitlines() if "child" in line), "?")

        before = windows()
        check("(OpenXR has not started yet)", not s.all("session"))
        n.wait("OpenXR", lambda: s.has("endframe,0,layers,1"), 60)
        n.wait("the runtime's window", n.output)
        settle(n)
        check("the runtime puts no window into the game's", windows() == before, f"{before} {windows()}")
        mine = [c for c in n.query("clients") if c["class"] != "oriel-screen3d"]
        check("the game has one window", len(mine) == 1, str([c["title"] for c in mine]))
        out, service = n.output(), next(p for name, p, _ in n.procs if name.startswith("service"))
        check("the output's window is the service's, not the game's", out["pid"] == service.pid and not out["xwayland"])
        click_and_key(n, s, "tiled")
        n.lua("hl.dispatch(hl.dsp.window.fullscreen({ window = 'title:^Mod sample' }))")
        n.lua("hl.dispatch(hl.dsp.focus({ window = 'title:^Mod sample' }))")
        settle(n, 1.5)
        c = s.client()
        check("fullscreen: the game is", c["fullscreen"] != 0 and c["size"] == [2560, 1440], f"{c['fullscreen']} {c['size']}")
        picture(n, s, "fullscreen", (0, 0.12, 0.65))
        click_and_key(n, s, "fullscreen")
        s.close()


def open_files(proc):
    """What a process has open, sorted, without the numbers in the names."""
    names = []
    for f in pathlib.Path(f"/proc/{proc.pid}/fd").iterdir():
        try:
            names.append(re.sub(r"\d+", "N", os.readlink(f)))
        except FileNotFoundError:
            pass
    return Counter(names)


def gpu_memory(proc):
    """What a process has on the GPU, in MB."""
    clients = {}
    for f in pathlib.Path(f"/proc/{proc.pid}/fdinfo").iterdir():
        text = f.read_text()
        if who := re.search(r"drm-client-id:\s*(\d+)", text):
            clients[who[1]] = sum(int(kb) for kb in re.findall(r"drm-total-(?:vram|gtt):\s*(\d+) KiB", text))
    return sum(clients.values()) / 1024


def at_rest(n, service):
    """Files, memory and GPU memory of the service once nobody uses it, which is the only time that they can be compared."""
    time.sleep(1.5)
    return open_files(service), int(re.search(r"VmRSS:\s*(\d+)", pathlib.Path(f"/proc/{service.pid}/status").read_text())[1]) / 1024, gpu_memory(service)


def check_leaks(name, first, last):
    more, fewer = dict(last[0] - first[0]), dict(first[0] - last[0])
    check(f"{name}: the service doesn't leak files", not more, f"{sum(first[0].values())} to {sum(last[0].values())}, more: {more}, fewer: {fewer}")
    check(f"{name}: nor memory of the GPU", last[2] < first[2] + 1, f"{first[2]:.1f} to {last[2]:.1f} MB, and its own {first[1]:.0f} to {last[1]:.0f} MB")


def test_sessions():
    count = int(os.environ.get("S3D_SESSIONS", "200"))
    print(f"sessions: {count} in one game, one service")
    with Rig() as n:
        service = n.service()
        n.eyes("--at", "0,0.12,0.65")
        # What the service makes once, with the first app that draws, is there after this.
        code, said = vk_client(n, "frames", 30)
        check("sessions: the app before the first measurement drew", code == 0 and ["end"] in said, f"exit {code}, {said[-1:]}")
        first = at_rest(n, service)
        # With work for the GPU, so that the swapchains are destroyed while it still draws.
        s = n.game(MOD_SESSIONS=count, MOD_LOAD=600, OXR_VULKAN_LOG="debug")
        n.wait("ten sessions", lambda: len(s.all("session")) >= 10, 60)
        began = time.monotonic()
        n.wait("all sessions", lambda: len(s.all("session")) >= count or s.proc.poll() is not None or service.poll() is not None, 400)
        made, stopped = s.all("session"), s.all("stopped")
        check(f"{count} sessions started", len(made) == count and all(line[1] == "0" for line in made), f"{len(made)} in {time.monotonic() - began:.0f} s")
        check(f"{count - 1} sessions stopped", len(stopped) == count - 1 and all(line[1:3] == ["0", "0"] for line in stopped), str(len(stopped)))
        settle(n, 2)
        print("      open during the last session:", dict(open_files(service)))
        check("the service still runs", service.poll() is None)
        picture(n, s, "after all sessions", (0, 0.12, 0.65))
        check("the game's device was not lost", not lost_device(n, s, "mod"))
        waits = [float(ms) for ms in re.findall(r"Waited ([0-9.]+) ms for the GPU before", (n.logs / "mod.log").read_text(errors="replace"))]
        print(f"      swapchains destroyed: {len(waits)}, with the GPU still at work: {sum(w > 0.1 for w in waits)}, longest wait {max(waits, default=0):.1f} ms")
        s.close()
        check_leaks("sessions", first, at_rest(n, service))


def lost_device(n, s, name):
    """Presenting fails from then on, and DXVK and vkd3d say so."""
    return bool(s.all("present")) or re.search(r"DEVICE_LOST|device lost|DEVICE_REMOVED", (n.logs / f"{name}.log").read_text(errors="replace"), re.I) is not None


STAGES = ("instance", "session", "swapchain", "begin", "wait", "frame", "acquired", "waited", "drawn", "released", "ended", "later", "quit")


def vk_client(n, *args, timeout=30, on_line=None, **env):
    """The small app of vk_client.cpp, which needs no Wine. Returns its exit code and what it said."""
    exe = rig.WORK / "vk_client"
    if not exe.exists() or exe.stat().st_mtime < (HERE / "vk_client.cpp").stat().st_mtime:
        subprocess.run(["g++", "-std=c++20", "-O1", "-Wall", "-rdynamic", HERE / "vk_client.cpp", "-o", exe, "-lopenxr_loader", "-lvulkan", "-ldl"], check=True)
    with open(n.logs / "vk_client.log", "ab") as log:
        proc = subprocess.Popen([exe, *map(str, args)], env={**n.env, **n.xr_env(), **(rig.all_egl() if rig.NVIDIA else {}), **{k: str(v) for k, v in env.items()}}, stdout=subprocess.PIPE, stderr=log, text=True, cwd=n.home)
    killer = threading.Timer(timeout, proc.kill)
    killer.start()
    said = []
    for line in proc.stdout:
        said.append(line.strip().split(","))
        if on_line:
            on_line(said[-1])
    killer.cancel()
    return proc.wait(), said


def test_deaths():
    count = int(os.environ.get("S3D_DEATHS", "200"))
    kinds = [*itertools.product(("die", "lose"), STAGES), ("again", "lost"), ("again", "full")]
    # The relay is a second device with images of its own in the service. For two GPUs, but it can be had with one.
    for name, env in (("direct", {}), ("relay", {"XRT_COMPOSITOR_CLIENT_GPU_RELAY": "always"})):
        print(f"deaths, {name}: {count} apps that kill themselves or lose their device, in {len(kinds)} ways, one service")
        with Rig() as n:
            service = n.service(**env)
            n.eyes("--at", "0,0.12,0.65")
            odd, first = [], None
            for i in range(count):
                mode, how = kinds[i % len(kinds)]
                code, said = vk_client(n, mode, how)
                if code != (-9 if mode == "die" else 0) or (mode != "again" and ["stage", how] not in said):
                    odd.append((mode, how, code, said[-2:]))
                if i == len(kinds) - 1:  # everything happened once, so what it keeps on purpose is there
                    first = at_rest(n, service)
            check(f"{name}: each app ended as it should", not odd, f"{len(odd)} did not: {odd[:3]}" if odd else f"{count} of {count}")
            check(f"{name}: the service still runs", service.poll() is None)
            check_leaks(name, first, at_rest(n, service))
            for _ in range(20):  # nothing is drawn after these, which is when the service used to free images
                vk_client(n, "die", "swapchain")
            check_leaks(f"{name}, 20 before they begin", first, at_rest(n, service))
            log = (n.logs / "service1.log").read_text(errors="replace")
            check(f"{name}: with the relay if it should be", ("Copying the images of apps" in log) == (name == "relay"))
            s = n.game()
            settle(n)
            picture(n, s, f"{name}, after all of them", (0, 0.12, 0.65))
            s.close()


def test_destroy():
    print("destroy: an app that destroys its swapchains when the GPU isn't done, is stuck, or is gone")
    with Rig() as n:
        n.service()
        value = lambda said, name: next(([float(v) if v.replace(".", "").replace("-", "").isdigit() else v for v in line[1:]] for line in said if line[0] == name), None)

        code, said = vk_client(n, "busy")
        chains, session, _, freed, _, in_use = value(said, "quit")
        check("busy: nothing is freed while the GPU uses it", code == 0 and freed > 0 and in_use == 0, f"{in_use:.0f} of {freed:.0f}, waited {chains:.1f} ms")

        for stage in ("drawn", "later", "quit"):
            code, said = vk_client(n, "lose", stage)
            chains, session, *_ = value(said, "quit")
            check(f"lost, {stage}: no waiting for a device that is lost", code == 0 and chains + session < 100, f"{chains:.1f} + {session:.1f} ms")

            code, said = vk_client(n, "stuck", stage, VKC_SWAPCHAINS=6)
            chains, session, *_ = value(said, "quit")
            check(f"stuck, {stage}: six swapchains take no longer than one", code == 0 and chains + session < 1500, f"{chains:.1f} + {session:.1f} ms")

        # Two swapchains with a submit each in acquire and release, and then the fence for the frame.
        for at in range(1, 6):
            shots = []

            def shoot(line):
                if line[0] == "fail":  # it holds its last picture now
                    time.sleep(0.7)
                    shots.append(look(n, n.logs / f"fail-{at}.png", FULL))

            code, said = vk_client(n, "fail", at, on_line=shoot)
            errors = [line[1:] for line in said if line[0] == "error"]
            check(f"submit {at} fails: one error, and the app goes on", code == 0 and value(said, "fail") == [1] and len(errors) == 1, str(errors or said[-3:]))
            seen = [pane[pane.shape[0] // 2, pane.shape[1] // 2] for pane in shots[0]]
            check(f"submit {at} fails: the last picture is on the screen, not an older one", all(abs(c - (0, 255, 0)).sum() < 60 for c in seen), str([list(map(int, c)) for c in seen]))


def test_cost():
    """No check: for comparing two builds, with S3D_BUILD."""
    with Rig() as n:
        n.service()
        code, said = vk_client(n, "frames", 1200, VKC_SWAPCHAINS=6, timeout=60)
        print("     ", ",".join(next(line for line in said if line[0] == "cost")), f"exit {code}")


def test_launches():
    count = int(os.environ.get("S3D_LAUNCHES", "20"))
    print(f"launches: {count} games, one service")
    with Rig() as n:
        service = n.service()
        n.eyes("--at", "0,0.12,0.65")
        crashed, lost, shown = [], [], 0
        for i in range(count):
            # With both APIs, and with and without work for the GPU of its own.
            s = n.game(name=f"mod{i}", MOD_API="d3d12" if i % 3 == 2 else "d3d11", MOD_LOAD=600 if i % 3 == 1 else 0)
            time.sleep(0.7)
            s.close()
            shown += len(s.all("views")) > 5
            if lost_device(n, s, f"mod{i}"):
                lost.append(i)
            if s.proc.returncode != 0:
                crashed.append((i, s.proc.returncode))
        check("no game lost its device", not lost, f"{len(lost)} of {count} {lost}")
        check("every game showed pictures", shown == count, f"{shown} of {count}")
        print(f"      crashes at quit, after the game said that it ended: {len(crashed)} of {count} {crashed}")
        check(f"the service survives {count} games", service.poll() is None)


def test_kill():
    print("kill: each side survives the other")
    with Rig() as n:
        n.service()
        n.eyes("--at", "0,0.12,0.65")
        s = n.game()
        settle(n)
        service = next(p for name, p, _ in n.procs if name.startswith("service"))
        assert os.path.realpath(f"/proc/{service.pid}/exe") == str(rig.SERVICE)
        service.kill()
        service.wait(5)
        time.sleep(1)
        before = len(s.all("second"))
        time.sleep(4)
        after = s.all("second")
        check("service killed: the game goes on", s.proc.poll() is None and len(after) >= before + 2, ",".join(after[-1])[:120])
        check("service killed: its window is gone", n.output() is None)
        print("      the game was told:", *[",".join(line) for line in (s.all("state")[-1:] + s.all("endframe")[-1:])])
        s.close()

        n.service()
        s = n.game()
        settle(n)
        picture(n, s, "a new service and game", (0, 0.12, 0.65))
        service = next(p for name, p, _ in n.procs if name == "service2")

        pid = s.client()["pid"]
        exe = os.path.realpath(f"/proc/{pid}/exe")
        assert "wine" in exe, exe
        os.kill(pid, 9)
        n.wait("the game to be gone", lambda: s.proc.poll() is not None, 30)
        time.sleep(1)
        check("game killed: the service goes on", service.poll() is None)
        s = n.game()
        settle(n)
        picture(n, s, "a new game", (0, 0.12, 0.65))
        s.close()


def test_apart():
    print("apart: sockets, and HypXRland does not take it for a headset")
    with Rig() as n:
        n.lua("hl.config({ openxr = { enabled = true } })")
        time.sleep(3)
        n.service()
        n.eyes("--at", "0,0.12,0.65")
        s = n.game()
        settle(n, 5)
        sockets = sorted(p.name for p in n.rt.rglob("*") if p.is_socket())
        print("      sockets:", *sockets)
        check("only its own socket", rig.SOCKET in sockets and not any(o in x for x in sockets for o in rig.OTHER_SOCKETS))
        check("no active runtime was set", not list(n.home.rglob("active_runtime.json")))
        log = next(n.rt.glob("hypr/*/hyprland*.log")).read_text(errors="replace")
        lines = [line for line in log.splitlines() if "openxr" in line.lower() or "[xr" in line.lower()]
        print("      HypXRland:", *lines[-6:], sep="\n        ")
        reply = n.ctl("openxr")
        print("      hyprctl openxr:", reply[:300].replace("\n", " | "))
        # Wine looks what the runtime can do before the game does, as "wineopenxr test instance".
        apps = set(re.findall(r"application_name: '(.*)'", (n.logs / "service1.log").read_text()))
        check("only the game and Wine have connected to the service", apps == {"HypXRland mod sample", "wineopenxr test instance"}, ", ".join(sorted(apps)))
        s.close()


def rate(n, seconds, skip=2):
    """Presented frames of the last seconds: intervals of all, and of those with a new picture."""
    time.sleep(seconds + skip)
    rows = [r for r in n.presented() if r[3] > 0]
    rows = [r for r in rows if r[3] > rows[-1][3] - seconds * 1e9]
    new = [b for a, b in zip(rows, rows[1:]) if b[1] != a[1]]
    span = (rows[-1][3] - rows[0][3]) / 1e9
    return rows, new, span


def test_pace():
    rates = [int(hz) for hz in os.environ.get("S3D_PACE_HZ", "60,120,165").split(",")]
    for hz, viewer in itertools.product(rates, ("still", "moving")):
        with Rig(hz=hz) as n:
            print(f"pace: a screen with {hz} Hz, {viewer} viewer")
            n.service()
            # The desktop draws whenever the viewer moves, which is what gets in the way of an even rate.
            n.eyes(*(("--source", "sway") if viewer == "moving" else ()), "--at", "0,0.12,0.65")
            s = n.game()
            settle(n)
            rows, new, span = rate(n, 10)
            fps = (len(rows) - 1) / span
            want = {60: 60, 120: 60, 165: 55}[hz]
            check(f"{hz} Hz: output frames per second", abs(fps - want) < 1.5 and fps < 60.6, f"{fps:.1f}, new pictures {len(new) / span:.1f}")
            check(f"{hz} Hz: nearly each is a new picture", len(new) / span > want - 3)
            print("      between new pictures, ms:", percentiles([(b[3] - a[3]) / 1e6 for a, b in zip(new, new[1:])]))
            print("      handed over until shown, ms:", percentiles([(r[3] - r[2]) / 1e6 for r in rows]))
            s.close()


def test_late():
    print("late: every tenth frame of the game takes 50 ms longer")
    with Rig() as n:
        n.service()
        n.eyes("--source", "sway", "--at", "0,0.12,0.65")
        s = n.game(MOD_LATE="10:50", MOD_FRAMES=1, MOD_LAYOUT="sbs")
        settle(n)
        rows, new, span = rate(n, 10)
        pictures = [find_markers(look(n, n.logs / f"late-{i}.png", FULL)) for i in range(8)]
        fps = (len(rows) - 1) / span
        check("the output goes on at full rate", fps > 58, f"{fps:.1f} per second, {len(new) / span:.1f} new pictures")
        print("      between output frames, ms:", percentiles([(b[3] - a[3]) / 1e6 for a, b in zip(rows, rows[1:])]))
        time.sleep(0.5)
        told = views_and_times(s)
        errors = [min(marker_error(p, v) for _, v in told) for p in pictures]
        check("both eyes always from the same frame", max(errors) <= 4, f"at most {max(errors):.1f} px off")
        s.close()


def frame_time(n, rounds):
    """How long the game takes for a frame with nothing to hold it back, in milliseconds, so what its GPU needs."""
    s = rig.Game(n, wait="second,", MOD_START=10**9, MOD_LOAD=rounds)
    time.sleep(3)
    loops = sorted(int(line[4]) for line in s.all("second")[1:])
    s.close()
    return 1000 / loops[len(loops) // 2]


def test_load():
    want = float(os.environ.get("S3D_LOAD_MS", "9.7"))
    size = os.environ.get("S3D_EYE", "1920x2160")
    print(f"load: {size} per eye, beside {want} ms of the game's own work on the GPU")
    with Rig(hz=int(os.environ.get("S3D_HZ", "60"))) as n:
        n.eyes("--source", "sway", "--at", "0,0.12,0.65")
        # The rest of the game's frame takes time as well, so by the difference between two loads.
        few, many = frame_time(n, 600), frame_time(n, 1200)
        rounds = round(want * 600 / (many - few))
        print(f"      the load: {rounds} rounds, 600 took {few:.1f} ms and 1200 {many:.1f} ms with the rest of the frame")
        n.service(SCREEN3D_VIEW_PX=size)
        s = n.game(MOD_LOAD=rounds, MOD_LAYOUT="sbs", MOD_FRAMES=1)
        settle(n)
        rows, new, span = rate(n, float(os.environ.get("S3D_SECONDS", "20")))
        check("at least 55 new pictures per second", len(new) / span >= 55, f"{len(new) / span:.1f}, output {(len(rows) - 1) / span:.1f}")
        print("      between new pictures, ms:", percentiles([(b[3] - a[3]) / 1e6 for a, b in zip(new, new[1:])]))
        print("      picture's time until shown, ms:", percentiles([(r[3] - r[1]) / 1e6 for r in new]))
        frames = [f for f in rig.session_frames(n.metrics) if f.get("gpu_done") and f.get("woke")][-len(new):]
        print("      handed in until the game's GPU was done, ms:", percentiles([(f["gpu_done"] - f["delivered"]) / 1e6 for f in frames]))
        print("      xrWaitFrame returned until the GPU was done, ms:", percentiles([(f["gpu_done"] - f["woke"]) / 1e6 for f in frames]))
        picture = [find_markers(look(n, n.logs / f"load-{i}.png", FULL)) for i in range(4)]
        time.sleep(0.5)
        told = views_and_times(s)
        errors = [min(marker_error(p, v) for _, v in told) for p in picture]
        check("both eyes' pixels belong to one frame's views", max(errors) <= 4, f"at most {max(errors):.1f} px off")
        s.close()
        check("the game's device was not lost", not lost_device(n, s, "mod"))


def test_hidden():
    print("hidden: the output's window on a workspace nobody sees")
    with Rig() as n:
        n.service()
        n.eyes("--at", "0,0.12,0.65")
        s = n.game()
        settle(n)
        n.lua("hl.dispatch(hl.dsp.window.pin({ window = 'class:^oriel-screen3d$' }))")
        n.lua("hl.dispatch(hl.dsp.focus({ workspace = '9' }))")
        time.sleep(4)
        hidden = s.all("second")[-1]
        loops = int(hidden[4])
        check("the game goes on", loops > 40, ",".join(hidden))
        n.lua("hl.dispatch(hl.dsp.focus({ workspace = 'previous' }))")
        time.sleep(3)
        picture(n, s, "shown again", (0, 0.12, 0.65))
        s.close()


TESTS = {name.removeprefix("test_"): f for name, f in list(globals().items()) if name.startswith("test_") and callable(f)}

if __name__ == "__main__":
    for t in sys.argv[1:] or TESTS:
        try:
            TESTS[t]()
        except (AssertionError, IndexError, RuntimeError, StopIteration, TimeoutError) as e:
            check(f"{t}: it ran to its end", False, f"{type(e).__name__}: {e}")
    failed = rig.test_nested.FAILED
    print(f"\n{len(failed)} failed" + "".join(f"\n  {f}" for f in failed) if failed else "\nall checks passed")
    sys.exit(bool(failed))
