# x86bridge-run: boot the guest engine

`x86bridge-run` starts the PE32 engine from `guest-build/` on the macOS main
thread and gives it the mod's Windows DLLs.

```sh
cmake -S x86bridge -B x86bridge/build -G Ninja && cmake --build x86bridge/build
python3 x86bridge/guest-build/build.py
python3 x86bridge/runner/stage.py
x86bridge/runner/run-rtbr.sh +map rtbr_d1_intro
```

```
x86bridge-run [options] <game root> -game <mod directory> [engine arguments]
  --background          unattended run (see platform/NOTES.md)
  --deny-write <dir>    every write beneath <dir> fails (Seatbelt, repeatable)
  --require-image <s>   refuse to start unless a loaded dylib path contains <s>
  --profile <file>      sample guest and host CPU time into <file>
  --timeout <seconds>   end the process after this long
```

The game root holds `hl2.exe` and `bin/` beside the content folders. Engine
arguments pass through to the Windows command line; the `-game` directory is
given as a host path. With `--background`, fatal host signals end the process
with a stack trace instead of raising a crash report dialog.

## Staging

`stage.py` builds `/Volumes/Storage/sco/mods/rtbr-stage/root` so nothing is
written into the mod or Steam folders.

- `hl2.exe` and `bin` link into `guest-build/out`.
- `hl2`, `episodic`, `ep2` and `platform` are real directories with one link per
  Steam file. Files the engine rewrites (`cfg`, sound caches) are copies.
- `rtbr` links the large mod content. `cfg`, `save`, `screenshots`, `custom`,
  `maps`, node graphs, `mapbase` and the directories that receive new files are
  real.

`--fresh` rebuilds the root and drops saves and configs. `run-rtbr.sh` also
passes `--deny-write` for both source folders.

## Background test runs

`run-rtbr.sh` is for a Mac that is in use: it refuses to run without
`libnofocus.dylib` (invisible, click-through, never activating windows), uses
`--background`, a silent audio driver, `-nosound` and a 1280x720 window.
`RTBR_WIDTH` and `RTBR_HEIGHT` set the window size. `RTBR_TIMEOUT`,
`X86B_RUNNER_OPTS` and `RTBR_SOUND=1` (engine audio running on the silent
driver) also apply. The engine's output goes to stderr and
`rtbr/console.log` in the stage.

Drive a run from a cfg in the staged `rtbr/cfg`; `stage.py` copies the scripts in
`cfg/` there (`x86b_menu`, `x86b_map`). A `wait` counts command ticks, roughly
frames, and delays only the rest of its own line, so chain aliases:

```
engine_no_focus_sleep 0
alias s_end "quit"
alias s_b "wait 600; jpeg shot_b; wait 5; s_end"
alias s_a "wait 200; jpeg shot_a; wait 5; s_b"
s_a
```

Screenshots land in `rtbr/screenshots`.

## Map tests

`maptest/` drives `run-rtbr.sh` runs from the host: the game polls
`cfg/x86b/c<n>.cfg` through a self-redefining alias, so Python sends one console
batch at a time and reads the reply from `console.log` (`session.py`). A small
VScript file in the stage's `custom/` reports the map, player state and
changelevel triggers. Each session holds `rtbr-scratch/game.lock`, uses its own
stage (`MAPTEST_STAGE`) and a copied build (`MAPTEST_SNAPSHOT`), sets
`X86BP_TRACE_SEH=1` and records the frontmost application.

```sh
x86bridge/runner/maptest/tour.py                 # every map: shots, save/load, transitions
x86bridge/runner/maptest/tour.py --transitions-only MAP:DESTINATION
x86bridge/runner/maptest/natural.py MAP --fire 'ent_fire relay Trigger'
x86bridge/runner/maptest/menu.py                 # dialogs, chapters, saves, video options
x86bridge/runner/maptest/chain.py                # the whole campaign in one process
x86bridge/runner/maptest/probe.py MAP script.txt # a scripted experiment
x86bridge/runner/maptest/analyze.py --assets     # missing files against every search path
x86bridge/runner/maptest/report.py               # status lines and chapter contact sheets
```

Driver rules that matter: `sv_cheats` is re-asserted after every load; a refused
changelevel latches its trigger, so each attempt starts from a save; a noclip
player does not touch a changelevel; an input outside the trigger_transition
volume (or the landmark's PVS) is refused. The report is
`../docs/rtbr-map-status.md`.

## Measuring

The profiler's sampler adds enough load to lower the frame rate, so measure frame
rates and take profiles in separate runs. Other GPU and CPU work on the machine
shows up in both.

```sh
X86B_FRAME_STATS=5 X86B_RUNNER_OPTS='--profile /path/run.prof' \
    x86bridge/runner/run-rtbr.sh +map rtbr_d1_intro +exec x86b_map
x86bridge/runner/profile-report.py /path/run.prof --after 70
```
