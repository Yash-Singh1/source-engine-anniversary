"""Build the retail Win32 tier libraries with Clang/LLD and an existing VS2013 cache."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
import re
from pathlib import Path
import shlex
import subprocess
import sys

here = Path(__file__).resolve().parent
root = here.parents[1]
manifest = json.loads((root / "devtools/bytematch/manifests/retail-win32.json").read_text())["modules"]
llvm = Path(os.environ.get("LLVM_BIN", "/opt/homebrew/opt/llvm/bin"))
lld = Path(os.environ.get("LLD_LINK", "/opt/homebrew/opt/lld/bin/lld-link"))
legacy = Path(os.environ.get("SOURCE_WIN32_BUILD", root.parent / "win32-games2-build"))
vs = Path(os.environ.get("BYTEMATCH_MSVC2013",
                        Path.home() / ".cache/source-bytematch/toolchain/win32/vs2013u5"))
tooling = root / "devtools/bytematch/toolchain/win32"
out = here / "out/dll"
overlay = out / "overlay"
telemetry = overlay / "thirdparty/telemetry"
telemetry.parent.mkdir(parents=True, exist_ok=True)
if not telemetry.is_symlink():
    telemetry.symlink_to(tooling / "telemetry")
(overlay / "public/tier0").mkdir(parents=True, exist_ok=True)
target = ["-target", "i686-pc-windows-msvc", "-fms-compatibility-version=18.00.40629"]
system = ["-isystem", str(vs / "VC/include"), "-isystem", str(vs / "sdk71a/Include")]
if not (vs / "VC/lib/libcmt.lib").is_file():
    sys.exit(f"Missing installed static CRT under {vs}")

def invoke(args, log):
    command = [str(a) for a in args]
    process = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, cwd=root)
    log.write_text(shlex.join(command) + "\n" + process.stdout)
    return process.returncode == 0

def patched_source(path):
    relative = path.relative_to(root).as_posix()
    if relative not in {"tier0/threadtools.cpp", "tier1/bitbuf.cpp", "vstdlib/cvar.cpp"}:
        return path
    source = path.read_text()
    if relative == "tier0/threadtools.cpp":
        # Clang's MS asm parser needs the lowercase mnemonic and explicit memory size.
        source = source.replace("CMPXCHG8B [esi]", "cmpxchg8b qword ptr [esi]")
    elif relative == "tier1/bitbuf.cpp":
        source = re.sub(r"(bf_read::ReadUBitLongNoInline\( int numbits \))", r"\1 RESTRICT", source)
    else:
        source = re.sub(r"(CCVarIteratorInternal::\w+\( void \) )RESTRICT", r"\1", source)
    dest = overlay / relative
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_text(source)
    return dest

def prepare_headers():
    source = root / "public/tier1/bitbuf.h"
    dest = overlay / "public/tier1/bitbuf.h"
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_text(source.read_text().replace(
        "bool bCheckRange=true );", "bool bCheckRange=true ) RESTRICT;"))

def compile_module(name):
    module = manifest[name]
    stage = out / name
    stage.mkdir(parents=True, exist_ok=True)
    includes = [overlay / "public", overlay / "public/tier1", *(root / p for p in module["includes"])]
    includes.extend([overlay / "public/tier0", legacy / name])
    flags = [*target, *system, *(f"-I{p}" for p in includes),
             *(f"-D{d}" for d in module["defines"]), "-DBYTEMATCH_RETAIL", "-DNO_X360_XDK",
             "-O2", "-fno-stack-protector", "-fno-sized-deallocation", "-fno-threadsafe-statics", "-ffunction-sections",
             "-fdata-sections", "-ffp-contract=off", "-msse2", "-Wno-everything",
             "-Xclang", "--dependent-lib=libcmt"]
    def compile_source(source):
        path = root / source["path"]
        obj = stage / (path.stem + ".obj")
        log = obj.with_suffix(".log")
        if obj.exists():
            obj.unlink()
        cxx = source["lang"] == "c++"
        opts = ["-std=c++14", "-fexceptions", "-fcxx-exceptions"] if cxx else ["-std=c11"]
        okay = invoke([llvm / ("clang++" if cxx else "clang"), *flags, *opts, "-I" + str(path.parent), "-c", patched_source(path), "-o", obj], log)
        return obj, okay
    sources = [s for s in module["sources"] if not s.get("missing") and s["lang"] in ("c", "c++")]
    with ThreadPoolExecutor(max_workers=4) as pool:
        results = list(pool.map(compile_source, sources))
    objects = [obj for obj, okay in results if okay]
    print(f"{name}: compiled {len(objects)}/{len(sources)} C/C++ units", flush=True)
    for obj, okay in results:
        if not okay:
            log = obj.with_suffix(".log")
            errors = [line for line in log.read_text().splitlines() if "error:" in line]
            print(f"  {obj.stem}: " + " | ".join(errors[:3]), flush=True)
    return objects, len(objects) == len(sources)

def case_path(directory, name):
    for path in directory.iterdir():
        if path.name.lower() == name.lower():
            return path
    raise FileNotFoundError(directory / name)

def link_module(name, objects):
    module = manifest[name]
    stage = out / name
    if module["type"] == "lib":
        return invoke([llvm / "llvm-lib", f"/out:{stage / (name + '.lib')}", *objects],
                      stage / "link.log")
    if name == "tier0":
        obj = stage / "telemetry_stub.obj"
        if not invoke([llvm / "clang", *target, *system, f"-I{tooling / 'telemetry/include'}",
                       "-c", tooling / "telemetry_stub.c", "-o", obj], obj.with_suffix(".log")):
            return False
        objects = [*objects, obj]
        res = legacy / "tier0/assert_dialog.rc.o"
        if res.is_file():
            objects.append(res)
    # Select the DLL CRT startup before LLD resolves the common environment globals.
    # Both the EXE and DLL startup archive members define __aenvptr and __wenvptr.
    crt = vs / "VC/lib/libcmt.lib"
    ar = llvm / "llvm-ar"
    members = subprocess.check_output([ar, "t", crt], text=True).splitlines()
    member = next(m for m in members if m.endswith("\\dllcrt0.obj"))
    startup = stage / "dllcrt0.obj"
    with startup.open("wb") as output:
        subprocess.run([ar, "p", crt, member], stdout=output, check=True)
    objects = [startup, *objects]
    sdk = vs / "sdk71a/Lib"
    systems = [case_path(sdk, lib) for lib in ["kernel32.lib", *module["system_libs"]]]
    dependencies = [out / d["project"] / (d["project"] + ".lib")
                    for d in module["libs"] if "project" in d]
    return invoke(
        [lld, "/dll", "/machine:x86", "/incremental:no", "/manifest:no", "/safeseh:no",
         "/opt:ref", "/largeaddressaware", "/subsystem:windows", f"/out:{stage / (name + '.dll')}",
         f"/implib:{stage / (name + '.lib')}", f"/libpath:{vs / 'VC/lib'}", f"/libpath:{sdk}",
         *objects, *dependencies, *systems, "libcmt.lib", "libcpmt.lib", "oldnames.lib"],
        stage / "link.log")

def main():
    prepare_headers()
    for name in sys.argv[1:] or ["tier0", "tier1", "vstdlib"]:
        objects, complete = compile_module(name)
        if not complete:
            return 1
        if not link_module(name, objects):
            print((out / name / "link.log").read_text())
            return 1
    return 0

if __name__ == "__main__":
    sys.exit(main())
