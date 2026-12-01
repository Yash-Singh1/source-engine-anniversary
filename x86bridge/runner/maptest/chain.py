#!/usr/bin/env python3
"""Play the campaign's forward transitions in one process, as a long session would.

    chain.py [--from MAP] [--to MAP] [--out DIR]

The player starts in --from with test weapons and takes each level's exit in
turn, so carried state, saves and memory use build up across every map. Writes
<out>/chain/*.jpg and <out>/chain/result.json.
"""
import argparse
import json
import re
import time
from pathlib import Path

import bsp
from session import Session, GameDied, GameHung
from tour import OUT, note, positions, public, wait_save

PATH = [m for m in bsp.ORDER if not m.startswith("background")]
# Levels left by the map's own script rather than a trigger_changelevel.
SCRIPTED = {("rtbr_d2_eliden", "rtbr_d2_elicollapse"): 'ent_fire alyx_angy Command "map rtbr_d2_elicollapse"'}


def take(g, m, target, lines):
    """Leave m for target; returns the method used, or None."""
    if (m, target) in SCRIPTED:
        lines += g.send("sv_cheats 1", SCRIPTED[(m, target)])
        return "script command" if g.wait_map(target, timeout=240, collect=lines) else None
    exits = [c for c in bsp.changelevels(m) if c["to"] == target]
    save = "x86b_chain"
    (g.mod / "save" / f"{save}.sav").unlink(missing_ok=True)
    lines += g.send(f"save {save}")
    saved = wait_save(g, save, lines)
    tries = 0
    for cl in exits:
        for method, where in positions(m, cl):
            if tries and saved:
                lines += g.send("sv_cheats 1", f"load {save}")
                lines += g.run(2)
                g.wait_map(m, collect=lines)
            tries += 1
            lines += g.send("sv_cheats 1", "noclip", f"setpos {where[0]:.1f} {where[1]:.1f} {where[2]:.1f}", "noclip")
            if method == "input":
                lines += g.run(0.5)
                lines += g.send("script_execute x86b_test",
                                f"script x86b_changelevel(\"{cl['model']}\", \"ChangeLevel\")")
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                state = g.state(timeout=240)
                if state and state["map"] != m:
                    return method if g.wait_map(target, timeout=200, collect=lines) else None
                lines += g.run(0.5)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--from", dest="start", default="rtbr_d1_trainstation01")
    parser.add_argument("--to", dest="end", default=PATH[-1])
    parser.add_argument("--out", type=Path, default=OUT)
    args = parser.parse_args()
    route = PATH[PATH.index(args.start):PATH.index(args.end) + 1]
    dest = args.out / "chain"
    dest.mkdir(parents=True, exist_ok=True)
    result = dict(route=route, steps=[], completed=False)
    lines = []
    label = f"chain-{int(time.time())}"
    try:
        with Session(label, args.out / "sessions", timeout=7200) as g:
            g.send(timeout=240)
            lines += g.send("sv_cheats 1", f"map {route[0]}", timeout=120)
            g.wait_map(route[0], collect=lines)
            lines += g.send("god")
            lines += g.run(3)
            lines += g.send("sv_cheats 1", "give weapon_crowbar", "give weapon_pistol", "give weapon_smg1")
            for index, m in enumerate(route):
                started = time.monotonic()
                lines += g.run(8)
                state = g.state(timeout=240)
                g.shot(f"chain_{index:02d}", dest / f"{index:02d}_{m.replace('rtbr_', '')}.jpg")
                step = dict(map=m, state=public(state))
                result["steps"].append(step)
                if m != route[-1]:
                    step["method"] = take(g, m, route[index + 1], lines)
                    step["seconds"] = round(time.monotonic() - started, 1)
                    note("chain", index, m, "->", route[index + 1], step["method"], state and state.get("weapons"))
                    if step["method"] is None:
                        break
                    lines += g.send("sv_cheats 1")
                else:
                    lines += g.send(f"save x86b_chain_end")
                    wait_save(g, "x86b_chain_end", lines)
                    lines += g.send("load x86b_chain_end", timeout=120)
                    step["reloaded"] = g.wait_map(m, collect=lines) is not None
                    result["completed"] = True
    except (GameDied, GameHung) as e:
        result["failure"] = f"{type(e).__name__}: {str(e)[-3000:]}"
        lines += getattr(e, "lines", [])
        note("chain FAILED", result["failure"][-1500:])
    runlog = args.out / "sessions" / f"{label}.run.log"
    if runlog.exists():
        result["frame_stats"] = re.findall(r"x86bridge frames: .*", runlog.read_text(errors="replace"))[-5:]
    result["front_violations"] = g.front_violations
    (dest / "result.json").write_text(json.dumps(dict(result, log=lines), indent=1))
    note("chain done", result["completed"], len(result["steps"]), "of", len(route))


if __name__ == "__main__":
    main()
