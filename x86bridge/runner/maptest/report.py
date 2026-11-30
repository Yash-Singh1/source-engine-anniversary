#!/usr/bin/env python3
"""Turn the tour results into contact sheets per chapter and the status table.

    report.py [--out DIR] [--table FILE]

Prints one line per map and per transition, writes <out>/sheets/<chapter>.jpg.
Judgements about rendering and issues are written by hand in docs/rtbr-map-status.md.
"""
import argparse
import json
from pathlib import Path

import bsp
from sheet import sheet
from tour import OUT

SHOTS = ("start", "run1", "run2", "view1", "view2", "view3", "view4", "view5", "view6", "view7", "water1",
         "water2", "loaded")


def load(path):
    return json.loads(path.read_text()) if path.exists() else None


def transition_status(entry):
    """Whether the engine reached the destination, even if a return trigger bounced the player back."""
    if entry.get("ok"):
        return "ok", entry.get("method")
    reached = any(line.startswith(f"Spawn Server: {entry['to']}:") for line in entry["log"])
    if reached:
        return "ok", "bounced back by the destination's return trigger"
    return "FAIL", "; ".join(entry.get("refused", [])[:2]) or entry.get("error", "")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", type=Path, default=OUT)
    parser.add_argument("--table", type=Path, help="also write the rows as JSON")
    args = parser.parse_args()
    rows = []
    for chapter, maps in bsp.CHAPTERS:
        images, labels = [], []
        for name in maps:
            directory = args.out / name
            result = load(directory / "result.json") or {}
            extra = load(directory / "transitions.json") or {}
            transitions = {}
            for source in (result, extra):
                for entry in source.get("transitions", []):
                    status = transition_status(entry)
                    key = (entry["to"], entry["model"])
                    if status[0] == "ok" or key not in transitions:
                        transitions[key] = status
            shots = [directory / f"{s}.jpg" for s in SHOTS]
            shots += sorted(directory.glob("to_*.jpg"))
            for path in shots:
                if path.exists():
                    images.append(path)
                    labels.append(f"{name}/{path.stem}")
            row = dict(map=name, chapter=chapter, loads=result.get("loads"), load_seconds=result.get("load_seconds"),
                       restored=result.get("restored"), save_bytes=result.get("save_bytes"),
                       completed=result.get("completed"), shots=sum(1 for p in shots if p.exists()),
                       transitions=[(to, *transitions[(to, model)]) for to, model in transitions])
            expected = [(c["to"], c["model"]) for c in bsp.changelevels(name)]
            row["untested"] = [to for to, model in expected if (to, model) not in transitions]
            rows.append(row)
            print(name, "loads", row["loads"], "restored", row["restored"], "shots", row["shots"],
                  row["transitions"], "UNTESTED " + str(row["untested"]) if row["untested"] else "")
        if images:
            sheet(images, args.out / "sheets" / f"{chapter}.jpg", columns=6, size=(320, 180), labels=labels)
    if args.table:
        args.table.write_text(json.dumps(rows, indent=1))


if __name__ == "__main__":
    main()
