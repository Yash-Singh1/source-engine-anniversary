"""Compare the i686 compiler dumps without filtering out shifts or type changes."""
from collections import defaultdict
from difflib import unified_diff
from pathlib import Path
import csv
import os
import re

here = Path(__file__).resolve().parent
reference = Path(os.environ.get("SOURCE_REFERENCES", here.parents[2] / "ref"))
baseline = reference / "abi-probes"
sides = ("sdk", "mapbase", "aug", "aug-gl", "aug-retail", "aug-retail-gl")

def read_tables(path):
    tables = defaultdict(list)
    pattern = r"^VFTable for (.*) \(\d+ entries\)\.\n((?:[^\n]+\n)+)"
    for title, block in re.findall(pattern, path.read_text(), re.M):
        probe = re.search(r"'Probe_([^']+)'$", title)
        if probe:
            base = title.split("'")[1]
            entries = [line.split(" | ", 1)[1] for line in block.splitlines()
                       if " | " in line and not line.endswith(" RTTI")]
            tables[probe[1]].append((base, entries))
    return tables

def format_table(groups):
    return [line for base, entries in groups
            for line in [f"[{base}]", *entries]]

def read_records(path):
    records = {}
    for block in path.read_text().split("*** Dumping AST Record Layout\n")[1:]:
        lines = block.splitlines()
        name = re.fullmatch(r"\s*0 \| (?:class|struct|union) (.*)", lines[0])
        size = re.search(r"\[sizeof=(\d+), align=(\d+),", block)
        if not (name and size):
            continue
        fields = []
        for line in lines[1:]:
            if re.match(r"\s*\d+(?::[0-9-]+)? \| ", line):
                line = re.sub(r'\((anonymous|unnamed)( struct| union| class)? at [^)]*\)',
                              r'(anonymous\2)', line)
                fields.append(line)
        records[name[1]] = ("/".join(size.groups()), fields)
    return records

def normalize(name):
    aliases = {"trace_t": "CGameTrace", "CUtlVector<void*>": "CUtlVector<void *>",
               "player_info_t": "player_info_s"}
    return aliases.get(name, name)

def describe(value):
    size, fields = value
    return [f"size/align {size}", *fields]

def differences(output, name, left, right, a, b):
    if a != b:
        output.write(f"### {name}\n")
        output.writelines(line + "\n" for line in unified_diff(a, b, left, right, lineterm="", n=1))
        output.write("\n")

def compare_tables():
    tables = [read_tables(here / "out" / side / "vtables.txt") for side in sides]
    with (here / "out/vtables.tsv").open("w") as summary, (here / "out/vtables.diff").open("w") as delta:
        rows = csv.writer(summary, delimiter="\t", lineterminator="\n")
        rows.writerow(("interface", *sides, "SDK vs Mapbase", "Mapbase vs Anniversary", "D3D9 vs togl", "Mapbase vs retail", "Anniversary vs retail", "Retail D3D9 vs togl"))
        for name in sorted(set().union(*(t.keys() for t in tables))):
            values = [table.get(name, []) for table in tables]
            counts = ["/".join(str(len(entries)) for _, entries in value) for value in values]
            comparisons = []
            for i, j in ((0, 1), (1, 2), (2, 3), (1, 4), (2, 4), (4, 5)):
                a, b = values[i], values[j]
                comparisons.append("missing" if not a or not b else "same" if a == b else "diff")
                if (i, j) != (1, 2):
                    differences(delta, name, sides[i], sides[j], format_table(a), format_table(b))
            rows.writerow((name, *counts, *comparisons))

def compare_records():
    names = re.findall(r"^RECORD\((.*)\)", (baseline / "records.h").read_text(), re.M)
    names += re.findall(r"^RECORD\((.*)\)", (here / "out/aug/probe.cpp").read_text(), re.M)
    with (here / "out/records.tsv").open("w") as summary, (here / "out/records.diff").open("w") as delta:
        rows = csv.writer(summary, delimiter="\t", lineterminator="\n")
        rows.writerow(("record", *sides, "SDK vs Mapbase", "Mapbase vs Anniversary", "D3D9 vs togl", "Mapbase vs retail", "Anniversary vs retail", "Retail D3D9 vs togl"))
        for name in dict.fromkeys(names + ["CUserCmd [HL2]"]):
            flavor, key = ("hl2", "CUserCmd") if name.endswith("[HL2]") else ("records", normalize(name))
            values = [dumps[side, flavor].get(key, ("", [])) for side in sides]
            if name in {"wchar_t", "long", "vgui::VPANEL", "vgui::HFont", "FileFindHandle_t"}:
                # Compile-time assertions for these scalar types are in the probe itself.
                values = [(("2/2" if name == "wchar_t" else "4/4"), [])] * len(sides)
            comparisons = []
            for i, j in ((0, 1), (1, 2), (2, 3), (1, 4), (2, 4), (4, 5)):
                a, b = values[i], values[j]
                comparisons.append("missing" if not a[0] or not b[0] else "same" if a == b else "diff")
                if (i, j) != (1, 2):
                    differences(delta, name, sides[i], sides[j], describe(a), describe(b))
            rows.writerow((name, *(v[0] for v in values), *comparisons))

dumps = {(side, flavor): read_records(here / "out" / side / f"{flavor}.txt")
         for side in sides for flavor in ("records", "hl2")}
compare_tables()
compare_records()
