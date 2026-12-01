# RTBR 3.1 map status on the native-ABI path

Raising the Bar: Redux 3.1 run by the native arm64 engine, with the mod's 32-bit `client.dll`
and `server.dll` in process (`-x86bridge_inprocess`, [../host/NOTES.md](../host/NOTES.md)) and
Mapbase's shaders built natively (`libgame_shader_dx9_mapbase`, [rtbr-shaders.md](rtbr-shaders.md)).
Updated 2026-12-01. The old guest-engine path's results are in [rtbr-map-status.md](rtbr-map-status.md).

How each column was measured (tools in `runner/maptest/` with `MAPTEST_NATIVE=1`, see
`runner/NOTES.md`; stage from `host/stage_native.py`, offline Steam library, nothing of ours
frontmost in any run):

- **Per map** (`tour.py`, sweep of 2026-12-01 05:50–07:48, three maps per process): load from
  the console, screenshots from fixed viewpoints, `save` then `load` of the same map, and every
  `trigger_changelevel` in the BSP taken from a fresh save, by touch or by its `ChangeLevel`
  input. `rtbr_d1_industrial` was run again after the `SurfInfo` array fix and
  `rtbr_d2_outercanals03 → outercanals02` again after the harness fix (both 07:50–07:58);
  innercanals, outercanals02 and wastelandjeep02 were shot again after the water fix.
  Results: `/Volumes/Storage/sco/scratch-native-abi/maptest/tour1/<map>/` (re-runs in
  `tour2/`, `tour3/`), contact sheets in `…/tour1/sheets/`. Load times are from a warm file
  cache.
- **Fresh-process load** (`tour.py --fresh-load`, 07:58–08:07): each map's tour save loaded in
  a process that did not make it, six maps per process; restored when the player is back
  within 200 units of the saved position and alive.
- **Campaign** (`chain.py`, final build): one process from trainstation01 to wastelandbridge,
  taking each level's exit in turn with carried weapons, then saving and reloading at the end.
  Results: `…/maptest/chain16/chain/`.

Status is `ok` when the map loads, renders, restores a save (in its own process and in
another) and every exit reachable in play works. The three `FAIL` transitions are the
map-side ones the old path has too.

| Map | Status | Evidence | Notes / open |
| --- | --- | --- | --- |
| background_01 | ok (menu background) | loads 4.3 s; 5 shots | Menu backgrounds do not save (as on the old path). |
| background_03 | ok (menu background) | loads 3.0 s; 12 shots | |
| rtbr_d1_intro | ok | loads 13.8 s; save/load ok; fresh-process load ok; 14 shots; transitions: d1_trainstation01 ok | The old path could not take this exit by its input; here the input works. |
| rtbr_d1_trainstation01 | ok | loads 7.1 s; save/load ok; fresh-process load ok; 13 shots; transitions: d1_terminal ok, d1_intro ok; chain → d1_terminal input | view3: hands viewmodel drawn large in mid-screen (see Open). |
| rtbr_d1_terminal | ok | loads 3.9 s; save/load ok; fresh-process load ok; 14 shots; transitions: d1_freetvs ok, d1_trainstation01 ok; chain → d1_freetvs touch | |
| rtbr_d1_freetvs | ok | loads 8.8 s; save/load ok; fresh-process load ok; 15 shots; transitions: d1_industrial ok, d1_terminal ok; chain → d1_industrial input | |
| rtbr_d1_industrial | ok | loads 6.8 s; save/load ok; fresh-process load ok; 13 shots; transitions: d1_lab01 ok, d1_freetvs ok; chain → d1_lab01 touch | Re-run after the SurfInfo array fix (the first sweep faulted here in GetIntersectingSurfaces). |
| rtbr_d1_lab01 | ok | loads 9.7 s; save/load ok; fresh-process load ok; 14 shots; transitions: d1_industrial ok, d1_lab02 ok; chain → d1_lab02 input | APC: vehicle controller restores with its car body since the WriteData fix. |
| rtbr_d1_lab02 | ok | loads 2.4 s; save/load ok; fresh-process load ok; 15 shots; transitions: d1_construction01 ok, d1_lab01 ok; chain → d1_construction01 touch | |
| rtbr_d1_construction01 | ok | loads 4.3 s; save/load ok; fresh-process load ok; 15 shots; transitions: d1_construction02 ok, d1_lab02 ok; chain → d1_construction02 touch | |
| rtbr_d1_construction02 | ok | loads 6.8 s; save/load ok; fresh-process load ok; 13 shots; transitions: d1_construction01 ok, d1_consulplaza01 ok; chain → d1_consulplaza01 touch | |
| rtbr_d1_consulplaza01 | ok | loads 2.3 s; save/load ok; fresh-process load ok; 13 shots; transitions: d1_consulplaza02 ok, d1_construction02 ok; chain → d1_consulplaza02 input | |
| rtbr_d1_consulplaza02 | ok | loads 3.2 s; save/load ok; fresh-process load ok; 13 shots; transitions: d1_consulplaza01 ok, d1_arcade ok; chain → d1_arcade input | |
| rtbr_d1_arcade | ok | loads 5.8 s; save/load ok; fresh-process load ok; 13 shots; transitions: d1_underground ok, d1_consulplaza02 ok; chain → d1_underground touch | |
| rtbr_d1_underground | ok | loads 3.7 s; save/load ok; fresh-process load ok; 15 shots; transitions: d2_innercanals ok, d1_arcade ok; chain → d2_innercanals touch | |
| rtbr_d2_innercanals | ok | loads 5.5 s; save/load ok; fresh-process load ok; 15 shots; transitions: d1_underground ok, d2_facility01 ok; chain → d2_facility01 touch | |
| rtbr_d2_facility01 | ok | loads 6.1 s; save/load ok; fresh-process load ok; 15 shots; transitions: d2_facility02 ok, d2_innercanals ok; chain → d2_facility02 touch | |
| rtbr_d2_facility02 | ok | loads 2.7 s; save/load ok; fresh-process load ok; 15 shots; transitions: d2_facility01 ok, d2_outercanals01 ok; chain → d2_outercanals01 touch | |
| rtbr_d2_outercanals01 | ok | loads 2.5 s; save/load ok; fresh-process load ok; 15 shots; transitions: d2_facility02 ok, d2_outercanals02 ok; chain → d2_outercanals02 touch | |
| rtbr_d2_outercanals02 | ok | loads 3.3 s; save/load ok; fresh-process load ok; 15 shots; transitions: d2_outercanals01 ok, d2_outercanals03 ok; chain → d2_outercanals03 touch | |
| rtbr_d2_outercanals03 | ok | loads 2.5 s; save/load ok; fresh-process load ok; 14 shots; transitions: d2_eliden ok, d2_outercanals02 ok; chain → d2_eliden input | outercanals02: bounced back by the destination's return trigger, as on the old path (re-run with the harness fix). |
| rtbr_d2_eliden | ok | loads 7.8 s; save/load ok; fresh-process load ok; 14 shots; transitions: d2_outercanals03 ok; chain → d2_elicollapse script command | |
| rtbr_d2_elicollapse | ok | loads 9.4 s; save/load ok; fresh-process load ok; 12 shots; transitions: d2_quarrytown_vista ok; chain → d2_quarrytown_vista input | Faulted in the campaign before the registry fix (IHandleEntity-only proxy). |
| rtbr_d2_quarrytown_vista | ok | loads 2.5 s; save/load ok; fresh-process load ok; 15 shots; transitions: d2_elicollapse ok, d2_quarrytown01 ok; chain → d2_quarrytown01 input | |
| rtbr_d2_quarrytown01 | ok | loads 2.8 s; save/load ok; fresh-process load ok; 13 shots; transitions: d2_quarrytown_vista ok, d2_quarrytown02 ok; chain → d2_quarrytown02 input | |
| rtbr_d2_quarrytown02 | ok | loads 9.1 s; save/load ok; fresh-process load ok; 15 shots; transitions: d2_quarrytown03 ok, d2_quarrytown01 ok; chain → d2_quarrytown03 input | phys_hinge restores its attached object since the record-extent fix. |
| rtbr_d2_quarrytown03 | ok | loads 2.9 s; save/load ok; fresh-process load ok; 14 shots; transitions: d2_quarrytown02 ok, d2_quarrytown04 ok; chain → d2_quarrytown04 input | |
| rtbr_d2_quarrytown04 | ok | loads 2.7 s; save/load ok; fresh-process load ok; 13 shots; transitions: d2_quarrytown03 ok, d2_minetown ok; chain → d2_minetown touch | |
| rtbr_d2_minetown | ok | loads 6.6 s; save/load ok; fresh-process load ok; 15 shots; transitions: d3_wastelandvista ok, d2_quarrytown04 ok; chain → d3_wastelandvista input | |
| rtbr_d3_wastelandvista | ok | loads 5.9 s; save/load ok; fresh-process load ok; 15 shots; transitions: d3_wasteland01 ok, d2_minetown ok; chain → d3_wasteland01 touch | |
| rtbr_d3_wasteland01 | ok | loads 3.8 s; save/load ok; fresh-process load ok; 14 shots; transitions: d3_wasteland02a ok, d3_wastelandvista ok; chain → d3_wasteland02a touch | |
| rtbr_d3_wasteland02a | ok | loads 7.9 s; save/load ok; fresh-process load ok; 14 shots; transitions: d3_wasteland02b ok, d3_wasteland01 FAIL; chain → d3_wasteland02b input | Back exit to wasteland01 is disabled in the map (StartDisabled), as on the old path. |
| rtbr_d3_wasteland02b | ok | loads 3.8 s; save/load ok; fresh-process load ok; 15 shots; transitions: d3_antlioncave01 ok, d3_wasteland02a ok; chain → d3_antlioncave01 touch | |
| rtbr_d3_antlioncave01 | ok | loads 2.8 s; save/load ok; fresh-process load ok; 15 shots; transitions: d3_antlioncave02 ok, d3_wasteland02b ok; chain → d3_antlioncave02 touch | |
| rtbr_d3_antlioncave02 | ok | loads 5.0 s; save/load ok; fresh-process load ok; 15 shots; transitions: d3_antlioncave01 ok, d3_cave_climax ok; chain → d3_cave_climax touch | |
| rtbr_d3_cave_climax | ok | loads 2.8 s; save/load ok; fresh-process load ok; 14 shots; transitions: d3_antlioncave02 FAIL, d3_wastelandjeep01 ok; chain → d3_wastelandjeep01 touch | Back exit to antlioncave02 has touch disabled and nothing in the map fires it: unreachable in play. |
| rtbr_d3_wastelandjeep01 | ok | loads 3.6 s; save/load ok; fresh-process load ok; 14 shots; transitions: d3_cave_climax FAIL, d3_wastelandjeep02 ok; chain → d3_wastelandjeep02 touch | Back exit to cave_climax has touch disabled and nothing in the map fires it: unreachable in play. |
| rtbr_d3_wastelandjeep02 | ok | loads 4.5 s; save/load ok; fresh-process load ok; 15 shots; transitions: d3_wastelandjeep01 ok, d3_wasteland_depotyard ok; chain → d3_wasteland_depotyard input | |
| rtbr_d3_wasteland_depotyard | ok | loads 2.9 s; save/load ok; fresh-process load ok; 13 shots; transitions: d3_wastelandjeep02 ok, d3_wastelanddepot01 ok; chain → d3_wastelanddepot01 input | |
| rtbr_d3_wastelanddepot01 | ok | loads 2.8 s; save/load ok; fresh-process load ok; 13 shots; transitions: d3_wastelanddepot02 ok, d3_wasteland_depotyard ok; chain → d3_wastelanddepot02 input | |
| rtbr_d3_wastelanddepot02 | ok | loads 6.9 s; save/load ok; fresh-process load ok; 15 shots; transitions: d3_wastelanddepot01 ok, d3_wastelanddepot03 ok; chain → d3_wastelanddepot03 input | |
| rtbr_d3_wastelanddepot03 | ok | loads 2.6 s; save/load ok; fresh-process load ok; 15 shots; transitions: d3_wastelandbridge ok, d3_wastelanddepot02 ok; chain → d3_wastelandbridge input | |
| rtbr_d3_wastelandbridge | ok | loads 2.7 s; save/load ok; fresh-process load ok; 12 shots; transitions: d3_wastelanddepot03 ok; chain end save/reload ok | |

## Campaign

One process, rtbr_d1_trainstation01 → rtbr_d3_wastelandbridge, 40/40 maps (20 exits by touch,
18 by their input, eliden → elicollapse by the map's script command), then `save` and `load`
at the end: restored. No guest exception, no host fault, no unresolved physics pointer, nothing
of ours frontmost; frames at `fps_max 60` held 51–56 fps (one 2.5 s stall at a level load).
Steam's `gameprocess_log.txt` gained no line in any run, and no `steam_appid.txt` was left in
the stage.

Before the fixes below the campaign stopped at lab02 → construction01, then at outercanals01,
then at elicollapse.

## Fixes that got here

In the generator, its annotations, the runtime, the layouts and the engine; nothing is
specific to RTBR.

- **Uninitialized out parameters** were converted in: an airboat's raycast `trace_t` (garbage
  `surface.name` interned: host fault on outercanals01), the mod's `TraceRay` traces (garbage
  `m_pEnt` became `IHandleEntity` proxies, one of which the spatial partition later stored
  for a real entity), `GetActiveObjects` and other out arrays (proxies of stack garbage).
  Generator: `out` for field-copied records and `ptrarray … out=1`.
- **Arrays of field-copied records** crossed as one record: `GetIntersectingSurfaces`
  (host stack overrun on industrial), `DrawStaticPropArrayFast`, `string_t` arrays.
  Generator: `out count=` / `records count=`.
- **Registry**: dropping a dead proxy erased keys a newer proxy had taken, and a new proxy did
  not get base keys a dead one held, so a server weapon got a proxy of `IHandleEntity` alone
  that the engine downcast to `IServerUnknown` (elicollapse). Replaced host proxies are now
  freed after a grace period.
- **Engine record copies** checked by address and counts only: `virtualmodel_t` (stale MDL
  handles after a level change: fault in lab02 → construction01) and `vcollide_t`.
- **Saves**: `ISave::WriteData` crossed binary data as a C string (vphysics' pointer keys cut
  at the first zero: APC on lab01 faulted on load); a native record's last unsized custom
  field fell outside the window copy (every constraint's attached object saved as NULL:
  `phys_hinge` faulted after a load on quarrytown02); vphysics now names saved objects by the
  mod's proxy addresses, so saves load in another process.
- **`IMaterialVar` data members** were zero in the guest proxy: every variable read as a float,
  and water never reflected or refracted.
- **Console groups**: tier0's `IsSpewActive` was unsupported, so Mapbase's `CGMsg` (VScript
  `printl`) printed nothing.
- **`FlashlightState_t`** is the `ASW_PROJECTED_TEXTURES` layout Mapbase builds with.
- **Speed**: the engine keeps each guest entity's `ServerClass`; guest RTTI lookups are kept
  per vftable.

## Frame rate

`rtbr_d1_trainstation01`, trainyard view (`x86b_perf`), 1920x1080, `mat_queue_mode -1`, the
two paths back to back (`/Volumes/Storage/sco/scratch-native-abi/runs/perf-lane2-*.log`):

| | fps | p50 / p95 / p99 ms | crossings/frame |
| --- | --- | --- | --- |
| Native ABI, Mapbase shaders | 109–110 | 11.0 / 12.3–12.6 / 13.0–14.0 | 19.5–19.7k |
| `x86bridge-run` (guest engine) | 105–108 | 8.5 / 14.0–14.4 / 15.8–20.6 | 17.7–18.1k |

Before the RTTI cache the native path ran this view at 67–70 fps. The previous native
measurement (stock shaders, 89–108 fps, 19–22k crossings) is not comparable: stock shaders
now draw this view garbled (below). `IServerNetworkable::GetServerClass` (about 1,200 calls a
frame) no longer appears among the crossings. In the one-process campaign (`fps_max 60`)
frames hold 51–56 fps.

## Open

- Rendering was judged from contact sheets against the old path, not frame by frame against
  Windows. Water was flat on every map until the `IMaterialVar` fix; the tour screenshots of
  water maps other than the three re-shot ones predate it.
- `rtbr_d1_trainstation01/view3` shows the hands viewmodel large in mid-screen where the old
  path shows it at the corner (a single view; the others match).
- The lead's lighting question (flatter sun patches and railing shadows on a trainstation01
  plaza view, stock and Mapbase shaders alike): `FlashlightState_t` was checked. Its scissor
  fields were read from the wrong offsets until the `ASW_PROJECTED_TEXTURES` fix; the ortho,
  far-attenuation, brightness, global-light and always-draw fields have no native
  counterpart (the Windows engine ignores them too), and trainstation01's projected textures
  are not orthographic. Cause not found.
- `-nonativemodshaders` (stock shaders) draws garbled post-processing again: Mapbase's
  unprefixed `.vcs` files override the stock ones (the workaround in `shadersystem.cpp` does
  not apply when that switch is given). For the shader lane.
- `IMaterialVar` proxy members are refreshed when the proxy is handed to the mod or called; a
  value native code changes in between reads stale through the inline accessors.
- Replaced host proxies are deleted 10 s after the replacement; an engine reference kept
  longer would be a use after free (none seen in the campaign or the sweep).
- Window copies of replaced `virtualmodel_t` and `vcollide_t` records are not freed (small,
  per model reload).
- A native datamap's last unsized custom field is taken as `fieldSize` pointers; vphysics'
  fields now carry their size, and no other native datamap crosses.
