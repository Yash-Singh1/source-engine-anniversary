# x86bridge

The native arm64 macOS engine runs Source SDK 2013 Singleplayer mods that ship only 32-bit
Windows `bin/client.dll` and `bin/server.dll` (Raising the Bar: Redux 3.1, Entropy : Zero 2)
without recompiling them.

## Architecture

The launcher adds `-x86bridge` when the `-game` directory has `bin/client.dll` and no native
client (`launcher/gamelink.cpp`). The engine's only hook is `tier1/interface.cpp`: with that
switch, when `Sys_LoadModule` finds no native library but a `.dll`, it dlopens
`libx86bridge_host.dylib` from its own directory and hands the module to `x86bh_load`;
`Sys_UnloadModule` and `Sys_GetFactory` pass the bridge's handles to `x86bh_unload` and
`x86bh_factory`. The host library (`host/`) reserves a 4 GiB guest window at a 4 GiB-aligned
host address B, so guest address g is host address B + g (`host/guestwindow.cpp`, which also
owns the bridge's arena for window copies), and loads `libx86bridge_abi.dylib` (the
generated adapters, `bridge/`) from its own directory. The engine's support for such mods
(native Mapbase shaders standing in for the mod's shader DLL, a stock shader library with
SDK 2013 combo layouts for mods shipping SDK 2013 shaders, SDK 2013 scheme keys, Windows font
substitution, the Windows cursor, Bink video, standalone content paths, the legacy menu title) checks the same
switch, so other games run unchanged. Wine owns the window: its i386 DLLs and loader, its
`ntdll.so` and `win32u.so`, and an unmodified `wineserver` run the guest process inside the
engine's (see Wine below). `pe/` loads the mod's DLLs through Wine's loader and provides the
modules the engine stands behind (tier0, vstdlib, GameUI) as generated DLLs. `core/` embeds FEXCore (`../thirdparty-fex`, patched by
`core/patches/` on configure), which runs only the mod's i386 code. Every C++ interface call between engine and
mod goes through a generated adapter: a guest proxy (g2h) is an MSVC-layout object in the
window whose vftable entries are host stubs, and a host proxy (h2g) is a native subclass of
the host interface whose overrides call the guest method with `x86b_call`. The records the
mod reads inline, with no call to intercept, reach it as bridge-owned window copies, twins
or aliases; the engine keeps its own native records.

```
native engine (arm64)  <-- bridge/ adapters + window copies of records -->  mod client/server.dll
  tier1 Sys_LoadModule -- host/ (x86bh_*, window) -- pe/ (x86bp_*) -- Wine (i386 DLLs, ntdll.so)
                                                     core/ FEXCore (i386) <-- wine/ libx86bwine (WoW64)
```

## Wine

The guest is a Wine WoW64 process embedded in the engine's: there is no 64-bit PE side and no
Wine loader process. `wine/patches/` (applied to the Wine checkout on configure, pinned at
`wine-12.0-rc2`) adds the embedded mode (`include/wine/embed.h`): `__wine_embed_init` starts
Wine in the calling thread with the window as the 32-bit address space and runs no wineboot;
host threads join through `__wine_embed_attach_thread`; callbacks and APCs call the guest
directly. 32-bit images and allocations go into the window (`virtual.c`), and the WoW64 thunks
convert guest pointers through it. The core keeps 4 GiB of `PROT_NONE` on each side of the
window (`x86b_reserve_window`): FEX folds displacements up to 16 KiB into the host address
without wrapping at 32 bits, so a fault there becomes a guest access violation at the wrapped
address. Wrapping in FEX would cost an add on most guest memory accesses, and Windows never
maps the ends of the 32-bit space, so the fault is what a Windows process gets too.

The engine owns the window and the main thread. The process runs on Wine's service window
station (`__wineservice_winstation`, as Wine's services do): no explorer, the null user
driver, no Cocoa. GDI fonts come from FreeType 2.11 (`../thirdparty/freetype`, built beside
`win32u.so`, which dlopens it), sound from `winecoreaudio.drv`. `GetModuleFileName(NULL)` is
the game's `hl2.exe`. Wine handles only the server's signals, for its own threads: SIGUSR1
(system APCs such as async socket I/O, suspends) and SIGQUIT, which the server sends a thread
it ends. A thread the guest created stops at once (`x86b_interrupt`): in the JIT as FEX stops
a thread, after the regions FEX defers signals in, in a sleep, or when the host call it is in
returns (host code that holds nothing calls the guest with `x86b_call_interruptible`), and
`TerminateThread` returns once it has stopped. A host thread ends at its next server request.
The wineserver it starts inherits
none of the engine's files. At exit (`x86bp_shutdown`, from the host's `atexit`, without the
adapters' transition hook, whose state is destroyed by then) the guest threads end first,
through the server like `TerminateThread`, then `LdrShutdownProcess` detaches the DLLs.

`libx86bwine.dylib` (`wine/`, LGPL, replaceable) holds Wine's WoW64 thunks built as Unix code
and the WoW64 CPU backend over the core (`wine/cpu.c`, after FEX's WOW64 frontend): the
`BTCpu*` functions, the system call and Unix call gates, and the `x86b_system` provider that
gives the core Wine's memory map, thread attach and exception dispatch. The core reaches
Wine only through that provider; `libx86bwine` finds the core's `x86b_*` in the process.
`x86bhost.exe` (`wine/exe/`) is the process's main image.

Everything Wine is in `x86bwine/` beside the bridge libraries, replaceable as a whole (LGPL;
`notices/` has the licenses, our patches and the source): `libx86bwine.dylib`,
`x86bhost.exe`, and Wine's own installed layout (`bin/wineserver`, `lib/wine/{i386-windows,
aarch64-unix}`, `share/wine/{nls,fonts}`) that `wine/runtime.py` picks from the build tree:
the DLLs in `wine/runtime.list` and their imports, stripped. `prefix/` is a registry made at
build time with Wine's `wine.inf` (`pe/prefix.cpp`, `wine/prefix.inf`); a new `WINEPREFIX`
(else `~/Library/Application Support/x86bridge/wine`) starts as a copy of it. The generated
DLLs are written to the prefix's `x86bridge/` folder before any mod DLL loads.

## Invariants a change must respect

- **Slots come only from the guest layout.** `abidump` reads each method's vftable slot from
  clang's MSVC layout of the Mapbase v7.0 headers (i686). Host methods are matched by name
  and signature; the host slot number is never used. Change a `public/` interface header and
  regenerate.
- **One identity registry.** `(host address, interface) -> guest` and back, registered under
  every bridged base at its subobject offset. Wrapping a pointer twice gives the same proxy;
  a proxy passed back unwraps to the original object.
- **Client and server share one guest heap.** The mod frees objects without telling the
  engine, so a guest address comes back as another class. A host proxy remembers the guest
  vfptr and interface it was made for, and a lookup that finds them changed replaces it.
- **Never hold a host proxy across retire or bury.** `retire_native` / `retire_guest` (after
  methods annotated `retire`, or when engine code learns of a death) and replacement on
  address reuse move proxies to the graveyard. A buried proxy forwards calls for its grace
  period (10 s, `X86B_GRAVEYARD_MS`) and is then deleted without the guest destructor. The
  proxy guard gives every dead proxy a trap vtable and keeps freed ones in a quarantine
  (`X86B_PROXY_QUARANTINE`, default 16384), so a stale native pointer produces a fault report
  naming the interface and retirement instead of a use-after-free. Engine caches that keep a
  proxy must drop it when the object dies, not rely on the guard.
- **Engine records the mod reads inline have a bridge-owned i386 copy.** The adapters hand
  the mod a window copy and the engine keeps its native record (`bridge/engine/`:
  `CGlobalVars` in `globals.cpp`, `ConVar` and `ConCommand` in `convars.cpp`). The core's
  transition hook (`x86b_set_transition_hook`, `sync.cpp`) runs when guest code starts or
  resumes and when it stops; only synced stubs (the adapters) count, not the tier0 or Steam stubs. On
  the game thread (the one that first hands out the globals) it copies the globals host to
  guest and back; pointer fields convert when one side changed them, string contents are
  compared at the outermost call, and the save data record while both sides hold one.
  Engine cvars get a window body that the engine's
  global change callback and every crossing refresh. The mod's own cvars stay guest objects:
  the engine registers a native shadow whose value setters run the mod's code and which is
  refreshed whenever the mod's object crosses (its tier1 reports changes through
  `ICvar::CallGlobalChangeCallbacks`). `FCVAR_NEVER_AS_STRING` cvars skip that callback and
  are copied at outermost calls into the mod's top-level interfaces (`IServerGameDLL`,
  `IServerGameClients`, `IServerGameEnts`, `IBaseClientDLL`; `sync.cpp` finds their methods).
- **The mod's edicts are a window copy of the engine's** (`edicts.cpp`): the edict array
  (mod code indexes it with the i386 stride), the change accessors and
  `CSharedEdictChangeInfo`. Both sides merge against the state they last agreed on (flags bit
  by bit, otherwise the side that changed a field wins; the guest on conflict). The whole
  array merges on entry to and return from an outermost call into the server's top-level
  interfaces, and one edict whenever
  it crosses and when that call returns. `m_pUnk` and `m_pNetworkable` hold guest objects on
  the guest side and their host proxies on the native side. Send-table proxies move the
  encoded base from the host proxy to the guest entity (`datatables.cpp`), and the proxies
  cache `GetServerClass` per object until the edict's serial number changes.
- **Records the engine hands out by pointer are twins or aliases.** `CPlayerState` and
  `PVSInfo_t` get a window twin per native record (`records.cpp`); the engine's changes are
  copied in when the host stub that handed the record over returns (guest code the engine calls
  meanwhile sees the old record). Save memory (`SaveAllocMemory` and the
  `CSaveRestoreData` buffers) is mapped into the window with `mach_vm_remap` (`runtime/aliases.cpp`),
  so both sides write the same bytes. The engine's own `Save/ReadFields` on mod tables run
  on a window copy with the native field offsets (`runtime/datamap_conv.cpp`). Entity
  handles cross as their 32-bit value. Mouth records (`speech.cpp`) get native twins whose
  writes go back at the next `GetMouth` and when the game thread next runs guest code.
- **Engine memory the mod reads by address is aliased or copied, never moved.** The dlight
  arrays are aliased. Studio headers, vertex files and anim blocks are window copies made on
  first crossing and validated on every crossing (`runtime/modeldata.cpp`); sprite storage,
  surface data, string table user data (also what the mod's change callbacks get), world-list
  leaves and frame-unlock counters are
  window copies refreshed when they cross or when guest code resumes; a static prop's render
  handle is a cell copied back when the mod returns (`runtime/engine_refs.cpp`). Message
  writers go back at `MessageEnd`, class IDs at the mod's top-level calls.
- **Records the mod owns are read in place through i386 views.** `datamap_t`, `SendTable`,
  `CUtlVector`, `CUtlBuffer`, ...: the converters read the mod's layout and grow its
  containers from its own heap (`bridge/runtime/utl_i386.h`, `GuestHeap_*`). Each view has
  `static_assert`s on its i386 size and field offsets; a field change must keep them.
- **A mod's own shader library runs like its game DLLs** for the shaders no native build
  stands in for (all of them, or those a mod added to Mapbase): the material system loads `game_shader_dx*.dll` through `Sys_LoadModule` and drives its
  `IShaderDLLInternal` and `IShader` objects with the native shader API. A shader's parameter
  array crosses as guest proxies of the material's variables, whose values are copied into
  the proxies (shaders read them inline) when handed over and after a call that may change
  them. The shader's per-material state is its own object behind a native stand-in
  (`runtime/shader_conv.cpp`), and its command buffers are rewritten into the host layout. The
  material system's settings (`MaterialSystem_Config_t`, the same layout in both ABIs) reach
  it as a window alias of the engine's record (`factory-record` in `annotations.txt`).
- **Every thread may cross both ways.** A host thread becomes a Wine thread (its TEB, guest
  stack and `LdrInitializeThunk`) on first entry. Join guest-using threads before shutdown.
- **Exceptions never cross.** g2h stubs catch native C++ exceptions, log them and return 0;
  guest exceptions go to Wine's SEH, and `x86b_call` pushes a boundary frame that stops any
  that would unwind past it.
- **x87 runs on native doubles.** Windows runs x87 at 53-bit precision; FEX's reduced
  precision mode matches it and is much faster than 80-bit emulation.
- **The guest reaches Steam as under Proton** (`pe/steamclient.cpp`). The mod's own Windows
  `steam_api.dll` loads `steamclient.dll` (`wine/steamclient/`, forwarding to lsteamclient as
  Steam's legacycompat one does) through the `ActiveProcess` registry values; lsteamclient,
  Proton's with NotProton's macOS port over it (`wine/lsteamclient/`, built in the Wine tree),
  converts to Steam for Mac's `steamclient.dylib` in `STEAM_COMPAT_CLIENT_INSTALL_PATH`, which
  the engine's `libsteam_api` also uses on its own pipe. A game with no `steam_api.dll` gets a
  generated one that behaves as Windows without Steam. Test runs never load Steam's client:
  the engine gets the offline stub (`host/steam_offline.cpp`) and the guest the test double
  `tests/steam/steamclient.cpp` (`run_native.py` sets it).

## Commands

Build (arm64, Apple Clang, Homebrew LLVM for the test fixtures and the generator):

```sh
./waf configure -T release --prefix= --build-games=hl2_complete -o build-arm64
./waf build -j8 && ./waf install --destdir <scratch install>
cmake -S x86bridge -B x86bridge/build -G Ninja -DCMAKE_BUILD_TYPE=Release   # needs build-arm64
cmake --build x86bridge/build && ctest --test-dir x86bridge/build
```

`../thirdparty-fex` is the Zagrios FEX Darwin fork at
`2a1728358a7025f7e0b016c01de039bd9614952e` with the External/fmt, xxhash, unordered_dense
and range-v3 submodules. `X86B_WINE_SOURCE` is a Wine checkout at `wine-12.0-rc2`; the first
build configures and builds it in `X86B_WINE_BUILD` (`--enable-archs=i386,aarch64`, MinGW for
the PE side, `llvm-dlltool` from Homebrew LLVM) for macOS 15, like the engine.
Configuring downloads Proton at `X86B_PROTON_COMMIT` (into `build/proton`) and
`wine/lsteamclient/assemble.py` puts its lsteamclient, with the files copied from NotProton
(`wine/lsteamclient/notproton`) over it, in the checkout's `dlls/lsteamclient`, which
`wine/patches` registers with configure. The tests run
Wine in `build/wineprefix`, made fresh from the template by the first test; `tests/wine_tests.cpp` covers Win32, SEH, delay imports and the generated
DLLs without the engine.

Regenerate the adapters after a `public/` header change (`X86B_GUEST_SDK` is the Mapbase v7.0
`sp/src`, `X86B_MINGW_INCLUDE` the i686 MinGW headers); review `bridge/generated/coverage.txt` in the diff:

```sh
x86bridge/bridge/codegen/regen.sh          # SDK adapters -> bridge/generated
x86bridge/bridge/codegen/regen.sh test     # test interfaces -> bridge/tests/generated
x86bridge/bridge/codegen/regen.sh audit    # SDK crossing inventory -> build/bridge-codegen/audit
```

Background game run (never takes focus or sound; waits while the player's game runs). With
`--tool` the stage runs what players get, the tool `steam_play.py install` writes; `--install`
takes the libraries from a `waf install` and the bridge build instead. The run's Wine prefix is
`<stage>/wineprefix`.

```sh
python3 x86bridge/host/steam_play.py install --build <scratch install> --bridge x86bridge/build \
    --tools <scratch>/tools
python3 x86bridge/host/stage_native.py --tool <scratch>/tools/source_native --bridge x86bridge/build \
    --stage <scratch>/stage [--mod <mod dir> --mod-name rtbr]
python3 x86bridge/host/run_native.py --root <scratch>/stage/root --game rtbr \
    --muted-sound x86bridge/build/host/libx86bridge_mute.dylib --timeout 300 --log run.log \
    -- +map rtbr_d1_trainstation01 +exec x86b_native_quick
```

`host/cfg/` holds the test cfgs, `host/map_sweep.py` loads every map of a mod, and
`maptest/` runs the ABI-guard scenarios (`abiguard.py`, summarised by
`bridge/codegen/abi_guard_report.py`) and RTBR map tours (`tour.py`, `MAPTEST_STAGE`).

Diagnostics: fault reports go to `~/Library/Logs/x86bridge/` (`X86B_CRASH_LOG_DIR`);
`X86B_ABI_GUARD=<dir>` makes wrong opaque, count and field-copy guesses fault and counts
crossings; `X86B_TRACE=<substring>`, `X86B_CALL_STATS=<s>`, `X86B_FRAME_STATS=<s>`,
`X86B_STACK_ON_MSG=<text>`, `X86BP_TRACE` (tier0 methods), `WINEDEBUG` and `X86B_DEBUG_*` log their
subsystems; `run_native.py --lldb` attaches lldb as the game starts.
