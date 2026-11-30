#!/usr/bin/env python3
"""Summarise an x86bridge-run --profile file.

    profile-report.py run.prof [--after SECONDS] [--before SECONDS] [--top N]

Guest samples are named from the guest build's linker maps; host samples by dladdr.
"""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "guest-build"))
import symbolize  # noqa: E402

LOCATION = re.compile(r"([\w.\-]+\.(?:dll|exe))\+0x([0-9a-f]+)", re.I)


def guest_function(symbol, cache={}):
    match = LOCATION.search(symbol)
    if not match:
        return "(unknown guest code)", "?"
    module, rva = match[1], int(match[2], 16)
    if (module, rva) not in cache:
        named = symbolize.describe(module, rva)
        if named:
            name = re.sub(r" \+0x[0-9a-f]+ \[.*$", "", named)
        else:
            name = "(no map symbol)"
        cache[module, rva] = name
    return cache[module, rva], module


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("profile", type=Path)
    parser.add_argument("--after", type=float, default=0, help="skip samples before this time (s)")
    parser.add_argument("--before", type=float, default=float("inf"))
    parser.add_argument("--top", type=int, default=30)
    parser.add_argument("--threads", type=int, default=3, help="busiest threads to detail")
    args = parser.parse_args()
    kinds, threads, modules = Counter(), Counter(), defaultdict(Counter)
    functions = defaultdict(Counter)
    first, last, instants = None, 0, set()
    for line in args.profile.open():
        ms, thread, kind, _, symbol = line.rstrip("\n").split(" ", 4)
        if not args.after <= int(ms) / 1000 < args.before:
            continue
        first, last = int(ms) if first is None else min(first, int(ms)), max(last, int(ms))
        instants.add(int(ms))
        threads[thread] += 1
        kinds[thread, kind] += 1
        if kind == "guest":
            name, module = guest_function(symbol)
        elif kind == "jit":
            name, module = "(JIT dispatcher and compiler stubs)", "FEX"
        else:
            image, _, function = symbol.partition("!")
            name, module = function.split("(")[0][:110] or "?", image or "?"
        modules[thread][module] += 1
        functions[thread][f"{module}: {name}"] += 1
    total = sum(threads.values())
    if not total:
        parser.error("no samples in that window")
    span = (last - first) / 1000 or 1
    ticks = len(instants) or 1
    print(f"{total} samples of running threads over {span:.1f} s (one per thread per sampler tick)")
    for thread, count in threads.most_common(args.threads):
        split = ", ".join(f"{kind} {kinds[thread, kind] * 100 / count:.0f}%" for kind in ("guest", "jit", "host"))
        print(f"\n== thread {thread}: {count} samples, {count / ticks:.0%} of the time running ({split})")
        print("  by module:")
        for module, n in modules[thread].most_common(14):
            print(f"    {n * 100 / count:5.1f}%  {module}")
        print("  by function:")
        for function, n in functions[thread].most_common(args.top):
            print(f"    {n * 100 / count:5.1f}%  {function}")


if __name__ == "__main__":
    main()
