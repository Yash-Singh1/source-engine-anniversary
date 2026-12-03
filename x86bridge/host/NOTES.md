# x86bridge in the native engine process

The native arm64 engine loads a mod's 32-bit Windows `client.dll` and
`server.dll` in process. FEX runs only the mod's code. Records the mod reads
inline live in the engine in their i386 layout inside the guest window
([../docs/native-abi-layouts.md](../docs/native-abi-layouts.md)). The adapter
lane converts interface calls ([../docs/native-abi-adapters.md](../docs/native-abi-adapters.md)).

This is the default for mods that ship only Windows game libraries. The launcher
hand-off to `x86bridge-run` (the 32-bit Windows engine) runs only with
`-x86bridge_guest`. `-x86bridge_inprocess`, which used to select this path, is no
longer needed.

## Pieces

| Where | What |
| --- | --- |
| `public/tier0/guestwindow.h`, `tier0/guestwindow.cpp` | tier0 reserves the 4 GiB window (4 GiB aligned) the first time anything asks for it, before any shared record exists. It owns an arena at guest `0x60000000`–`0x80000000` for engine records, with a size-class allocator (`GuestWindow_Alloc`/`Free`/`Realloc`, zero filled, usable from static constructors) and an interned string pool (`GuestWindow_String`). It also keeps the registry of foreign modules, so every module's copy of tier1 sees the same handles. |
| `public/tier0/gref.h` | `gref<T>` (32-bit window reference), `gstr` (window string), `WindowNew<T>`, and the `I386_LAYOUT_*` static-assert macros. In 32-bit builds `gref<T>` is `T *`. |
| `tier1/interface.cpp` | `Sys_LoadModule` falls back to the `.dll` when no native library exists and the `.dll` is PE32 i386. `Sys_GetFactory` and `Sys_UnloadModule` route foreign handles to tier0. |
| `x86bridge/host/` | `libx86bridge_host.dylib`: core + PE loader. It exports `x86bh_*` ([x86bridge_host.h](x86bridge_host.h)) and the core and loader C APIs (`x86b_*`, `x86bp_*`) for the adapters; FEX and fmt stay private. tier0 `dlopen`s it from tier0's own directory on the first foreign load. |
| `public/tier0/guestheap.h`, `public/tier1/utl_i386.h` | The mod's own heap (installed by the host library from `x86bp_heap_*`) and i386 views of `CUtlMemory`, `CUtlVector` and `CUtlBuffer` that grow mod-owned containers with it. |
| `engine/foreign_game.cpp` | The probe used while no adapters exist (below). |
| `launcher/x86bridge_handoff.cpp` | Hands off only with `-x86bridge_guest`. `waf install` copies `x86bridge/build/libx86bridge_host.dylib` and `libx86bridge_abi.dylib` into `bin/` when they have been built. |

## Start-up order

1. Any static constructor or engine start-up code that calls `GuestWindow_*`
   reserves the window. Nothing else in the process maps there: the
   reservation is `PROT_NONE` and the arena commits 1 MiB at a time.
2. The first PE32 load calls `x86bh_load`. The library looks up tier0's window
   functions with `dlsym(RTLD_DEFAULT)`, calls `x86b_use_window(base)` and
   `x86b_init()`, then `x86b_claim()`s the arena so guest allocations never land
   in it. Without tier0 (standalone tests) the core reserves its own window.
3. `x86bp_init` gets the DLL's directory as the bin directory, the process
   working directory as the guest's current directory, `<cwd>/hl2.exe` as the
   main module path and the process arguments as the Windows command line.
   Guest `ExitProcess` ends the process with `_exit`.
4. `x86bp_load` maps the image and runs TLS callbacks, CRT start-up and
   `DllMain`. Imports from `tier0.dll`, `vstdlib.dll` and `steam_api.dll` bind
   to the PE layer's built-in Source shims, which forward stateless calls to the
   native tier0 symbols now present in the process.

## Factories

`Sys_GetFactory` on a foreign module returns a host-callable
`CreateInterface(const char *, int *)`: one of 32 fixed thunks, each bound to a
module slot. It copies the name into the window, calls the guest factory
(cdecl) and gives a non-null guest object to the adapter registered with
`x86bh_set_factory_adapter(adapter, user)`, which returns the native object.
Without an adapter it logs the raw pointer and fails the lookup.
`x86bh_create_interface_raw` and tier0's `Plat_ForeignCreateInterfaceRaw`
return the raw guest pointer. Other exports are guest addresses only
(`x86bh_export`); they need a typed adapter to be called from host code.

## Probe (milestone)

While `Plat_ForeignFactoriesAdapted()` is false, the engine does not start a
mod whose game DLLs are foreign. After the client (or server) DLL loads, it
loads the other one, calls both factories for `VClient017` and
`ServerGameDLL009`, logs the guest pointers, unloads both, stops the bridge
and shuts down normally with exit code 0.

```
x86bridge: guest window at 0x300000000, engine arena 0x60000000-0x80000000
x86bridge: loaded .../rtbr/bin/client.dll at guest 0x10000000 (DllMain, TLS and CRT start-up done), CreateInterface at 0x10352e60
x86bridge: loaded .../rtbr/bin/server.dll at guest 0x00590000 (DllMain, TLS and CRT start-up done), CreateInterface at 0x00b68050
x86bridge probe: client.dll CreateInterface("VClient017") = guest 0x105f6ac4, return code 0
x86bridge probe: server.dll CreateInterface("ServerGameDLL009") = guest 0x00e75008, return code 0
x86bridge probe: both game interfaces obtained
x86bridge: unloaded server.dll
x86bridge: unloaded client.dll
x86bridge: stopped
```

The material system also finds RTBR's `game_shader_dx6.dll` through the same
fallback. It loads, returns a `ShaderDLL004` guest object, finds no adapter and
unloads. `game_shader_dx9.dll` is Mapbase's and never loads: a native build of it
stands in (Mod shaders, below).

## Testing

Build the library in its own tree (the adapter lane uses `x86bridge/build`):

```sh
cmake -S x86bridge -B /Volumes/Storage/sco/scratch-native-abi/xb-build -G Ninja -DX86B_BUILD_TESTS=OFF
cmake --build /Volumes/Storage/sco/scratch-native-abi/xb-build --target x86bridge_host
python3 ./waf install -o build-arm64 --destdir=/Volumes/Storage/sco/scratch-native-abi/install
ln -sf .../xb-build/libx86bridge_host.dylib .../install/bin/
x86bridge/host/stage_native.py --install .../install --bridge .../xb-build
x86bridge/host/run_native.py --game rtbr --log probe.log -- -x86bridge_inprocess
x86bridge/host/run_native.py --game hl2 --log hl2.log -- +map d1_trainstation_01 +exec x86b_native_map
```

`stage_native.py` builds a game root like `../runner/stage.py`: real
directories with one link per Steam or mod file, with the native launcher,
engine and HL2 game libraries linked from the install. tier0 resolves its own
real path, so the host library must sit in the install's `bin`, not only the
stage's. `run_native.py` holds `rtbr-scratch/game.lock`, injects
`libnofocus.dylib`, uses SDL's dummy audio driver and `-nosound`, and runs the
engine under a sandbox profile that denies writes to the mod and Steam
folders. Screenshots come from the engine's `jpeg` command.

The stage also holds `hl2_complete` (the game dir Steam starts with `-game hl2_complete`:
HL2, Episode One and Episode Two maps in one game), without the player's `config.cfg`,
`videoconfig_mac.cfg` or saves: `run_native.py --game hl2_complete -- +map ep2_outland_01`.
hl2_complete mounts one expansion at a time (hl2, episodic or ep2; the last one comes back at
start-up) and keeps saves in that expansion's `save` folder, as the chapter menu does: start
runs with `+launchmod <expansion>` before `+map` or `+load`. Stages never link the Steam `save`
folders (the player's own saves); `stage.py` removes such links from older stages.
After a `waf install` into the install directory, run `stage_native.py` again: the install
brings back the Steam-loading `libsteam_api.dylib`, and `run_native.py` refuses to start.

`run_native.py --lldb` starts the game as usual and attaches lldb to it;
`libx86bridge_waitdebugger.dylib` (target `x86bridge_waitdebugger`, inserted first) holds the
game before `main()` until lldb is there. lldb used to launch the game itself, and then dyld
failed on the inserted libraries with "file system sandbox blocked open()". That was not the
sandbox-exec profile but macOS privacy control: debugserver starts a launched process as its
own "responsible" process, so TCC asked whether the ad hoc signed `hl2_osx` itself may read the
external volume (Removable Volumes). Each rebuild is a new identity: the request was denied, or
a permission prompt came up on the user's screen. A game started from the terminal app inherits
its access. Never let lldb launch anything stored under `/Volumes` for the same reason.

## Steam: test runs never reach the Steam client

The engine's own `libsteam_api` (`stub_steam/`) loads `steamclient` from the Steam
install. A test run then registered with the user's running Steam client as Half-Life
2 (AppID 220) or the mod (243730); Steam Cloud synced the stage's `config.cfg` through
the client, where the sandbox's write denial cannot see it, and AutoCloud raised
conflicts on the user's real HL2 config. So:

- `stage_native.py` installs `steam_offline.cpp`'s library (target
  `x86bridge_steam_offline`, `build/steam_offline/libsteam_api.dylib`) in the
  install's `bin` and, as a real file, in the stage's `bin`, and deletes
  `steam_appid.txt`. Every init fails and every interface is NULL; nothing is loaded.
- `run_native.py` refuses to start unless every `libsteam_api.dylib` in the stage
  carries the stub's marker (`x86b_offline_steam`), and deletes `steam_appid.txt`
  (the engine writes it) before each run.
- Check after changing either script: Steam's `logs/gameprocess_log.txt` must gain no
  `AppID ... adding PID` line during a run, and nothing may appear under
  `userdata/<id>/<appid>/remote`. Never write anything under the Steam folder.

The mod's own `steam_api.dll` is the PE layer's guest Steam (`pe/steam.cpp`): Steam
running with an offline user who owns nothing, with real interface objects whose vtables
are generated from the Steamworks headers per interface version
([../docs/guest-steam.md](../docs/guest-steam.md)). It never talks to the host's Steam, and
`x86bridge-run` does not link Steam.

`cfg/x86b_native_minute.cfg` (`+map <map> +exec x86b_native_minute`) stays about a minute in
a map; waits count frames, so each shot also prints `status`, whose "connected" column is
the time in the map.

## Running RTBR in process

`run_native.py --game rtbr -- -x86bridge_inprocess +map rtbr_d1_trainstation01`
attaches `libx86bridge_abi.dylib` (the generated adapters) and runs the mod's
`client.dll`/`server.dll` in the engine. The cfgs in `cfg/` drive unattended runs:
`x86b_native_quick` (one shot after the intro fade, which keeps the screen black for
about 5000 ticks), `x86b_native_play` (weapons, movement, firing, save, load, then
the `changelevel_trigger` input to `rtbr_d1_terminal`, as `runner/maptest` does) and
`x86b_perf` (a fixed view for frame statistics, shared with `x86bridge-run`;
`--size 1920x1080`). Evidence of each milestone is in
`/Volumes/Storage/sco/scratch-native-abi/evidence`.

The stage's `rtbr/cfg/config.cfg` is the engine's own and keeps archived cvars:
`mat_queue_mode` must stay `-1` (the queued material system, as `x86bridge-run`
uses) for frame rates to be comparable.

### Mod shaders

RTBR's materials use Mapbase's shaders, built as `SDK_<name>` in its
`game_shader_dx9.dll`, an unmodified Mapbase v7.0 build. The engine reads that file,
recognises Mapbase 7.0 by the default of its `mapbase_version_shaders` ConVar, and loads
`libgame_shader_dx9_mapbase.dylib` (`materialsystem/stdshaders_mapbase`, Mapbase's
open-source shader code built natively) from the engine's `bin`. Mapbase 7.3, used
by Entropy : Zero 2, loads `libgame_shader_dx9_mapbase_73.dylib`. The mod's compiled
`sdk_*.vcs` files match the port's combo headers. Unrecognized versions and
`-nonativemodshaders` use the stock fallback for `SDK_` shaders.

Mapbase also ships `.vcs` files under stock names that override stock ones
(`engine_post_ps20b.vcs` with 8192 combos where the stock `Engine_Post` has 320); with
them the stock shaders drew garbage. So when a mod shader library is a 32-bit module,
the material system exposes `GAME` mounts outside the `MOD` search path as
`NATIVE_SHADERS`, which the shader API searches first. Mapbase's own code reads `sdk_*` and
`depth_of_field_*` files, which only the mod has.

The Shader Editor (`shadereditor_2013.dll`) is never loaded by RTBR's client. Inventory,
details and the comparison with `x86bridge-run`: [../docs/rtbr-shaders.md](../docs/rtbr-shaders.md).

## Lip sync

Faces speak through two engine records the mod keeps in its own layout: the entity's
`CMouthInfo`, which the mixer writes, and the `CSentence` phonemes it reads back through
`IVEngineClient::GetSentence` (`bridge/engine/speech.cpp`, see
[../docs/native-abi-adapters.md](../docs/native-abi-adapters.md)). `cfg/x86b_lipsync.cfg`
(`+map rtbr_d1_terminal`) and `cfg/x86b_lipsync_hl2.cfg` (`--game hl2 +map d1_canals_01`)
spawn a citizen who speaks HL2's `matt_survived.vcd` facing the camera and take 24 shots.
Run them with `--muted-sound`, and with `X86B_DEBUG_SPEECH=1` for the bridge's side (each
sentence copy with its phoneme count, and the mouth's voice sources and their elapsed time).
The game window never has focus, and with `snd_mute_losefocus 1` (the default) the mixer
drops every channel of an inactive game, so speech never advances and no mouth moves, in
native HL2 as well; the cfgs set it to 0.

## Mouse and keyboard

A client built for Windows reads mouse look (`m_rawinput 0`) as the hidden cursor's
distance from the window centre each frame through `vgui::input()->GetCursorPos`, then
puts the cursor back in the centre (`CInput::AccumulateMouse`, `PLATFORM_WINDOWS` path).
The engine pins the hidden cursor to the centre (relative mouse mode), so that read
nothing. While a foreign library is loaded and the cursor is hidden,
`vguimatsurface/Cursor.cpp` keeps a Windows-style cursor instead: the last position set
plus the mouse motion since, counted by its own SDL event watch so `m_rawinput 1`
(`GetRawMouseAccumulators`, the launcher's delta) is untouched. Native clients keep the
old path. RTBR's DLLs import no user32 cursor or key-state functions and no VCR cursor
hooks, so those PE stubs are not on its input path.

`libx86bridge_inputtest.dylib` (`inputtest.c`, target `x86bridge_inputtest`) tests input
without touching the real mouse or keyboard. Pass it with
`X86B_EXTRA_INSERT=x86bridge/build/host/libx86bridge_inputtest.dylib`. It interposes the
engine's SDL cursor calls (warp, relative mode, grab, show, raise) and the CoreGraphics
ones under them so they only record what was asked, and injects SDL motion, button, wheel,
key and focus events on the engine's thread when the console prints `MTCMD=...` (it reads
tier0 spew). `cfg/x86b_input.cfg` runs the look, settings, focus, pause-menu, button, wheel
and key checks; summarise with `x86b_input.py <game>/console.log <run log>`.
`cfg/x86b_input_newgame_rtbr.cfg` (`--size 1920x1200`) starts RTBR as a player does: it
clicks NEW GAME, chapter 2 and "Start new game", then checks mouse look and the pause menu.
(A `map` command from a cfg at the main menu is ignored: `Host_Map_Helper` wants
`src_command`.) The game window never has focus, so the cfgs send `MTCMD=focus,1` first
(a window event inside the process only). sdl2-compat drops the integer `y` of a pushed
SDL2 wheel event; the library restores it from `preciseY` on the way to the engine.

Native HL2 and RTBR give the same numbers at sensitivity 3 (1000 counts of yaw, 300 of
pitch): yaw -66, pitch +19.8, `m_pitch -0.022` -19.8, `sensitivity 1` -22, 400 counts in
one frame -26.4, 1500 in one frame -99, `m_filter 1` -66, `m_customaccel 1` -74.8,
`m_rawinput 1` -66 (and -19.8 inverted), `joystick 1` -66, no turn while unfocused or with
the pause menu open, -66 again after.

## Map tests

`runner/maptest` drives this path with `MAPTEST_NATIVE=1` (stage from `stage_native.py`):
`chain.py` plays the whole campaign in one process, `tour.py` every map (shots, save and
load, every changelevel), `tour.py --fresh-load` loads each tour save in a process that did
not make it. Results: [../docs/rtbr-native-map-status.md](../docs/rtbr-native-map-status.md).
`MAPTEST_LLDB=1` (with `MAPTEST_LLDB_PRE` breakpoints and `MAPTEST_LLDB_CMDS` for the stop)
runs the game under lldb; a host fault prints registers and the vtable each one points at.

`map_sweep.py` loads each map of a list in its own run (play, save, load, then
`changelevel2` to the next map with its landmark) and writes `results.tsv`. The console
command keeps the player's offset from the old landmark, wherever the player stands, so the
shot after the transition can be black (outside the new map) without anything being wrong.

### Entropy : Zero 2 messages that are the mod's own

Checked against EZ2's source (github.com/entropy-zero/source-sdk-2013) and the save bytes;
Windows prints them too:

- `Expected CAI_BehaviorBase found (null) ( raw 'CAI_FollowBehavior' )! ... save file is
  suspect` after a load or transition (six for the soldier in ez2_c1_1). Some EZ2 soldiers carry two
  behaviors with the same datamap name (Standoff, Follow, FuncTank twice in one saved list).
  `CAI_BehaviorBase::RestoreBehaviors` restores every behavior whose name matches an item, so
  the second one reads past the item into the next item's header; `ReadFields` warns, rewinds,
  and `EndBlock` puts the reader back. The guest stack under the message
  (`X86B_STACK_ON_MSG`) is the plain `RestoreBehaviors` path, and the data is well formed.
- `ERROR: LoadSchd (CAI_SurrenderBehavior): ... Unknown condition COND_HEAR_SPOOKY!`: EZ2's
  surrender schedule names a condition the SDK never registers (`ai_condition.cpp` has no
  `COND_HEAR_SPOOKY`). A `DevMsg`.

### Entropy : Zero 2 bugs the bridge has to tolerate

- Mapbase's `Mapbase_GetChapterMaps` (every `LevelInit`, through `UpdateChapterRestrictions`)
  writes 4 bytes past its chapter vector (`sizeof(MODCHAPTER)` for a 64-byte name). Windows
  heap blocks always have room after them; the guest heap now does too (`BlockSlack`,
  [../pe/NOTES.md](../pe/NOTES.md)). Before, `ez2_bg_night_alpha` faulted at
  server.dll+0x6a20c9 (`strncpy` padding) when the block ended a heap region.
- `game_text` writes up to 512 bytes into the engine's `__NETMESSAGE__` text record
  (`client_textmessage_t`, [../docs/native-abi-layouts.md](../docs/native-abi-layouts.md)).
  `at05_coldsignal`'s intro text overwrote the arena and the exit aborted in
  `GuestWindow_Free` from `ConVar::~ConVar` (`gl_batch_vis`); the text did not show either.

## Next

- See the open list in [../docs/rtbr-native-map-status.md](../docs/rtbr-native-map-status.md).
