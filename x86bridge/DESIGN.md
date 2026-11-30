# x86bridge: run Windows x86 (32-bit) Source mod DLLs inside the native arm64 engine

Goal: a Source SDK 2013 Singleplayer mod that ships only Windows `bin/client.dll` and
`bin/server.dll` (32-bit x86, MSVC-built) runs drop-in on the native macOS arm64
Anniversary engine: no recompiling the mod. First target: **Raising the Bar: Redux,
Division 3.1** (every map must play through).

## Architecture

```
 native arm64 engine (engine, materialsystem, vphysics, vgui2, datacache, ...)
        |  ^
        |  |   bridge/   : Source interface adapters (both directions), datatable /
        |  |               struct translation, CreateInterface plumbing
        v  |
 x86bridge core (core/)  : FEXCore (thirdparty fex, Darwin port) running i386 guest code
        |                  in a 4 GiB guest window at host base B; host<->guest calls
        v
 pe/                     : PE32 loader + Win32 API shim (kernel32/ntdll/user32/... on host)
        |
 guest: mod client.dll / server.dll (+ their static MSVC CRT)
```

### Guest memory window
- One 4 GiB region reserved at a 4 GiB-aligned host address `B`. Guest address `g`
  (uint32) is host address `B + g`. Guest page 0..64K stays unmapped (null traps).
- Everything the guest can address lives in the window: PE images, guest stacks, TEBs,
  guest heaps, and any host data that must be shared by pointer (see bridge/ notes).
- Host page size is 16 KiB, guest expects 4 KiB. Protections are applied at 16 KiB
  granularity (the union of what the 4 KiB pages ask for); FEX is told which ranges are
  code so self-modifying-code tracking still works.

### Calling conventions crossing the boundary
- host->guest: `cdecl`, `stdcall`, `thiscall` (this in ECX), `fastcall`; return in
  EAX, EDX:EAX, ST0 (float/double), or via hidden struct-return pointer (MSVC rules).
- guest->host: guest code calls a *host stub* (a small guest-code trampoline in the
  window) which traps into a registered host handler. The handler reads args from the
  guest stack/registers, does the work (possibly calling back into the guest, nested to
  any depth), sets return registers and tells the core how many arg bytes to pop.

### Threads
Any host thread may call into the guest. On first entry it gets a guest thread state:
its own guest stack (1 MiB in the window), a TEB (FS base) built by pe/, and
DLL_THREAD_ATTACH notifications. Engine worker threads (thread pool, queued material
system, audio) can therefore run mod code.

## Directory layout
- `include/x86bridge.h` - core API (contract between core/, pe/, bridge/). Change it only
  with care: other lanes build against it.
- `core/` - FEXCore embedding (lane: core)
- `pe/` - PE32 loader + Win32 shim (lane: pe)
- `bridge/` - Source engine <-> mod adapters (lane: bridge, after analysis)
- `tests/` - standalone test programs, runnable without the game
- `docs/` - analysis results (boundary inventory, layouts, decisions)

## Rules for every lane
- arm64 macOS only. Build with CMake/ninja under `x86bridge/` (standalone), so lanes do not
  need the full engine build until integration.
- Do not touch engine code outside `x86bridge/` unless your brief says so.
- Never launch the game interactively, never open Steam, never write into the user's
  Steam folders or Steam Cloud. Game test runs happen only when a brief says so.
- Keep a `NOTES.md` in your directory: what works, what is stubbed, what is next.
