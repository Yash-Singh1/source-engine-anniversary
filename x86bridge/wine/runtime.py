#!/usr/bin/env python3
"""Lay out the Wine runtime that ships next to the bridge libraries.

    runtime.py --build <Wine build> --source <Wine source> --tag <tag> --roots <runtime.list>
               --freetype <libfreetype.6.dylib> --freetype-source <dir> --fex-source <dir>
               --patches <dir> --lsteamclient-pe <dll> --lsteamclient-unix <so> --lsteamclient <dir>
               --proton-commit <commit> --out <dir>

<out> gets Wine's installed layout (bin/wineserver, lib/wine/{aarch64-unix,i386-windows},
share/wine/{nls,fonts}) cut down to the import closure of the i386 DLLs in --roots and the
Unix libraries those DLLs use, FreeType beside win32u.so (Wine loads it by its leaf name,
which dyld finds through win32u.so's @loader_path rpath), lsteamclient (NotProton's port of
Proton's), and the licence and source notices.
Files come from the build tree, stripped of debug information; a file is copied again only
when the build changed it. The rest of <out> (libx86bwine.dylib, x86bhost.exe, prefix/)
belongs to the build and is left alone.
"""
import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

OBJDUMP = shutil.which("i686-w64-mingw32-objdump")
STRIP_PE = shutil.which("i686-w64-mingw32-strip")
# The unix side loads these itself in an embedded process.
UNIX_ALWAYS = ("ntdll", "win32u")
# ntdll.so maps the host-architecture apiset schema; nothing else of aarch64-windows is used.
NATIVE_PE = ("apisetschema.dll",)
OWNED = ("bin", "lib", "share", "notices")


def run(*command, **kwargs):
    subprocess.run(command, check=True, **kwargs)


def imports(dll):
    """Lower-case names of the DLLs dll imports, delay imports included."""
    text = subprocess.run([OBJDUMP, "-p", str(dll)], capture_output=True, text=True, check=True).stdout
    return {m.group(1).lower() for m in re.finditer(r"DLL Name: (\S+)", text)}


def apisets(source):
    table = {}
    for line in (source / "dlls/apisetschema/apisetschema.spec").read_text().splitlines():
        m = re.match(r"apiset (\S+) = (\S+)", line)
        if m:
            table[m.group(1).lower()] = m.group(2).lower()
    return table


def resolve(name, available, schema):
    if name in available:
        return name
    stem = name[:-4] if name.endswith(".dll") else name
    if stem.startswith(("api-ms-", "ext-ms-")):
        if stem in schema:
            return schema[stem]
        base = stem.rsplit("-", 1)[0]  # version-insensitive, as the loader matches
        for key, value in schema.items():
            if key.rsplit("-", 1)[0] == base:
                return value
    return None


def closure(roots, available, schema):
    keep, todo, missing = set(), list(roots), set()
    while todo:
        name = resolve(todo.pop().lower(), available, schema)
        if not name or name in keep:
            continue
        if name not in available:
            missing.add(name)
            continue
        keep.add(name)
        todo.extend(imports(available[name]))
    return keep, missing


def stale(source, target):
    return not target.exists() or source.stat().st_mtime > target.stat().st_mtime


def place_pe(source, target):
    if stale(source, target):
        shutil.copyfile(source, target)
        run(STRIP_PE, "--strip-debug", str(target))


def place_macho(source, target):
    if stale(source, target):
        shutil.copyfile(source, target)
        target.chmod(0o755)
        run("strip", "-S", "-x", str(target), stderr=subprocess.DEVNULL)
        run("codesign", "-f", "-s", "-", str(target), stderr=subprocess.DEVNULL)


def place(source, target):
    if stale(source, target):
        shutil.copyfile(source, target)


def sync(directory, wanted):
    """Remove what directory holds beyond the names in wanted."""
    directory.mkdir(parents=True, exist_ok=True)
    for entry in directory.iterdir():
        if entry.name not in wanted:
            shutil.rmtree(entry) if entry.is_dir() else entry.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ("build", "source", "roots", "freetype", "freetype-source", "fex-source", "patches", "lsteamclient-pe",
                 "lsteamclient-unix", "lsteamclient", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--tag", required=True)
    parser.add_argument("--proton-commit", required=True)
    args = parser.parse_args()
    if not OBJDUMP or not STRIP_PE:
        sys.exit("needs i686-w64-mingw32-objdump and -strip")
    build, out = args.build, args.out

    # Built i386 PE files by name: dlls/<module>/i386-windows/<file>
    available = {p.name.lower(): p for p in build.glob("dlls/*/i386-windows/*")
                 if p.suffix.lower() in (".dll", ".drv", ".acm") and p.is_file()}
    lsteamclient = {"pe": args.lsteamclient_pe, "unix": args.lsteamclient_unix}
    roots = [line.split("#")[0].strip() for line in args.roots.read_text().splitlines()]
    roots = [root for root in roots if root]
    # Drivers with only a Unix side (winecoreaudio.drv): mmdevapi loads their .so by name.
    unix_only = [root for root in roots if root.lower() not in available
                 and (build / "dlls" / root / (root.rsplit(".", 1)[0] + ".so")).is_file()]
    keep, missing = closure([root for root in roots if root not in unix_only] + list(imports(lsteamclient["pe"])),
                            available, apisets(args.source))
    if missing:
        print("runtime.py: not built, skipped: " + ", ".join(sorted(missing)), file=sys.stderr)

    for name in out.iterdir() if out.exists() else ():
        if name.name in OWNED and not name.is_dir():
            name.unlink()
    pe_dir, unix_dir, native_dir = (out / "lib/wine" / arch for arch in
                                    ("i386-windows", "aarch64-unix", "aarch64-windows"))
    sync(out / "lib", {"wine"})
    sync(out / "lib/wine", {"i386-windows", "aarch64-unix", "aarch64-windows"})

    sync(pe_dir, keep | {"lsteamclient.dll"})
    for name in keep:
        place_pe(available[name], pe_dir / name)
    place_pe(lsteamclient["pe"], pe_dir / "lsteamclient.dll")

    unix = {}
    for name in [*UNIX_ALWAYS, *unix_only, *(available[n].parent.parent.name for n in keep)]:
        stem = name.rsplit(".", 1)[0] if name.endswith((".drv", ".acm")) else name
        library = build / "dlls" / name / (stem + ".so")
        if library.is_file():
            unix[stem + ".so"] = library
    unix["lsteamclient.so"] = lsteamclient["unix"]
    sync(unix_dir, {*unix, "libfreetype.6.dylib"})
    for name, library in unix.items():
        place_macho(library, unix_dir / name)
    place_macho(args.freetype, unix_dir / "libfreetype.6.dylib")

    sync(native_dir, set(NATIVE_PE))
    for name in NATIVE_PE:
        place(build / "dlls" / Path(name).stem / "aarch64-windows" / name, native_dir / name)

    sync(out / "bin", {"wineserver"})
    place_macho(build / "server/wineserver", out / "bin/wineserver")

    nls = {p.name: p for p in (args.source / "nls").glob("*.nls")}
    nls.update({p.name: p for p in (build / "nls").glob("*.nls")})
    fonts = {p.name: p for p in (args.source / "fonts").glob("*.ttf")}
    fonts.update({p.name: p for p in (build / "fonts").glob("*.ttf")})
    fonts.update({p.name: p for p in (build / "fonts").glob("*.fon")})
    sync(out / "share", {"wine"})
    sync(out / "share/wine", {"nls", "fonts"})
    for directory, files in (("nls", nls), ("fonts", fonts)):
        sync(out / "share/wine" / directory, set(files))
        for name, source in files.items():
            place(source, out / "share/wine" / directory / name)

    notices = out / "notices"
    shutil.rmtree(notices, ignore_errors=True)
    notices.mkdir()
    shutil.copy2(args.source / "COPYING.LIB", notices / "Wine-COPYING.LIB")
    shutil.copy2(args.source / "LICENSE", notices / "Wine-LICENSE")
    shutil.copy2(args.source / "AUTHORS", notices / "Wine-AUTHORS")
    shutil.copy2(args.freetype_source / "LICENSE.TXT", notices / "FreeType-LICENSE.TXT")
    shutil.copy2(args.freetype_source / "docs/FTL.TXT", notices / "FreeType-FTL.TXT")
    shutil.copy2(args.fex_source / "LICENSE", notices / "FEX-LICENSE")
    shutil.copytree(args.patches, notices / "wine-patches")
    shutil.copytree(args.lsteamclient, notices / "lsteamclient", ignore=shutil.ignore_patterns("__pycache__"))
    commit = subprocess.run(["git", "-C", str(args.source), "rev-parse", args.tag + "^{commit}"],
                            capture_output=True, text=True).stdout.strip()
    (notices / "SOURCE.txt").write_text(
        "This directory holds Wine (https://www.winehq.org), licensed under the GNU Lesser General\n"
        "Public License 2.1 or later (Wine-COPYING.LIB), and FreeType (FreeType-FTL.TXT).\n\n"
        f"Wine source: {args.tag} ({commit}) from https://gitlab.winehq.org/wine/wine.git\n"
        "with the patches in wine-patches/ applied, configured with --enable-archs=i386,aarch64.\n"
        "libx86bwine.dylib holds Wine's dlls/wow64 and dlls/wow64win built as Unix code, with\n"
        "x86bridge's WoW64 CPU backend (LGPL, after FEX's WOW64 frontend, FEX-LICENSE). Its source\n"
        "is the x86bridge/wine directory of the engine's repository. Every file here can be\n"
        "replaced by one built from modified sources.\n\n"
        "lib/wine/{i386-windows/lsteamclient.dll,aarch64-unix/lsteamclient.so} are Valve's lsteamclient from\n"
        f"Proton (https://github.com/ValveSoftware/Proton, {args.proton_commit}) with NotProton's macOS\n"
        "port over it (lsteamclient/notproton, see its README.txt and LICENSE), assembled by\n"
        "lsteamclient/assemble.py, which also applies lsteamclient/wow64-pointers.patch, and built\n"
        "in the Wine tree above (wine-patches/ registers dlls/lsteamclient).\n"
        "steamclient.dll forwards to lsteamclient.dll; its source is x86bridge/wine/steamclient.\n")


if __name__ == "__main__":
    main()
