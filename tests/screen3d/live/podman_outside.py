#!/usr/bin/env python3
# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
"""`podman` for live.py while that is itself tested in a container: passes each command on to the host.

    podman_outside.py ARGS...            in the container: as podman
    podman_outside.py --serve TMP DIR... on the host: runs the commands. TMP is what the container has as /tmp, and
                                         programs may only be given files from there and from the DIRs
"""

import json
import os
import pathlib
import re
import signal
import subprocess
import sys
import threading
import time
import uuid

NAME = re.compile(r"^oriel-live-\d+-disp$")


def ask(argv):
    base = pathlib.Path("/tmp/podman") / uuid.uuid4().hex
    base.parent.mkdir(exist_ok=True)
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, lambda *_: base.with_suffix(".term").touch())
    base.with_suffix(".new").write_text(json.dumps(argv))
    base.with_suffix(".new").rename(base.with_suffix(".req"))
    while not base.with_suffix(".code").exists():
        time.sleep(0.02)
    sys.stdout.write(base.with_suffix(".out").read_text())
    return int(base.with_suffix(".code").read_text())


def allowed(argv, tmp, dirs):
    """With the container's /tmp replaced by what it is on the host."""
    if argv[0] in ("ps", "inspect") or argv[:2] == ["image", "exists"]:
        return argv
    if argv[0] in ("stop", "rm") and NAME.match(argv[-1]):
        return argv
    if argv[0] != "run" or not NAME.match(argv[argv.index("--name") + 1]) or argv[argv.index("--network") + 1] != "none" or "--privileged" in argv:
        raise ValueError(f"not allowed: {argv}")
    argv = list(argv)
    for i, a in enumerate(argv):
        if a == "-v":
            source, rest = argv[i + 1].split(":", 1)
            if source.startswith("/tmp/"):
                source = tmp + source.removeprefix("/tmp")
            elif source not in dirs:
                raise ValueError(f"not allowed: {source}")
            argv[i + 1] = f"{source}:{rest}"
    return argv


def serve(tmp, dirs):
    def work(req):
        base = req.with_suffix("")
        with open(base.with_suffix(".out"), "wb") as out:
            try:
                proc = subprocess.Popen(["podman", *allowed(json.loads(req.read_text()), tmp, dirs)], stdin=subprocess.DEVNULL, stdout=out, stderr=out)
                while proc.poll() is None:
                    if base.with_suffix(".term").exists():
                        base.with_suffix(".term").unlink()
                        proc.terminate()
                    time.sleep(0.02)
                code = proc.returncode
            except (ValueError, OSError) as e:
                out.write(str(e).encode())
                code = 125
        base.with_suffix(".tmp").write_text(str(code))
        base.with_suffix(".tmp").rename(base.with_suffix(".code"))

    seen = set()
    while True:
        for req in pathlib.Path(tmp, "podman").glob("*.req"):
            if req not in seen:
                seen.add(req)
                threading.Thread(target=work, args=(req,), daemon=True).start()
        time.sleep(0.02)


if __name__ == "__main__":
    sys.exit(serve(os.path.realpath(sys.argv[2]), sys.argv[3:]) if sys.argv[1:2] == ["--serve"] else ask(sys.argv[1:]))
