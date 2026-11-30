"""Guest changes to the retail Windows module graph."""
from copy import deepcopy
import posixpath
import re


def configure(manifest, root):
    modules = deepcopy(manifest)
    omit = {"BINK_VIDEO", "AVI_VIDEO", "WMV_VIDEO", "REPLAY_ENABLED",
            "USE_BREAKPAD_HANDLER", "ENABLE_RPT", "USE_ACTUAL_DX"}
    for module in modules.values():
        module["defines"] = [d for d in module["defines"] if d not in omit]
        module["libs"] = [lib for lib in module["libs"] if
                          lib.get("project") != "replay_common" and
                          not any(key in lib.get("prebuilt", "").lower()
                                  for key in ("binkw32", "telemetry"))]
        module["system_libs"] = [lib for lib in module.get("system_libs", [])
                                 if lib.lower() not in {"dinput8.lib", "vfw32.lib"}]

    def sources(module, add=(), remove=()):
        module["sources"] = [s for s in module["sources"] if s["path"] not in remove]
        module["sources"].extend({"path": path, "lang": "c++"} for path in add)

    def dependencies(module, *names):
        module["libs"].extend({"project": name} for name in names)

    def new(name, directory, files, defines=(), deps=(), template="scenefilecache"):
        module = deepcopy(modules[template])
        modules[name] = module
        module.update(output=name, project_dir=directory, sources=[], libs=[],
                      includes=["common", "public", "public/tier0", "public/tier1", directory])
        module["defines"] = [d for d in module["defines"] if not d.startswith("DLLNAME=")]
        module["defines"] += [f"DLLNAME={name}", *defines]
        sources(module, files)
        dependencies(module, *deps)
        return module

    tiers = ("tier0", "tier1", "vstdlib", "tier2")
    modules["tier0"]["sources"].append({
        "path": "devtools/bytematch/toolchain/win32/telemetry_stub.c", "lang": "c",
    })
    new("steam_api", "stub_steam", ["stub_steam/steam_api.cpp"], ["STEAM_API_EXPORTS"])
    new("togl", "togl", [f"togl/linuxwin/{file}.cpp" for file in (
        "dx9asmtogl2", "dxabstract", "glentrypoints", "glmgr", "glmgrbasics",
        "cglmtex", "cglmfbo", "cglmprogram", "cglmbuffer", "cglmquery", "asanstubs")],
        ["TOGL_DLL_EXPORT"], (*tiers, "mathlib"))
    sources(modules["togl"], ["x86bridge/guest-build/togl_refcount.cpp"])
    new("video_services", "video", ["video/videoservices.cpp", "public/tier0/memoverride.cpp"],
        deps=(*tiers, "tier3"))
    debug = deepcopy(modules["stdshader_dx9"])
    modules["stdshader_dbg"] = debug
    debug["output"] = "stdshader_dbg"
    debug["defines"] = [d for d in debug["defines"]
                        if d not in {"DLLNAME=stdshader_dx9", "STDSHADER_DX9_DLL_EXPORT"}]
    debug["defines"] += ["DLLNAME=stdshader_dbg", "STDSHADER_DBG_DLL_EXPORT"]
    debug["sources"] = [s for s in debug["sources"] if not s["path"].startswith("materialsystem/stdshaders/")]
    sources(debug, [f"materialsystem/stdshaders/{file}.cpp" for file in (
        "BaseVSShader", "debugdepth", "DebugDrawEnvmapMask", "debugluxel", "debugnormalmap",
        "debugtangentspace", "fillrate")])
    new("vaudio_minimp3", "engine/voice_codecs/minimp3",
        ["engine/voice_codecs/minimp3/mp3codecs.cpp", "public/tier0/memoverride.cpp"],
        deps=("tier0", "tier1", "vstdlib"))
    empty = new("shaderapiempty", "materialsystem/shaderapiempty",
                ["materialsystem/shaderapiempty/shaderapiempty.cpp", "public/tier0/memoverride.cpp"],
                ["SHADER_DLL_EXPORT", "PROTECTED_THINGS_ENABLE"], tiers)
    empty["includes"].append("materialsystem")
    # The material system loads these before DX9 for legacy material fallbacks.
    shader_dir = "materialsystem/stdshaders"
    for level in (6, 7, 8):
        name = f"stdshader_dx{level}"
        project = (root / shader_dir / f"{name}.vpc").read_text()
        files = re.findall(r'^\s*\$File\s+"([^"]+\.cpp)"\s*$', project, re.M | re.I)
        paths = []
        for filename in files:
            path = filename.replace("\\", "/")
            path = path.removeprefix("$SRCDIR/") if path.startswith("$SRCDIR/") else f"{shader_dir}/{path}"
            paths.append(posixpath.normpath(path))
        shader = new(name, shader_dir, [*paths, "public/tier0/memoverride.cpp",
                     "common/debug_dll_check.cpp"],
                     [f"{name.upper()}_DLL_EXPORT", "FAST_MATERIALVAR_ACCESS"],
                     (*tiers, "mathlib", "shaderlib"))
        shader["includes"] = modules["stdshader_dx9"]["includes"]
        shader["system_libs"] = modules["stdshader_dx9"]["system_libs"]

    # buildcubemaps loads this on demand to write upgraded map lumps.
    bsp = new("bsppack", "utils/bsppack", [
        "utils/bsppack/bsppack.cpp", "utils/common/bsplib.cpp", "utils/common/cmdlib.cpp",
        "utils/common/filesystem_tools.cpp", "utils/common/scriplib.cpp",
        "public/filesystem_init.cpp", "public/filesystem_helpers.cpp", "public/lumpfiles.cpp",
        "public/zip_utils.cpp",
    ], ["BSPPACK_EXPORTS", "ZIP_SUPPORT_LZMA_ENCODE"], (*tiers, "mathlib", "lzma"))
    bsp["includes"].append("utils/common")
    modules["launcher_main"]["output"] = "hl2"
    sources(modules["appframework"], ["appframework/sdlmgr.cpp"])
    sources(modules["engine"], ["engine/audio/snd_dev_sdl.cpp", "engine/audio/voice_record_sdl.cpp",
                               "x86bridge/guest-build/overlays/offline_services.cpp"], [
        "engine/audio/snd_dev_direct.cpp", "engine/audio/snd_dev_wave.cpp",
        "engine/audio/voice_record_dsound.cpp", "engine/audio/voice_mixer_controls.cpp",
        "engine/workshop.cpp",
    ])
    modules["engine"]["defines"].append("NO_STEAM")
    dependencies(modules["launcher"], "togl")
    dependencies(modules["shaderapidx9"], "togl")
    for name in ("engine", "launcher", "shaderapidx9", "togl", "inputsystem", "vgui2", "vguimatsurface", "GameUI"):
        modules[name]["libs"].append({"prebuilt": "lib/public/SDL2.lib"})
    return modules


TARGETS = (
    "launcher_main", "launcher", "engine", "filesystem_stdio", "inputsystem",
    "materialsystem", "shaderapidx9", "togl", "stdshader_dx9", "stdshader_dbg",
    "studiorender", "datacache", "vphysics", "vgui2", "vguimatsurface",
    "soundemittersystem", "scenefilecache", "GameUI", "ServerBrowser", "video_services",
    "tier0", "vstdlib", "steam_api", "vaudio_minimp3", "shaderapiempty",
    "stdshader_dx6", "stdshader_dx7", "stdshader_dx8", "bsppack",
)
