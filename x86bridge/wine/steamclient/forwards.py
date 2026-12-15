#!/usr/bin/env python3
"""Writes steamclient.def: every public export of lsteamclient.spec, forwarded to lsteamclient.dll."""
import sys

spec, out = sys.argv[1:]
lines = ["LIBRARY steamclient.dll", "EXPORTS"]
for line in open(spec):
    words = line.split()
    if not words or words[0].startswith("#") or "-private" in words:
        continue
    name = next(w for w in words[2:] if not w.startswith("-")).split("(")[0]
    ordinal = "" if words[0] == "@" else f" @{words[0]}"
    lines.append(f"    {name} = lsteamclient.{name}{ordinal}")
open(out, "w").write("\n".join(lines) + "\n")
