#!/usr/bin/env python3
"""Name guest addresses in x86bridge logs from the linker maps in out/map.

    symbolize.py engine.dll+0x2065e7 ...     name each argument
    symbolize.py < run.log                   annotate every module+0xrva in a log
"""
import bisect
from pathlib import Path
import re
import subprocess
import sys

MAPS = Path(__file__).resolve().parent / "out/map"
SYMBOL = re.compile(r"^ ([0-9a-f]{4}):[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{8,16})\s+(?:f\s+)?(?:i\s+)?(\S+)", re.M)
LOCATION = re.compile(r"([\w.\-]+\.(?:dll|exe))\+0x([0-9a-f]+)", re.I)
tables = {}


def table(module):
    stem = module.lower().rsplit(".", 1)[0]
    if stem not in tables:
        tables[stem] = None
        for path in MAPS.glob("*.map"):
            if path.stem.lower() != stem:
                continue
            text = path.read_text(errors="replace")
            base = int(re.search(r"Preferred load address is ([0-9a-f]+)", text)[1], 16)
            entries = sorted((int(address, 16) - base, name, source)
                             for _, name, address, source in SYMBOL.findall(text) if int(address, 16) >= base)
            tables[stem] = ([e[0] for e in entries], entries)
    return tables[stem]


def demangle(name):
    if name.startswith("?"):
        out = subprocess.run(["/opt/homebrew/opt/llvm/bin/llvm-undname", name], capture_output=True,
                             text=True).stdout.splitlines()
        if len(out) > 1:
            return out[1]
    return name


def describe(module, rva):
    found = table(module)
    if not found:
        return None
    index = bisect.bisect_right(found[0], rva) - 1
    if index < 0:
        return None
    start, name, source = found[1][index]
    return f"{demangle(name)} +0x{rva - start:x} [{source}]"


def main():
    if len(sys.argv) > 1:
        for argument in sys.argv[1:]:
            match = LOCATION.search(argument)
            print(argument, describe(match[1], int(match[2], 16)) if match else "")
        return
    for line in sys.stdin:
        line = line.rstrip("\n")
        match = LOCATION.search(line)
        name = describe(match[1], int(match[2], 16)) if match else None
        print(f"{line}    {name}" if name else line)


if __name__ == "__main__":
    main()
