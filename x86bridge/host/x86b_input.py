#!/usr/bin/env python3
"""Summarise a run of cfg/x86b_input.cfg: view angle and position changes per test.

    x86b_input.py <console.log> [<run log>]

For each test the cfg prints getpos and then a label, before (X86B_B=<name>) and after
(X86B_A=<name>) the input;
this prints the change in pitch, yaw and position, the events the bindings echoed
(X86B_EV=...) and, with the run log, the cursor states libx86bridge_inputtest reported.
"""
import re
import sys

text = open(sys.argv[1], errors="replace").read()
setpos = re.compile(r"setpos (\S+) (\S+) (\S+);")
setang = re.compile(r"setang (\S+) (\S+) (\S+)")


def last(pattern, end):
    found = None
    for m in pattern.finditer(text, 0, end):
        found = m
    return [float(v) for v in found.groups()] if found else None


def before(label):
    """The getpos just before the label (the cfg prints the label a few frames later)."""
    i = text.rfind(label + " ")
    if i < 0:
        i = text.rfind(label + "\n")
    if i < 0:
        return None
    p, a = last(setpos, i), last(setang, i)
    return p + a if p and a else None


names = []
for m in re.finditer(r"X86B_B=(\w+)", text):
    if m.group(1) not in names:
        names.append(m.group(1))
for name in names:
    b, a = before(f"X86B_B={name}"), before(f"X86B_A={name}")
    if not b or not a:
        print(f"{name:14} missing getpos")
        continue
    dyaw = (a[4] - b[4] + 180) % 360 - 180
    dpitch = a[3] - b[3]
    moved = ((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2) ** 0.5
    print(f"{name:14} pitch {dpitch:+9.3f}  yaw {dyaw:+9.3f}  moved {moved:8.1f} (dy {a[1] - b[1]:+.1f})")
print("events:", " ".join(re.findall(r"X86B_EV=(\w+)", text)))
if len(sys.argv) > 2:
    for line in open(sys.argv[2], errors="replace"):
        if "inputtest: state" in line or "inputtest: SDL_" in line or "CGWarp" in line or "CGAssociate" in line:
            print(line[line.index("inputtest:"):].rstrip())
