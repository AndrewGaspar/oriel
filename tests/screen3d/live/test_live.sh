#!/usr/bin/env bash
# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
#
# test_live.sh [test...]: test_live.py in container.sh, see both. A `podman` in there reaches the real one through
# podman_outside.py, so that the test of the Windows program uses the container that live.py really asks for.

set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
: "${S3D_INSTALL:?}" "${PROTON:?}"
# Short, the sockets in it have long names. In memory, as Wine's files and the logs are there.
S3D_TMP=$(mktemp -d /tmp/s3dl.XXXX)
export S3D_TMP
chmod 1777 "$S3D_TMP"
python3 -B "$HERE/podman_outside.py" --serve "$S3D_TMP" "$S3D_INSTALL" "$(realpath "$PROTON")" &
server=$!
trap 'kill $server; rm -rf "$S3D_TMP"' EXIT
"$HERE/../container.sh" python3 "$HERE/test_live.py" "$@"
