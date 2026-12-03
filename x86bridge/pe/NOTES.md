# PE32 loader and Win32 shim

Initialize the core with `x86b_init()`, then call `x86bp_init()` before
starting any guest worker threads. Set `bin_directory` to the mod's binary
directory. The main executable path and Windows command line are configurable.
Use `x86bp_load()`, `x86bp_proc()` and `x86bp_free()` for module lifetime.
Link the `x86bridge_pe` CMake target as a subdirectory after the core target.
The shell runners also build directly against the core archive. Join all
guest workers, call `x86bp_shutdown()`, then call `x86b_shutdown()`.

## Headless verification

The fake core and FEX both loaded the six shipped game DLLs in one process
with zero missing static imports. The fake core checked that the first image
used 0x10000000, later images relocated, and static TLS templates were copied
into distinct guest slots. The loader's full per-image audit is in
[imports.tsv](imports.tsv). The generator compares it against
`llvm-readobj --coff-imports` and preserves Winsock ordinals.

| DLL | Resolved | Stubbed | Missing | Interface returned after process attach |
| --- | ---: | ---: | ---: | --- |
| client.dll | 193 | 26 | 0 | VClient017 |
| server.dll | 187 | 22 | 0 | ServerGameDLL009 |
| game_shader_dx9.dll | 68 | 3 | 0 | ShaderDLL004 |
| gamepadui.dll | 96 | 3 | 0 | GamepadUI001 |
| game_shader_dx6.dll | 64 | 3 | 0 | ShaderDLL004 |
| shadereditor_2013.dll | 130 | 8 | 0 | ShaderEditor005 |

Resolved means the IAT points to an implemented service or guest object.
Stubbed means the IAT points to a defined failure, offline or placeholder
implementation. The audit counts imports only. A resolved object can still
contain optional or unsupported vtable entries.

Each factory also returned `IFACE_FAILED` for a fabricated interface name.
A separate pthread received DLL thread attach and detach with a distinct
TEB and distinct static TLS blocks for all four TLS-enabled images. Explicit
unload ran process detach. Client and server emitted expected headless
warnings about engine ConVars. Client registered a Steam callback against the
offline shim.

The generated i386 fixture tests delay loading and forwarding by name and
ordinal. It tests software exception continuation, a recovered read access
violation and i386 `RtlUnwind`. It also starts a suspended guest thread,
checks its exit code after detach, and exercises virtual memory reserve,
commit, protection, query, decommit and release.

```sh
bin='/Volumes/Storage/sco/mods/rtbr/RaisingTheBarRedux_Release/bin'
pe=x86bridge/pe
"$pe/inventory.py" "$bin"
"$pe/run-tests.sh" --real "$bin" --attach client.dll server.dll \
    game_shader_dx9.dll gamepadui.dll game_shader_dx6.dll shadereditor_2013.dll
"$pe/run-fixtures.sh"
```

Set `X86BP_TRACE=1` to see shim calls and runtime module and symbol lookups.
[dynamic-imports.tsv](dynamic-imports.tsv) records the named startup
lookups from the FEX run. To regenerate it, capture both output streams
with tracing enabled and give the log to `inventory.py --runtime-trace`.
`X86B_CORE_BUILD` selects the core build directory for the tests.

## G1 guest engine

Set `guest_bin_directory` to the guest build's `out/bin` and
`bin_directory` to the mod's `bin`. The loader searches the guest bin first
for DLL basenames, then the mod bin. Guest Source DLLs take precedence over
the built-in Source shims in this profile. A basename resolves to one
module instance. Pass the launcher arguments in `command_line`, and
register the SDL platform resolver through `resolve` and `has_module`.

The arm64 tests use the real guest tier0 and vstdlib. They run four jobs on
two guest workers, exercise the worker pool's suspend and resume messaging,
and stop the pool. They also send a UDP datagram over loopback, test mixed-case
file access, overlapped I/O, named file mappings, wait-all, mutexes, registry
values, and Windows version reporting. The exception fixture links the
VS2013 static CRT into two Clang-built PE32 DLLs. It checks a typed catch
across DLLs, destructor order, rethrow, and vectored exception dispatch.

```sh
x86bridge/tests/run-guest-eh.sh
x86bridge/tests/run-guest-engine.sh --services
x86bridge/tests/run-guest-engine.sh --coverage
x86bridge/tests/run-guest-engine.sh --all
x86bridge/tests/run-guest-engine.sh --vpk
```

`--services` includes a contended critical section, condition variable and TLS
probe across five guest threads.

The coverage test resolves each name and ordinal in
`guest-build/out/win32-imports-needed.txt`. The attachment test runs each
packaged DLL in its own process through `DLL_PROCESS_ATTACH`. The VPK test
initializes `filesystem_stdio.dll`, mounts the Mapbase shared VPK, and
verifies the 886-byte `scripts/talker/mapbase.txt` by CRC32. It accepts an
explicit filesystem DLL path after `--vpk` for testing a scratch build.

All 32 packaged DLLs attach in one process (`--combined`), which also checks that
Crypto++'s self test in `filesystem_stdio.dll` and `GameUI.dll` reports success.
See the guest build notes for the two build fixes behind that.

## Running an executable

`x86bp_load_executable()` maps the configured `hl2.exe` as the main module and
returns its CRT entry point. `ExitProcess`, `TerminateProcess` on the process
itself and the MSVCRT `exit`, `abort` and `_assert` paths end in the
`exit_process` hook; the default aborts. `current_directory` sets the first
guest working directory.

Engine boot added `DuplicateHandle` on the current-thread pseudo handle
(winpthreads in the font libraries aborts without it) and `AddFontResourceA`,
which reports success because the guest rasterises with FreeType.

## Guest fast paths

`TlsGetValue`, `TlsSetValue`, `GetLastError`, `SetLastError`,
`GetCurrentThreadId` and entering and leaving critical sections are guest code
(`fast.inl`), because the engine calls them thousands of times a frame from the
main and render threads. A critical section is a three-state word in `LockCount`
beside the owner and recursion count; contention waits and wakes through a host
stub on `os_sync_wait_on_address`. As on Windows, a section must be initialised,
and TLS reads do not check that the index was allocated.

## Diagnostics

Aborts, nonzero exits and unhandled exceptions print the return addresses found on
the guest stack. `X86BP_TRACE_SEH=1` also reports every first-chance exception,
with registers, instruction bytes and that stack for access violations. Name the
addresses with `../guest-build/symbolize.py < run.log`.

## Factory bindings

The six DLLs have no static `CreateInterface` imports. All six export it.
The server's factory is ordinal 7, and the other five factories are ordinal
1. Each factory is i386 cdecl with a guest string and a guest pointer to an
optional result code. To attach native factory adapters, have
`x86bp_config.has_module` declare the normalized DLL basename and
`x86bp_config.resolve` return an i386 host stub for its `CreateInterface`.
The static import resolver also accepts individual export overrides.
The boundary team's [factory inventory](../docs/factory-inventory.tsv)
covers the interface version requests and registrations.

There is no `fmod.dll` import in any of the six images or in `propper.exe`.
The six DLLs contain no exact ASCII or UTF-16 `fmod.dll` string. The
`FMod` identifiers in client and server are frequency-modulation names used
by pose controllers. This inspection leaves computed library names and
other modules outside its scope.

## Loader and core contract

The loader checks PE32 bounds, copies sections, applies i386 base
relocations, and resolves imports and forwarded exports. It reports
logical 4 KiB protections to the core. The core applies the 16 KiB host-page
union and tracks executable ranges. `VirtualProtect` also handles loaded
image pages, which the MSVC CRT needs for its floating-point function table.
Delay-import thunks resolve and cache their destination on first use, then
tail-transfer to it with the caller's guest registers and stack layout.

The shared header adds `x86b_stack_bounds`, `x86b_set_fault_hook`,
`x86b_get_context` and `x86b_resume`. The core lane implemented all four.
The PE lane installs the TEB, PEB loader lists, separate static TLS and
Win32 TLS/FLS storage, and an SEH dispatcher on top. Crash reports use the
module RVA and the nearest named export when available.

The SEH dispatcher uses the integer and control parts of the x86 exception
context. Handlers run directly on the guest stack so the MSVC CRT can jump
to a catch continuation after `RtlUnwind`. Collided unwind across native
callbacks, the floating-point context, and delay-load failure recovery
remain unverified. An unresolved delay import currently terminates the
guest run with its qualified symbol name.

The PE field layout follows the [PE format specification](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format).
The callback order and x86 unwind behavior were checked against the
[Wine loader](https://github.com/wine-mirror/wine/blob/master/dlls/ntdll/loader.c)
and [Wine i386 exception implementation](https://github.com/wine-mirror/wine/blob/master/dlls/ntdll/signal_i386.c).

## Compatibility limits

- The Win32 table implements the paths exercised by the CRT and common
  file, heap, synchronization, thread, UDP/TCP socket, code-page, timing
  and loader operations. It uses a guest-local current directory and
  environment. `C:` points to the mod root and `Z:` maps host absolute
  paths. Process enumeration exposes the emulated process. Process
  launch/termination, shell execution, full console and UI behavior, and
  several optional CRT APIs remain partial. File mappings use Darwin VM
  mappings. Overlapped operations perform positioned I/O and complete
  inline. Suspend and resume cover workers before their entry points run.
  Unsupported bound functions return failure values and log their names
  once.
- Modern MSVC CRT lookup strings include FLS functions, NLS functions,
  `InitializeCriticalSectionEx`, `GetSystemTimePreciseAsFileTime`,
  `GetTempPath2W` and app policy. Ancillary DLLs also contain old CRT
  lookups for threadpool timers and waits, package queries, file and CPU
  information, and window-station functions. Supported exports are
  explicit table entries. Unknown optional exports get
  `ERROR_PROC_NOT_FOUND`. A string scan can identify candidates without
  establishing that execution reaches the lookup.
- Tier0 logging formats i386 varargs before using native logging where
  symbols are available. Timing and global random functions can forward
  to native symbols. The command line, KeyValues and memory allocator
  return guest objects. For RTBR, the release allocator slots are
  Alloc at 1, Realloc at 3, Free at 5 and GetSize at 8, as verified in
  the Windows call sites. The older local header declaration order
  differs from the binary vtable order.
- The built-in tier0 and vstdlib shims cover basic locking, events, TLS
  and thread operations. G1 runs worker messaging and pool scheduling in
  the file-backed tier0 and vstdlib. Profiling and telemetry in the
  built-in shims remain partial. KeyValues symbol IDs stay in the guest,
  so any KeyValues data crossing into native code needs translation.
- Steam API initialization returns false for offline use. Handles and
  interfaces are null, callbacks are inert, and the shim opens no Steam
  connection. The headless tests did not run client/server Init or gameplay.

## File lookup and heap costs

The shim uses native path resolution for exact paths and for leaf lookups
in case-insensitive directories. It still scans directories when it needs
to find the spelling on a case-sensitive filesystem or expand a wildcard.
Literal FindFirstFile misses on case-insensitive volumes skip enumeration.

The guest heap indexes free blocks by size for allocation and by address
for coalescing adjacent ranges on free. Both indices share the heap lock.

Blocks up to 16 KiB use size classes, like the Windows low-fragmentation
heap: 16-byte steps to 1 KiB, then 16 steps per doubling. A freed small
block goes to its class's FIFO list and is only reused by an allocation of
the same class; it never merges with its neighbours. Game code depends on
this. RTBR's `C_FireSmoke` keeps a raw pointer to its particle effect. The
particle manager deletes the effect when it finishes, and the destructor
then calls `StopEmission` on the freed object at level shutdown. On Windows
the freed 7 KiB block still holds the old effect, or another effect of the
same size. With best-fit coalescing, a 32 KiB render scratch buffer was
carved over it, and the shutdown crashed in client.dll+0x3142ba on some
transitions. With `X86B_HEAP_DEBUG=track=7059,nostacks,0` on the
underground→facility01 stress route, the old heap placed 32 KiB, 23 KiB,
1 KiB and larger allocations over freed effects; with size classes only
allocations of 6.9 to 7.2 KiB did.

Every block also keeps at least 8 bytes past the requested size that no other
block uses (`BlockSlack`), the room the next block's 8-byte header takes on
Windows. Mods write a few bytes past allocations and Windows lets that pass:
Mapbase's `Mapbase_GetChapterMaps` copies each chapter name of
`scripts/chapters.txt` with `sizeof(MODCHAPTER)` (68) into its 64-byte field,
4 bytes past the end of the `CUtlVector` whenever it is full (4 and 8 entries,
blocks of 0x110 and 0x220 bytes). Packed back to back, those 4 zero bytes landed
on the next block's first word, or faulted in `IServerGameDLL::LevelInit` when the
block ended a heap region (Entropy : Zero 2's `ez2_bg_night_alpha`, by heap layout).

`X86B_HEAP_DEBUG=quarantine[,poison][,fill][,nostacks][,<MiB>][,track=<bytes>]`
is a diagnostic mode for heap misuse. It holds freed blocks back from reuse
(512 MiB by default, `0` releases them at once) and records where each block
was allocated and freed. A guest fault report then says which block each
register points into, with both stacks. `poison` fills freed blocks with
0xdd, which turns a use-after-free into a deterministic fault; `fill` fills
new blocks with 0xcd; `nostacks` skips the stack captures. `track=<bytes>`
keeps the history of freed blocks with that exact requested size after the
quarantine releases them, and logs each allocation placed over one. The
size is the allocator's request: RTBR's aligned `operator new` asks for the
object size plus 0x13. With the variable unset, the heap only tests a flag.
