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
modules the engine stands behind (tier0, vstdlib, GameUI and an offline `steam_api.dll`,
`pe/steam.cpp`) as generated DLLs. `core/` embeds FEXCore (`../thirdparty-fex`, patched by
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
Wine in the calling thread with the window as the 32-bit address space, installs no signal
handlers and runs no wineboot; host threads join through `__wine_embed_attach_thread`;
callbacks and APCs call the guest directly. 32-bit images and allocations go into the window
(`virtual.c`), and the WoW64 thunks convert guest pointers through it. The core keeps 4 GiB
of `PROT_NONE` on each side of the window (`x86b_reserve_window`): FEX forms window base +
register + displacement without wrapping at 32 bits, so a fault there becomes a guest access
violation at the wrapped address.

`libx86bwine.dylib` (`wine/`, LGPL, replaceable) holds Wine's WoW64 thunks built as Unix code
and the WoW64 CPU backend over the core (`wine/cpu.c`, after FEX's WOW64 frontend): the
`BTCpu*` functions, the system call and Unix call gates, and the `x86b_system` provider that
gives the core Wine's memory map, thread attach and exception dispatch. The core reaches
Wine only through that provider; `libx86bwine` finds the core's `x86b_*` in the process.
`x86bhost.exe` (`wine/exe/`) is the process's main image. Wine makes its prefix on first use
(`WINEPREFIX`, else `~/Library/Application Support/x86bridge/wine`); the generated DLLs are
written to its `x86bridge/` folder before any mod DLL loads.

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
- **Every thread may cross both ways.** A host thread becomes a Wine thread (its TEB, guest
  stack and `LdrInitializeThunk`) on first entry. Join guest-using threads before shutdown.
- **Exceptions never cross.** g2h stubs catch native C++ exceptions, log them and return 0;
  guest exceptions go to Wine's SEH, and `x86b_call` pushes a boundary frame that stops any
  that would unwind past it.
- **x87 runs on native doubles.** Windows runs x87 at 53-bit precision; FEX's reduced
  precision mode matches it and is much faster than 80-bit emulation.
- **The guest never talks to Steam.** `pe/steam.cpp` answers as "Steam running, user offline,
  owns nothing" with vtables generated by `bridge/codegen/steam/regen.sh`. Test runs use the
  offline host stub (`host/steam_offline.cpp`) in place of the engine's `libsteam_api`.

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
configure builds it in `X86B_WINE_BUILD` (`--enable-archs=i386,aarch64`, MinGW for the PE
side) and the build target `x86b_wine_build` rebuilds it. The tests run Wine in
`build/wineprefix`; `tests/wine_tests.cpp` covers Win32, SEH, delay imports and the generated
DLLs without the engine.

Regenerate the adapters after a `public/` header change (`X86B_GUEST_SDK` is the Mapbase v7.0
`sp/src`, `X86B_MINGW_INCLUDE` the i686 MinGW headers); review `bridge/generated/coverage.txt` in the diff:

```sh
x86bridge/bridge/codegen/regen.sh          # SDK adapters -> bridge/generated
x86bridge/bridge/codegen/regen.sh test     # test interfaces -> bridge/tests/generated
x86bridge/bridge/codegen/regen.sh audit    # SDK crossing inventory -> build/bridge-codegen/audit
x86bridge/bridge/codegen/steam/regen.sh    # guest Steam tables -> pe/steam_abi.inc
```

Background game run (never takes focus or sound; waits while the player's game runs):

```sh
python3 x86bridge/host/stage_native.py --install <scratch install> --bridge x86bridge/build \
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
