#!/usr/bin/env python3
"""Run one scripted experiment on a map.

    probe.py MAP SCRIPT [--out DIR] [-- engine arguments]

SCRIPT lines are console commands, run one batch per line, except:
    #wait SECONDS     let the game run
    #shot NAME        engine screenshot to <out>/NAME.jpg
    #state            print the player's state
    #map NAME         wait until the player is in map NAME
Console output goes to <out>/probe.log.
"""
import argparse
import time
from pathlib import Path

from session import Session
from tour import note, public


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("map", help="map to load first, or - to stay at the menu")
    parser.add_argument("script", type=Path)
    parser.add_argument("--out", type=Path, default=Path("/Volumes/Storage/sco/mods/rtbr-scratch/maps/probes"))
    parser.add_argument("--timeout", type=int, default=900)
    parser.add_argument("engine", nargs="*", help="extra engine arguments after --")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    log = []
    with Session(f"probe-{int(time.time())}", args.out, args=args.engine, timeout=args.timeout) as g:
        try:
            log += g.send(timeout=240)
            if args.map != "-":
                log += g.send("sv_cheats 1", f"map {args.map}")
                state = g.wait_map(args.map, collect=log)
                note("loaded", public(state))
                log += g.send("god")
            for line in args.script.read_text().splitlines():
                line = line.strip()
                if not line or line.startswith("//"):
                    continue
                word, _, rest = line.partition(" ")
                if word == "#wait":
                    log += g.run(float(rest))
                elif word == "#shot":
                    path, lines = g.shot(f"probe_{rest}", args.out / f"{rest}.jpg")
                    log += lines
                    note("shot", path)
                elif word == "#state":
                    state = g.state(timeout=240)
                    note("state", public(state))
                    log += state["lines"] if state else []
                elif word == "#map":
                    state = g.wait_map(rest, collect=log)
                    note("map", public(state))
                else:
                    log.append(f"> {line}")
                    log += g.send(line, timeout=240)
        finally:
            (args.out / "probe.log").write_text("\n".join(log) + "\n")
    note("front", g.front_violations, "exit", g.exit_code)


if __name__ == "__main__":
    main()
