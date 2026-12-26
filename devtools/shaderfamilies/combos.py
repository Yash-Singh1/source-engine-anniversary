"""Read combo numbering from the same generated index classes as stdshaders."""
from functools import cache
from math import prod
from pathlib import Path
import re

PROFILES = {"ps30": "ps_3_0", "ps20b": "ps_2_b", "ps20": "ps_2_0", "vs30": "vs_3_0", "vs20": "vs_2_0"}


def read_input(path):
    lines = []
    for line in path.read_text(encoding="latin-1").splitlines(keepends=True):
        m = re.match(r'\s*#include\s+"([^"]+)"', line, re.I)
        if m and (path.parent / m[1]).exists():
            lines += read_input(path.parent / m[1])
        else:
            lines.append(line)
    return lines


@cache
def index_files(directory):
    return {path.stem.lower(): path for path in directory.glob("*.inc")}


class Config:
    def __init__(self, path, name):
        self.path = Path(path)
        self.name = name
        self.profile = PROFILES[name.split("_")[-1]]
        # The installed shaders include radial fog and bicubic lightmaps. Their
        # combo order is recorded in include/, even when the .fxc omits them.
        inc = index_files(self.path.parent / "include")[name]
        text = inc.read_text(encoding="latin-1")
        static, dynamic = re.split(r"class \w+_Dynamic_Index", text)
        self.dynamic = self.indices(dynamic, 1)
        self.num_dynamic = prod(hi - lo + 1 for _, lo, hi in self.dynamic)
        self.static = self.indices(static, self.num_dynamic)
        self.defines = self.dynamic + self.static
        self.total = prod(hi - lo + 1 for _, lo, hi in self.defines)
        self.centroid = 0
        for line in read_input(self.path):
            m = re.match(r"^\s*//\s*CENTROID\s*:\s*TEXCOORD(\d+)\s*$", line)
            if m:
                self.centroid |= 1 << int(m[1])

    def indices(self, text, stride):
        ranges = {name: (int(lo), int(hi)) for name, lo, hi in re.findall(
            r'void Set(\w+)\( int i \)\s*\{\s*Assert\( i >= (\d+) && i <= (\d+)', text)}
        result = []
        for scale, name in re.findall(r'(\d+)\s*\*\s*m_n(\w+)', text):
            if int(scale) != stride:
                raise ValueError(f"{self.name}: unexpected stride for {name}")
            lo, hi = ranges.pop(name)
            result.append((name, lo, hi))
            stride *= hi - lo + 1
        if ranges:
            raise ValueError(f"{self.name}: no multiplier for {list(ranges)}")
        return result

    def values(self, combo):
        out = {}
        for name, lo, hi in self.defines:
            combo, digit = divmod(combo, hi - lo + 1)
            out[name] = digit + lo
        return out
