#!/usr/bin/env bash
# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
#
# Run a command in a throwaway container that has the GPUs and nothing of the desktop you are in: no display, no
# buses, no network, no home directory. The service, Wine and the test compositor must only ever run in here, see
# doc/screen3d.md.
#
#   container.sh python3 test_screen3d.py views input ...
#
# Environment, all paths are absolute and mounted at the same place:
#   S3D_BUILD     build directory of Oriel with XRT_BUILD_DRIVER_SCREEN3D=ON
#   S3D_TOOLS     tools/displayxr of HypXRland: nested.py and the test programs' sources
#   S3D_COMPOSITOR directory with HypXRland's binary and its hypxr-srweave-fake
#   S3D_CACHE     what the scripts in S3D_TOOLS built: hypxr-eyes, labwc, the sample game
#   S3D_WORK      scratch directory, written to
#   S3D_LOGS      where logs and pictures go
#   PROTON        a Proton directory, never written to
#   S3D_IMAGE     container image
#   S3D_NODE      render node of the GPU that shows the picture
#   S3D_SAMPLE    the sample game, built by build-sample.sh, in S3D_WORK or a directory above that
#   S3D_GAME_GPU  amd (default) or nvidia, the latter wakes that GPU
#   S3D_NAME      name of the container, gets the suffix -disp
#   S3D_INSTALL   what live/install.sh made, for live/test_live.py
#   S3D_TMP       directory to use as /tmp instead of memory of its own

set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
: "${S3D_BUILD:?}" "${S3D_TOOLS:?}" "${S3D_COMPOSITOR:?}" "${S3D_CACHE:?}" "${S3D_WORK:?}" "${S3D_LOGS:?}" "${PROTON:?}" "${S3D_IMAGE:?}"
node=${S3D_NODE:-/dev/dri/renderD129}
mkdir -p "$S3D_WORK" "$S3D_LOGS"

gpu=()
case ${S3D_GAME_GPU:-amd} in
amd) ;;
nvidia) gpu=(--device nvidia.com/gpu=all) ;;
*)
	echo "container.sh: S3D_GAME_GPU is amd or nvidia" >&2
	exit 2
	;;
esac

mounts=(-v "$HERE:$HERE:ro" -v "$S3D_WORK:$S3D_WORK" -v "$S3D_LOGS:$S3D_LOGS" -v "$PROTON:$PROTON:O")
for m in "$(dirname "${S3D_SAMPLE:?}")" "$S3D_BUILD" "$S3D_TOOLS" "$S3D_COMPOSITOR" "$S3D_CACHE"; do
	mounts+=(-v "$m:$m:ro")
done
[[ -z ${S3D_INSTALL:-} ]] || mounts+=(-v "$S3D_INSTALL:$S3D_INSTALL:ro")
env=()
for v in $(compgen -e | grep -E '^(S3D|MOD|SCREEN3D|XRT|U_PACING|SD)_' || true); do
	env+=(-e "$v")
done

# The service, the game and the compositor write logs from the threads that make pictures, and a disk that is busy
# with something else can hold them there for half a second. So /tmp and the logs are in memory, and rig.py copies the
# logs of a run that failed to S3D_LOGS. S3D_KEEP=1 copies them always, S3D_LOGS_ON_DISK=1 is the way to see the effect.
logs=(--tmpfs /tmp:mode=1777 -e DXR_LOGS=/tmp/logs)
[[ -z ${S3D_TMP:-} ]] || logs=(-v "$S3D_TMP:/tmp" -e DXR_LOGS=/tmp/logs)
[[ -z ${S3D_LOGS_ON_DISK:-} ]] || logs=(-e DXR_LOGS="$S3D_LOGS")

exec podman run --rm --init --name "oriel-${S3D_NAME:-$$}-disp" --network none --userns=keep-id \
	--security-opt label=disable --ulimit core=0 --entrypoint '' --device "$node" "${gpu[@]}" --shm-size 2g \
	--tmpfs "/run/user/$UID:mode=1777" "${mounts[@]}" -w "$HERE" "${env[@]}" \
	-e HOME="$HOME" -e PYTHONDONTWRITEBYTECODE=1 -e PROTON="$PROTON" \
	-e DXR_RENDER_NODE="$node" -e S3D_LOGS="$S3D_LOGS" "${logs[@]}" -e DXR_GPU="${S3D_GAME_GPU:-amd}" \
	-e DXR_FAKE_HELPER="$S3D_COMPOSITOR/hypxr-srweave-fake" -e HYPRLAND_BUILD="$S3D_COMPOSITOR" \
	-e OUT="$S3D_CACHE/hypxr" -e VK_LOADER_DRIVERS_SELECT='*radeon*' "$S3D_IMAGE" "$@"
