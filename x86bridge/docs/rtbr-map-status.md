# RTBR 3.1 map status

Raising the Bar: Redux 3.1, drop-in, through x86bridge on arm64 macOS. Updated 2026-11-30.

How each column was measured (tools in `runner/maptest/`, see `runner/NOTES.md`):

- **Per map** (`tour.py`, guest togl, sweeps of 2026-11-30 07:30–09:00): load from the
  console, screenshots from fixed viewpoints, `save` then `load` of the same map, and every
  `trigger_changelevel` in the BSP taken from a fresh save, either by touch or by its
  `ChangeLevel` input. Results: `/Volumes/Storage/sco/mods/rtbr-stage/shots/all-maps/<map>/`,
  contact sheets in `…/all-maps/sheets/`. Load times are from a warm file cache.
- **Campaign** (`chain.py`, native togl, build a498cb268): one process from trainstation01
  to wastelandbridge, taking each level's exit in turn with carried weapons, then saving
  and reloading at the end. 40/40 maps, 0 guest exceptions, ~59 fps, nothing of ours
  frontmost. Results: `/Volumes/Storage/sco/mods/rtbr-stage/shots/chain-fix/chain/`.
- **Drop-in**: `x86bridge-run --mod <RTBR> --hl2 <HL2> --stage <dir>` boots to
  trainstation01, renders and quits (50 s, exit 0).

Status is `ok` when the map loads, renders, restores a save and every exit reachable in
play works. A `FAIL` in the transitions column is explained in the last column.

| Map | Status | Evidence | Notes / open |
| --- | --- | --- | --- |
| background_01 | ok (menu background) | loads 10.7 s, 5 shots | |
| background_03 | ok (menu background) | loads 2.8 s, 12 shots | |
| rtbr_d1_intro | ok | loads 5.3 s; save/load ok; 13 shots; transitions: d1_trainstation01 FAIL | Forward exit is fired by the intro sequence; natural.py reached trainstation01 at 279 s. The driver's direct input is refused while the player rides the intro. |
| rtbr_d1_trainstation01 | ok | loads 25.9 s; save/load ok; 13 shots; transitions: d1_terminal ok, d1_intro ok; chain → d1_terminal input | Drop-in `x86bridge-run --mod --hl2` boot reaches this map and renders. |
| rtbr_d1_terminal | ok | loads 19.7 s; save/load ok; 14 shots; transitions: d1_freetvs ok, d1_trainstation01 ok; chain → d1_freetvs touch |  |
| rtbr_d1_freetvs | ok | loads 7.3 s; save/load ok; 15 shots; transitions: d1_industrial ok, d1_terminal ok; chain → d1_industrial input |  |
| rtbr_d1_industrial | ok | loads 8.6 s; save/load ok; 13 shots; transitions: d1_lab01 ok, d1_freetvs ok; chain → d1_lab01 touch |  |
| rtbr_d1_lab01 | ok | loads 19.0 s; save/load ok; 14 shots; transitions: d1_industrial ok, d1_lab02 ok; chain → d1_lab02 input |  |
| rtbr_d1_lab02 | ok | loads 12.4 s; save/load ok; 15 shots; transitions: d1_construction01 ok, d1_lab01 ok; chain → d1_construction01 touch |  |
| rtbr_d1_construction01 | ok | loads 7.2 s; save/load ok; 15 shots; transitions: d1_construction02 ok, d1_lab02 ok; chain → d1_construction02 touch |  |
| rtbr_d1_construction02 | ok | loads 6.9 s; save/load ok; 13 shots; transitions: d1_construction01 ok, d1_consulplaza01 ok; chain → d1_consulplaza01 touch |  |
| rtbr_d1_consulplaza01 | ok | loads 16.3 s; save/load ok; 13 shots; transitions: d1_consulplaza02 ok, d1_construction02 ok; chain → d1_consulplaza02 input |  |
| rtbr_d1_consulplaza02 | ok | loads 6.1 s; save/load ok; 13 shots; transitions: d1_consulplaza01 ok, d1_arcade ok; chain → d1_arcade input |  |
| rtbr_d1_arcade | ok | loads 2.8 s; save/load ok; 13 shots; transitions: d1_underground ok, d1_consulplaza02 ok; chain → d1_underground touch |  |
| rtbr_d1_underground | ok | loads 22.6 s; save/load ok; 15 shots; transitions: d2_innercanals ok, d1_arcade ok; chain → d2_innercanals touch | Transition to innercanals is the client.dll+0x3142ba shutdown crash route; fixed in a498cb268: 10 stress runs clean, and the heap trace shows no other-size allocation lands on a freed effect (`pe/NOTES.md`). |
| rtbr_d2_innercanals | ok | loads 16.2 s; save/load ok; 15 shots; transitions: d1_underground ok, d2_facility01 ok; chain → d2_facility01 touch |  |
| rtbr_d2_facility01 | ok | loads 2.1 s; save/load ok; 15 shots; transitions: d2_facility02 ok, d2_innercanals ok; chain → d2_facility02 touch | Stress route endpoint for the C_FireSmoke use-after-free; fixed in a498cb268. |
| rtbr_d2_facility02 | ok | loads 13.6 s; save/load ok; 15 shots; transitions: d2_facility01 ok, d2_outercanals01 ok; chain → d2_outercanals01 touch |  |
| rtbr_d2_outercanals01 | ok | loads 18.5 s; save/load ok; 15 shots; transitions: d2_facility02 ok, d2_outercanals02 ok; chain → d2_outercanals02 touch |  |
| rtbr_d2_outercanals02 | ok | loads 2.4 s; save/load ok; 15 shots; transitions: d2_outercanals01 ok, d2_outercanals03 ok; chain → d2_outercanals03 touch |  |
| rtbr_d2_outercanals03 | ok | loads 2.4 s; save/load ok; 14 shots; transitions: d2_eliden ok, d2_outercanals02 ok; chain → d2_eliden input |  |
| rtbr_d2_eliden | ok | loads 17.6 s; save/load ok; 14 shots; transitions: d2_outercanals03 ok; chain → d2_elicollapse script command |  |
| rtbr_d2_elicollapse | ok | loads 7.8 s; save/load ok; 12 shots; transitions: d2_quarrytown_vista ok; chain → d2_quarrytown_vista input |  |
| rtbr_d2_quarrytown_vista | ok | loads 2.3 s; save/load ok; 15 shots; transitions: d2_elicollapse ok, d2_quarrytown01 ok; chain → d2_quarrytown01 input |  |
| rtbr_d2_quarrytown01 | ok | loads 8.1 s; save/load ok; 13 shots; transitions: d2_quarrytown_vista ok, d2_quarrytown02 ok; chain → d2_quarrytown02 input |  |
| rtbr_d2_quarrytown02 | ok | loads 2.7 s; save/load ok; 15 shots; transitions: d2_quarrytown03 ok, d2_quarrytown01 ok; chain → d2_quarrytown03 input |  |
| rtbr_d2_quarrytown03 | ok | loads 5.6 s; save/load ok; 14 shots; transitions: d2_quarrytown02 ok, d2_quarrytown04 ok; chain → d2_quarrytown04 input |  |
| rtbr_d2_quarrytown04 | ok | loads 16.0 s; save/load ok; 13 shots; transitions: d2_quarrytown03 ok, d2_minetown ok; chain → d2_minetown touch |  |
| rtbr_d2_minetown | ok | loads 3.0 s; save/load ok; 15 shots; transitions: d3_wastelandvista ok, d2_quarrytown04 ok; chain → d3_wastelandvista input |  |
| rtbr_d3_wastelandvista | ok | loads 9.9 s; save/load ok; 15 shots; transitions: d3_wasteland01 ok, d2_minetown ok; chain → d3_wasteland01 touch | The 1920x1080 `+map` boot that exited with code 1 on 11-30 07:23 passes 5/5 in guest and native togl on a498cb268 and on the 06:36 snapshot; not reproducible. |
| rtbr_d3_wasteland01 | ok | loads 20.5 s; save/load ok; 14 shots; transitions: d3_wasteland02a ok, d3_wastelandvista ok; chain → d3_wasteland02a touch |  |
| rtbr_d3_wasteland02a | ok | loads 7.7 s; save/load ok; 14 shots; transitions: d3_wasteland02b ok, d3_wasteland01 FAIL; chain → d3_wasteland02b input | Back exit to wasteland01 is disabled in the map (StartDisabled). |
| rtbr_d3_wasteland02b | ok | loads 7.5 s; save/load ok; 15 shots; transitions: d3_antlioncave01 ok, d3_wasteland02a ok; chain → d3_antlioncave01 touch |  |
| rtbr_d3_antlioncave01 | ok | loads 16.3 s; save/load ok; 15 shots; transitions: d3_antlioncave02 ok, d3_wasteland02b ok; chain → d3_antlioncave02 touch |  |
| rtbr_d3_antlioncave02 | ok | loads 3.3 s; save/load ok; 15 shots; transitions: d3_antlioncave01 ok, d3_cave_climax ok; chain → d3_cave_climax touch |  |
| rtbr_d3_cave_climax | ok | loads 3.2 s; save/load ok; 14 shots; transitions: d3_antlioncave02 FAIL, d3_wastelandjeep01 ok; chain → d3_wastelandjeep01 touch | Back exit to antlioncave02 has touch disabled and nothing in the map fires it: unreachable in play. |
| rtbr_d3_wastelandjeep01 | ok | loads 22.0 s; save/load ok; 14 shots; transitions: d3_cave_climax FAIL, d3_wastelandjeep02 ok; chain → d3_wastelandjeep02 touch | Back exit to cave_climax has touch disabled and nothing in the map fires it: unreachable in play. |
| rtbr_d3_wastelandjeep02 | ok | loads 4.6 s; save/load ok; 15 shots; transitions: d3_wastelandjeep01 ok, d3_wasteland_depotyard ok; chain → d3_wasteland_depotyard input |  |
| rtbr_d3_wasteland_depotyard | ok | loads 3.7 s; save/load ok; 13 shots; transitions: d3_wastelandjeep02 ok, d3_wastelanddepot01 ok; chain → d3_wastelanddepot01 input |  |
| rtbr_d3_wastelanddepot01 | ok | loads 19.2 s; save/load ok; 13 shots; transitions: d3_wastelanddepot02 ok, d3_wasteland_depotyard ok; chain → d3_wastelanddepot02 input |  |
| rtbr_d3_wastelanddepot02 | ok | loads 8.4 s; save/load ok; 15 shots; transitions: d3_wastelanddepot01 ok, d3_wastelanddepot03 ok; chain → d3_wastelanddepot03 input |  |
| rtbr_d3_wastelanddepot03 | ok | loads 3.1 s; save/load ok; 15 shots; transitions: d3_wastelandbridge ok, d3_wastelanddepot02 ok; chain → d3_wastelandbridge input |  |
| rtbr_d3_wastelandbridge | ok | loads 17.5 s; save/load ok; 12 shots; transitions: d3_wastelanddepot03 ok; chain end save/reload ok |  |

## Open

- Rendering was judged from the contact sheets only, not frame by frame against Windows.
  `rtbr_d1_underground/view7` is mostly white (a viewpoint looking into a light); not checked
  against a Windows capture.
- The `tour.py` per-map results predate a498cb268 (heap size classes). The campaign run and
  the stress routes used a498cb268; the per-map save/load sweep was not repeated on it.
- The guest engine builds the request-only `exp` and `root_mod` search paths as
  `<base>\<-game>`, and the runner passes `-game` as an absolute path, so both are doubled
  (`…\root\z:\…\root\<mod>\`). Nothing in RTBR requests them; GAME and MOD paths are correct.
