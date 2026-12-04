# x86bridge-run: boot the guest engine

`x86bridge-run` starts the PE32 engine from `guest-build/` on the macOS main
thread and gives it the mod's Windows DLLs.

## Playing a Windows-only mod

Install the mod as on Windows, in `sourcemods/` or any folder, and start it with
the native launcher from the Half-Life 2 directory:

```sh
./hl2_launcher -game /path/to/sourcemods/mymod
```

Adding `-game <path>` to Half-Life 2's launch options in Steam reaches the same
code, since the last `-game` wins. Nothing else is needed: the launcher sees
Windows game libraries and execs `x86bridge-run`.

The first run creates the mod's stage, where its saves and settings are kept:
`~/Library/Application Support/x86bridge/<mod folder, at most 20 bytes>-<hash of its path>/root/<mod folder>`.
Nothing is written into the mod or Half-Life 2 folders. Moving the mod folder
gives it a new stage; copy `save/` and `cfg/` across to keep them. Saves that the
mod folder already holds are copied into a new stage.

| Launcher option | Environment | Meaning |
| --- | --- | --- |
| `-x86bridge_hl2 <dir>` | `X86B_HL2_ROOT` | Half-Life 2 content. Default: where the native game reads it (`-basedir`, or the launcher's directory). |
| `-x86bridge_stage <dir>` | `X86B_STAGE_ROOT` | The option names this mod's stage; the variable names the folder that holds all stages. |
| `-x86bridge_guest` | | Hand the mod to `x86bridge-run`. Without it the native engine runs the mod's DLLs in process ([../host/NOTES.md](../host/NOTES.md)). |
| `-nox86bridge` | | Load the mod natively. |
| | `X86B_RUNNER`, `X86B_GUEST` | Another runner or guest engine build. |
| | `X86B_TOGL=guest` | The guest renderer instead of the native one. |
| | `X86B_NO_DIALOG=1` | Report start failures on stderr only (unattended runs). |

Other arguments go to the guest engine, apart from `-steam` (it has no Steam
connection). `-novid` is added.

### Detection (`../../launcher/x86bridge_handoff.cpp`)

The launcher reads the `-game` directory's `gameinfo.txt` and resolves its
`GameBin` search paths as the file system does. It hands off when a `GameBin`
directory inside the mod folder holds a PE32 `client.dll` or `server.dll`, and
none there holds an arm64 `client.dylib`, `server.dylib` or their `lib` forms.
Libraries listed from other games (`episodic/bin`) do not count. Mods with native
libraries, content mods and Half-Life 2's own games start natively. An x86-only
Mac library does not count as native.

A failure inside the guest engine after it starts is reported on stderr and in
`~/Library/Logs/x86bridge/<mod>-<date>-<time>-<pid>.log` (newest 10 kept;
`X86B_CRASH_LOG_DIR` overrides the folder).

## Building and installing

```sh
python3 ./waf build                                  # the native engine, as usual
cmake -S x86bridge -B x86bridge/build -G Ninja \
    -DX86B_NATIVE_SOURCE_BUILD="$PWD/build"          # your waf output directory
cmake --build x86bridge/build
python3 x86bridge/guest-build/build.py               # see ../guest-build/NOTES.md
python3 ./waf install --destdir="<Half-Life 2 directory>"
```

`waf install` copies `x86bridge/build/x86bridge-run` and `guest-build/out` to
`bin/x86bridge/` (`guest/` below it) when both exist. Without them the install is
unchanged and the launcher says what is missing. `X86B_NATIVE_SOURCE_BUILD`
selects the native renderer; the guest one works without it and is about a third
slower. The installed runner uses the `tier0` and `vstdlib` in `bin/`, and the
same Homebrew SDL2 as the engine.

Tests, neither of which starts the game:

```sh
ctest --test-dir x86bridge/build -R runner_stage     # staging, on fake trees
x86bridge/runner/test_handoff.py <waf install directory> --mod <Windows-only mod>
```

## Running the bridge by hand

```
x86bridge-run [options] --mod <mod directory> --hl2 <Half-Life 2> [--] [engine arguments]
x86bridge-run [options] <game root> -game <mod directory> [engine arguments]
  --stage <dir>         --mod: this stage instead of the per-mod default
  --mod-name <name>     --mod: staged directory name (default: the mod folder's)
  --engine <dir>        --mod: guest build (default: guest/ or ../guest-build/out)
  --fresh               --mod: rebuild the stage, dropping saves and configs
  --stage-only          --mod: prepare the stage, print its root and exit
  --alert               also show start failures in a dialog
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

`--mod` (`stage.cpp`) builds `<stage>/root`, and refreshes it on every start,
with the mod and Half-Life 2 folders write-protected.

- `hl2.exe` and `bin` link into the guest build.
- `hl2`, `episodic`, `ep2`, `platform` and any other Half-Life 2 directory that
  `gameinfo.txt` names are real directories with one link per file. Files the
  engine rewrites (`cfg`, sound caches) are copies.
- The mod directory links the large content. `cfg`, `save`, `screenshots`,
  `custom`, `maps`, node graphs, `mapbase` and the directories that receive new
  files are real; configs, saves, node graphs and sound caches are copies.

A refresh keeps existing copies, so saves and configs survive, and drops links
to files a mod update removed. `--fresh` rebuilds the root.

`stage.py` builds the same layout for development, in
`/Volumes/Storage/sco/mods/rtbr-stage/root`, and also copies the scripts in
`cfg/`. `test_stage.py` compares the two on fake trees (`ctest -R runner_stage`).

```sh
python3 x86bridge/runner/stage.py
x86bridge/runner/run-rtbr.sh +map rtbr_d1_intro
```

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

`MAPTEST_NATIVE=1` runs the same tools on the native engine with the mod's DLLs in
process (`../host/run_native.py -x86bridge_inprocess`, stage `MAPTEST_NATIVE_STAGE`,
default `/Volumes/Storage/sco/scratch-native-abi/stage` from `../host/stage_native.py`).
The session holds the game lock and tells `run_native.py` so (`X86B_GAME_LOCK_HELD=1`);
a hang kills the whole process group. `tour.py --fresh-load` loads each map's save from
an earlier tour in a process that did not make it. The native report is
`../docs/rtbr-native-map-status.md`.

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
