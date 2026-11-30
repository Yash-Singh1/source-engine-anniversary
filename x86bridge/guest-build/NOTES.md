# PE32 guest engine for HL2 single-player mods

Build from this directory with Python 3.10 or newer.

```sh
python3 build.py
python3 inventory.py
python3 check_abi.py
```

The build uses Clang's i686 Windows MSVC target with VS2013 Update 5 compatibility, LLD, the VS2013 static CRT and STL, and Windows SDK 7.1A. It reads the tracked retail Win32 module manifest and uses the engine's SDL and togl source selections. Clang reads the patches in `overlays/` through a virtual filesystem. The native source files and waf build tree are outside that filesystem.

| Environment variable | Local input |
| --- | --- |
| `LLVM_BIN`, `LLD_LINK` | Homebrew LLVM tools and LLD. |
| `BYTEMATCH_MSVC2013` | Installed VS2013 and SDK 7.1A under the bytematch cache. |
| `BYTEMATCH_WIN32_THIRDPARTY` | Matching Crypto++ and libpng headers and static libraries in the cache. |
| `SOURCE_WIN32_BUILD` | Earlier Windows build with the generated ETW header and optional tier0 assert dialog resource. Defaults to the sibling `win32-games2-build`. |
| `SOURCE_SDK_2013` | SDK 2013 source directory containing the VS2013-compatible `lib/public/libz.lib`. |
| `SOURCE_RETAIL_WIN32_BIN` | Local Anniversary depot 222 Windows `bin` for the FreeType, Fontconfig, HarfBuzz and libxml2 PE32 dependencies. |
| `RTBR_BIN` | Directory containing RTBR's DLLs for the import audit. |
| `SOURCE_REFERENCES` | Local Mapbase v7.0 SP source and the existing ABI probes. |

## Guest layout

`out/hl2.exe` loads `out/bin/launcher.dll`. The other Source binaries belong in the same `bin` directory. The guest loader must supply its `SDL2.dll` thunk and use the real file-backed `tier0.dll`, `vstdlib.dll` and offline `steam_api.dll`. The assets and mod DLLs come from the user's existing game and mod installs. VPK support stays enabled for RTBR's search paths.

- Startup and core modules are `launcher`, `engine`, `filesystem_stdio`, `tier0` and `vstdlib`. The launcher uses the SDL window manager. The engine uses SDL playback and capture, with `vaudio_minimp3` for MP3 decoding.
- Graphics modules are `materialsystem`, `shaderapidx9` using `togl`, `shaderapiempty` for the no-renderer option, `stdshader_dbg`, `stdshader_dx6`, `stdshader_dx7`, `stdshader_dx8`, `stdshader_dx9` and `studiorender`.
- The other Source modules are `datacache`, `vphysics`, `inputsystem`, `vgui2`, `vguimatsurface`, `soundemittersystem`, `scenefilecache`, `GameUI`, `ServerBrowser`, `video_services` and `bsppack`. The build copies the four local Windows font dependency DLLs to `out/bin`.
- This profile uses the HL2 client launcher. Replay, Workshop, video codec plugins and a dedicated-server executable are outside the RTBR single-player package. Video services expose the normal factory with no bundled video codecs. Steam initialization returns failure and Steam interfaces return null. Shell launch, Win32 IME and minidumps are disabled. Win32 APIs still cover the CRT, engine services, simple registry settings and legacy UI calls.

## Guest-only source changes found by running it

- Every module is compiled with `-Dnovtable=`. MSVC binds virtual calls made in a
  constructor of a `__declspec(novtable)` class directly; Clang emits the indirect
  call through the vtable pointer that `novtable` left unset. Crypto++'s
  `IteratedHashWithStaticTransform()` calls `this->Init()` and faulted in
  `filesystem_stdio.dll` and `GameUI.dll`.
- Those two DLLs link Crypto++'s DLL entry point, which checks a module MAC and
  runs known-answer tests at load. The build writes the real MAC over the library's
  placeholder after linking and gives each DLL its own preferred base, so both the
  in-memory and on-disk checks pass.
- `togl` runs without sampler objects, as the macOS build does: the host GL 2.1
  profile exports `glGenSamplers` and rejects it.
- `togl` also takes the macOS buffer upload path: dynamic buffers are mapped and
  flushed through `GL_APPLE_flush_buffer_range` without synchronisation. The
  Windows path's `glBufferSubData` waited for the GPU on the render thread; on
  the RTBR intro this raised the frame rate from about 40-120 to 170-230 fps.
- `vgui2` applies the 360-only `_lodef`/`_hidef` scheme keys only on the 360, as
  `vgui_controls` does. On PC they moved the mod's main menu title over its menu.
  The native engine's `vgui2/src/Scheme.cpp` still applies them.
- The guest has no GDI rasteriser. `vgui_surfacelib` always uses FreeType, and
  Windows system font names resolve to the Microsoft fonts macOS ships in
  `/System/Library/Fonts/Supplemental` unless fontconfig has a registered game
  font of that name.

Found by the all-map tests (`../runner/maptest`):

- Every module is compiled with `-fno-delete-null-pointer-checks`. MSVC keeps
  null checks that Clang may delete, and the engine relies on them. vphysics
  gives a virtual-mesh (displacement) ledge `ledgetree_node_offset = -(int)ledge`
  so that `ledge + offset` is a NULL node. Clang assumed the sum could not be
  null, dropped the test and read address 0x14 in
  `IVP_Mindist_Recursive::exact_mindist_went_invalid`: `construction01`,
  `construction02` and `consulplaza01` ended the game while loading.
- Streamed MP3s (every `*#` music track) are loaded into memory
  (`overlays/engine__audio__snd_wave_source.cpp.patch`). The guest decodes with
  minimp3 instead of Miles, and minimp3 seeks back while it opens a stream, which
  the engine's streaming buffer cannot do. Each play failed with "Failed to load
  sound".
- togl's `SetSamplerTex` unbinds the previous GL target when a sampler changes
  to another texture type or to none (`public/togl/linuxwin/glmgr.h`, guarded
  for the guest and native togl builds). Direct3D reads black when a shader
  samples a type the stage does not hold; GL kept the previous texture. Reflective
  materials on `quarrytown01`, which ships without built cubemaps, sampled stale
  cube maps and glowed magenta and white.

Each link writes `out/map/<name>.map`. `symbolize.py` names `module.dll+0xRVA`
locations from those maps.

## ABI and static checks

The guest profile removes the SDL mouse-delta insertion from the engine client table. It makes the material backend query and shader fog-combo query nonvirtual and moves the GL shader-cache preload into the shader device's initialization. Guest shaders use the legacy pixel fog combo query. The VGUI surface has the SDK's typed HTML-controller return. Allocator registration uses signed 32-bit sizes. The Mapbase flashlight record has `m_bAlwaysDraw` at offset 112, `m_bScissor` at offset 113, and a total size of 132 bytes. Existing tail extensions keep the Mapbase slot prefixes intact.

`inventory.py` inspects PE32 IATs, including delay imports. It checks imports between packaged images and RTBR's imports from the tier and Steam DLLs. Reports are in `out/imports/`, `out/win32-imports-needed.txt`, `out/platform-imports.txt` and `out/rtbr-export-check.tsv`. The Win32 list covers PE imports. Runtime DLL and symbol lookups require separate loader coverage. The GL list comes from the preprocessed guest togl table and records signatures, extension groups and required flags. `check_abi.py` writes compiler dumps and the comparison table under `out/abi/`.

The runner boots the images under FEX with the Win32 and SDL thunks and renders RTBR with togl on the host GL context (see `../runner/NOTES.md`). The static checks do not exercise those paths. RTBR's GamepadUI interface has not been exercised.
