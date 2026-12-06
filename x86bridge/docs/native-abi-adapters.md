# Native ABI adapters: generated Source interface bridges

The native arm64 engine loads the mod's 32-bit `client.dll` and `server.dll` in
process; FEX runs only the mod's code. Every C++ interface call between the two
crosses an ABI: the mod speaks i386 MSVC (thiscall, MSVC vftables, 4-byte
pointers), the engine arm64 Itanium. This lane generates the call adapters and
the proxy runtime that make those calls work. The records the mod reads inline
are the layouts lane's ([native-abi-layouts.md](native-abi-layouts.md)); the
analysis behind both is [boundary.md](boundary.md).

| Where | What |
| --- | --- |
| `bridge/gen/abidump.cpp` | Clang tool. Dumps the facts the generator needs from one compiled view of the SDK headers. |
| `bridge/gen/generate.py` | Pairs guest and host methods, classifies every parameter, emits C++. |
| `bridge/gen/interfaces.tsv`, `stop.txt`, `annotations.txt`, `sdk_headers.h` | Roots, classes never proxied, per-type/method/field policies, the headers parsed. |
| `bridge/gen/regen.sh` | Builds `abidump`, dumps both views, runs the generator. |
| `bridge/generated/` | Generated SDK adapters (committed): `ifaces_*.cpp`, `fnptrs.cpp`, `records.cpp`, `versions.cpp`, `xbgen.h`, coverage tables. Library `x86bridge_abi`. |
| `bridge/runtime/` | Proxy runtime (`xb.h`, `runtime.cpp`, library `x86bridge_bridge_rt`), hand-written SDK converters (`sdk_conv.*`), weak SDK globals (`sdk_weak.cpp`). |
| `bridge/tests/` | Standalone tests: i686 test DLLs loaded through the PE loader. |

## How a call crosses

**Guest → host (g2h).** For a native object the mod obtains (factory result,
return value, out parameter), the runtime builds a *guest proxy* in the guest
window: an 8-byte header holding a host pointer to its `ProxyRecord`, then one
4-byte vfptr per MSVC vftable of the interface, each pointing at a guest vftable
whose entries are `x86b_make_host_stub` gates. A generated stub per slot reads
`this` from ECX (or the first stack word for variadic methods, which MSVC
compiles as cdecl), subtracts the vfptr's offset to find the proxy, reads the
i386 arguments off the guest stack (`x86b_arg`), converts them, calls the native
virtual through the declaring class, converts the result (EAX, EDX:EAX, x87
ST0, or the MSVC hidden struct-return pointer, which is the first stack
argument for every class-type return from a method) and returns the number of
bytes the callee pops.

**Host → guest (h2g).** For a mod object the engine obtains, the runtime makes a
*host proxy*: a generated native subclass of the host interface. Each override
builds an `xb::Call` (thiscall with `this` = guest object + the method's vfptr
offset, slot from the guest's MSVC layout), pushes converted arguments, runs the
guest method with `x86b_call` and converts the result. Methods the guest's
version lacks log and return zero; non-pure host methods the guest lacks keep
the host implementation.

**Slots come only from the guest layout.** `abidump` asks clang's
`MicrosoftVTableContext` for every method's vftable location and every
vftable's slot list on the i686 view of the Mapbase v7.0 headers. Host methods
are matched to guest methods by name and fully qualified signature, then by
name, constness and arity if a spelling differs. Overload groups that MSVC
reorders, the single MSVC deleting destructor, multiple vfptrs and methods
Anniversary appended (VEngineClient014 has 139 guest and 144 host methods) all
fall out of that: the host slot number is never used.

## The generator

`abidump` runs on `sdk_headers.h` twice:

- **guest**: `i686-pc-windows-msvc`, `-fms-extensions -fms-compatibility`,
  Mapbase v7.0 `sp/src` headers with `-DMAPBASE`, MinGW C headers, the probe
  shims in `gen/compat` and `gen/guest-prelude.h`, and `ssemath.h` rewritten by
  `gen/ssemath_fix.py` (MSVC `__m128` members do not parse with clang).
- **host**: `arm64-apple-macos` with the engine's defines
  (`build-arm64/compile_commands.json`), this tree's headers.

For each root in `interfaces.tsv` and every polymorphic class reachable through
method signatures (depth 2, minus `stop.txt`), it writes the final-overrider set
of virtual methods with fully qualified parameter spellings, the target's size,
kind and signedness of every type (with its typedef chain), the calling
convention, base subobject offsets, and on the guest the vftable locations.
Record layouts (field offsets, kinds, sizes, bases) are dumped for every record
passed by value or pointer and for the records those contain.

`generate.py` then:

1. computes directions: roots keep the direction in `interfaces.tsv`; reached
   classes get g2h when a g2h method returns them (or an h2g method passes them)
   and h2g in the opposite case;
2. matches methods (above) and classifies every parameter and return for each
   direction it needs (table below); a method whose parameters all classify is
   generated, otherwise its slot becomes a logging stub;
3. emits per interface: g2h stubs and guest vftable descriptors, the host proxy
   class, base subobject casts, and the `IfaceInfo` descriptor; `versions.cpp`
   maps factory names to interfaces; `fnptrs.cpp` has trampolines per function
   pointer type; `records.cpp` has field converters per record;
4. writes `coverage.tsv` (every method and direction with status and reason),
   `coverage-interfaces.tsv` (per interface) and `coverage.txt` (summary).

Status values: **auto** (types alone decide), **heuristic** (a default that can
be wrong for some callee: a `void *` treated as an opaque cookie, a buffer size
taken from the next `int` parameter named like `maxlen`, a record copied field
by field with pointer fields, `long` narrowed to 32 bits), **annotated**,
**unsupported** (logs at run time), **host-only** (method not in the guest's
version), **dtor** (guest deleting a native object: logged and ignored).

### Regenerating

```sh
x86bridge/bridge/gen/regen.sh          # SDK adapters -> bridge/generated (about 10 s)
x86bridge/bridge/gen/regen.sh test     # test interfaces -> bridge/tests/generated
cmake --build x86bridge/build && ctest --test-dir x86bridge/build
```

Needs Homebrew LLVM (`/opt/homebrew/opt/llvm`, for `libclang-cpp`), the Mapbase
tree (`X86B_GUEST_SDK`, default `/Volumes/Storage/sco/ref/mapbase-v7.0/sp/src`)
and MinGW headers (`X86B_MINGW_INCLUDE`). Scratch goes to
`x86bridge/build/bridge-gen`. Regenerate whenever `public/` headers change,
in particular after the layouts lane converts records: a record that becomes
identical drops its converter automatically. Review `coverage.txt` in the diff.

## Conversions

| Kind | When | guest → host (g2h) | host → guest (h2g) |
| --- | --- | --- | --- |
| scalar | bool, integers, enums, float, double | widen by guest signedness; `long`/`size_t` narrow on the way back (logged on overflow); bool from AL only | push 1 or 2 dwords; float/double return via ST0 |
| pod value | record with identical layout (`Vector`, `QAngle`, `Color`, `matrix3x4_t`, `CViewSetup`…) | copy from the stack | push its bytes; returns use the hidden pointer |
| pod pointer | pointer/reference to identical record or scalar | guest memory is used directly | window memory passes; host memory is copied to scratch (and back unless const); count 1 or annotated |
| string | `const char *` | used directly | copied to scratch unless in the window |
| string return | `const char *`, `char *` | pointer into the window as is, else an interned window copy (never freed) | used directly |
| buffer | `char *`/`void *` + size parameter | used directly | scratch copy in and out |
| wide string / buffer | `wchar_t` | UTF-16 → UTF-32 temporary (buffers converted back) | UTF-32 → UTF-16 scratch |
| interface | pointer/reference to a bridged class | unwrap a guest proxy or make/reuse a host proxy | unwrap a host proxy or make/reuse a guest proxy |
| mirror | records the engine keeps in i386 layout (`annotations.txt` `mirror`) | the same object: window address translation, or the type's hooks | same |
| opaque | `void *` cookies, incomplete types (`model_t`, `CBaseEntity *`), `FileHandle_t` | window addresses pass; tokens map back | window addresses pass; other host pointers get a 16-byte-spaced token in an inaccessible guest region (faults if dereferenced) |
| handle | `VPANEL` | tokens with the high bit set for values ≥ 2³¹ | same |
| int-like | `CBaseHandle` (`unsigned long`, 8 bytes on arm64) | constructed from the 32-bit value; reference returns use a per-thread copy | `ToInt()`; out values written back |
| field copy | record whose layout differs only in pointer width, `long`, `wchar_t` or extra fields (`trace_t`, `FlashlightState_t`, `ModelRenderInfo_t`, `vcollisionevent_t`, `vrect_t`…) | host temporary filled field by field, copied back unless const | scratch record in i386 layout, copied back unless const |
| pointer array | `T **`, `T *&` of interfaces, opaque types or strings | host array of converted pointers, converted back | scratch array, converted back |
| function pointer | any C function pointer type whose parameters classify | host trampoline (32 per type) bound to the guest function | guest stub bound to the host function; a trampoline maps back to its guest function |
| factory | `CreateInterfaceFn` | host function that wraps results by name | guest stub that wraps native results by name |
| custom | `CCommand`, `bf_read`, `bf_write` (`runtime/sdk_conv.cpp`) | the guest's object (i386 layout) | rebuilt in scratch from the accessors (argv rebased; bit buffer payload copied, position and overflow copied back); objects in the window pass through |
| variadic | method whose last fixed parameter is the format | the guest's MSVC vararg list is formatted on the host (`%I64d`, `%ls`, `%S`, 32-bit `%ld` handled) and passed as `("%s", text)` | formatted on the host, guest gets `("%s", text)` |

Scratch is a 1 MiB per-thread arena in the window, released when the call
returns (larger allocations map separately). By-reference returns of host
values the guest must read use a 64 KiB per-thread ring; callers that keep such
a reference past the next few calls would need an annotation.

## Runtime

**Identity.** One registry maps `(host address, interface)` → guest address
and `(guest address, interface)` → host address. Creating a proxy registers the
object under its interface and under every bridged base interface at that base's
subobject offset (guest offsets from the MSVC layout, host offsets by
`static_cast`), so a base pointer of either side maps to the matching base
pointer of the other. Wrapping the same pointer twice returns the same proxy, a
proxy passed back unwraps to the original, and a guest object first seen through
a base interface keeps that proxy (a later derived proxy only adds missing
entries).

**Lifetime.** `retire_native` (a native object died) unregisters its guest proxy
and marks the record dead; the record stays as a tombstone so a stale guest call
logs "called on a retired proxy" instead of crashing. `retire_guest` (a mod
object died) unregisters and deletes the host proxy. The generated code calls
these after methods annotated `retire` (`IGameEventManager2::FreeEvent`, the
`IPhysicsEnvironment::Destroy*` family, `IPhysics::DestroyEnvironment`,
`IClientNetworkable::Release`, `IServerNetworkable::Release`,
`IMaterialProxy::Release`, …). When the engine `delete`s a host proxy, the proxy
runs the guest's MSVC deleting destructor (flag 1) and unregisters. Engine code
that learns of a death another way calls the two functions directly.

**Reused addresses.** The client and the server share one guest heap, and the mod frees
objects without telling the engine, so a guest address can come back as an object of
another class. Each host proxy records the guest vfptr and the interface it was made as;
a lookup whose object's vfptr changed and whose RTTI no longer includes that interface
drops the old proxy's entries and makes a new one. A proxy made where there was no RTTI
(an uninitialized pointer that crossed) is not kept for a typed object there. Each owner
remembers what its keys mapped to and drops only keys still mapped so (a newer proxy may
have taken one); a new proxy first checks the dead proxies holding its base keys, and a
derived proxy that lacks a base key is given it rather than a proxy of the base alone
(which engine code would downcast, IHandleEntity -> IServerUnknown). The replaced host
proxies are buried and deleted 10 s later without the guest destructor
(`X86B_KEEP_BURIED=1` keeps them; `X86B_GRAVEYARD_MS=<ms>` changes the grace period).

**Proxy guard** (`runtime/proxy_guard.cpp`, on by default, `X86B_PROXY_GUARD=0` turns it
off). A native pointer that outlives its host proxy (an engine cache, a stale list entry)
must not call through freed memory, so every buried or retired proxy gets a trap vtable:
its primary vptr and every base subobject's (via `host_cast`) point at 512 two-instruction
thunks that pass the slot to `xb_trap_dispatch`. A buried proxy still in its grace period
forwards each call to its own method (the first call is logged). A proxy that was retired,
deleted by the engine, or buried past its grace period is not returned to malloc: its memory
stays in a quarantine of `X86B_PROXY_QUARANTINE` proxies (default 16384, oldest freed
first), and a call through it opens the fault report (`~/Library/Logs/x86bridge/...`) with
the vtable slot, the interface, the guest address, why and when the proxy was retired, what
the guest address holds now and the host caller, then faults at `0xdead0000 + 8 * slot`
with the caller's registers. The registers of every host fault report are classified: a live
host proxy (interface, guest, the guest object's class), a buried or quarantined proxy (with
its retirement), a recently freed one (a ring of the last 1024 that left the quarantine), or
a guest address with its MSVC RTTI class. The cost is a lock and a map lookup per proxy
retirement and deletion and about 0.6 KiB per quarantined proxy (10 MiB at most by default); calls on live proxies are
unchanged.

**Threads.** Any host thread may call either way: each gets its own guest stack
(core), scratch arena and return ring. Registry reads take a shared lock; the
per-call `this` check in g2h stubs is lock-free (arena range table plus a
per-thread cache of known records).

**Exceptions.** Every g2h stub catches native C++ exceptions, logs them with the
guest caller and returns zero. Guest exceptions are the PE layer's SEH and never
reach host frames.

**Diagnostics.** Unsupported g2h slots log interface, factory version, slot,
reason and the guest caller as `module+RVA (symbol)`, once and then at powers
of two. Unsupported h2g methods log the host caller (`dladdr`). Logs go to
`xb::set_log`. A call through a host proxy costs about 120 ns, a guest call
through a guest proxy about 90 ns (M-series, `bridge_tests`).

**Factories.** `xb::factory_to_guest(fn)` gives the mod a callable for a host
`CreateInterfaceFn`; `xb::factory_to_host(g)` the reverse (64 slots). Results
are wrapped by version string through the tables `xbgen::register_versions()`
installs; an unknown name logs and returns NULL with `IFACE_FAILED`. Names
starting with `*` match as suffixes (`*_IMaterialProxy003`).
`IAppSystem::QueryInterface` results are wrapped the same way.
`xb_factory_adapter` has the signature `x86bh_set_factory_adapter` expects.

**Type hooks.** `xb::type_hooks("Name")` returns a per-type pair of conversion
functions the engine can install. Mirror and opaque conversions of that type use
them instead of the defaults (window address translation, tokens). `XB_TYPE` in
generated code caches the lookup. A third hook, `back`, copies the guest's side
into the host object after an h2g call that passed it as a mirror
(`xb::Call::mirror`); `CSaveRestoreData` uses it. Hooks installed by the abi module:
`virtualmodel_t`, the datatable records, `CSaveRestoreData`, `datamap_t`,
`typedescription_t`, `client_textmessage_t`, `OverlayText_t` (i386 copies of
engine records the mod reads inline), `vcollide_t` and `CSysModule` (below). Copies of engine records are
checked against what they copied, not only the record's address and counts: the engine
frees a `virtualmodel_t` at a level change and can build the next one at the same address
with other MDL handles, and the MDL cache reloads a model's collision into the same
`vcollide_t`.

**Modules the mod loads** (`engine/abi_module.cpp`). `IFileSystem::LoadModule` gives the mod
tier1's `CSysModule *`, which its own statically linked tier1 hands to Win32 `GetProcAddress`
(`Sys_GetFactory`). For a Windows module (Entropy : Zero 2's `gamepadui.dll`) the `CSysModule`
hook passes the module's image base, its HMODULE in the PE loader, and maps it back to the host
handle for `UnloadModule`; native modules keep opaque tokens. The other way round, a game DLL
may `LoadLibrary` one of the engine's own DLLs and take its factory (GamepadUI and the bonus maps
accessor use `CDllDemandLoader("GameUI")`): the host library answers the PE loader's
`has_module`/`resolve` with `x86babi_has_native_module`/`x86babi_native_module_export`, so
`GameUI.dll` is a built-in stub whose `CreateInterface` is a guest stub of native GameUI's
factory (results wrapped by version name, `GameUI011` → `IGameUI`). Only `GameUI.dll` is listed.

**Lip sync** (`engine/speech.cpp`). `CSentence` (`IVEngineClient::GetSentence`) gets an i386
copy per engine sentence, with the runtime phonemes and emphasis samples
`C_BaseFlex::ProcessVisemes` reads, rebuilt when the engine's sentence differs from it. The
mod's `CMouthInfo` sits inside each of its entities in the i386 layout (64 bytes; 84
natively): `IClientEntity::GetMouth` and `IBaseClientDLL::GetClientUIMouthInfo` give the
engine a native copy loaded from the mod's record, and the mixer (`engine/audio/snd_mix.cpp`)
hands it back through `x86babi_store_mouth` after writing it. Voice sources cross as the
`CAudioSource` tokens `GetSentence` takes back.

**Saved games.** The mod's save code writes native records (vphysics' save templates)
through `ISave::WriteAll` from a window copy sized by the record's datamap; a field
without a size (`DEFINE_CUSTOM_FIELD`, `DEFINE_VPHYSPTR`) reaches the next field in memory,
or is `fieldSize` pointers when last. vphysics names each object and pointer it saves by
the mod's proxy address (`VPhysics_SetSaveKeyFunc`), so the world object the mod recreates
on load (named the same way in `physprerestoreparams_t`) matches in any process.

**Opaque pointers.** A host pointer that is a host proxy of a guest object crosses
as that guest object, whatever the parameter's type (the engine's own traces keep
`IHandleEntity` proxies in `trace_t::m_pEnt` and pass them on as `CBaseEntity *`).
Other host pointers get tokens that fault when the guest dereferences them;
`X86B_DEBUG_OPAQUE=1` logs each new token with its type and the crossing, and an
unknown token is logged with both.

**ABI guard.** `X86B_ABI_GUARD=<dir>` makes wrong opaque, count and field-copy guesses fault
and reports each with its crossing while the game goes on, and counts every method that
crosses ([abi-guard.md](abi-guard.md)).

**Debugging switches.** `X86B_TRACE=<substring>[,<substring>...]` logs matching crossings with
their arguments (calls into the mod with the guest object; a leading `+` on a substring also
logs the host call stack). A game DLL's own `_purecall` and invalid-parameter handlers
call tier0's `WriteMiniDump` and then end the process with code 0 and no exception: the PE
layer logs the reason (`PureClass`, `InvalidParameterHandler`), the guest and host stacks and
the RTTI class behind each register (with `X86B_HEAP_DEBUG=quarantine`, also where the block
a register points into was allocated and freed). `X86B_STACK_ON_MSG=<text>` logs the guest
stack, and what the callee-saved registers point at, under every message the mod prints
through tier0 that contains `<text>` (which guest code printed a warning). `X86B_CALL_STATS=<seconds>` (with `X86B_CALL_STATS_ROWS`) counts
crossings per method; `X86B_FRAME_STATS=<seconds>` prints frame times and the
bridge's crossings per frame from the native engine (`appframework/sdlmgr.cpp`),
in the format `x86bridge-run` uses; `X86B_DEBUG_SAVE`, `X86B_DEBUG_MESH`,
`X86B_DEBUG_PROXIES`, `X86B_DEBUG_OPAQUE` and `X86B_DEBUG_VCOLLIDE` log their
subsystems (`X86B_DEBUG_SAVE` also logs physics saves, save keys and restores). A host
fault prints the registers and the symbol each one's first word names (a C++ object's
vtable).
Every fault report (host and guest faults, unhandled guest exceptions, a game DLL's
`WriteMiniDump` and nonzero `ExitProcess`, with the guest and host stacks and the bridge
lines logged after it) also goes to `~/Library/Logs/x86bridge/<game>-<date>-<time>-<pid>.log`,
because a game started from Steam has no terminal for stderr; stderr names the file. The
file is created only when there is a report, the folder keeps the newest 10, and
`X86B_CRASH_LOG_DIR=<dir>` puts them elsewhere (tests).
`host/run_native.py --lldb` runs the game under lldb, passing the faults FEX
handles itself, and prints every thread's stack when it stops.

**Engine objects in guest layout.** `ConCommandBase`, `ConVar` and `ConCommand`
are generated as *mirror classes*: guest vftables only, whose `this` resolves
through the type's `to_host` hook (body address → native object). Their tables
come from `xb::guest_vtable(&xbgen::IF_ConVar, 0)` (offset 0: `ConCommandBase`
part and `ConVar`'s own virtuals) and `(…, 1)` (offset 24: `IConVar`);
`ConCommand` and `ConCommandBase` have one each. Protected virtuals
(`InternalSetValue` …) are reached through member pointers formed in a derived
helper struct. `ConVar::Create` family and private methods stay unsupported (7).

## Annotations

`bridge/gen/annotations.txt` (tests: `bridge/tests/bridgetest-annotations.txt`).
`#` followed by a space or end of line starts a comment; `#0` is a parameter
index. Quote selectors that contain spaces.

```
mirror <Type>...                          kept in i386 layout by the engine; pointers cross unchanged
type <Typedef|Record|Record*> <policy> [k=v]  policy for every use (Record* covers pointers and references)
field <Record>::<field> <policy> [k=v]    pointer field meaning for field converters (iface type=X, opaque, mirror, string, skip)
iface <Name> dir=g2h|h2g|both|none        override the direction closure
<Iface>::<method>[(<signature>)] <target> <policy> [k=v]
    target   ret | <parameter name> | #<index> | method
    policies opaque  string  wstring  buf count=<param|N>  wbuf count=<param|N> [unit=bytes]
             podptr [count=]  ptrarray [count=] [out=1]  mirror  custom name=<converter>  intlike [get=<expr>]
             factory  iface [type=X]  iface_by_name name=<param>  handle domain=<d>  int  skip
             unsupported reason="..."   string kept=1 (h2g: an interned window copy the guest may keep)
             kv mode=in|inout|own  typed [out=1]
             out [count=] (a field-copied record the callee fills: plain fields cross both
                  ways, pointer fields go in as null and come back only when the callee set
                  them; with count, an array of them)   records count= (an array of them)
    method-level: unsupported reason=..., retire param=<name|#index|this>,
                  custom name=<fn> [dir=h2g]
```

A method-level `custom` replaces the generated body with a hand-written function in
`xbsdk::` (`runtime/sdk_conv.h`); parameters it cannot classify only size the
stack. The default direction is g2h: `fn(x86b_thread *, Iface *self)` reads the
guest arguments and sets EAX itself. With `dir=h2g` the host proxy's method calls
`fn(const xb::HostProxy *, this_offset, slot, method, host args...)`, which makes
the guest call with `xb::Call` (`ISave::WriteAll`, `IRestore::ReadFields`, …).

Pointer arrays (`ptrarray`) of plain records with identical layouts (`Vector **`)
cross as window addresses.

A `typed` `void *` is a record the engine names at run time (`GuestWindow_NoteRecord`):
the guest gets a converted copy and the copy comes back after the call. Without `out=1`
the copy starts from the engine's record, so fields the mod leaves alone keep their
values, as they would on Windows. `out=1` starts it from zeros and is only right when the
callee writes every field. `IVPhysicsKeyHandler::SetDefaults` is in/out: Valve's
`CSolidSetDefaults` sets only `solid_t::params`, and `CSkipKeys` (used by
`PhysSolidOverride` for a prop's override script) sets nothing. With `out=1` that wiped
the prop's solid (game data, name, index, surface property): Entropy : Zero 2 props with
an override script got physics objects without an entity, and the first NPC to touch one
crashed `CCollisionEvent::ShouldSolvePenetration`. Engine callers therefore pass
initialized records (`CStaticProp::CreateVPhysics` zeroes its `solid_t`), because
pointer fields are converted on the way in.

A method selector applies to the interface and to every interface deriving from
it (`IAppSystem::QueryInterface ret iface_by_name name=pInterfaceName` covers
all app systems). Selectors without a signature match every overload.

Examples in use:

```
type CreateInterfaceFn factory
type vgui::VPANEL handle domain=vpanel
type CBaseHandle intlike get=ToInt()
type bf_write* custom name=bfwrite
field CGameTrace::m_pEnt iface type=IHandleEntity
"ICenterPrint::Print(wchar_t *)" #0 wstring
IPhysicsEnvironment::DestroyObject method retire param=#0
type MeshDesc_t* unsupported reason="mesh lock buffers need window storage"
```

## Coverage

Generated from the RTBR inventory: every factory name in
[factory-inventory.tsv](factory-inventory.tsv) that RTBR's `client.dll` or
`server.dll` contains and that both header sets declare, the object interfaces
they hand over (entities, trace filters, event listeners, physics callbacks,
VGUI client panels, material proxies, cvar accessors), and everything reached
from their signatures.

| | Interfaces | Methods | Generated | of which heuristic / annotated | Unsupported |
| --- | ---: | ---: | ---: | --- | ---: |
| guest → host | 117 | 3532 (+46 destructor slots) | 3417 (96.7%) | 279 / 351 | 115 |
| host → guest | 103 | 1680 | 1628 (96.9%) | 107 / 73 | 49 (+3 host-only) |
| engine objects in guest layout | 3 | 39 (+3 destructors) | 31 | 0 / 1 | 8 |
| 80 factory roots only | 80 | 2581 | 2505 (97.1%) | 232 / 334 | 76 |

All 169 interfaces compile, link (`x86b_bridge_link_check`) and register their
factory names. Per-method detail: `bridge/generated/coverage.tsv`.

### Factory interfaces

| Interface | Factory names | Dir | Methods | Generated (auto / heuristic / annotated) | Unsupported |
| --- | --- | --- | ---: | --- | ---: |
| `IClientEngineTools` | VCLIENTENGINETOOLS001 | g2h | 14 | 14 (14 / 0 / 0) | 0 |
| `ICvar` | VEngineCvar004 | g2h | 35 | 34 (32 / 0 / 2) | 1 |
| `IDataCache` | VDataCache003 | g2h | 15 | 15 (13 / 0 / 2) | 0 |
| `IDebugTextureInfo` | DebugTextureInfo001 | g2h | 6 | 6 (6 / 0 / 0) | 0 |
| `IEngineSound` | IEngineSoundClient003, IEngineSoundServer003 | g2h | 21 | 17 (17 / 0 / 0) | 4 |
| `IEngineTrace` | EngineTraceClient003, EngineTraceServer003 | g2h | 18 | 13 (8 / 5 / 0) | 5 |
| `IEngineVGui` | VEngineVGui001 | g2h | 2 | 2 (1 / 0 / 1) | 0 |
| `IFileSystem` | VFileSystem022 | g2h | 129 | 115 (71 / 21 / 23) | 14 |
| `IG15` | G15_INTERFACE_VERSION001 | g2h | 12 | 12 (6 / 6 / 0) | 0 |
| `IGameEventManager2` | GAMEEVENTSMANAGER002 | g2h | 12 | 12 (9 / 0 / 3) | 0 |
| `IGameUI` | GameUI011 | g2h | 38 | 38 (32 / 2 / 4) | 0 |
| `IGameUIFuncs` | VENGINE_GAMEUIFUNCS_VERSION005 | g2h | 7 | 6 (6 / 0 / 0) | 1 |
| `IHaptics` | HapticsInterface001 | g2h | 26 | 25 (24 / 0 / 1) | 1 |
| `IInputSystem` | InputSystemVersion001 | g2h | 41 | 41 (37 / 2 / 2) | 0 |
| `IMDLCache` | MDLCache004 | g2h | 45 | 43 (39 / 2 / 2) | 2 |
| `IMatSystemSurface` | MatSystemSurface008 | g2h | 174 | 173 (107 / 5 / 61) | 1 |
| `IMaterialSystem` | VMaterialSystem080 | g2h | 125 | 125 (113 / 9 / 3) | 0 |
| `IMaterialSystemHardwareConfig` | MaterialSystemHardwareConfig012 | g2h | 73 | 73 (73 / 0 / 0) | 0 |
| `IMaterialSystemStub` | VMaterialSystemStub001 | g2h | 126 | 126 (114 / 9 / 3) | 0 |
| `INetworkStringTableContainer` | VEngineClientStringTable001, VEngineServerStringTable001 | g2h | 7 | 7 (7 / 0 / 0) | 0 |
| `IP4` | VP4001 | g2h | 44 | 37 (24 / 11 / 2) | 7 |
| `IPhysics` | VPhysics031 | g2h | 13 | 13 (9 / 0 / 4) | 0 |
| `IPhysicsCollision` | VPhysicsCollision007 | g2h | 51 | 49 (37 / 10 / 2) | 2 |
| `IPhysicsSurfaceProps` | VPhysicsSurfaceProps001 | g2h | 9 | 9 (9 / 0 / 0) | 0 |
| `IProcessUtils` | VProcessUtils001 | g2h | 15 | 15 (10 / 3 / 2) | 0 |
| `IQueuedLoader` | QueuedLoaderVersion004 | g2h | 23 | 22 (16 / 4 / 2) | 1 |
| `ISceneFileCache` | SceneFileCache002 | g2h | 11 | 11 (7 / 0 / 4) | 0 |
| `IServerEngineTools` | VSERVERENGINETOOLS001 | g2h | 10 | 10 (10 / 0 / 0) | 0 |
| `IServerPluginHelpers` | ISERVERPLUGINHELPERS001 | g2h | 3 | 3 (3 / 0 / 0) | 0 |
| `IShadowMgr` | VEngineShadowMgr002 | g2h | 23 | 22 (18 / 4 / 0) | 1 |
| `ISoundEmitterSystemBase` | VSoundEmitter002 | g2h | 44 | 40 (36 / 2 / 2) | 4 |
| `ISourceVirtualReality` | SourceVirtualReality001 | g2h | 25 | 25 (23 / 0 / 2) | 0 |
| `ISpatialPartition` | SpatialPartition001 | g2h | 33 | 33 (33 / 0 / 0) | 0 |
| `IStaticPropMgrClient` | StaticPropMgrClient004 | g2h | 15 | 12 (5 / 6 / 1) | 3 |
| `IStaticPropMgrServer` | StaticPropMgrServer002 | g2h | 8 | 5 (2 / 2 / 1) | 3 |
| `IStudioRender` | VStudioRender025 | g2h | 47 | 43 (26 / 15 / 2) | 4 |
| `IUniformRandomStream` | VEngineRandom001 | g2h | 4 | 4 (4 / 0 / 0) | 0 |
| `IUploadGameStats` | ServerUploadGameStats001 | g2h | 7 | 7 (5 / 1 / 1) | 0 |
| `IVBAllocTracker` | VBAllocTracker001 | g2h | 3 | 3 (1 / 2 / 0) | 0 |
| `IVDebugOverlay` | VDebugOverlay003 | g2h | 19 | 19 (19 / 0 / 0) | 0 |
| `IVEfx` | VEngineEffects001 | g2h | 9 | 8 (6 / 2 / 0) | 1 |
| `IVEngineClient` | VEngineClient014 | g2h | 139 | 138 (127 / 10 / 1) | 1 |
| `IVEngineServer` | VEngineServer021 | g2h | 119 | 114 (102 / 9 / 3) | 5 |
| `IVModelInfo` | VModelInfoServer004 | g2h | 57 | 55 (48 / 7 / 0) | 2 |
| `IVModelInfoClient` | VModelInfoClient006 | g2h | 58 | 56 (48 / 8 / 0) | 2 |
| `IVModelRender` | VEngineModel016 | g2h | 25 | 21 (15 / 6 / 0) | 4 |
| `IVRenderView` | VEngineRenderView014 | g2h | 52 | 51 (46 / 5 / 0) | 1 |
| `IVTex` | VTEX_003 | g2h | 7 | 5 (3 / 0 / 2) | 2 |
| `IVideoServices` | IVideoServices002 | g2h | 27 | 27 (22 / 3 / 2) | 0 |
| `IVoiceServer` | VoiceServer002 | g2h | 3 | 3 (3 / 0 / 0) | 0 |
| `vgui::IInput` | VGUI_Input005 | g2h | 62 | 62 (41 / 6 / 15) | 0 |
| `vgui::IInputInternal` | VGUI_InputInternal001 | g2h | 84 | 84 (61 / 6 / 17) | 0 |
| `vgui::ILocalize` | VGUI_Localize005 | g2h | 18 | 18 (7 / 9 / 2) | 0 |
| `vgui::IPanel` | VGUI_Panel009 | g2h | 60 | 59 (0 / 0 / 59) | 1 |
| `vgui::ISchemeManager` | VGUI_Scheme010 | g2h | 15 | 15 (7 / 0 / 8) | 0 |
| `vgui::ISurface` | VGUI_Surface030 | g2h | 152 | 151 (92 / 3 / 56) | 1 |
| `vgui::ISystem` | VGUI_System010 | g2h | 34 | 34 (26 / 8 / 0) | 0 |
| `vgui::IVGui` | VGUI_ivgui008 | g2h | 30 | 30 (15 / 0 / 15) | 0 |
| `IBaseClientDLL` | VClient017 | h2g | 77 | 76 (64 / 5 / 7) | 1 |
| `IBotManager` | BotManager001 | h2g | 2 | 2 (2 / 0 / 0) | 0 |
| `ICenterPrint` | VCENTERPRINT002 | h2g | 6 | 6 (2 / 0 / 4) | 0 |
| `IClientDLLSharedAppSystems` | VClientDllSharedAppSystems001 | h2g | 3 | 3 (3 / 0 / 0) | 0 |
| `IClientEntityList` | VClientEntityList003 | h2g | 9 | 9 (6 / 0 / 3) | 0 |
| `IClientLeafSystemEngine` | ClientLeafSystem002 | h2g | 4 | 4 (4 / 0 / 0) | 0 |
| `IClientTools` | VCLIENTTOOLS001 | h2g | 45 | 45 (32 / 12 / 1) | 0 |
| `IClientVirtualReality` | ClientVirtualReality001 | h2g | 6 | 6 (4 / 0 / 2) | 0 |
| `IGameClientExports` | GameClientExports001 | h2g | 10 | 10 (10 / 0 / 0) | 0 |
| `IHLTVDirector` | HLTVDirector001 | h2g | 8 | 7 (7 / 0 / 0) | 1 |
| `IMaterialProxy` | *_IMaterialProxy003 | h2g | 4 | 4 (2 / 1 / 1) | 0 |
| `IPlayerInfoManager` | PlayerInfoManager002 | h2g | 2 | 2 (2 / 0 / 0) | 0 |
| `IPluginHelpersCheck` | PluginHelpersCheck001 | h2g | 1 | 1 (1 / 0 / 0) | 0 |
| `IPrediction` | VClientPrediction001 | h2g | 13 | 13 (13 / 0 / 0) | 0 |
| `IServerChoreoTools` | VSERVERCHOREOTOOLS001 | h2g | 4 | 4 (1 / 3 / 0) | 0 |
| `IServerDLLSharedAppSystems` | VServerDllSharedAppSystems001 | h2g | 3 | 3 (3 / 0 / 0) | 0 |
| `IServerGameClients` | ServerGameClients004 | h2g | 18 | 18 (14 / 2 / 2) | 0 |
| `IServerGameDLL` | ServerGameDLL009 | h2g | 42 | 42 (36 / 4 / 2) | 0 |
| `IServerGameEnts` | ServerGameEnts001 | h2g | 6 | 6 (6 / 0 / 0) | 0 |
| `IServerGameTags` | ServerGameTags001 | h2g | 1 | 1 (1 / 0 / 0) | 0 |
| `IServerTools` | VSERVERTOOLS002 | h2g | 32 | 32 (30 / 2 / 0) | 0 |
| `IShaderDLL` | ShaderDLL004 | h2g | 1 | 1 (1 / 0 / 0) | 0 |

### What is still unsupported, by cause

| Methods | Cause | Needed |
| ---: | --- | --- |
| 58 | Mesh and vertex/index buffer locks (`MeshDesc_t`, `VertexDesc_t`, `IndexDesc_t`, `CMeshBuilder`) on `IMatRenderContext`, `IMesh`, `IVertexBuffer`, `IIndexBuffer` | Window-backed lock storage with copy-back on unlock ([boundary.md](boundary.md)). The mod's own particle, sprite and beam rendering goes through these. |
| 36 | Containers by reference: `CUtlBuffer` (`IFileSystem::ReadFile`, `ReadToBuffer`, `WriteFile`, `IVModelInfo::GetModelKeyValue`), `CUtlVector<…>` outputs (`IEngineTrace::GetBrushesInAABB`, `IPanel::GetChildren`, `IEngineSound::GetActiveSounds`, P4) | The layouts lane's i386 container views (`CUtlBuffer_i386`); the adapter then fills the guest container through the guest allocator. |
| 21 | Pointer-to-pointer outs and returns without a policy (`ReadFileEx`'s `void **`, `OpenEx`'s `char **`, `GetAutoplayList`, `LightCacheHandle_t *`, `IMaterialVar **` and `IPhysicsObject **` returns) | One annotation each once their lifetime is known. |
| 7 | Private host virtuals (`ConVar::Create`, `ConCommand::Create`) | Called only by constructors; the mod's own ConVars construct guest-side. |
| 7 | Async file requests (`FileAsyncRequest_t`, `FSAsyncControl_t *`) | Window-backed request records and callback queuing on the owning thread. |
| 6 | `size_t *` outs (`IFileSystem`, `IVTex`) | `podptr` with a narrowing copy (easy, not needed so far). |
| 5 | `FlashlightState_t *` returns (`IShadowMgr`) | Stable storage per flashlight. |
| 4 | `CSteamID` (complete only on the host) | Steam is a separate path ([boundary.md](boundary.md)). |
| 3 | `CTraceListData` (concrete class with data) | Hand-written converter if the mod's leaf/entity list traces are used. |
| 25 | Single cases: physics save/restore (`physsaveparams_t` holds `ISave *`), `CSoundParametersInternal`, `CBitVec<>` references, `CFunctor`, `CMemoryFileBacking`, `CBotCmd`, `IMDLCache::GetHardwareData`, `IMatRenderContext::PrintfVA`/`Knob`, `IHaptics::ProcessHapticEvent` (varargs without a format), HTML controller | Case by case when a run reaches them; the log names each. |

### Not generated

- `VScriptManager009`: no host interface. Mapbase falls back to the vscript it
  links into the game DLLs (boundary.md).
- `GamepadUI001`: the interface header is not in Mapbase v7.0, and none is needed:
  the mod's client loads its own `gamepadui.dll` (PE32) and talks to it guest to guest.
  Entropy : Zero 2 always does (its client appends `-gamepadui`; `-nogamepadui` gives the
  old GameUI menu), RTBR only with `-gamepadui` or `SteamDeck=1`. GamepadUI reaches the
  engine through the client's factory and native GameUI as above, then calls
  `IGameUI::SetMainMenuOverride`.
- `NetworkSystemVersion001`, `VDmeMakeFileUtils001`, `VMDLLIB001`: no host (or
  no) header; lookups get NULL, as the reference allows.
- Older versions RTBR also exports (`ServerGameDLL008`, `ServerGameClients003`,
  `VSERVERTOOLS001`, `PlayerInfoManager001`): the engine asks for the newer one
  first. Adding one is a row in `interfaces.tsv` if a classic consumer needs it.
- `IHTMLChromeController` (guest only) and `IReplaySystem` (host only).

## Tests

`ctest --test-dir x86bridge/build` runs, without the game:

- **`x86bridge-bridge`** (`bridge_tests` + `bt_guest.dll`, i686, `-nostdlib`,
  lld-link, generated from `tests/bridgetest.h`): by-value structs and MSVC
  struct returns (4-, 12- and 32-byte), x87 float/double returns, 64-bit
  arguments and EDX:EAX returns, bool/short/char returns, overloads whose MSVC
  slots differ from declaration order, multiple inheritance with calls through
  the second base in both directions, base-pointer identity, guest varargs
  (`%d %s %.2f %lld %x %ls %5s %c`) and host varargs, nested host → guest →
  host → guest recursion, three extra host threads calling both ways, proxy
  identity and round trips, factories both ways, `QueryInterface`-style
  results, function pointer trampolines, pointer-array out parameters, an
  annotated out array, buffers, UTF-16 strings, destructor and `Release`
  retirement, an unsupported method's log line with `bt_guest.dll+0x…`.
- **`x86bridge-bridge-sdk`** (`bridge_sdk_tests` + `bt_sdk_guest.dll`,
  compiled against the Mapbase v7.0 headers): the real generated adapters for
  `IVDebugOverlay` (reordered `AddTextOverlay`/`ScreenPosition`/
  `AddTextOverlayRGB` overloads, varargs, `Color`/`QAngle` references),
  `IUniformRandomStream`, `IEngineTrace::TraceRay`/`ClipRayToEntity`
  (`trace_t` field conversion, surface name interned, `m_pEnt` mapped to the
  guest's own entity, a guest `ITraceFilter`, `CBaseHandle` reference return),
  host calls into guest `ICenterPrint` (reordered `char`/`wchar_t` overloads)
  and `IGameEventListener2` with a host `IGameEvent`.
- **`x86bridge-bridge-link`**: links all 169 SDK adapters and resolves
  factory names.

## What the integration step needs

Engine side (after in-process loading):

1. Link `x86bridge_abi` (and `x86bridge_bridge_rt`) into the module that runs
   the bridged game, which also links tier1 (the bit-buffer converters call
   out-of-line `bf_write`/`bf_read` members). At start-up call
   `xbgen::register_versions()`, `xb::set_log(...)` with the engine's logger, and
   `x86bh_set_factory_adapter(xb_factory_adapter, nullptr)`.
2. Nothing else is needed for factories: `IBaseClientDLL::Init` and
   `IServerGameDLL::DLLInit` convert the engine's `CreateInterfaceFn`s, and the
   mod's `ConnectTier*Libraries` lookups come back as guest proxies.
3. Install type hooks once the layouts lane's objects exist: `ConVar`,
   `ConCommand`, `ConCommandBase`, `IConVar` (native object ↔ window body;
   `IConVar` is the body + 24), `model_t` (native ↔ window token); then
   `ConCommandBase::SetGuestVTables` with `xb::guest_vtable(...)` (above).
4. The engine must not cast host proxies to concrete game classes
   ([boundary.md](boundary.md)). Where it needs the guest storage of an entity
   (datatable encode/decode), `xb::find_guest(proxy, &xbgen::IF_IServerUnknown)`
   (or the matching interface) gives the guest address.
5. Static props and the world in traces: `trace_t::m_pEnt` maps native
   `IHandleEntity` objects to guest proxies; the mod treats `m_pEnt` as a
   `CBaseEntity *`, so engine-side handle entities (static props) need a
   decision (world entity or NULL) before maps with props are traced.
6. Regenerate after the layouts lane's header changes are committed (the
   current output was generated against the working tree with its in-progress
   `edict.h`, `globalvars_base.h`, `string_t.h`).

### Requests to the layouts lane

- **Exported core API.** The adapters call `x86b_call`, `x86b_make_host_stub`,
  `x86b_arg`, `x86b_get_reg`/`set_reg`, `x86b_set_st0`, `x86b_map`/`unmap`,
  `x86b_base`, `x86b_guest`, `x86b_current_thread` from the module that links
  them. `libx86bridge_host.dylib` exports only `x86bh_*`; please export the
  `x86b_*` entry points too (or say which module should link the adapters).
- **`x86b_symbolize`.** The runtime uses the core's internal
  `x86b::symbolize` to print `module+RVA`; a public C entry in
  `include/x86bridge.h` would keep that working across the dylib boundary.
- **Type hooks** for `ConVar`/`ConCommand`/`ConCommandBase`/`IConVar` and
  `model_t` as described above, set before the first factory call.
- **`CBaseHandle`**: when `m_Index` becomes `uint32`, the layout is identical
  and the `intlike` annotations can go (regenerate; both work).
- **Container views** (`CUtlBuffer_i386`, `CUtlVector_i386<T>`) with growth
  through the guest-visible allocator: 30 methods wait on them.
- **Bit buffers**: `sdk_conv.cpp` copies engine bit buffers that are not in the
  window. Once the engine's message writers live in the window they pass
  through unchanged.

## What turned out easier or harder than expected

Easier:

- Clang's `MicrosoftVTableContext` gives exact MSVC slots, vfptr offsets and
  deleting-destructor positions directly, so overload reordering and multiple
  inheritance needed no special cases, and no dump text is parsed.
- The core's host stubs and nested `x86b_call` made both directions plain C++;
  nesting, threads and FPU returns worked in the first full test run.
- About 80% of guest → host and 86% of host → guest methods need nothing beyond
  their types. Per-call records with pointer fields (`trace_t` and friends) are
  generated from the dumped layouts instead of being written by hand.

Harder:

- Spelling host types in generated overrides (function-pointer and array
  parameters, protected nested types, names hidden by derived classes,
  protected virtuals) took member-pointer and alias tricks.
- Engine headers have side effects: inline destructors reference globals
  (`modelinfo`), inline bit-buffer code calls tier1, and the headers do not
  compile as C++20 (rewritten comparison operators), so SDK-including tests
  build as C++17.
- Typedef-level meaning the headers do not carry (`VPANEL` is a pointer on the
  host, `CBaseHandle` is `unsigned long`, `trace_t::m_pEnt` is really an
  `IHandleEntity`, `char *` parameters that are input strings) has to be
  annotated. The heuristics are listed per method in `coverage.tsv`.
- Identity is per `(address, interface)`, not per complete object: a guest
  object first handed over through a base interface keeps that proxy. Round
  trips stay consistent, but engine code comparing pointers obtained through
  different interfaces of one object should compare guest addresses
  (`xb::find_guest`).
