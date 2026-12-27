# 3D screens {#screen3d}

<!--
Copyright 2026, Oriel contributors
SPDX-License-Identifier: BSL-1.0
-->

The `screen3d` driver makes a glasses-free 3D monitor an OpenXR device. The app
draws two pictures, as it does for a headset. The compositor puts them next to
each other in an ordinary window, and the desktop shows the left half to the left
eye and the right half to the right one. The driver never talks to the monitor,
its lens or its camera: that is the desktop's and the eye tracker's job.

It is made for HypXRland, which shows a window with the `stereo:sbs` tag in 3D,
and for the Samsung Odyssey 3D G90XF.

## Building

The driver is off by default, and the devices of other builds behave as before.
It needs a socket of its own. HypXRland and others take Monado's
`monado_comp_ipc` for a headset that is there, so CMake refuses that name:

```sh
cmake -B build -DXRT_BUILD_DRIVER_SCREEN3D=ON \
  -DXRT_IPC_MSG_SOCK_FILENAME=oriel_screen3d_ipc \
  -DXRT_IPC_SERVICE_PID_FILENAME=oriel_screen3d.pid \
  -DXRT_OXR_RUNTIME_SUFFIX=oriel_screen3d
```

Turn off the drivers for real devices too. This service has no use for them, and
it would look for USB devices when it starts.

## Running

```sh
SCREEN3D_ENABLE=1 XRT_COMPOSITOR_GPU=renderD129 XRT_COMPOSITOR_CLIENT_GPU=renderD128 \
  build/src/xrt/targets/service/monado-service
XR_RUNTIME_JSON=build/openxr_oriel_screen3d-dev.json some-app
```

The window needs a rule in HypXRland. Without any `stereo` rule the tag is
ignored. This is for a 3840x2160 monitor at scale 1.5:

```lua
hl.window_rule({ match = { class = '^oriel-screen3d$' }, monitor = 'DP-1', stereo = 'auto', depth = 0,
                 float = true, pin = true, size = { 2560, 1440 }, move = { 0, 0 }, no_focus = true, no_anim = true, border_size = 0 })
```

Do not make it fullscreen: with `no_focus` a fullscreen window swallows the
clicks. The window has an empty input region, so while it floats, the mouse and
the keyboard go to the game below.

| Variable | Default | Meaning |
|---|---|---|
| `SCREEN3D_ENABLE` | off | Use this driver. |
| `SCREEN3D_SIZE_MM` | `597x336` | Size of the glass. |
| `SCREEN3D_VIEW_PX` | `1920x2160` | Recommended size per eye. The picture is twice as wide. |
| `SCREEN3D_MAX_FPS` | 60 | Pictures per second at most. |
| `SCREEN3D_VIEWER_MM` | 600 | Distance of the nominal viewer. |
| `SCREEN3D_FOV_DEG` | 36 | Vertical field of view of an app, for the nominal viewer. |
| `SCREEN3D_DISTANCE_MM` | 2000 | Distance in the app's world at which things are on the glass. |
| `SCREEN3D_PHYSICAL` | off | The app's world is the real one: replaces the two above. |
| `SCREEN3D_PARALLAX` | 1 | How much of the viewer's movement the app sees. |
| `SCREEN3D_IPD_FACTOR` | 1 | How much of the distance between the eyes the app sees. |
| `SCREEN3D_EYES` | `$XDG_RUNTIME_DIR/hypxr-eyes` | The page with the viewer's eyes. |
| `SCREEN3D_APP_ID`, `SCREEN3D_TAG` | `oriel-screen3d`, `stereo:sbs` | The window's. |
| `SCREEN3D_COMP_TIME_MS`, `SCREEN3D_MARGIN_MS` | 6, 4 | Time to draw the window, and to spare before the screen takes it. |
| `SCREEN3D_FRAME_LOG` | none | Write a line of CSV per frame of the window: number, time stamp of the app's picture, when handed over, when shown (0: never), refresh period; nanoseconds. A new time stamp is a new picture. Keep it in memory, say in `$XDG_RUNTIME_DIR`: the window waits for each write, and a disk that is busy with something else has held it up for a second. |
| `XRT_COMPOSITOR_GPU` | first | GPU that draws the window, a DRM node or device UUID. Is not specific to this driver. |
| `XRT_COMPOSITOR_CLIENT_GPU` | same | GPU that apps are told to use. |
| `XRT_COMPOSITOR_CLIENT_GPU_RELAY` | on for a screen | Copy the images of apps on another GPU there, see "Two GPUs". `always` also does it with one GPU, for tests. |

## Views

The app gets a camera that it can do something with, not the real screen, which is
a very narrow view for a game. A window with a 36 degree field of view hangs 2 m
in front of the origin of LOCAL space. A viewer at the nominal place looks from
the origin. When the viewer moves, the eyes move by the same distance, and the
fields of view change so that the window stays where it is. So each view always
covers exactly the screen. LOCAL space does not depend on where the viewer was
when the app started.

- The orientation of a view is always identity, and valid, but never tracked: the
  tracker does not know which way the viewer looks.
- The position is tracked as long as the tracker sees the viewer. After that it is
  still valid and stays where it was. Before a viewer was ever seen it is the
  nominal one.
- Reprojection is off. It would slide the picture over the glass.

`XR_ORIELX_fixed_screen` tells an app the rest, see the header of that name: where
the glass is in the app's world and how large, how large it really is, which
pixels show the picture, and if the viewer is seen. It is one structure chained to
`XrViewState` and has no functions, because Proton's OpenXR bridge passes on
unknown structures but not unknown functions.

`XR_DXR_view_rig` of DisplayXR has the same in its `XrViewDisplayRawDXR`, and its
header (Apache-2.0) could be used here. But an app that sees that name may also
ask for its display and camera rigs, which replace the views per call, and a
runtime that offers the extension has to implement them. That can be added when an
app wants it.

## Where the eyes come from

`s3d_eye_source` is the interface, with one implementation: a page of shared
memory that HypXRland's `hypxr-eyes` writes, with the positions of both eyes for
times a little ahead. Between two samples the driver interpolates. After the
newest the eyes go on as they moved, along the line through two samples that are
two steps of a 120 Hz tracker apart, for at most 20 ms. Then they stay there. They
don't go on after a sample in which the tracker saw nobody, until there are enough
new ones. For a viewer who sways by 10 cm in 4 s this is wrong by less than 0.1 mm
after 20 ms, where holding the newest position would be 3 mm behind.

The planned second source is HypXRland's protocol `hypxr_viewpoint_v1`. It gives
the viewer's position relative to the monitor that a window is on, also when that
monitor hangs in XR. The screen of this driver would then be whichever monitor the
window is on, and `s3d_view_setup::size_m` would come with the eyes.

## Timing

- The pacer (@ref u_pc_screen_create) shows a new picture every whole number of
  refreshes, as often as `SCREEN3D_MAX_FPS` allows: 60 per second at 60 and 120 Hz,
  55 at 165 Hz. `xrWaitFrame` runs at that rate, also for an app whose frames take
  longer than that from start to end, as long as they can overlap
  (@ref u_pa_factory_create_full_rate). The pacer learns from the reports
  of the desktop when the screen takes a frame and when it shows it.
- A desktop that was held up may go on with its refreshes at another phase. The pacer
  jumps there after three reports that agree. Until then it may predict wrongly.
- The page with the eyes only reaches so far ahead, 40 ms with `hypxr-eyes` as it is.
  A game that needs more than about 30 ms from `xrWaitFrame` to the screen gets past
  that, and the driver extrapolates, see above. The service's log says so once, and
  with `SCREEN3D_LOG=debug` for each picture. A longer `--horizon` avoids it, but then
  *every* picture uses a prediction that the tracker made that much earlier, with
  more error and overshoot. A simulated viewer doesn't show that, only a real one
  can tell which is better.
- The window's frames never wait for an app. When a picture is not done in time, on
  the CPU or the GPU, the last complete one is shown again, always both eyes from
  the same picture.
- The desktop draws the 3D picture anew whenever the viewer moves. A window's frame
  that arrives around that time is shown at once or one refresh later, and then two
  can fall together at 60 Hz, where each refresh gets one. `SCREEN3D_MARGIN_MS` moves
  the hand-over away from it. If `SCREEN3D_FRAME_LOG` has frames that were never
  shown, change it by 2 at a time.
- Nor do they wait for the desktop. If the window is hidden, or the desktop is gone,
  frames are dropped, and the window opens again when it can.

## Two GPUs

With the game on another GPU than the window, the service relays its images. The app
draws into ordinary images on its own GPU. When its GPU is done with a frame, the
service copies them, on that same GPU, into linear dma-bufs that belong to the
window's GPU, and only then may the frame be shown. See `comp_relay.h`.

The copy runs on a queue that can only transfer. That matters more than its speed:
beside a game that keeps its GPU busy for 9.7 ms per frame, a copy of both eyes
(1920x2160 each) from an RTX 5070 Laptop to a Radeon 890M took, from submit to done:

| Queue | game at 60 fps, median / max | game without a cap, median / max |
| --- | --- | --- |
| graphics | 8.1 / 29.6 ms | 27.8 / 39.0 ms |
| compute | 9.0 / 31.4 ms | 26.9 / 37.0 ms |
| transfer | 2.5 / 4.9 ms | 2.7 / 4.6 ms |

A higher global priority is no way around that: both drivers refuse "high" and
"realtime" to a process without privileges, and "medium" gained nothing worth having.

Without the relay (`XRT_COMPOSITOR_CLIENT_GPU_RELAY=0`) the app draws right into the
linear dma-bufs, over PCIe, which costs it several milliseconds of its GPU per frame.
Such an image can also have only one array layer. Use one swapchain with both eyes
next to each other, or two swapchains; array layers have not been tested with the
relay either.

**Known problem:** on NVIDIA, a game that ended its session and started another lost
its device (Xid 31, a fault of the graphics engine in the game's process). It had
destroyed its swapchains while its last frame was still being drawn. The client now
waits for its GPU before it frees the images. That has been tested on AMD only, so
do not take the problem for solved. An app should itself wait for its GPU
before `xrDestroySwapchain`, which OpenXR asks of it anyway.

The service needs the Vulkan drivers of both GPUs to name the game's. NVIDIA's does
not load if `__EGL_VENDOR_LIBRARY_FILENAMES` lists only Mesa's: leave that variable
unset for the service. If it goes wrong, the service's log says that a client GPU
"matches 0" of the visible ones.

## Quad layers and Proton

Proton's OpenXR bridge copies the layers of `xrEndFrame` with room for the type of
the *first* one. Quad layers behind a projection layer then overwrite each other,
and arrive with wrong poses or not at all. An app can go around that by putting a
quad layer first, anywhere under an opaque projection layer. This was seen with
GE-Proton11-12.

## On the real monitor

`tests/screen3d/live` is for a person in front of a real 3D monitor with its eye
tracker. `install.sh` copies the service, the runtime, the test programs and
`live.py` to `~/.local/opt/oriel-screen3d`, so that a later build doesn't change what
runs. Its header lists what it needs. Then, in a terminal on the HypXRland desktop:

```sh
~/.local/opt/oriel-screen3d/live.py --check             # what is missing or in the way
~/.local/opt/oriel-screen3d/live.py scene               # in front of, on and behind the glass
~/.local/opt/oriel-screen3d/live.py glass               # a chart that must not move or double
~/.local/opt/oriel-screen3d/live.py windows             # a game's path: Windows, Proton, a container
~/.local/opt/oriel-screen3d/live.py windows --gpu nvidia
```

`q` or Ctrl-C in the terminal ends it. It says what to look for. To compare:
`--horizon 40|60|80` (how far ahead the tracker predicts) and
`--eye 1920x2160|3840x2160`.

- It finds the monitor by its description, and doesn't start if that sleeps, is not
  in 3D mode or not at 60 Hz, or if a game, a headset, another service or another
  `hypxr-eyes` is there, or nobody sits in front of it. What would have been a reason
  not to start is one to end later. `--gpu nvidia` also refuses if XREAL glasses are plugged in, which
  that GPU resets when it wakes up, or if other programs use the GPU.
- The tag of the window is not enough without a `stereo` rule, so it adds one to the
  running compositor, and again after a reload of the configuration. The rule has
  `monitor = '... silent'`: otherwise the focus and the mouse would go to that monitor
  with the window. HypXRland has no way to delete a rule, so at the end it is disabled.
- A second process, the janitor, is told of everything before it exists. When the
  script ends, however that happens, it stops the programs by their process ids,
  disables the rule and removes the socket, the page with the eyes and the logs.
- The result is in `~/.local/state/oriel-screen3d`: pictures per second, late frames
  and those never shown, lead times, and how often the tracker lost the viewer and how
  much its positions tremble. If something failed the logs are beside it.

`test_live.sh` tests all that in the nested compositor with simulated eyes.

## Tests

`tests_screen3d` has the views, the flags and the page with the eyes,
`tests_pacing_screen` the pacer, and `tests_comp_multi_repeat` that a late app does
not hold up the output. All run with `ctest` and need no GPU.

`tests/screen3d` tests the whole path: a D3D11 or D3D12 game under Proton, this
service, and HypXRland with a simulated 3D monitor. They run in a container
without a network or a display, never in the desktop you are using. The header of
`container.sh` lists what it needs. Then:

```sh
tests/screen3d/build-sample.sh
tests/screen3d/container.sh python3 test_screen3d.py          # all
tests/screen3d/container.sh python3 test_screen3d.py views    # one, see the test_ functions
S3D_GAME_GPU=nvidia tests/screen3d/container.sh python3 test_screen3d.py views load
```

`load` draws a shader in the game that takes 9.7 ms of its GPU per frame and needs 55
new pictures per second. The shader runs before the eyes are drawn, as a game's own
picture would. `sessions` and `launches` also fail if the game loses its device.
`deaths` kills apps, and takes their device away, at each stage of their life, and
compares the service's open files and memory before and after. `destroy` has an app
that quits while its GPU is busy, stuck or gone, and one with a failed submit. Both use
`vk_client.cpp`, which needs neither Proton nor a real fault of the GPU.
`moving` knows where the simulated viewer is at each time of the monotonic clock. Views
for times that the tracker's samples cover have to be right to 1e-5. Later ones have
to be as close as the viewer's acceleration allows. It prints how far the eyes are
from the real ones in either case.
`copy_beside_game.py` runs `copy_priority.cpp` beside a game,
to see whether a queue with a higher priority gets a copy past it.

`pace`, `late` and `load` measure time and `moving` is sensitive to it: run them
when the machine has nothing else to do. The logs of a run stay in memory and are only
kept if it fails, or with `S3D_KEEP=1`. `S3D_LOGS_ON_DISK=1` writes them to the disk
right away, which then is part of what is measured.
