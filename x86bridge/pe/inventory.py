#!/usr/bin/env python3
"""Compare the loader's import audit against LLVM and emit the RTBR inventory."""

import argparse
from collections import Counter
from pathlib import Path
import re
import subprocess
import sys

DLLS = (
    "client.dll",
    "server.dll",
    "game_shader_dx9.dll",
    "gamepadui.dll",
    "game_shader_dx6.dll",
    "shadereditor_2013.dll",
)


def imports(readobj, path):
    text = subprocess.check_output([readobj, "--coff-imports", path], text=True)
    for descriptor in re.findall(r"^Import \{\n(.*?)^\}", text, re.M | re.S):
        dll = re.search(r"^  Name: (.*)$", descriptor, re.M)[1].lower()
        for symbol, hint in re.findall(r"^  Symbol: (.*?) \((\d+)\)$", descriptor, re.M):
            yield path.name, dll, symbol or f"#{hint}"


def runtime_lookups(path):
    counts = {}
    name = None
    for line in path.read_text().splitlines():
        if line.startswith("  export "):
            name = line[len("  export "):]
        match = re.fullmatch(r"ret  .+!GetProcAddress ([0-9a-f]{8})", line)
        if match and name:
            results = counts.setdefault(name, [0, 0])
            results[int(match[1], 16) == 0] += 1
            name = None
    if not counts:
        sys.exit("no GetProcAddress lookups in trace")
    print("symbol\taddress_returned\tproc_not_found")
    for name, results in sorted(counts.items()):
        print(name, *results, sep="\t")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--readobj", default="/opt/homebrew/opt/llvm/bin/llvm-readobj")
    parser.add_argument("--runtime-trace", type=Path, help="emit GetProcAddress lookups from X86BP_TRACE")
    options = parser.parse_args()
    if options.runtime_trace:
        runtime_lookups(options.runtime_trace)
        return
    pe = Path(__file__).resolve().parent
    report = subprocess.check_output(
        [pe / "run-tests.sh", options.bin, "--imports", *DLLS], text=True
    )
    rows = []
    module = None
    for line in report.splitlines():
        if line.startswith("mapping "):
            module = line.split()[1]
        match = re.fullmatch(r"  ([^!]+)!(\S+) (resolved|stubbed|missing)", line)
        if match and module:
            rows.append((module, match[1].lower(), match[2], match[3]))
    actual = Counter(row[:3] for row in rows)
    expected = Counter(item for dll in DLLS for item in imports(options.readobj, options.bin / dll))
    if actual != expected:
        sys.exit(f"missing from audit: {expected - actual}\nextra in audit: {actual - expected}")
    print("image\tdll\tsymbol\tbinding")
    for row in sorted(rows):
        print(*row, sep="\t")


if __name__ == "__main__":
    main()
