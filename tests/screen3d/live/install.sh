#!/usr/bin/env bash
# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
#
# Copies everything that live.py needs to one directory, so that a later build doesn't change what it runs.
#
#   install.sh [directory]     default ~/.local/opt/oriel-screen3d
#
#   S3D_BUILD   build directory of Oriel with XRT_BUILD_DRIVER_SCREEN3D=ON
#   S3D_EYES    HypXRland's hypxr-eyes
#   S3D_SAMPLE  the Windows program, made by ../build-sample.sh, with its libopenxr_loader.dll beside it
#   S3D_IMAGE   container image with Wine's and Proton's libraries, gets the name that live.py uses

set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=${1:-$HOME/.local/opt/oriel-screen3d}
: "${S3D_BUILD:?}" "${S3D_EYES:?}" "${S3D_SAMPLE:?}"

service=$S3D_BUILD/src/xrt/targets/service/monado-service
runtime=$S3D_BUILD/src/xrt/targets/openxr/libopenxr_oriel_screen3d.so
grep -q 'XRT_IPC_MSG_SOCK_FILENAME.*=oriel_screen3d_ipc$' "$S3D_BUILD/CMakeCache.txt" || {
	echo "install.sh: $S3D_BUILD has another socket, see doc/screen3d.md" >&2
	exit 1
}

tmp=$(mktemp -d "$OUT.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp"/{bin,lib,sample,build}

python3 "$HERE/make_shaders.py" "$tmp/build"
g++ -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -I"$tmp/build" -isystem "$HERE/../../../src/external/openxr_includes" \
	"$HERE/scene.cpp" -o "$tmp/bin/scene" -lopenxr_loader -lvulkan
rm -r "$tmp/build"

# Nothing may take it for Monado's service by its name.
install -m755 "$service" "$tmp/bin/oriel-screen3d-service"
install -m755 "$S3D_EYES" "$tmp/bin/hypxr-eyes"
install -m755 "$runtime" "$tmp/lib/"
strip --strip-debug "$tmp/bin/oriel-screen3d-service" "$tmp/lib/libopenxr_oriel_screen3d.so"
install -m644 "$S3D_SAMPLE" "$(dirname "$S3D_SAMPLE")/libopenxr_loader.dll" "$tmp/sample/"
install -m755 "$HERE/live.py" "$tmp/"
install -m644 "$HERE/../metrics.py" "$tmp/"
cat >"$tmp/openxr_oriel_screen3d.json" <<-JSON
	{
	    "file_format_version": "1.0.0",
	    "runtime": {
	        "name": "Oriel 3D screen",
	        "library_path": "./lib/libopenxr_oriel_screen3d.so"
	    }
	}
JSON
git -C "$HERE" describe --always --dirty --abbrev=12 --exclude '*' >"$tmp/VERSION"

if ldd "$tmp"/bin/* "$tmp"/lib/*.so | grep "not found"; then
	echo "install.sh: libraries are missing" >&2
	exit 1
fi
[[ -z ${S3D_IMAGE:-} ]] || podman tag "$S3D_IMAGE" localhost/oriel-screen3d-app:1

# The old one stays until the new one is complete.
chmod 755 "$tmp"
old=
[[ ! -e $OUT ]] || { old=$(mktemp -d "$OUT.old.XXXXXX") && mv -T "$OUT" "$old"; }
mv -T "$tmp" "$OUT"
trap - EXIT
[[ -z $old ]] || rm -rf "$old"
echo "installed $(cat "$OUT/VERSION") in $OUT"
