# RTBR visual bugs and video settings on the native-ABI path

Raising the Bar: Redux 3.1 (a Mapbase 7.0 mod built for Source SDK Base 2013 SP) run by the
native arm64 engine with its 32-bit game DLLs in process
([../host/NOTES.md](../host/NOTES.md)). Updated 2026-12-01. Evidence (screenshots, logs,
contact sheets) is in `/Volumes/Storage/sco/scratch-native-abi/vis/` (`shots/<run>/`,
`runs/<run>.log`).

## Bugs the user reported

| Bug | Cause | Kind | Fix |
| --- | --- | --- | --- |
| Main menu items drawn over the title | `_hidef` scheme keys applied on PC | Anniversary vs SDK 2013 | `vgui2/src/Scheme.cpp` |
| "Loading..." stays lit in the corner of the menu | mod's `startup_loading.vmt` lacks `$vertexalpha` | the mod's material (same on Windows) | `gameui/BasePanel.cpp` |
| Dynamic shadows are solid boxes | one bone matrix crossed back for the shadow pass | bridge | `DrawModelShadowSetup` converter |
| Shadows wrong on other models (shadow-on-model pass) | shadow handles crossed as renderables | bridge | `IShadowMgr` annotations |
| Frame clipped to a 256×256 corner after changing shadow (and other) video options | back buffer depth captured from a bound render target | engine port (HL2 too) | `shaderapidx8.cpp` |
| Props drawn as flat white silhouettes | not reproduced | — | see Open |

### Menu items drawn over the title

**Anniversary vs SDK 2013.** RTBR's `resource/ClientScheme.res` carries Xbox 360 `_hidef`
keys (`Main.Title1.Y_hidef 224`, `Main.Title2.Y_hidef 194`, `Main.Menu.X_hidef 76`,
`ClientTitleFont tall_hidef 48`). Source SDK Base 2013's vgui2 applied `_hidef`/`_lodef`
keys only on consoles (the SDK's own `BuildGroup.cpp` still gates them on `IsX360()`, and
`KeyValues::ProcessResolutionKeys` says "not for pc, console only"), so the mod was laid out
with `Main.Title1.Y 160`, `Main.Title2.Y 190`, `Main.Menu.X 53`. The 2024 Anniversary vgui2
applies them on PC at any screen taller than 480 lines: the retail `libvgui2.dylib` calls
`ProcessResolutionKeys(g_pSurface->GetResolutionKey())` unconditionally in
`CSchemeManager::LoadSchemeFromFileEx` and the retail `CMatSystemSurface::GetResolutionKey`
returns `"_hidef"`. Our engine reproduced that, so the first title line landed at
224 × 2.5 = 560 px on a 1200-line screen, below the menu's top, and the menu moved to
x = 190.

Fix: games whose `gameinfo.txt` names an SDK Base app (`SteamAppId` 215, 218, 243730,
243750) skip the resolution keys on PC. Half-Life 2 and its episodes (220, 380, 420) keep the
Anniversary behaviour (checked: HL2's menu is unchanged). Result:
`shots/menu3/vis_menu2_d.jpg` (title, REDUX under it, menu below).

### "Loading..." in the corner of the main menu

**The mod's material, not the port.** The glowing plaque is GameUI's own
`console/startup_loading`, not the client's loading disc. `CBasePanel::DrawBackgroundImage`
draws it with the blurred background image during the 3-second fade from that image to the
live menu map, passing the fade as the draw colour's alpha. Half-Life 2's material has
`$vertexalpha 1`; RTBR's copy (converted to `SDK_UnlitGeneric`) has only `$vertexcolor 1`,
so the shader ignored the alpha: the plaque stayed fully lit for the whole fade and vanished
when the alpha reached 0 (the surface skips zero-alpha draws). GameUI has drawn it this way
since before SDK 2013, so Windows shows the same; with a long first frame after a slow load
the fade can last well beyond 3 s. The user's recording (13 frames) covers one fade: lit in
12 frames, gone in the last.

Fix: GameUI sets `MATERIAL_VAR_VERTEXALPHA` on that material when it draws the plaque (set
once at load it did not stick: the material's vars were not loaded yet, and a reload drops
it). Result: `shots/menu5/` (lit, faint, gone).

### Shadows

Two bridge bugs, both in the render-to-texture shadow path that only the mod's
`CClientShadowMgr` exercises:

- **Solid boxes.** For each shadow the mod calls `IVModelRender::DrawModelShadowSetup`,
  which returns the engine's bone-to-world array, and passes that pointer straight back to
  `DrawModelShadow`. The generated adapter copied one `matrix3x4_t` into a return slot, so
  skinned models (NPCs, the player) were drawn into their shadow tile with garbage for every
  bone but the first: the model smeared over the whole tile and the shadow projected as a
  rectangle. Single-bone props looked right, which is why physics props cast proper shadows.
  A custom converter (`modelrender_draw_model_shadow_setup`) returns a window copy of every
  bone, from the ring `DrawModelSetup` already uses. Evidence: `shots/bg3_q1/` (boxes under
  the soldier and the walking citizen on background_03) vs `shots/bg3_fix/` (silhouettes).
  `mat_queue_mode 0` showed the same boxes (`shots/bg3_q0/`), so the queued renderer was not
  involved.
- **Shadow handles.** `IShadowMgr::CreateShadow`, `CreateShadowEx` and `SetShadowMaterial`
  take a `void *` bind proxy that the engine hands back to the `Shadow` and `ShadowModel`
  material proxies (mod code); `CClientShadowMgr` passes its shadow handle cast to `void *`.
  The annotations converted it as an `IClientRenderable *`; a small integer is no readable
  guest object, so the engine stored NULL and every proxy saw shadow handle 0. Now `opaque`.
  The world pass only takes the atlas texture from its proxy, so this mainly affected
  shadows cast on other models.

### Frame clipped to a 256×256 corner after changing video options

**Engine port bug, in Half-Life 2 too.** Changing `r_shadowrendertotexture` (and
afterwards most Advanced options) makes the client re-create its shadow atlas inside
`BeginRenderTargetAllocation`/`EndRenderTargetAllocation`, which (as in retail Anniversary)
releases and reacquires all device resources. `CShaderAPIDx8::AcquireInternalRenderTargets`
takes whatever colour and depth surfaces are bound as the back buffer, and the GL device is
not reset in between: with a 256×256 render target bound, its depth buffer stayed on the back
buffer and every later frame was clipped to that corner until the next video-mode change
(the log shows `GLMContext::DelTex: Leaking tex … 256x256`). `ReleaseShaderObjects` now
rebinds the back buffer and its depth buffer first. Evidence: `shots/hl2_toggle/` (HL2, broken
after the toggle) vs `shots/hl2_toggle2/`.

## Settings matrix

Method (`/Volumes/Storage/sco/scratch-native-abi/vis/tools/matrix.py`, driver `run.sh`): one
process per map, windowed 1920×1200, the user's `config.cfg` and `videoconfig_mac.cfg`
(`mat_hdr_level 2`, `mat_queue_mode -1`, `r_shadowrendertotexture 1`, vsync on, no MSAA)
restored before every run. Each variant sets its cvars on top of that baseline and applies
them with `mat_savechanges`, as Options > Video > Advanced does, then shoots each view and
restores the baseline. Contact sheets with size, mean and difference from the baseline:
`shots/mx_*/sheet_v*.jpg`. Final build (all fixes above).

| Setting | trainstation01 (user's spot + platform) | background_03 (NPC shadows) | wasteland02a (sun) | innercanals (water) | underground (dark, flashlight) |
| --- | --- | --- | --- | --- | --- |
| baseline (user's config) | ok | ok, NPC shadows are silhouettes | ok | ok | ok |
| `mat_hdr_level 0` / `1` (live) | ok | ok | ok | ok | ok; over-bright until the map reloads (expected) |
| `mat_antialias 2` | ok | ok | ok | ok | ok |
| `mat_antialias 4` | ok | ok | ok (fixed: was a guest crash) | ok (fixed: was a guest crash) | ok (fixed: was a guest crash) |
| `mat_antialias 8` | ok | ok | ok (fixed: was a guest crash) | ok | ok |
| `r_shadowrendertotexture 0` | ok | ok (blob shadows) | not reached | not reached | not reached |
| `r_flashlightdepthtexture 1` | ok | ok | not reached | not reached | not reached |
| `r_rootlod 1` / `2` | ok | ok | not reached | not reached | not reached |
| `mat_picmip 1` / `2` / `-1` | ok | ok | not reached | not reached | not reached |
| `mat_reducefillrate 1` | ok | ok | not reached | not reached | not reached |
| `r_waterforceexpensive 0` | ok | ok | not reached | not reached | not reached |
| `r_waterforcereflectentities 1` | ok | ok | not reached | not reached | not reached |
| bilinear (`mat_trilinear 0`) / `mat_forceaniso 16` | ok | ok | not reached | not reached | not reached |
| `mat_vsync 0` | ok | ok | not reached | not reached | not reached |
| `mat_motion_blur_enabled 1` | ok | ok | not reached | not reached | not reached |
| `mat_queue_mode 0` / `2` | ok | ok | not reached | not reached | not reached |
| `mat_colorcorrection 0` | ok | ok | not reached | not reached | not reached |
| all low | ok | ok | not reached | not reached | not reached |
| all high (AA 8) | ok | ok | not reached | not reached | not reached |
| windowed 1280×800 | ok (user's spot) | | | | |

"not reached": the process had ended at the MSAA crash (since fixed, below) before that variant;
after the fix, `msaa/tools/mkverify.py` ran AA 2/4/8/0/4/0, 1280×800 and back, HDR 1 and 2,
`r_shadowrendertotexture` 0/1, `r_flashlightdepthtexture` 1/0 and AA 8 on all three maps and
trainstation01 without a crash (`/Volumes/Storage/sco/scratch-native-abi/msaa/shots/ver_*`). Other checks:
`mat_antialias 4` set at startup on innercanals renders water correctly
(`shots/w_aa4/`); before the `shaderapidx8.cpp` fix every variant after
`r_shadowrendertotexture` was re-enabled rendered into a 256×256 corner
(`shots/mx_ts` of the first run, recorded in `runs/mx_ts.log`); Half-Life 2 (`--game hl2`)
menu and the RTT toggle work (`shots/hl2_toggle2/`).

## Open

- **White silhouettes** (user's screenshot of rtbr_d1_trainstation01: the newspaper box by the
  bench and the sign on the hand cart behind the railing). Not reproduced at that spot in
  windowed 1920×1200 runs with the user's config, with the old or the fixed adapters, with
  props falling or entities removed. Both objects are physics props that receive
  render-to-texture shadows from other casters; the two shadow bridge bugs above fed exactly
  that pass, so it should be retested in the user's own setup (fullscreen) with this build.
- **Live MSAA switch crashed the mod on some maps (fixed).** Applying video settings in a
  running game re-sets `mat_hdr_level`, whose callback queues `save modeswitchsave; wait;
  load modeswitchsave` on maps with HDR lighting (innercanals, underground, wasteland02a;
  not trainstation01 or background_03). The MSAA change then resized the scaled game UI:
  `CEngineVGui::UpdateStaticSizingPanelSize`, called from `CEngineVGui::Paint` inside the
  client's `View_Render`, used `ExecuteClientCmd`, which ran the whole command buffer, so the
  load disconnected in the middle of the client's frame. `LevelShutdown` freed every entity,
  and `CViewRender::Render` then called the local player it had read at the start of the frame:
  a pure virtual call, and the mod's `_purecall` handler (`WriteMiniDump("PureClass")`,
  `TerminateProcess(0)`). The engine now dispatches only `refresh_gameui_dialogs_modeset`
  there (`engine/vgui_baseui_interface.cpp`). Native HL2 had the same path.
- Fullscreen was not tested (test runs must not take focus). HDR levels 0 and 1 were only
  tested as a live switch, which the engine completes on the next map load.
