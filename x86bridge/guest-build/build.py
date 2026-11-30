#!/usr/bin/env python3
"""Build the Anniversary engine's PE32 SDL/togl guest profile without Wine."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import hmac
import json
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess

from modules import TARGETS, configure

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = HERE / "out"
LLVM = Path(os.environ.get("LLVM_BIN", "/opt/homebrew/opt/llvm/bin"))
LLD = Path(os.environ.get("LLD_LINK", "/opt/homebrew/opt/lld/bin/lld-link"))
VS = Path(os.environ.get("BYTEMATCH_MSVC2013",
                         Path.home() / ".cache/source-bytematch/toolchain/win32/vs2013u5"))
LEGACY = Path(os.environ.get("SOURCE_WIN32_BUILD", ROOT.parent / "win32-games2-build"))
SDK2013 = Path(os.environ.get("SOURCE_SDK_2013", ROOT.parent / "source-sdk-2013/src"))
THIRDPARTY = Path(os.environ.get("BYTEMATCH_WIN32_THIRDPARTY", VS.parent / "thirdparty"))
RETAIL_BIN = Path(os.environ.get("SOURCE_RETAIL_WIN32_BIN",
    "/Volumes/Expansion/mac-ports/hl2-anniversary-depot/depots/222/19307283/bin"))
TOOLING = ROOT / "devtools/bytematch/toolchain/win32"
SDK = VS / "sdk71a/Lib"
VC = VS / "VC/lib"
TARGET = ["-target", "i686-pc-windows-msvc", "-fms-compatibility-version=18.00.40629"]
SYSTEM = ["-idirafter", VS / "VC/include", "-idirafter", VS / "sdk71a/Include"]
# MSVC keeps null checks that C++ lets a compiler delete, and the engine relies on them:
# vphysics stores -(int)ledge so that "ledge + offset" yields a NULL ledgetree node.
FLAGS = ["-O2", "-fno-stack-protector", "-fno-sized-deallocation", "-fno-threadsafe-statics",
         "-fno-delete-null-pointer-checks", "-ffunction-sections", "-fdata-sections", "-ffp-contract=off",
         "-msse2", "-Wno-everything", "-Xclang", "--dependent-lib=libcmt", "-MMD"]
# MSVC binds a virtual call made from a constructor of a __declspec(novtable) class directly,
# so the unset vtable pointer is never read. Clang keeps the indirect call (Crypto++'s
# IteratedHashWithStaticTransform() calls this->Init()), so define the keyword away and
# let every constructor store its vtable pointer. Object layouts do not change.
DEFINES = ["BYTEMATCH_RETAIL", "X86BRIDGE_GUEST", "NO_X360_XDK", "USE_SDL", "DX_TO_GL_ABSTRACTION",
           "GL_GLEXT_PROTOTYPES", "__PRFCHWINTRIN_H", "RAD_TELEMETRY_DISABLED", "novtable="]
# Modules that statically link Crypto++ get its DllMain, which verifies the module MAC.
# A preferred base keeps the in-memory half of that check valid (no relocation).
CRYPTO_BASES = {"filesystem_stdio": 0x2A000000, "GameUI": 0x2C000000}
CRYPTO_DUMMY_MAC = b"MAC_51f34b8db820ae8\0"
CRYPTO_MAC_KEY = bytes.fromhex("471e339665b16aed0bf86bfd016505cc")
MODULES = configure(json.loads((ROOT / "devtools/bytematch/manifests/retail-win32.json")
                               .read_text())["modules"], ROOT)


def write_changed(path, contents):
    if not path.exists() or path.read_bytes() != contents:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(contents)


def invoke(args, log):
    args = list(map(str, args))
    process = subprocess.run(args, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    log.write_bytes(shlex.join(args).encode() + b"\n" + process.stdout)
    return process.returncode == 0


def overlay():
    work = OUT / "overlay"
    mappings = {}
    for patch in sorted((HERE / "overlays").glob("*.patch")):
        relative = patch.read_text().splitlines()[0].split(" ", 1)[1]
        source = ROOT / relative
        result = subprocess.run(["patch", "-s", "-o", "-", source, patch], check=True,
                                stdout=subprocess.PIPE).stdout
        output = work / relative
        write_changed(output, result)
        mappings[source] = output
    vfs = work / "vfs.json"
    write_changed(vfs, json.dumps({"version": 0, "use-external-names": False, "roots": [
        {"type": "file", "name": str(source), "external-contents": str(output)}
        for source, output in mappings.items()
    ]}).encode())
    telemetry = work / "thirdparty/telemetry"
    telemetry.parent.mkdir(parents=True, exist_ok=True)
    if not telemetry.is_symlink():
        telemetry.symlink_to(TOOLING / "telemetry", target_is_directory=True)
    shim = work / "sdk-overrides/ksmedia.h"
    write_changed(shim, b"#include <KsMedia.h>\n")
    return vfs


def order(targets):
    result = []

    def visit(name):
        if name in result:
            return
        for lib in MODULES[name]["libs"]:
            if "project" in lib and lib["project"] in MODULES:
                visit(lib["project"])
            if Path(lib.get("prebuilt", lib.get("external", ""))).name.lower() == "steam_api.lib":
                visit("steam_api")
        result.append(name)

    for name in targets:
        visit(name)
    return result


def compile_source(name, source, vfs, optimize):
    module = MODULES[name]
    path = ROOT / source["path"]
    stage = OUT / "obj" / name
    stage.mkdir(parents=True, exist_ok=True)
    obj = stage / (path.stem + "-" + hashlib.sha1(source["path"].encode()).hexdigest()[:8] + ".obj")
    log = obj.with_suffix(".log")
    dep = obj.with_suffix(".d")
    cxx = source["lang"] == "c++"
    includes = [OUT / "overlay/sdk-overrides", ROOT / module["project_dir"],
                *(ROOT / p for p in module["includes"]), ROOT / "thirdparty/SDL",
                ROOT / "thirdparty/zlib", THIRDPARTY / "include",
                ROOT / "dx9sdk/include", LEGACY / module["project_dir"]]
    opts = ["-std=c++14", "-fexceptions", "-fcxx-exceptions"] if cxx else ["-std=c11"]
    if not optimize:
        opts.append("-O0")
    defines = dict.fromkeys((*module["defines"], *source.get("defines", []), *DEFINES))
    if name == "tier0":
        # RTBR imports the Telemetry state object even though the loader is disabled.
        del defines["RAD_TELEMETRY_DISABLED"]
        includes.extend([OUT / "overlay", TOOLING / "telemetry/include"])
    flags = [f"-D{define}" for define in defines]
    command = [LLVM / ("clang++" if cxx else "clang"), *TARGET, *SYSTEM, *FLAGS, *opts,
               *flags, *(f"-I{p}" for p in includes), "-ivfsoverlay", vfs, "-c", path, "-o", obj]
    stamp = shlex.join(map(str, command))
    if obj.exists() and dep.exists() and log.exists() and log.open().readline().rstrip() == stamp:
        contents = dep.read_text().replace("\\\n", "").split(": ", 1)[-1]
        dependencies = [ROOT / p for p in shlex.split(contents, posix=True)]
        dependencies.extend([vfs, path])
        work = OUT / "overlay"
        dependencies += [work / p.relative_to(ROOT) for p in dependencies if p.is_relative_to(ROOT)
                         and (work / p.relative_to(ROOT)).is_file()]
        if all(p.exists() and p.stat().st_mtime_ns <= obj.stat().st_mtime_ns for p in dependencies):
            return name, obj, True
    obj.unlink(missing_ok=True)
    return name, obj, invoke(command, log)


def case_path(directory, filename):
    expected = directory / filename
    if expected.exists():
        return expected
    return next((p for p in directory.iterdir() if p.name.lower() == filename.lower()), expected)


def seal_crypto_mac(binary):
    """Store the real module MAC over Crypto++'s dummy, as its FIPS build step does.

    Mirrors the on-disk hash in fipstest.cpp IntegrityCheckModule: HMAC-SHA1 of the file
    without the PE checksum, the certificate directory and table, and the stored MAC.
    """
    data = bytearray(binary.read_bytes())
    where = data.find(CRYPTO_DUMMY_MAC)
    if where < 0 or data.find(CRYPTO_DUMMY_MAC, where + 1) >= 0:
        return False
    optional = struct.unpack_from("<I", data, 0x3C)[0] + 24
    certificate = optional + 96 + 4 * 8
    table, size = struct.unpack_from("<II", data, certificate)
    skip = [(optional + 64, 4), (certificate, 8), (table, size), (where, len(CRYPTO_DUMMY_MAC))]
    digest = hmac.new(CRYPTO_MAC_KEY, digestmod=hashlib.sha1)
    position = 0
    for start, length in sorted(r for r in skip if r[1]):
        digest.update(data[position:start])
        position = start + length
    digest.update(data[position:])
    data[where:where + len(CRYPTO_DUMMY_MAC)] = digest.digest()
    binary.write_bytes(data)
    return True


def dependency(lib):
    if "project" in lib and lib["project"] in MODULES:
        name = MODULES[lib["project"]]["output"]
        return OUT / "lib" / f"{name}.lib"
    name = Path(lib.get("prebuilt", lib.get("external", lib.get("path", "")))).name
    if name.lower() == "steam_api.lib":
        return OUT / "lib/steam_api.lib"
    if name.lower() == "vgui_surfacelib.lib":
        return OUT / "lib" / name
    if name in {"libfreetype-6.lib", "libfontconfig-1.lib"}:
        return OUT / "lib" / name
    if name == "libz.lib":
        return SDK2013 / "lib/public/libz.lib"
    if name in {"cryptlib.lib", "libpng.lib"}:
        return THIRDPARTY / "lib" / name
    local = ROOT / "lib/win32/x86" / name
    if local.exists():
        return local
    generated = LEGACY / "retail-win32-libs" / name
    if generated.exists():
        return generated
    return ROOT / lib.get("prebuilt", name)


def link_module(name, objects):
    module = MODULES[name]
    stage = OUT / "obj" / name
    log = stage / "link.log"
    output = module["output"]
    implib = OUT / "lib" / f"{output}.lib"
    if module["type"] == "lib":
        implib.unlink(missing_ok=True)
        return invoke([LLVM / "llvm-lib", f"/out:{implib}", *objects], log)
    dll = module["type"] == "dll"
    binary = OUT / "bin" / f"{output}.dll" if dll else OUT / f"{output}.exe"
    binary.unlink(missing_ok=True)
    systems = [ROOT / "lib/win32/x86/nvtc.lib" if lib == "nvtc.lib" else case_path(SDK, lib) for lib in
               dict.fromkeys(lib.lower() for lib in ["kernel32.lib", *module["system_libs"]])]
    libs = list(dict.fromkeys(dependency(lib) for lib in module["libs"]))
    if "vgui_surfacelib.lib" in (p.name for p in systems):
        systems = [p for p in systems if p.name != "vgui_surfacelib.lib"]
    crt_object = "dllcrt0.obj" if dll else "wincrt0.obj"
    if dll or module["type"] == "exe":
        startup = OUT / "obj" / crt_object
        if not startup.exists():
            ar = LLVM / "llvm-ar"
            crt = VC / "libcmt.lib"
            members = subprocess.check_output([ar, "t", crt], text=True).splitlines()
            member = next(m for m in members if m.endswith("\\" + crt_object))
            write_changed(startup, subprocess.check_output([ar, "p", crt, member]))
        objects = [startup, *objects]
    if name == "tier0":
        res = LEGACY / "tier0/assert_dialog.rc.o"
        if res.exists():
            objects.append(res)
    mode = ["/dll", f"/implib:{implib}"] if dll else []
    crypto = dll and any(p.name == "cryptlib.lib" for p in libs)
    if crypto:
        mode.append(f"/base:{CRYPTO_BASES[name]:#x}")
    mode.append(f"/map:{OUT / 'map' / (output + '.map')}")
    if not invoke([LLD, *mode, "/machine:x86", "/incremental:no", "/manifest:no", "/safeseh:no",
                   "/opt:ref", "/errorlimit:0", "/nodefaultlib:libc.lib", "/largeaddressaware", "/subsystem:windows", f"/out:{binary}",
                   f"/libpath:{VC}", f"/libpath:{SDK}", *objects, *libs, *systems,
                   "libcmt.lib", "libcpmt.lib", "oldnames.lib"], log):
        return False
    if crypto and not seal_crypto_mac(binary):
        print(f"  cannot find the Crypto++ module MAC placeholder in {binary.name}", flush=True)
        return False
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("modules", nargs="*", metavar="MODULE")
    parser.add_argument("-j", "--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--compile-only", action="store_true")
    parser.add_argument("--debug-compile", action="store_true", help="Disable optimization for compile diagnostics.")
    args = parser.parse_args()
    if not (VC / "libcmt.lib").is_file():
        parser.error(f"Missing installed VS2013 static CRT in {VC}")
    unknown = set(args.modules) - set(MODULES)
    if unknown:
        parser.error(f"Unknown modules: {', '.join(sorted(unknown))}")
    names = order(args.modules or TARGETS)
    vfs = overlay()
    for folder in ("obj", "bin", "lib", "map"):
        (OUT / folder).mkdir(exist_ok=True)
    results = {name: [] for name in names}
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [pool.submit(compile_source, name, source, vfs, not args.debug_compile)
                   for name in names for source in MODULES[name]["sources"]
                   if source["lang"] in {"c", "c++"} and not source.get("missing")]
        for future in futures:
            name, obj, okay = future.result()
            results[name].append((obj, okay))
    if not args.compile_only and {"vgui2", "vguimatsurface"}.intersection(names):
        for name in ("libfreetype-6", "libfontconfig-1"):
            dll = RETAIL_BIN / f"{name}.dll"
            exports = subprocess.check_output([LLVM / "llvm-readobj", "--coff-exports", dll], text=True)
            symbols = [line.split(": ", 1)[1] for line in exports.splitlines() if line.startswith("  Name: ")]
            definition = OUT / "lib" / f"{name}.def"
            write_changed(definition, (f"LIBRARY {dll.name}\nEXPORTS\n" + "".join(
                f"  {symbol}\n" for symbol in symbols if symbol)).encode())
            subprocess.run([LLVM / "llvm-dlltool", "-m", "i386", "-d", definition,
                            "-l", definition.with_suffix(".lib")], check=True)
    failed = set()
    for name, entries in results.items():
        if not args.compile_only:
            module = MODULES[name]
            output = module["output"]
            (OUT / "lib" / f"{output}.lib").unlink(missing_ok=True)
            if module["type"] == "dll":
                (OUT / "bin" / f"{output}.dll").unlink(missing_ok=True)
            elif module["type"] == "exe":
                (OUT / f"{output}.exe").unlink(missing_ok=True)
        good = [obj for obj, okay in entries if okay]
        print(f"{name}: compiled {len(good)}/{len(entries)}", flush=True)
        if len(good) != len(entries):
            failed.add(name)
            continue
        if args.compile_only:
            continue
        libs = [dependency(lib) for lib in MODULES[name]["libs"]]
        missing = [p.name for p in libs if not p.is_file()]
        if missing:
            print(f"  missing libraries: {', '.join(missing)}", flush=True)
            failed.add(name)
        elif not link_module(name, good):
            print("  link failed", flush=True)
            failed.add(name)
        else:
            print("  linked", flush=True)
    if not args.compile_only and {"vgui2", "vguimatsurface"}.intersection(names) - failed:
        # The two font libraries have a cycle with HarfBuzz plus an XML parser dependency.
        for name in ("libfontconfig-1", "libfreetype-6", "libharfbuzz-0", "libxml2-2"):
            dll = f"{name}.dll"
            shutil.copy2(RETAIL_BIN / dll, OUT / "bin" / dll)
    return bool(failed)


if __name__ == "__main__":
    raise SystemExit(main())
