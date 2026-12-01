# Mapbase v7.0 game shaders, native

`libgame_shader_dx9_mapbase.dylib`: Mapbase's `game_shader_dx9` (the `SDK_` shaders) built
for this engine. The material system loads it in place of a Windows-only Mapbase mod's
32-bit `game_shader_dx9.dll`, which x86bridge does not run
(`materialsystem/shadersystem.cpp`, `NativeShaderDLLForForeignMod`). The mod's own compiled
shaders (`shaders/fxc/sdk_*.vcs`, shipped in Mapbase's `shared_content_v7_0.vpk`) are the
ones the combo headers here were generated for; togl translates their D3D9 bytecode as it
does for the stock shaders.

## Source

- github.com/mapbase-source/source-sdk-2013, tag `mapbase-v7.0`
  (commit `4aeaaa46c7b304b260e044e1cfe6b3efe1ca93e8`), `sp/src/materialsystem/stdshaders`.
- The files are those of `game_shader_dx9_base.vpc` and `game_shader_dx9_mapbase.vpc`
  (both kept here for reference), every header of that directory, and the generated
  combo headers `fxctmp9/*.inc` and `vshtmp9/*.inc`. The `.fxc` sources are not copied;
  nothing here compiles shaders.
- Defines as Mapbase builds it: `MAPBASE`, `MAPBASE_VERSION="7.0"`,
  `PARALLAX_CORRECTED_CUBEMAPS`, `STDSHADER_DX9_DLL_EXPORT`, `FAST_MATERIALVAR_ACCESS`.
- Every `.inc` here matches the static and dynamic combo counts in the header of the
  `.vcs` file RTBR 3.1 ships for it (checked 2026-12-01; see
  `x86bridge/docs/rtbr-shaders.md`). A Mapbase version with other combos needs its own
  headers, which is why the engine checks the version (below).

## License

Valve's Source 1 SDK License (the repository's `LICENSE`): use, copy, modify and
distribute in source and object form, only for free, keeping the license and
`thirdpartylegalnotices.txt` with any distribution. Mapbase's own code is distributed on
the same terms; its content-usage rules (wiki, "Using Mapbase Content") cover assets,
which are not in this directory.

## Changes for this engine

| Change | Why |
| --- | --- |
| `commandbuilder.h` is the engine's (`../stdshaders/commandbuilder.h`) | 64-bit: texture handles are pointer-sized in the command buffer; Mapbase's 32-bit `int` handles crashed `ExecuteCommandBuffer`. |
| `mapbase_port.h`, force-included | Mapbase's additions to `renderparm.h` (`VECTOR_RENDERPARM_WIND_DIRECTION`, `INT_FLASHLIGHT_DEPTHTEXTURE_FALLBACK_FIRST/LAST`, `FLOAT_RENDERPARM_MINIMUMLIGHTING`), with the same values: Mapbase appends them after the entries both headers share. |
| `MapbaseFallbackFlashlightDepthTexture` (`mapbase_port.cpp`), used by `BaseVSShader.cpp` and `lightmappedgeneric_dx9_helper.cpp` | Mapbase's client stores extra projected-texture shadow depth textures as `ITexture *` cast to `int`. In 64 bits that cannot hold a pointer, and a 32-bit client under x86bridge stores its guest address. The helper resolves it through an optional `x86bridge_guest_object_to_host(guest, "ITexture")` export, else gives no texture (the light draws unshadowed). |
| `lightmappedgeneric_dx9_helper.cpp`: `FLASHLIGHTSHADOWS` also needs a depth texture | Every other Mapbase shader already tests `pFlashlightDepthTexture != NULL`; this one sampled an unbound depth map when the fallback texture was missing. |
| `-Wno-c++11-narrowing` | MSVC-era initialiser lists. |

## Build

Part of the `game` project list (`wscript`); a tree configured before it existed skips
it until `waf configure` runs again. Installed into `bin/` next to `libstdshader_dx9`.
