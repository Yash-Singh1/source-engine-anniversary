# ABI guard: finding layout and extent mistakes at run time

The generated adapters ([native-abi-adapters.md](native-abi-adapters.md)) decide from types
alone how each argument crosses. Where a type says too little they guess: a `void *` or an
incomplete type crosses as an opaque cookie, a `T *` as one `T`, a record field by field. A
wrong guess rarely crashes. The other side reads a record in the wrong layout
(`CMouthInfo`), reads past a one-element copy (shadow bone matrices, delayed flex weights) or
writes fields the copy-back drops. `X86B_ABI_GUARD` makes those mistakes fault, reports each
one with the crossing that caused it, and keeps the game running, so one campaign run finds
every place it reaches.

```sh
X86B_ABI_GUARD=/Volumes/Storage/sco/scratch-native-abi/abiguard/run1 \
    x86bridge/host/run_native.py --game rtbr --muted-sound x86bridge/build/host/libx86bridge_mute.dylib -- +map ...
x86bridge/runner/maptest/abiguard.py            # the RTBR campaign under the guard
x86bridge/runner/abi_guard_report.py <dir>      # hits, coverage by status, untested guesses
```

The value is the report directory (`1` writes to the working directory). Off by default;
when off, every check is one test of a global flag. In the game, reports are console lines
starting `abi-guard:` and files in the directory:

| File | Contents |
| --- | --- |
| `hits-<pid>.tsv` | One row per distinct hit as it happens: kind, summary, host and guest stacks. |
| `hit-counts-<pid>.tsv` | How often each hit occurred (written with the coverage). |
| `coverage-<pid>.tsv` | Every method that crossed, per direction, with its call count; every 30 s and at exit. |

## What it checks

| Kind | Mistake | How |
| --- | --- | --- |
| `host-deref-of-guest-opaque` | The engine dereferences a mod pointer that crossed as opaque (`void *`, incomplete type, a record the generator could not convert): it reads an i386 record as a native one. | `opaque_to_host` returns the address's alias in a 4 GiB `PROT_NONE` host reservation (alias base + guest address, 4 GiB aligned like the window). A load or store faults; the host fault filter (`x86b_set_host_fault_filter`, before the handler that preceded x86bridge) names the access (size, offset into the object, read or write), the crossing that produced the pointer, its type and the host stack, then rewrites every register holding an alias to the real window address and retries. `x86b_guest` and tier0's `GuestWindow_ToGuest` map an alias back, so it returns to the mod unchanged. |
| `guest-deref-of-host-opaque` | The mod dereferences an engine pointer that crossed as opaque (`SpatializationInfo_t`, `CSentence` before they were converted). Without the guard this is a crash. | Host pointers outside the window get tokens in a `PROT_NONE` guest region, 256 bytes apart, so the offset into the record is exact. The guest fault filter (`x86b_set_guest_fault_filter`, before the PE layer's SEH) reports the access, the crossing and type, guest and host stacks, and redirects the registers holding tokens to a zero-filled sink. |
| `copy-overrun` | A copy is one element where the receiver reads or writes several (`count=1` default, `ret_slot` of `sizeof(*r)`): shadow bone matrices, delayed flex weights. | Scratch copies (h2g pointer arguments, field-copied records, strings, struct returns) and by-reference returns are placed so they end against a `PROT_NONE` page (16 KiB host pages, 192 per thread for scratch, a ring of 64 for returns). The first access past the end is reported with the method, copy kind and size, and how far past; the page then opens until the copy is released. |
| `record-dropped-guest-writes` | The mod wrote a field of a field-copied record that the converter does not copy back (a field only the guest layout has). | Scratch is zero filled. Each generated converter (`records.cpp`) carries the guest byte ranges it copies and the guest's field names; after the call, nonzero bytes in guest fields outside those ranges are reported by name. |
| `record-guest-only-fields` | A field-copied record has guest fields the host has no counterpart for; the mod reads zero there (before the guard, whatever an earlier call left in scratch). | Reported once per record and method, as information. |
| `interface-from-non-object` | A value crossing as an interface pointer is no object (a handle cast to a pointer, an uninitialized out value): the engine gets NULL or a proxy of garbage. | `host_of` reports guest addresses that are unreadable or have no MSVC RTTI. |

What it does not see: a guest pointer the engine uses as a typed pointer (pod pointers, mirrors)
whose layout the generator thinks identical but is not (the static audit,
[abi-audit.md](abi-audit.md), compares layouts); engine writes past a guest object passed
directly (window memory crosses without a copy); kernel accesses through an alias (a system
call gets `EFAULT`, no fault); reads of guest-only fields (they read zero, reported once).

Side effects: guarded copies are 4-byte aligned unless the record's size is a multiple of
its alignment (then exact); pointer comparisons between an alias and the same object reached
another way (a mirror) differ; host code that calls `GuestWindow_Contains` on an alias takes
the native branch (the hit names it). `X86B_ABI_GUARD_NOALIAS=<type>,...` exempts opaque types
from aliasing after triage (`void` for `void *`).

## Pieces

| Where | What |
| --- | --- |
| `bridge/runtime/abi_guard.cpp`, `abi_guard.h` | Regions, fault filters, reports, coverage. |
| `bridge/runtime/runtime.cpp` | Calls into it from `self_slow`/`Call` (coverage), `Scratch` (frames, guarded copies), `ret_slot`, `opaque_to_host`/`opaque_to_guest`, `host_of`. Scratch is zero filled with or without the guard. |
| `bridge/gen/generate.py` | `RecordGuard` tables and the `guard_record_fill`/`guard_record_back` calls in every field converter. |
| `core/x86bridge.cpp`, `core/darwin.cpp`, `include/x86bridge.h` | `x86b_set_guest_fault_filter`, `x86b_set_host_fault_filter`, `x86b_set_guest_alias`. |
| `runner/maptest/abiguard.py`, `runner/abi_guard_report.py` | The campaign and its report. |

## Campaign (2026-12-02)

`runner/maptest/abiguard.py`, RTBR 3.1 on the native-ABI path, every scenario in its own
process with the sound system on and muted (`--muted-sound`, `snd_mute_losefocus 0`; every run
logged `x86bridge_mute: loaded`), the user's `config.cfg` and `videoconfig_mac.cfg`, nothing
frontmost. Reports: `/Volumes/Storage/sco/scratch-native-abi/abiguard/` (`run3/` is the full
set with the final guard, `veh2/` and `run4/` the reruns after the fix; `report-final.md`).

| Scenario | What it does |
| --- | --- |
| startup | startup videos (`--vid`), main menu, every dialog, achievements panel, bonus maps |
| options | video options applied in a water map: AA, anisotropy, picmip, water, shadows, HDR levels, resolution, vsync, queue mode |
| saves, fresh | save, quick save, autosave and loads in one process; then five of those saves (trainstation01, lab01, outercanals02, wastelandjeep01) loaded in a new process |
| chain | the campaign in one process, 40 maps, every exit taken |
| lipsync, story | a choreographed scene with speech and captions; scripted scenes on intro, trainstation01, eliden with captions |
| vehicles | airboat (spawned and the map's), jalopy and buggy entered and driven, gun fired |
| combat | eight NPC types, every weapon fired, grenades, RPG, explosion, damage, deaths, decals |
| physics | gravity gun pull, hold and punt of props and a ragdoll, mega cannon, gravity and timescale changes |
| flashlight, water, effects, hud | flashlight on NPCs and walls, expensive water above and below the surface, fire, sparks, smoke, particles, sprites, beams, ropes, weapon switching, zoom, pickups, damage, pause menu |

Coverage (`report-final.md`): 1200 adapter methods crossed (958 of 3641 guest → host, 242 of
1617 host → guest): 900 of 4112 `auto`, 209 of 644 `annotated`, 88 of 363 `heuristic`; no
unsupported slot was called. In one vehicles process the guard placed 19.3 M copies and 2.7 M
by-reference returns against guard pages, handed out 843 k aliases and 7.7 k tokens and checked
86 k field-copied records.

Hits:

| Hit | Verdict |
| --- | --- |
| `interface-from-non-object`: `IHandleEntity 0x00127fa0 from IStaticPropMgrClient::AddDecalToStaticProp` (vehicles: airboat gunfire on static props) | **Bug, fixed** (a59452506). The engine fills the trace when `doTrace` is set and the mod passes an uninitialized one; the adapter converted it in and made guest stack garbage into an `IHandleEntity` proxy on every static prop decal. `AddDecalToStaticProp` and `AddColorDecalToStaticProp` now take it `out`. |
| `host-deref-of-guest-opaque` from `IClientEntity::GetDataTableBasePtr`, `IVEngineServer::PlaybackTempEntity`, `IServerGameClients::GetPlayerState` (`CPlayerState`), `INetworkStringTable::AddString`, `ISaveRestoreOps::*` | By design (checked against the engine code with the audit lane): the datatable code writes and reads guest entities and temp entity senders with the guest offsets the imported tables carry; `PlayerState.h` reads the 52-byte i386 view; string table user data is a byte blob of the given length; native save-restore ops get fields in window copies of native records. Default exemptions. |

No copy overrun, no dropped record write and no guest dereference of an engine pointer occurred
in any scenario after the guard's copies were made to end exactly at the guard page.

The vehicles scenario also stopped once in `server.dll` (`CPropAirboat`, vftable slot 59: a
driver `EHANDLE` at +0x76c used without a check) after the driver left with `+use` and the
scenario then fired `ExitVehicle` as well. It happens the same without the guard, and not with
`+use` alone: an input sequence no player produces, not a crossing. The scenario leaves with
`+use` only.

Not covered: 275 `heuristic` methods were never called (`report-final.md` lists them: Perforce,
G15, shader API constants, studio render lighting and decal lists, physics serialization,
`IClientTools`, flex weights); the custom return rings in `runtime/sdk_conv.cpp`
(`DrawModelSetup`, `DrawModelShadowSetup`, flex weights) are not guarded; the jeep that
`ch_createjeep` makes does not exist in Mapbase (`prop_vehicle_hl2buggy`), the APC on lab01 is
not drivable. The engine also printed `Too many vertex format changes in frame, whole world not
rendered` for a few frames on outercanals01 with the airboat (for the renderer lane).
