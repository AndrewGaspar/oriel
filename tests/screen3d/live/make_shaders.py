#!/usr/bin/env python3
# Copyright 2026, Oriel contributors.
# SPDX-License-Identifier: BSL-1.0
"""make_shaders.py DIR: compiles the shaders of scene.cpp to headers there. The text and its letters come from here."""

import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent

FONT = {
    " ": "..... ..... ..... ..... ..... ..... .....", "A": ".###. #...# #...# ##### #...# #...# #...#", "B": "####. #...# #...# ####. #...# #...# ####.",
    "C": ".###. #...# #.... #.... #.... #...# .###.", "D": "####. #...# #...# #...# #...# #...# ####.", "E": "##### #.... #.... ####. #.... #.... #####",
    "F": "##### #.... #.... ####. #.... #.... #....", "G": ".###. #...# #.... #.### #...# #...# .###.", "H": "#...# #...# #...# ##### #...# #...# #...#",
    "I": ".###. ..#.. ..#.. ..#.. ..#.. ..#.. .###.", "K": "#...# #..#. #.#.. ##... #.#.. #..#. #...#", "L": "#.... #.... #.... #.... #.... #.... #####",
    "M": "#...# ##.## #.#.# #.#.# #...# #...# #...#", "N": "#...# ##..# #.#.# #..## #...# #...# #...#", "O": ".###. #...# #...# #...# #...# #...# .###.",
    "P": "####. #...# #...# ####. #.... #.... #....", "R": "####. #...# #...# ####. #.#.. #..#. #...#", "S": ".#### #.... #.... .###. ....# ....# ####.",
    "T": "##### ..#.. ..#.. ..#.. ..#.. ..#.. ..#..", "U": "#...# #...# #...# #...# #...# #...# .###.", "V": "#...# #...# #...# #...# #...# .#.#. ..#..",
    "W": "#...# #...# #...# #.#.# #.#.# ##.## #...#", "Y": "#...# #...# .#.#. ..#.. ..#.. ..#.. ..#..", "1": "..#.. .##.. ..#.. ..#.. ..#.. ..#.. .###.",
    "2": ".###. #...# ....# ..##. .#... #.... #####", "3": "####. ....# ....# .###. ....# ....# ####.", "4": "#...# #...# #...# ##### ....# ....# ....#",
    "5": "##### #.... ####. ....# ....# #...# .###.", "8": ".###. #...# #...# .###. #...# #...# .###.",
}
WORDS = ["FRONT", "GLASS", "BACK", "L", "R"]
CHART = [(0.012, "THIS LIES ON THE GLASS"), (0.012, "IT MUST NOT MOVE"), (0.012, "OR DOUBLE"), (0.008, "8 MM HIGH LETTERS"), (0.005, "5 MM  THE GRID BEHIND IT MOVES WITH YOU"),
         (0.004, "4 MM  THE LETTERS ABOVE DO NOT"), (0.003, "3 MM  LINES BELOW ARE 1 2 3 AND 4 DOTS")]


def text_glsl():
    letters, lines, codes = list(FONT), [*WORDS, *(t for _, t in CHART)], []
    glyphs = []
    for art in FONT.values():
        bits = sum(1 << i for i, c in enumerate(art.replace(" ", "")) if c == "#")
        glyphs.append(f"uvec2({bits & 0xFFFFFFFF}u, {bits >> 32}u)")
    where = []
    for line in lines:
        where.append(f"ivec2({len(codes)}, {len(line)})")
        codes += [str(letters.index(c)) for c in line]
    names = "\n".join(f"const int WORD_{w} = {i};" for i, w in enumerate(WORDS))
    return f"""{names}
const int CHART_FIRST = {len(WORDS)}, CHART_LINES = {len(CHART)};
const float CHART_HEIGHT[] = float[]({", ".join(str(h) for h, _ in CHART)});
const uvec2 FONT[] = uvec2[]({", ".join(glyphs)});
const ivec2 LINES[] = ivec2[]({", ".join(where)});
const int TEXT[] = int[]({", ".join(codes)});
"""


def main():
    out = pathlib.Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    for name in ("vert", "frag"):
        source = out / f"scene.{name}"
        source.write_text((HERE / f"scene.{name}").read_text().replace("//@TEXT@", text_glsl()))
        subprocess.run(["glslangValidator", "-V", "--quiet", "--vn", f"scene_{name}", "-o", out / f"scene_{name}.h", source], check=True)


if __name__ == "__main__":
    main()
