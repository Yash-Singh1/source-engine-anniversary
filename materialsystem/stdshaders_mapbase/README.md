# Native Mapbase game shaders

The material system reads the `mapbase_version_shaders` ConVar default from the mod's
32-bit `game_shader_dx9.dll` and loads the corresponding native library from the
engine's `bin/` directory.

| Mapbase version | Native library | Mod |
| --- | --- | --- |
| 7.0 | `libgame_shader_dx9_mapbase.dylib` | Raising the Bar Redux 3.1 |
| 7.3 | `libgame_shader_dx9_mapbase_73.dylib` | Entropy : Zero 2 1.10.10 |

The mod supplies the compiled `.vcs` files. togl translates their D3D9 bytecode.

## Source

- Both versions come from `sp/src/materialsystem/stdshaders`. The tags are
  `mapbase-v7.0` (`4aeaaa46c7b304b260e044e1cfe6b3efe1ca93e8`) and
  `mapbase-v7.3` (`ab6dbb860db0e0d254baef375ff87b99d0080e5d`).
  [Mapbase Source SDK](https://github.com/mapbase-source/source-sdk-2013).
- The files are those of `game_shader_dx9_base.vpc` and `game_shader_dx9_mapbase.vpc`
  (both kept here for reference), every header of that directory, and the generated
  combo headers `fxctmp9/*.inc` and `vshtmp9/*.inc`. The `.fxc` sources are not copied;
  nothing here compiles shaders.
- The upstream versions have identical shader manifests and generated combo headers.
  7.3 fixes the decal flashlight assertion and passes the editor blend flag in the
  fourth component of the parallax cubemap origin. The builds share the assertion fix.
  The 7.0 build keeps that component zero and omits the out-of-bounds write.
- All 152 compiled files corresponding to these headers in EZ2's mounted mod archives
  match the headers' static and dynamic combo counts. See
  [RTBR shader inventory](../../x86bridge/docs/rtbr-shaders.md) for the 7.0 check.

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
| `vertexlitgeneric_dx9_helper.cpp` disables envmap-mask self-illumination in PC flashlight passes | The compiled shader skips flashlight combos that use an envmap mask. |
| `-Wno-c++11-narrowing` | MSVC-era initialiser lists. |

## Build

Part of the `game` project list (`wscript`); a tree configured before it existed skips
it until `waf configure` runs again. Installed into `bin/` next to `libstdshader_dx9`.
