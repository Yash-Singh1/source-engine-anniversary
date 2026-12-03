# RTBR's shaders on the native engine

Raising the Bar: Redux 3.1 is a Mapbase v7.0 mod. Its materials use Mapbase's `SDK_`
shaders from `bin/game_shader_dx9.dll`, a 32-bit Windows library x86bridge does not run
(shaders run per draw call). The native engine now loads a native build of the same
Mapbase source instead: `materialsystem/stdshaders_mapbase` (README there).

## Inventory

Scanned 2026-12-01: every VMT in the mod's loose `materials/`, the Mapbase VPKs it mounts
(`mapbase/mapbase_episodic/*`, `mapbase/mapbase_hl2/*`,
`mapbase/mapbase_shared/shared_content_v7_0.vpk`), the pakfile of each of the 43 maps,
and the strings of the mod's DLLs. Patch materials are resolved through their `include`
in the game's search order (mod, Mapbase episodic, Mapbase HL2, shared, then Steam).

### World brushes, all 43 maps

The texture names in each map's `TEXDATA_STRING_DATA` lump, resolved to a shader (a
material counts once per map):

| Shader | Uses | Maps |
| --- | ---: | ---: |
| `SDK_LightmappedGeneric` | 24127 | 43 |
| `LightmappedGeneric` (stock) | 1344 | 41 |
| `SDK_WorldVertexTransition` | 277 | 42 |
| `SDK_UnlitTwoTexture` | 253 | 28 |
| `SDK_DecalModulate` | 249 | 34 |
| `SDK_Water` | 177 | 28 |
| `SDK_UnlitGeneric` | 168 | 41 |
| `SDK_Refract` | 98 | 10 |
| `SDK_VertexLitGeneric` | 26 | 12 |
| `DecalBaseTimesLightmapAlphaBlendSelfIllum` (stock) | 22 | 12 |
| `Cloud` (stock) | 5 | 5 |
| `SDK_WindowImposter` | 3 | 2 |
| (material not found) | 6 | 5 |

### Material definitions the mod provides

The copy of each VMT path the game would load, if it comes from the mod or Mapbase
(Mapbase's `hl2_materials`/`episodic_materials` VPKs re-point about 6300 HL2 and Episode
materials at `SDK_` shaders):

| Shader | VMTs |
| --- | ---: |
| `SDK_VertexLitGeneric` | 5493 |
| `SDK_LightmappedGeneric` | 4990 |
| `SDK_UnlitGeneric` | 1574 |
| `SDK_Sprite` | 285 |
| `SDK_WorldVertexTransition` | 240 |
| `SDK_Refract` | 159 |
| `SDK_UnlitTwoTexture` | 113 |
| `SDK_DecalModulate` | 86 |
| `SDK_Water` | 78 |
| `SDK_Eyes` 38, `SDK_Teeth` 19, `SDK_EyeRefract` 18, `SDK_Cable` 18, `SDK_LightmappedReflective` 8, `SDK_MonitorScreen` 7, `SDK_ShatteredGlass` 2, `SDK_DepthWrite`, `SDK_Core`, `SDK_WorldTwoTextureBlend`, `SDK_WindowImposter`, `SDK_Engine_Post` 1 each | |
| Stock: `VertexLitGeneric` 104, `Sky` 42, `SpriteCard` 33, `Subrect` 26, `Modulate` 14, `Eyeball` 10, `DecalBaseTimesLightmapAlphaBlendSelfIllum` 10, `LightmappedGeneric` 8, `UnlitGeneric` 4, `BlurFilterX/Y`, `screenspace_general` 2 each, `DepthOfField`, `MotionBlur`, `Cable`, `ColorCorrection`, `FilmDust`, `FilmGrain`, `Occlusion`, `WriteZ`, `WriteStencil`, `ShadowBuild`, `LightmappedTwoTexture`, `WorldVertexTransition` 1 each | |
| `EDITOR_SHADER` (Shader Editor) | 4 |
| Unknown to any library: `predator`, `kralich`, `volumetricfog`, `internalframesync`, `colorpicker_blend` | 1 each |

### Set by game code at run time

`client.dll` creates materials with `SDK_DepthWrite` (projected-texture shadow depth),
`UnlitGeneric`, `Sprite`, `Wireframe`, `Core`, `Eyes`, `Water` and `FillRate`;
`server.dll` with `DepthWrite`, `Sprite`, `Eyes`, `Water`. The post-processing material
(`shared_content_v7_0.vpk`, `SDK_Engine_Post`) is driven by the client's
`postprocess_controller` code (vignette, local contrast, screen blur, film grain).

### What RTBR's `game_shader_dx9.dll` is

Unmodified Mapbase v7.0: the PDB path is
`E:\Mapbase\mapbase-hl2-master\sp\src\materialsystem\stdshaders\Release_dx9_mod_episodic\`,
`mapbase_version_shaders` defaults to `7.0`, and it registers exactly the shaders of
Mapbase's `game_shader_dx9_base.vpc` + `game_shader_dx9_mapbase.vpc`: `SDK_Bloom`,
`SDK_Cable` (spline rope), `SDK_Core`, `SDK_DecalModulate`, `SDK_DepthWrite`,
`SDK_Engine_Post`, `SDK_EyeGlint`, `SDK_EyeRefract`, `SDK_Eyeball`, `SDK_Eyes`,
`SDK_LightmappedGeneric`, `SDK_LightmappedReflective`, `SDK_MonitorScreen`,
`SDK_Refract`, `SDK_ShatteredGlass`, `SDK_Sprite`, `SDK_Teeth`, `SDK_UnlitGeneric`,
`SDK_UnlitTwoTexture`, `SDK_VertexLitGeneric`, `SDK_Water`, `SDK_WorldTwoTextureBlend`,
`SDK_WorldVertexTransition`, `SDK_screenspace_general`, `sdk_windowimposter`,
`DepthOfField`, `Example_Model`. `game_shader_dx6.dll` registers nothing RTBR uses.

Its compiled shaders are in `shared_content_v7_0.vpk` (162 `.vcs`, 155 named `sdk_*`)
plus a few in the mod's `shaders/fxc`. Every combo header of the port matches the combo
counts of the `.vcs` the game finds for it.

### Mapbase features in RTBR's content

- Parallax-corrected cubemaps: `parallax_obb` brushes exist in `rtbr_d1_trainstation01`
  (`para_plazaexit`), `rtbr_d1_industrial` and `rtbr_d1_lab01` (`tunnel_obb`,
  `mainlab_obb`), but no cubemap-patched material in any map carries
  `$envmapparallaxobb*`: the maps were compiled without linking them, so RTBR draws no
  parallax-corrected reflection in either path.
- Post-processing: `postprocess_controller` in `rtbr_d1_intro` (`intro_pp`, vignette and
  a screen-blur pulse) and `rtbr_d3_wastelandjeep01` (`Healing_Pool_Vision`: local
  contrast 3, edge strength 1, screen blur 0.45 while in the pool); `color_correction` on
  9 maps; `env_screeneffect`/`env_screenoverlay` on 10.
- Material parameters only Mapbase's shaders read: `$detailblendmode` (3800+ VMTs),
  `$phong` (1080 VMTs, 26 of them map-patched brushes), `$rimlight`, `$envmapfresnel`, `$parallaxmap`,
  `$seamless_scale`, `$bumpmap2`, `$treesway`, `$blendtintbybasealpha`.

## Shader Editor

RTBR ships `bin/shadereditor_2013.dll` and its compiled effects in `shaders/fxc`
(`ssao_*`, `sunrays_calc`, `gauss_blur_*`, `pbr_*`, `lightmap_parallax`,
`detail_prop_shader`, ...), but nothing loads it: the Shader Editor runs only when the
client DLL loads it, and RTBR's `client.dll` contains no reference to it (no
`shadereditor` string, ASCII or UTF-16, in `client.dll`, `server.dll` or
`gamepadui.dll`). There are no `shadereditorui/` dumps, `postprocessing_effects.txt` or
`shaderlist.txt` either. The only materials that name its shader, the four
`EDITOR_SHADER` VMTs in `materials/detail/` (`detail_prop_shader` grass), are referenced
by no map (every map's `detailmaterial` is `detail/detailsprites`) and no model. So
neither path runs a Shader Editor effect, and RTBR's look does not depend on it; there is
nothing to port.

## How the engine picks the native library

`materialsystem/shadersystem.cpp`, `NativeShaderDLLForForeignMod`: for each
`game_shader_dxN` a mod loads, the first `GAMEBIN` directory holding it decides, as in
`LoadModule`. A native library there wins. If it is a `.dll` that is a 32-bit Windows
module, the engine reads the file: Mapbase's library registers the ConVar
`mapbase_version_shaders`, and MSVC builds it as `push <help>; push <flags>; push
<default>; push <name>`, so the version is the string pushed before the name. Version
`7.0` loads `game_shader_dx9_mapbase` from the engine's `bin`. Version `7.3` loads
`game_shader_dx9_mapbase_73`. Unrecognized versions produce a warning and use the
stock fallback. `-nonativemodshaders` opts out of the native library selection.

### Shader file lookup

The stock-first lookup (`NATIVE_SHADERS`, `GAME` mounts outside the `MOD` search path, searched
before `GAME`) stays. The stock shader code still runs for stock-named materials, and
Mapbase ships `.vcs` files under stock names that were built for its code
(`engine_post_ps20b.vcs`, 8192 combos where the stock `Engine_Post` has 320; also
`blurgaussian_3x3` and `pbr`), and `engine_post` made the stock shader draw garbage. Mapbase's own code
reads `sdk_*` files, which only the mod has, and `depth_of_field_*`, which only the mod
has, so stock-first never hides one of its files. The one file in both is
`example_model_*`, and no RTBR material uses `Example_Model`. Mod-first would break the
stock shaders again and gain nothing.

## Visual comparison

Same viewpoints in the old path (the mod's real `game_shader_dx9.dll` in the 32-bit
guest engine, `runner/run-rtbr.sh`) and the native path (`host/run_native.py
-x86bridge_inprocess`), plus the native path with `-nonativemodshaders` (stock
fallback, the state before this port). 1280x720, `host_framerate 60`, `ai_disable 1`,
HUD and view model off, engine `jpeg`. Files:
`/Volumes/Storage/sco/scratch-native-abi/shaders/<map>/{old,native,stock}_<view>.jpg`,
`pair_*` (old | native) and `triple_*` (old | native | stock). The cfgs and scripts are
in `.../shaders/cfg/` (`x86b_shd_*.cfg`, `views.sh`, `pairs.py`, `triple.py`).

Mean absolute difference from the old path, 0-255 per channel (R, G, B):

| Map, view | Native Mapbase | Stock fallback | Notes |
| --- | --- | --- | --- |
| `rtbr_d1_trainstation01` v1, train car (`train_v1`) | 4.7 4.5 4.5 | 5.5 4.9 4.8 | Same picture; NPC poses differ. |
| trainstation01 v2, concourse (`train_v2`) | 4.7 4.5 4.5 | 6.8 6.4 6.0 | Stock is brighter. |
| trainstation01 v3, plaza by `para_plazaexit` (`train_v3`) | 5.4 5.2 5.0 | 8.0 6.6 5.8 | Both native variants are flatter than the old path: weaker sun patches and railing shadows. The stock fallback shows it too, and fog off changes nothing, so it predates this port (Open). |
| `rtbr_d1_lab01` v1, main lab (`mainlab_obb`) | 3.6 3.5 3.2 | 3.9 3.6 3.3 | Close in all three. |
| lab01 v2, tunnel (`tunnel_obb`) | 4.0 3.7 3.3 | 3.7 3.4 3.1 | Close in all three. |
| `rtbr_d3_wastelandjeep01` v1, healing pool | 4.7 4.3 4.1 | 6.0 5.1 4.6 | |
| wastelandjeep01 v2, pool post-processing forced on (local contrast 3, edge 1, blur 0.45) | **5.9 4.9 3.2** | **42.0 32.2 18.8** | The stock `Engine_Post` cannot do Mapbase's local contrast: washed out, mean 107/81/48 against the old path's 65/48/30. Native Mapbase matches (60/44/28). |

No map of RTBR draws a parallax-corrected cubemap (Inventory), so `lab01` and
trainstation01 v3 stand in for "a map with parallax-corrected cubemaps": the rooms
around its `parallax_obb` brushes, whose cubemap materials are the plain ones in both
paths.

Native HL2 with this engine (`d1_canals_01`, same stage) is identical to the build
before the port (mean difference 0.06): HL2 loads no mod shader library, so nothing of
this runs.

## Open

- Flatter lighting in some native views (trainstation01 v3) than in the old path, with
  stock and Mapbase shaders alike: not a shader-port issue, unexplained so far (not
  fog; same `mat_*` settings in both paths).
- Extra projected-texture shadows. Mapbase's client hands the shaders the shadow depth
  textures of projected textures beyond the engine's own as `ITexture *` cast to `int`
  (`INT_FLASHLIGHT_DEPTHTEXTURE_FALLBACK_FIRST..LAST`). Through x86bridge that is the
  guest address of the client's texture proxy. The port asks for an optional export,
  `extern "C" void *x86bridge_guest_object_to_host(uint32_t guest, const char
  *interface)` (for `"ITexture"`: `xb::find_host(guest, IF_ITexture)`), from the bridge;
  until the bridge provides it, those lights draw without shadows instead of crashing.
- `FlashlightState_t`: Mapbase's client builds it with `ASW_PROJECTED_TEXTURES` (ortho
  bounds, brightness scale after `m_nShadowQuality`). The shaders read only the fields
  both layouts share; the bridge's conversion decides what arrives.
- Mapbase versions with different combos need the generated combo headers (`.inc`)
  from their own tag.
