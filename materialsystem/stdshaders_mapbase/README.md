# Native Mapbase game shaders

Native builds of Mapbase's `game_shader_dx9`, loaded in place of a Windows-only mod's
32-bit library (`materialsystem/shadersystem.cpp` picks one by the DLL's
`mapbase_version_shaders` default). The mod supplies the compiled `.vcs` files.

| Mapbase version | Native library | Mod |
| --- | --- | --- |
| 7.0 | `libgame_shader_dx9_mapbase.dylib` | Raising the Bar Redux 3.1 |
| 7.3 | `libgame_shader_dx9_mapbase_73.dylib` | Entropy : Zero 2 1.10.10 |
| 6.x | `libgame_shader_dx9_mapbase_6.dylib` | Mapbase 6.3 (`mapbase_episodic`) |

## Source

`sp/src/materialsystem/stdshaders` of the
[Mapbase Source SDK](https://github.com/mapbase-source/source-sdk-2013) at `mapbase-v7.0`
(`4aeaaa46c7b304b260e044e1cfe6b3efe1ca93e8`) and `mapbase-v7.3`
(`ab6dbb860db0e0d254baef375ff87b99d0080e5d`): the files of `game_shader_dx9_base.vpc` and
`game_shader_dx9_mapbase.vpc`, every header, and the generated `fxctmp9/*.inc` and
`vshtmp9/*.inc`. Mapbase 6.x libraries have no `mapbase_version_shaders` ConVar; one is
known by its `$ENVMAPPARALLAX` parameter together with the mod's compiled
`sdk_vertexlit_and_unlit_generic_ps20b.vcs` having the 6.x combo count. Their build takes VertexLitGeneric's pixel
shader headers from before `b0689150e5` ($envmapfresnel), in `fxctmp9_mapbase6`, and leaves
out SDK_Core, which 6.x did not have. The 7.3 build passes the editor blend flag in the fourth component of the
parallax cubemap origin; the 7.0 build keeps it zero.

## License

Valve's Source 1 SDK License (the repository's `LICENSE`): free use and distribution only,
keeping the license and `thirdpartylegalnotices.txt` with any distribution. Mapbase's code
is under the same terms.

## Changes for this engine

| Change | Why |
| --- | --- |
| `commandbuilder.h` is the engine's (`../stdshaders/commandbuilder.h`) | Texture handles are pointer-sized in the command buffer. |
| `mapbase_port.h`, force-included | Mapbase's `renderparm.h` additions, with Mapbase's values. |
| `MapbaseFallbackFlashlightDepthTexture` (`mapbase_port.cpp`) | Mapbase's client stores extra shadow depth textures as `int`; a bridged client stores a guest address, resolved through `x86bridge_guest_object_to_host`. Without it the light draws unshadowed. |
| `lightmappedgeneric_dx9_helper.cpp`: `FLASHLIGHTSHADOWS` also needs a depth texture | It sampled an unbound depth map when the fallback texture was missing. |
| `vertexlitgeneric_dx9_helper.cpp` disables envmap-mask self-illumination in PC flashlight passes | The compiled shader has no such combos. |
| `-Wno-c++11-narrowing` | MSVC-era initialiser lists. |
