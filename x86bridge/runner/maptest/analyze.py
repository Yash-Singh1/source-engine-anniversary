#!/usr/bin/env python3
"""Summarize the console output the tour collected.

    analyze.py [--out DIR] [--lines] [--assets]

--assets lists every file the logs report missing and whether any search path
or the map's pakfile provides it (a file nobody ships is a mod defect, not ours).
"""
import argparse
import collections
import json
import re
from pathlib import Path

import assets
import bsp
from tour import OUT

SKIP = re.compile(r"^(X86B|execing x86b|noclip O|godmode|Wrote 'screenshots|Queued Material System)")
MISSING = [
    ("material", re.compile(r'material "([^"]+)" not found', re.I), "materials/{}.vmt"),
    ("material", re.compile(r"--- Missing Vgui material (\S+)"), "materials/{}.vmt"),
    ("texture", re.compile(r'"(materials/[^"]+\.vtf)": (?:can\'t|cannot) be found', re.I), "{}"),
    ("model", re.compile(r"Failed to load (models/\S+?\.mdl)", re.I), "{}"),
    ("model", re.compile(r"(?:Model|model) '?(models/\S+?\.mdl)'? not found", re.I), "{}"),
    ("sound", re.compile(r"(?:Failed to load sound|missing wav file|Missing wav file|can't find sound)\W+\"?([\w\-./\\ ]+\.(?:wav|mp3))", re.I), "sound/{}"),
]


def results(out):
    for name in bsp.ORDER:
        for file in ("result.json", "transitions.json"):
            path = out / name / file
            if path.exists():
                yield name, file, json.loads(path.read_text())


def phases(name, result):
    for phase, lines in result.get("log", {}).items():
        yield name, phase, lines
    for t in result.get("transitions", []):
        yield t["to"], f"transition from {name}", t["log"]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", type=Path, default=OUT)
    parser.add_argument("--lines", action="store_true", help="every distinct message with the maps that print it")
    parser.add_argument("--assets", action="store_true")
    args = parser.parse_args()
    seen = collections.defaultdict(lambda: [0, set(), ""])
    missing = collections.defaultdict(set)
    for name, file, result in results(args.out):
        for mapname, phase, lines in phases(name, result):
            for line in lines:
                if SKIP.match(line):
                    continue
                key = re.sub(r"0x[0-9a-fA-F]+|-?\d+(\.\d+)?", "#", line)
                entry = seen[key]
                entry[0] += 1
                entry[1].add(mapname)
                entry[2] = line
                for kind, pattern, template in MISSING:
                    m = pattern.search(line)
                    if m:
                        missing[(kind, template.format(m[1]).replace("\\", "/").lower())].add(mapname)
    if args.lines:
        for key, (count, maps, example) in sorted(seen.items(), key=lambda kv: (-len(kv[1][1]), -kv[1][0])):
            print(f"{count:6d} {len(maps):3d} maps  {example[:200]}   [{sorted(maps)[0]}]")
    if args.assets:
        for (kind, path), maps in sorted(missing.items()):
            path = re.sub(r"\.vmt\.vmt$", ".vmt", path)
            found = any(assets.exists(path, m) for m in maps if (bsp.MAPS / f"{m}.bsp").exists())
            print(f"{'PRESENT' if found else 'absent ':7} {kind:8} {path}  ({len(maps)} maps, e.g. {sorted(maps)[0]})")


if __name__ == "__main__":
    main()
