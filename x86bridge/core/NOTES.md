# x86bridge core

## Build

`../thirdparty-fex` is a plain clone of the MIT-licensed
[Zagrios/FEX Darwin fork](https://github.com/Zagrios/FEX), detached at
`2a1728358a7025f7e0b016c01de039bd9614952e`. This is also the FEX revision pinned by the
[Voile embedding reference](https://github.com/Zagrios/voile-lkd/tree/23911c4601425e58509b56041af5ab882b7c87bd/fexdarwin).
The FEX checkout is pristine. To recreate it, run these commands from the engine checkout.

```sh
git clone https://github.com/Zagrios/FEX thirdparty-fex
git -C thirdparty-fex checkout --detach 2a1728358a7025f7e0b016c01de039bd9614952e
git -C thirdparty-fex submodule update --init --depth 1 \
  External/fmt External/xxhash External/unordered_dense External/range-v3
cmake -S x86bridge -B x86bridge/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build x86bridge/build
ctest --test-dir x86bridge/build -V
```

Configuration applies `core/patches/*.patch` to the FEX checkout once, so the
submodule shows local changes afterwards. The FEX build step always runs, which
lets Ninja pick up patched or updated sources.

Build with Apple Clang, Python 3.9 or newer, CMake and Ninja on arm64 macOS.
The default deployment target is macOS 15. The tests use Homebrew LLVM
tools to build relocation-free i386 COFF fixtures and extract their `.text`.
Set `X86B_BUILD_TESTS=OFF` for a library-only build.
Consumers can link the `x86bridge` CMake target. It links FEXCore's static
dependencies alongside `build/core/libx86bridge.a`.

## Mapping and calling conventions

- The bridge reserves 4 GiB at a 4 GiB-aligned host address and sets
  `FEXCore::GuestBase` before creating the i386 context. The first 64 KiB
  stays inaccessible.
- The allocator tracks ownership and requested protections in 4 KiB units.
  Darwin data access uses the union on each 16 KiB host page. FEX separately
  checks the 4 KiB execute permission. On an executable guest page, FEX checks
  each instruction's bytes if any of the four subpages make the host page
  writable. A mapping change that adds or removes host write access also
  invalidates translations covering its executable neighbors. Protection
  changes and explicit invalidations update shared translations and thread-local
  lookups.
- A host thread gets one 1 MiB guest stack with a 16 KiB lower guard, a FEX
  thread, and an FS selector on first use. The attach and detach hooks can
  call the guest. PE owns the TEB data and stores its pointer with
  `x86b_set_fs_base`. Join guest-using worker threads and finish guest calls
  before shutting the bridge down on the owner thread.
- `x86b_call` writes the specified stack words and argument registers and
  restores the starting ESP when the call finishes. It checks cdecl and callee
  cleanup separately. For MSVC struct returns, supply the hidden result pointer
  in the descriptor as dictated by the guest signature. The API marshals
  scalar returns and leaves struct storage and layout to the caller.

## Trap and fault handling

A bridge stub is one x86 `HLT` byte in an execute-enabled guest slab. An
internal return address points at another `HLT`. FEX's `EnableExitOnHLT`
uses its generated general-protection exit to spill state and return to the
host dispatcher without a Darwin signal. The bridge recognizes only the
registered stub addresses and the internal return address. The host handler
receives the original guest ESP, and the dispatcher advances ESP past the
return address and the byte count returned by that handler. A suspended
call keeps its guest registers and FP state while a nested `x86b_call` runs
below its current ESP.

Each thread caches recently used stub addresses to avoid locking the
registry on every call. Darwin only writes FPCR and FPSR when switching
between different host and guest values.

Darwin signal handlers recover the guest EIP and register state from translated
code and return to the host dispatcher. Reports include a symbolizer lookup,
registers and, when available, the fault address. The optional PE APIs
already in the shared header are implemented: stack bounds, the synchronous
fault hook, integer context snapshots and explicit continuation from a stub.
The core made no edits to the public header.

An unhandled guest fault emits a report and aborts. The PE fault hook handles
common access violations and x86 traps. Its context exposes general registers,
EIP and EFLAGS, so complete Windows exception context support is still pending.
FEX can report the guest instruction during faults in translated code, but an
instruction that faults after a partial update or inside an out-of-line runtime
helper may require additional recovery. The bridge expects guest calls and
callbacks to use their assigned stack. Windows fibers and switching to an
alternate guest stack are outside this build. Callers must coordinate changes
to code and memory with any threads actively executing or using those ranges.
This build has only been exercised headless with the test fixture.

## Guest CPU settings

The old `SMCChecks=full` default inserted a CRC check before every guest
instruction. The bridge now uses `SMCChecks=mtrack` and reports writable code
through FEX's `NeedsCodeValidation` hook. Read-only host pages rely on Darwin's
write protection and the bridge's mapping invalidation. RWX guest pages and RX
guest pages that share a 16 KiB host page with writable data still get byte
checks. The shared-page benchmark models this case. Set `X86B_FULL_SMC=1` before
calling `x86b_init` to restore checks on every page.

The bridge keeps FEX's integer TSO emulation on. Apple Silicon with
`FEAT_LRCPC2` gets acquire loads and release stores with immediate offsets.
The Darwin signal handler keeps FEX's half-barrier backpatch for unaligned
integer accesses that trap. That preserves ordering on the backpatched path,
with atomicity limited by the resulting Arm load or store. This macOS embedding
uses software ordering. Apple documents hardware TSO for
[virtualized Linux](https://developer.apple.com/documentation/virtualization/accelerating-the-performance-of-rosetta).

By default, the bridge keeps FEX's existing weaker ordering for floating-point
and SIMD memory operations, and for REP MOVS and REP STOS. Guest code that uses
those accesses to synchronize without explicit fences can observe weaker
ordering than on x86. Set `X86B_STRICT_TSO=1` before `x86b_init` to enable both
`VectorTSOEnabled` and `MemcpySetTSOEnabled`. That adds barriers around FP/SIMD
memory operations and uses acquire/release accesses in the string loops.
Unaligned SIMD accesses and split locks retain FEX's atomicity limits. The
bridge retains FEX's default multiblock compilation.

x87 registers are doubles by default (FEX's reduced precision mode). Windows runs
x87 at 53-bit precision, and FEX's 80-bit software arithmetic showed up in the
engine's main thread. `X86B_X87_FULL=1` restores 80-bit emulation.

## FEX patches

- `fex-x32-guest-base-register.patch`: the fork pins the guest base in `x24` but
  left `x24` in the 32-bit dynamic register pool (the 64-bit pool already omits
  it). A block that needed 13 live registers overwrote the guest base, and every
  later memory access in it went to `address + that value`. In the guest engine
  this faulted in the vectorised half-float conversion that loads HDR cubemaps.
  The `register-pressure` core test fails without the patch. Its code runs from a
  16 KiB page of its own, because per-instruction code validation ends every JIT
  block after one instruction.

## Profiling

`x86b_profile_start(file)` starts a thread that signals every running thread with
`SIGPROF` each millisecond; blocked threads are not sampled. (A process CPU timer
delivers to arbitrary threads on Darwin and mostly reported blocked ones.)
Translated code is reported as the guest instruction (FEX's host PC to RIP
recovery, named by the embedder's symbolizer while its module is still loaded),
other time by the host symbol from `dladdr`. `x86b_profile_write()` appends what
is left. The sampler itself slows a busy process noticeably. The runner's
`--profile` option and `runner/profile-report.py` wrap both.

## Persistent translation cache

The fork has two cache paths. `EnableCodeCachingWIP` and the AOT generator
support file-backed translated sections in the Linux frontend. On Darwin,
`CodeCache::FinalizeCodePages` explicitly rejects this path because the
publication step depends on Linux `mremap(MREMAP_DONTUNMAP)` and the executable
buffers need Darwin `MAP_JIT` handling.

The fork also has a block-level Fossilize `DiskCache`. File-backed entries
need the frontend to return executable section identities and addresses from
`LookupExecutableFileSection`. The anonymous path still dereferences raw
guest addresses in `DiskCache::Lookup`, which is incompatible with this
bridge's nonzero guest base. Both disk paths remain disabled. FEX's normal
in-process JIT cache is active.

## Verification

The CTest suite covers all four i386 call conventions, integer and x87 returns,
SSE2 and x87 arithmetic, nested floating-point state, stdcall host stub cleanup,
eight nested re-entries, four concurrent threads with distinct stacks and FS
bases, the page allocator and code invalidation, and the PE context hooks.
A child process reads guest address zero and the test checks its symbolized
report, recovered ECX, and termination by SIGABRT.

The kernel benchmark runs under CTest and checks guest results against native
results for ConcatTransforms, a scalar SSE transform loop, two dependent pointer
walks, and a REP MOVS/STOS workload. It reports timings without asserting a
speed ratio. Run `bash x86bridge/proto-guest/bench.sh` against a configured
Release build. Pass `--shared-code-page` to put code and writable data on the
same host page. The functional test also covers an RX page that becomes writable
when a neighbor is mapped or reprotected.

On an Apple M5 Pro with macOS 26.5.2, the single-thread Release benchmark had a
median of **5.18 million round trips/s** or **193 ns per trip** across five runs
of one million iterations. Each warm trip calls an i386 function, executes a
stdcall host stub that adds two arguments, resumes the guest, and returns to
the native caller. The five runs ranged from 4.75 to 5.24 million trips/s.
