"""Test representative Windows/SDL/togl translation units without linking an engine."""
from pathlib import Path
from runpy import run_path

build = run_path(str(Path(__file__).with_name("guest-build.py")))
root, out, llvm, invoke = (build[k] for k in ("root", "out", "llvm", "invoke"))
build["prepare_headers"]()

files = {
    "togl/linuxwin/dxabstract.cpp": ["TOGL_DLL_EXPORT"],
    "togl/linuxwin/glentrypoints.cpp": ["TOGL_DLL_EXPORT"],
    "appframework/sdlmgr.cpp": [],
    "engine/audio/snd_dev_sdl.cpp": ["ENGINE_DLL", "VERSION_SAFE_STEAM_API_INTERFACES"],
    "inputsystem/inputsystem.cpp": ["VERSION_SAFE_STEAM_API_INTERFACES"],
    "materialsystem/shaderapidx9/shaderapidx8.cpp": ["SHADERAPIDX9", "SHADER_DLL_EXPORT"],
}
headers = ["public", "public/tier0", "public/tier1", "common", "dx9sdk/include",
           "thirdparty/SDL", "engine", "engine/audio", "public/engine/audio", "materialsystem"]
work = out / "render-probe"
work.mkdir(exist_ok=True)
failed = False
gl_defines = ["DX_TO_GL_ABSTRACTION", "GL_GLEXT_PROTOTYPES", "USE_SDL"]
for flavor, extra in (("gl", gl_defines),
                      ("retail-gl", [*gl_defines, "BYTEMATCH_RETAIL"]),
                      ("d3d", ["USE_ACTUAL_DX"])):
    for file, defines in files.items():
        if flavor == "d3d" and not file.startswith("materialsystem/"):
            continue
        destination = work / f"{flavor}-{Path(file).stem}"
        flags = ["-std=c++14", "-DWIN32", "-D_WINDOWS", "-DNDEBUG", "-DNO_X360_XDK",
                 "-DMSVC", "-DCOMPILER_MSVC32", "-DCOMPILER_MSVC", "-D_USING_V110_SDK71_",
                 "-D_DLL_EXT=.dll", "-DRAD_TELEMETRY_DISABLED", "-Wno-everything", "-msse2",
                 *(f"-D{d}" for d in (*extra, *defines)),
                 f"-I{out / 'overlay/public'}", f"-I{out / 'overlay/public/tier1'}",
                 *(f"-I{root / h}" for h in headers)]
        if flavor.endswith("gl"):
            # This historical SDL header defines a function that is now a Clang builtin.
            flags.append("-D__PRFCHWINTRIN_H")
        if file == "engine/audio/snd_dev_sdl.cpp":
            # inetmessage.h reaches the original header with a relative include.
            flags.extend(["-include", str(out / "overlay/public/tier1/bitbuf.h")])
        source = root / file
        if flavor == "retail-gl" and source.name == "dxabstract.cpp":
            # The retail D3DMATRIX is a POD and does not declare these two operators.
            original = "#if defined( WIN32 )\n\nbool D3DMATRIX::operator"
            patched = "#if defined( WIN32 ) && !defined( BYTEMATCH_RETAIL )\n\nbool D3DMATRIX::operator"
            contents = source.read_text()
            if contents.count(original) != 1:
                raise ValueError("The D3DMATRIX operator guard changed")
            flags.append(f"-I{source.parent}")
            source = work / "dxabstract-retail.cpp"
            source.write_text(contents.replace(original, patched))
        log = destination.with_suffix(".log")
        success = invoke([llvm / "clang++", *build["target"], *build["system"], *flags,
                          "-c", source, "-o", destination.with_suffix(".obj")], log)
        print(flavor, file, "compiled" if success else "blocked", flush=True)
        if not success:
            failed = True
            print("\n".join(line for line in log.read_text().splitlines() if "error:" in line)[:2200])

raise SystemExit(int(failed))
