#!/usr/bin/env python3
"""Inspect PE32 imports and exports and list the guest SDL and GL calls."""
import argparse
from collections import defaultdict
import os
from pathlib import Path
import re
import subprocess

from build import DEFINES, LLVM, MODULES, OUT, ROOT, SYSTEM, TARGET, overlay
from modules import TARGETS

DEFAULT_RTBR = ROOT.parent / "mods/rtbr/RaisingTheBarRedux_Release/bin"
CHECKED_DLLS = ("tier0.dll", "vstdlib.dll", "steam_api.dll")


def readobj(option, image):
    return subprocess.check_output([LLVM / "llvm-readobj", option, image], text=True)


def parse_imports(dump):
    dependencies = defaultdict(set)
    for group in re.findall(r"^(?:Import|DelayImport) \{\n(.*?)^\}", dump, re.M | re.S):
        dll = re.search(r"^  Name: (.+)$", group, re.M)[1].lower()
        for name, ordinal in re.findall(r"^\s+Symbol: (.*?) \((\d+)\)$", group, re.M):
            dependencies[dll].add(name or f"#{ordinal}")
        for ordinal in re.findall(r"^\s+Ordinal: (\d+)\b", group, re.M):
            dependencies[dll].add(f"#{ordinal}")
    return dependencies


def exports(image):
    names = set()
    for entry in re.findall(r"^Export \{\n(.*?)^\}", readobj("--coff-exports", image), re.M | re.S):
        ordinal = re.search(r"^  Ordinal: (\d+)$", entry, re.M)
        name = re.search(r"^  Name: (\S+)$", entry, re.M)
        rva = re.search(r"^  RVA: (\S+)$", entry, re.M)
        if rva and int(rva[1], 0):
            names.add(f"#{ordinal[1]}")
            if name:
                names.add(name[1])
    return names


def gl_entries():
    probe = """#include "togl/linuxwin/glentrypoints.h"
#define GL_EXT(ext, major, minor)
#define GL_FUNC(ext, required, result, name, args, call) LOOKUP(#name, #ext, #required, #result, #args)
#define GL_FUNC_VOID(ext, required, name, args, call) LOOKUP(#name, #ext, #required, "void", #args)
#include "togl/linuxwin/glfuncs.h"
"""
    preprocessed = subprocess.check_output([
        LLVM / "clang++", *TARGET, *SYSTEM, "-ivfsoverlay", overlay(), "-E", "-std=c++14", "-Wno-everything",
        "-DWIN32", "-DNDEBUG", "-DCOMPILER_MSVC32", "-DCOMPILER_MSVC",
        *(f"-D{define}" for define in DEFINES),
        *(f"-I{ROOT / include}" for include in (
            "public", "public/tier0", "public/tier1", "common", "dx9sdk/include", "thirdparty/SDL")),
        "-x", "c++", "-",
    ], input=probe, text=True)
    return sorted(set(re.findall(r'^LOOKUP\("([^"]+)", "([^"]+)", "([^"]+)", "([^"]+)", "([^"]+)"\)',
                                 preprocessed, re.M)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rtbr-bin", type=Path, default=Path(os.environ.get("RTBR_BIN", DEFAULT_RTBR)))
    args = parser.parse_args()
    mods = sorted(p for p in args.rtbr_bin.iterdir() if p.suffix.lower() == ".dll")
    if not mods:
        parser.error(f"No DLLs in {args.rtbr_bin}")
    guests = sorted((OUT / "bin").glob("*.dll")) + sorted(OUT.glob("*.exe"))
    expected = {
        f"{MODULES[name]['output']}.{MODULES[name]['type']}".lower() for name in TARGETS
    }
    needed = expected - {path.name.lower() for path in guests}
    if needed:
        parser.error(f"Missing guest images: {', '.join(sorted(needed))}")
    import_dir = OUT / "imports"
    (import_dir / "rtbr").mkdir(parents=True, exist_ok=True)
    all_imports = defaultdict(set)
    platforms = defaultdict(set)
    mod_imports = {}
    guest_imports = {}
    for files, destination in ((guests, import_dir), (mods, import_dir / "rtbr")):
        for path in files:
            dump = readobj("--coff-imports", path)
            if "Format: COFF-i386" not in dump:
                raise ValueError(f"Expected PE32 i386: {path}")
            (destination / f"{path.name}.txt").write_text(dump)
            imports = parse_imports(dump)
            for dll, symbols in imports.items():
                all_imports[dll].update(symbols)
            if destination == import_dir:
                platforms[path.name].update(imports.get("sdl2.dll", ()))
                guest_imports[path.name] = imports
            else:
                mod_imports[path.name] = imports

    provided = {path.name.lower() for path in guests + mods} | {"sdl2.dll"}
    (OUT / "win32-imports-needed.txt").write_text(
        "# Static and delay-load imports across guest and RTBR PE32 images.\n"
        "# Excludes DLLs present in either set and the SDL2 thunk. #N is an ordinal.\n" +
        "".join(f"\n[{dll}]\n" + "".join(f"{symbol}\n" for symbol in sorted(symbols))
                for dll, symbols in sorted(all_imports.items()) if dll not in provided))
    sdl = defaultdict(list)
    for image, symbols in platforms.items():
        for symbol in symbols:
            sdl[symbol].append(image)
    gl = gl_entries()
    (OUT / "platform-imports.txt").write_text(
        "# SDL2.dll PE imports (cdecl)\n"
        + "".join(f"{symbol}\t{', '.join(images)}\n" for symbol, images in sorted(sdl.items()))
        + "\n# SDL_GL_GetProcAddress lookups (APIENTRY / stdcall)\n"
        + "# name\textension group\trequired by togl\treturn type\targuments\n"
        + "".join("\t".join(entry) + "\n" for entry in gl))

    present = {path.name.lower(): exports(path) for path in guests if path.suffix == ".dll"}
    unresolved = []
    for image, imports in guest_imports.items():
        for dll in imports.keys() & present.keys():
            unresolved.extend(f"{image}: {dll}!{symbol}" for symbol in sorted(imports[dll] - present[dll]))
    if "LauncherMain" not in present["launcher.dll"]:
        unresolved.append("hl2.exe: launcher.dll!LauncherMain")
    for message in unresolved:
        print(f"Missing guest export: {message}")
    required = defaultdict(set)
    rows = ["PE image\tProvider\tImport\tExport found"]
    for image, imports in mod_imports.items():
        for dll in CHECKED_DLLS:
            for symbol in sorted(imports.get(dll, ())):
                required[dll].add(symbol)
                rows.append(f"{image}\t{dll}\t{symbol}\t{symbol in present[dll]}")
    (OUT / "rtbr-export-check.tsv").write_text("\n".join(rows) + "\n")
    print(f"Inspected {len(guests)} guest images and {len(mods)} RTBR DLLs.")
    print(f"Recorded {len(sdl)} SDL and {len(gl)} dynamic GL entry points.")
    for dll in CHECKED_DLLS:
        matched = required[dll] & present[dll]
        print(f"{dll}: {len(matched)}/{len(required[dll])} unique RTBR imports resolved")
    print(f"{len(unresolved)} unresolved imports between guest images.")
    return bool(unresolved) or any(required[dll] - present[dll] for dll in CHECKED_DLLS)


if __name__ == "__main__":
    raise SystemExit(main())
