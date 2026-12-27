#!/usr/bin/env bash
# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
#
# Build the sample game for test_screen3d.py: HypXRland's ModSample.cpp with ModSample.patch, using mingw. Writes to
# the directory of S3D_SAMPLE. See container.sh for the other variables.

set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=$(dirname "${S3D_SAMPLE:?}")
PROTON_CACHE=${S3D_CACHE:?}/proton
mkdir -p "$OUT"
cp "${S3D_TOOLS:?}/windows/ModSample.cpp" "$OUT/"
patch -s "$OUT/ModSample.cpp" "$HERE/ModSample.patch"
# -idirafter: the openxr.h to use is the one of the SDK that the loader is from.
x86_64-w64-mingw32-g++ -std=c++23 -O2 -Wall -Wextra -mwindows -static \
	-I"$PROTON_CACHE/src/openxr-sdk/include" -I"$PROTON_CACHE/sample/include" \
	-idirafter "$HERE/../../src/external/openxr_includes/openxr" "$OUT/ModSample.cpp" -o "$S3D_SAMPLE" \
	"$PROTON_CACHE/build-loader/src/loader/libopenxr_loader.dll.a" -ld3d11 -ld3d12 -ldxgi -ldxguid -luuid
cp "$PROTON_CACHE/sample/libopenxr_loader.dll" "$OUT/"
