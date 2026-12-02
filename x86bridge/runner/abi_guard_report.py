#!/usr/bin/env python3
"""Summarize ABI guard runs (X86B_ABI_GUARD=<dir>, ../docs/abi-guard.md).

    abi_guard_report.py <dir> [<dir>...] [--out report.md] [--tsv merged.tsv]

Reads every coverage-<pid>.tsv, hits-<pid>.tsv and hit-counts-<pid>.tsv under the
directories (recursively), joins the exercised methods with the generator's table
(bridge/generated/coverage.tsv: status and reason per method and direction) and writes:

  * the hits, deduplicated across runs, with how many runs and calls hit each;
  * per status (auto, heuristic, annotated, unsupported...), how many generated methods
    the runs exercised;
  * the heuristic and annotated methods never exercised (where a wrong guess would hide).
"""
import argparse
import collections
import csv
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
COVERAGE = HERE.parent / "bridge" / "generated" / "coverage.tsv"


def read_tsv(path):
    with open(path, newline="", errors="replace") as f:
        return list(csv.DictReader(f, delimiter="\t", quoting=csv.QUOTE_NONE))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dirs", nargs="+", type=Path)
    ap.add_argument("--out", type=Path)
    ap.add_argument("--tsv", type=Path, help="merged per-method table")
    args = ap.parse_args()

    calls = collections.Counter()          # (dir, Iface::Method) -> calls
    runs = 0
    hits = collections.OrderedDict()       # summary -> {kind, detail, runs, count}
    for d in args.dirs:
        for p in sorted(d.rglob("coverage-*.tsv")):
            runs += 1
            for row in read_tsv(p):
                if row["direction"].startswith("#"):
                    continue
                # Unsupported slots and hand-written crossings may carry a signature.
                calls[(row["direction"], row["method"].split("(")[0])] += int(row["calls"])
        for p in sorted(d.rglob("hits-*.tsv")):
            for row in read_tsv(p):
                h = hits.setdefault(row["summary"], {"kind": row["kind"], "detail": row["detail"], "runs": 0, "count": 0})
                h["runs"] += 1
        for p in sorted(d.rglob("hit-counts-*.tsv")):
            for row in read_tsv(p):
                if row["summary"] in hits:
                    hits[row["summary"]]["count"] += int(row["count"])

    # Generator table: status per (direction, Iface::Method); overloads share a runtime name.
    table = collections.defaultdict(set)
    reasons = collections.defaultdict(set)
    for row in read_tsv(COVERAGE):
        name = row["interface"] + "::" + row["method"].split("(")[0]
        direction = "g2h" if row["direction"] in ("g2h", "mirror") else row["direction"]
        table[(direction, name)].add(row["status"])
        if row.get("reason"):
            reasons[(direction, name)].add(row["reason"])

    per_status = collections.defaultdict(lambda: [0, 0])
    never = collections.defaultdict(list)
    for key, statuses in table.items():
        for st in statuses:
            per_status[st][1] += 1
            if calls.get(key):
                per_status[st][0] += 1
            elif st in ("heuristic", "annotated", "annotated+loose"):
                never[st].append(key)
    hand = sorted(k for k in calls if k not in table)

    out = []
    out.append(f"# ABI guard report\n\n{runs} process(es), {len(calls)} methods exercised, {sum(calls.values())} calls.\n")
    out.append("## Hits\n")
    if not hits:
        out.append("None.\n")
    by_kind = collections.defaultdict(list)
    for s, h in hits.items():
        by_kind[h["kind"]].append((s, h))
    for kind, items in sorted(by_kind.items()):
        out.append(f"### {kind} ({len(items)})\n")
        for s, h in items:
            out.append(f"- {s}  \n  runs {h['runs']}, occurrences {h['count']}")
            if h["detail"]:
                out.append("  <details><summary>stack</summary>\n\n  " + h["detail"].replace("|", "  \n  ") + "\n  </details>")
        out.append("")
    out.append("## Generated methods exercised, by status\n")
    out.append("| status | exercised | generated |\n| --- | ---: | ---: |")
    for st, (ex, total) in sorted(per_status.items()):
        out.append(f"| {st} | {ex} | {total} |")
    out.append("")
    out.append(f"Hand-written or unlisted crossings exercised: {len(hand)}\n")
    for st in ("heuristic", "annotated", "annotated+loose"):
        if never.get(st):
            out.append(f"## {st.capitalize()} methods not exercised ({len(never[st])})\n")
            for d, n in sorted(never[st]):
                r = "; ".join(sorted(reasons[(d, n)]))
                out.append(f"- {d} {n}" + (f" — {r}" if r else ""))
            out.append("")
    text = "\n".join(out) + "\n"
    if args.out:
        args.out.write_text(text)
    else:
        sys.stdout.write(text)
    if args.tsv:
        with open(args.tsv, "w") as f:
            f.write("direction\tmethod\tstatus\tcalls\n")
            for key in sorted(set(table) | set(calls)):
                f.write(f"{key[0]}\t{key[1]}\t{','.join(sorted(table.get(key, {'hand-written'})))}\t{calls.get(key, 0)}\n")


if __name__ == "__main__":
    main()
