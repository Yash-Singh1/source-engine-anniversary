#!/usr/bin/env python3
"""Compare the guest Win32 interface prefixes and flashlight record with Mapbase SP."""
from collections import defaultdict
import os
from pathlib import Path
import re
import subprocess

from build import DEFINES, HERE, LLVM, OUT, ROOT, SYSTEM, TARGET, overlay

REFERENCES = Path(os.environ.get("SOURCE_REFERENCES", ROOT.parent / "ref"))
PROBES = REFERENCES / "abi-probes"
MAPBASE = REFERENCES / "mapbase-v7.0/sp/src"
PATCHED = {
    "IVEngineClient", "IMaterialSystem", "IMaterialSystemStub", "IShaderDevice",
    "IShaderDynamicAPI", "IShaderAPI", "vgui_ISurface", "IMatSystemSurface", "IMemAlloc",
}


def compile_probes(source, directory, extra, system):
    directory.mkdir(parents=True, exist_ok=True)
    subprocess.run(["python3", HERE.parent / "proto-guest/prepare-abi.py", source, PROBES, directory],
                   check=True)
    includes = [source / path for path in (
        "public", "common", "public/tier0", "public/tier1", "game/shared", "game/client",
        "game/server", "public/game/client", "public/game/server", "thirdparty/SDL", "dx9sdk/include",
    )]
    for name, layout in (("vtables", "vtable"), ("probe", "record")):
        with (directory / f"{layout}.txt").open("w") as output:
            subprocess.run([
                LLVM / "clang++", *TARGET, *system, "-std=c++14", "-Wno-everything",
                "-DWIN32", "-D_WINDOWS", "-D_X86_", "-DNDEBUG", "-DMSVC",
                "-DCOMPILER_MSVC", "-DCOMPILER_MSVC32", "-DRAD_TELEMETRY_DISABLED",
                *extra, *(f"-I{path}" for path in (*includes, PROBES)),
                '-DRECORDS_FILE="records.h"', "-include", directory / "guest-prelude.h",
                "-Xclang", f"-fdump-{layout}-layouts", "-c", directory / f"{name}.cpp",
                "-o", directory / f"{name}.obj",
            ], stdout=output, check=True)


def vtables(path):
    tables = defaultdict(dict)
    text = path.read_text()
    for title, entries in re.findall(r"^VFTable for (.*) \(\d+ entries\)\.\n((?:[^\n]+\n)+)", text, re.M):
        probe = re.search(r"'Probe_([^']+)'$", title)
        if probe:
            base = title.split("'")[1]
            tables[probe[1]][base] = [
                line.split(" | ", 1)[1].replace("MemAllocRegistrationSize", "int")
                for line in entries.splitlines() if " | " in line and not line.endswith(" RTTI")]
    return tables


def flashlight(path):
    text = path.read_text()
    record = re.search(r"^\s*0 \| struct FlashlightState_t\n(.*?)\[sizeof=(\d+), align=(\d+),",
                       text, re.M | re.S)
    fields = [(int(offset), name) for offset, name in re.findall(
        r"^\s*(\d+) \|   (?! ).+? (m_\w+)$", record[1], re.M)]
    return int(record[2]), int(record[3]), fields


def main():
    work = OUT / "abi"
    guest = work / "guest"
    mapbase = work / "mapbase"
    compile_probes(ROOT, guest, ["-ivfsoverlay", overlay(), "-DENGINE_DLL",
                               "-DVERSION_SAFE_STEAM_API_INTERFACES",
                               *(f"-D{define}" for define in DEFINES if define != "RAD_TELEMETRY_DISABLED")],
                   SYSTEM)
    # The SDK headers use the MSVC SIMD union. The prototype prelude adapts the
    # four lane accessors without changing the types or methods under test.
    compile_probes(MAPBASE, mapbase, ["-DMAPBASE", "-DMAPBASE_VSCRIPT"],
                   ["-isystem" if flag == "-idirafter" else flag for flag in SYSTEM])
    actual, expected = (vtables(side / "vtable.txt") for side in (guest, mapbase))
    rows = ["Interface\tMapbase slots\tGuest slots\tResult"]
    failed = set(PATCHED) - actual.keys()
    for name, groups in sorted(expected.items()):
        current = actual.get(name, {})
        if not current:
            result = "missing"
        elif all(current.get(base) == slots for base, slots in groups.items()):
            result = "exact"
        elif all(current.get(base, [])[:len(slots)] == slots for base, slots in groups.items()):
            result = "prefix"
        else:
            result = "different"
        if name in PATCHED and result not in {"exact", "prefix"}:
            failed.add(name)
        rows.append(f"{name}\t{sum(map(len, groups.values()))}\t{sum(map(len, current.values()))}\t{result}")
    (work / "interfaces.tsv").write_text("\n".join(rows) + "\n")
    actual_record, expected_record = (flashlight(side / "record.txt") for side in (guest, mapbase))
    if actual_record != expected_record:
        failed.add("FlashlightState_t")
    print("Guest FlashlightState_t layout:", actual_record)
    print(f"Checked {len(expected)} interface tables. Changed ABI declarations: "
          + (", ".join(sorted(failed)) if failed else "Mapbase-compatible"))
    return bool(failed)


if __name__ == "__main__":
    raise SystemExit(main())
