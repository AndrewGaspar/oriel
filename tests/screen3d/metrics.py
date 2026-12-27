# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
"""Reads what the service writes about its frames, for rig.py and live/live.py."""

import csv
import math
import pathlib


def window_frames(path):
    """SCREEN3D_FRAME_LOG: number, picture, committed, presented (0: never), refresh period."""
    with open(path) as f:
        return [[int(v) for v in line] for line in csv.reader(f) if len(line) == 5 and line[0].isdigit() and line[4]]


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


def percentiles(values):
    v = sorted(values)
    at = lambda p: v[min(len(v) - 1, math.ceil(p * len(v)) - 1)]
    return f"p50 {at(0.5):.2f}, p95 {at(0.95):.2f}, p99 {at(0.99):.2f}, max {v[-1]:.2f}, n {len(v)}"
