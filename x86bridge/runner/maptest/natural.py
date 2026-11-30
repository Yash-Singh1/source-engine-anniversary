#!/usr/bin/env python3
"""Leave the player alone and watch a map's own scripts, photographing every few seconds.

    natural.py MAP [--seconds N] [--every S] [--fire COMMAND]... [--name NAME] [--out DIR]

Stops early when the map changes (the level's scripts took a transition), then
records a few more shots in the next map.
"""
import argparse
import json
import time
from pathlib import Path

from session import Session
from tour import OUT, note, public


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("map")
    parser.add_argument("--seconds", type=float, default=300)
    parser.add_argument("--every", type=float, default=15)
    parser.add_argument("--fire", action="append", default=[], help="console command to run once the map is up")
    parser.add_argument("--name", default="natural", help="result directory under <out>/<map>")
    parser.add_argument("--out", type=Path, default=OUT)
    args = parser.parse_args()
    dest = args.out / args.map / args.name
    dest.mkdir(parents=True, exist_ok=True)
    result = dict(map=args.map, samples=[], log=[])
    label = f"natural-{int(time.time())}"
    with Session(label, args.out / "sessions", timeout=int(args.seconds) + 900) as g:
        g.send(timeout=240)
        result["log"] += g.send("sv_cheats 1", f"map {args.map}")
        state = g.wait_map(args.map, collect=result["log"])
        result["log"] += g.send("god")
        for command in args.fire:
            result["log"] += g.run(3) + g.send(command)
        start = time.monotonic()
        index = 0
        changed = None
        while time.monotonic() - start < args.seconds:
            result["log"] += g.run(args.every)
            index += 1
            state = g.state(timeout=240)
            elapsed = round(time.monotonic() - start, 1)
            result["samples"].append(dict(at=elapsed, state=public(state)))
            g.shot(f"nat{index}", dest / f"t{index:02d}.jpg")
            note(args.map, elapsed, state and (state["map"], state.get("pos"), state["time"]))
            if state and state["map"] != args.map:
                if changed is None:
                    changed = index
                    result["changed_to"] = state["map"]
                    result["changed_at"] = elapsed
                if index - changed >= 3:
                    break
    result["front_violations"] = g.front_violations
    (dest / "result.json").write_text(json.dumps(result, indent=1))
    note("done", args.map, "changed to", result.get("changed_to"), "at", result.get("changed_at"))


if __name__ == "__main__":
    main()
