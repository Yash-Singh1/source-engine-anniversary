# Native ABI layouts: SDK records shared with 32-bit mod code

The native arm64 engine loads a mod's 32-bit `client.dll` and `server.dll` in
process. FEX runs only the mod's code. The mod reads and writes some engine
objects directly, with no call the bridge could intercept: inline SDK methods,
public fields, and the static tier1/mathlib code compiled into each DLL. The
engine also reads some objects the mod owns. This file lists those records and
how the engine stores or reads each one.

The adapter lane (`x86bridge/bridge/`, [native-abi-adapters.md](native-abi-adapters.md))
converts interface calls. This lane gives every record below one in-memory
representation that both sides use. Nothing is mirrored or synchronised.

Offsets are bytes for the i686 MSVC ABI as measured by the probes in
[record-offsets.txt](record-offsets.txt) (Mapbase v7.0 i686, which matches the
SDK 2013 dump wherever both have the field). RTBR is a Mapbase 7.0 fork; where
Mapbase and the SDK differ, the Mapbase layout is the one used.

## Kinds of crossing

| Kind | Meaning | What the engine does |
| --- | --- | --- |
| **E** engine-owned, mod-visible | The engine allocates it. The mod keeps a pointer and reads or writes fields inline, often every frame. | The engine stores the record itself in the i386 layout inside the 4 GiB guest window. Native engine and native game code use the same object through 64-bit pointers into the window. Pointer fields become 32-bit window references. |
| **M** mod-owned, engine-read | The mod allocates it, in guest memory, and hands the engine a pointer. | The engine reads and writes it through an i386 *view* struct (same layout, references instead of pointers). A native game DLL hands over native objects of the same converted type, so one code path serves both. Where the native type cannot change (vtables, member function pointers), the engine keeps two readers and selects by origin. |
| **C** per-call record | Passed by value or by reference for the duration of one call. | The generated adapter copies and converts. No storage change. |
| **H** opaque handle | The mod only stores and compares the value. | 32-bit tokens with a host lookup table. |

"Pointer field" means a field the mod dereferences or compares. Each one becomes
one of:

- `gref<T>`: a 32-bit guest address of a `T` in the window. Native code reads it
  as `T *` (`window base + value`, 0 is null). It is a plain `T *` in the i386
  guest-engine build, so the layout there is unchanged.
- `gstr`: a `gref<const char>` whose text lives in the window. Assigning a host
  string interns a copy in the window string pool.
- `hostslot<T>`: the i386 slot holds the value the mod expects (a guest
  pointer to a guest object, or 0), and the native pointer the engine needs
  lives in the slot's *host shadow*: tier0 maps one 16-byte entry per 4-byte
  guest slot at `g_pGuestWindowShadow[g / 4]` (16 GiB of address space, backed
  only where written), holding the native pointer and the slot value it belongs
  to. A native write stores the pointer there and the marker 1 in the slot. When
  mod code has written a guest object inline, the first read calls
  `GuestWindow_Resolve(guest, type)`, which the adapter lane implements
  (`GuestWindow_SetResolver`) to return its native proxy, and caches the
  answer. Used where the pointee is a native C++ object that cannot live in the
  window (entities, networkables). A `hostslot` must itself be in the window.

Reference types, window allocation and window statics are in
`public/tier0/guestwindow.h` and `public/tier0/gref.h`. Every converted type has
`static_assert`s on its size and on each field offset, written against the
numbers in this file, and compiled in both the arm64 and i386 builds.

## Summary

| Type | i386 size | Kind | Status |
| --- | ---: | --- | --- |
| `CGlobalVarsBase`, `CGlobalVars` | 60, 88 | E | **converted** |
| `string_t` (fields of shared records) | 4 | E/M | **`gstring_t`** in shared records; game `string_t` unchanged |
| `ConCommandBase`, `ConVar`, `ConCommand` | 24, 72, 36 | E and M | **converted** (window body) |
| `CCommand` | 1288 | C (engine-built, mod-read) | **custom** (`runtime/sdk_conv.cpp`) |
| `CBaseEdict`, `edict_t`, edict array | 16, 20 | E | **converted** (`hostslot` pointers) |
| `CSharedEdictChangeInfo`, `IChangeInfoAccessor` | 4004, 4 | E | **moved to the window** (layout already identical) |
| `PVSInfo_t` | 32 | M | **i386 view** (`PVSInfo_i386`) |
| `CCheckTransmitInfo` | 8504 | E | **custom** (window copy, copied back) |
| `bf_write`, `bf_read` | 24, 24 | E and C | **custom** |
| `KeyValues` | 32 | E and M | **tree copy** (`kv` policy) |
| `CUtlMemory`, `CUtlVector`, `CUtlString`, `CUtlBuffer` | 12, 20, 16, 48 | M (engine fills mod containers) | **views done** (`tier1/utl_i386.h`; `CUtlString` planned) |
| `CSaveRestoreData`, `CSaveRestoreSegment`, `CGameSaveRestoreInfo` | 1440, 24, 1412 | M | **i386 twin**, synced per crossing (`bridge/engine/saverestore.cpp`) |
| `datamap_t`, `typedescription_t` | 24, 52 | M and E | **i386 copies** (engine tables: `ForeignGame_GuestFields`; native maps: `runtime/datamap_conv.cpp`) |
| `SendProp`, `SendTable`, `ServerClass` | 80, 20, 20 | M | **imported** into native tables (`bridge/engine/datatables.cpp`) |
| `RecvProp`, `RecvTable`, `ClientClass` | 60, 20, 24 | M | **imported** into native tables |
| `DVariant`, `CRecvProxyData`, `CSendProxyRecipients` | 16, 28, 32 | C | adapter |
| `CStandardSendProxies`, `CStandardRecvProxies` | 44, 20 | M | **mapped** to the native proxies |
| `CUserCmd` | 84 (HL2 flags) | game-local | none |
| `Ray_t` | 80 | C | identical layout, share bytes |
| `trace_t`/`CGameTrace`, `csurface_t` | 84, 8 | C | adapter |
| `model_t` | opaque | H | **token** |
| `studiohdr_t`, `studiohdr2_t`, `mstudio*` | 408, 256, … | E | **window model cache** |
| `virtualmodel_t`, `virtualgroup_t` | 168, 144 | E | **i386 copy** (`bridge/engine/models.cpp`) |
| `vcollide_t` | 12 | E | **hooks** (window record) |
| `surfacedata_t` | 96 | E | **moved to the window** |
| `dlight_t` | 64 | E | **moved to the window** |
| `client_textmessage_t` | 64 | E | **i386 copies** (type hook) |
| `FlashlightState_t` (Mapbase) | 160 | C | adapter, Mapbase variant (`ASW_PROJECTED_TEXTURES`) |
| `CBaseHandle` | 4 | E/M/C | **converted** (`uint32 m_Index`) |
| MDL cache frame-unlock counters | 4 each | E | **moved to the window** |
| Engine-returned C strings, string-table user data | n/a | E | **interned window copies**; string tables store user data in the window |
| `CPlayerState` | 52 | M | **i386 view** (`CPlayerState_i386`, `CPlayerStateRef`) |
| `OverlayText_t` | 572 | E | **window copies** of the list (type hook) |
| `DrawModelState_t`, bone matrices | 28, 48·n | C | adapter; `DrawModelSetup` returns bones in a window ring |
| `CViewSetup`, `player_info_t`, `InputEvent_t`, `vgui::Vertex_t`, `Vector`, `QAngle`, `matrix3x4_t`, `VMatrix`, `cplane_t`, `mstudiobone_t` … | identical | C | share bytes |

## Engine-owned records the mod touches inline (E)

### CGlobalVarsBase, CGlobalVars: 60, 88 bytes

The engine owns `g_ServerGlobalVariables` and `g_ClientGlobalVariables`. It
passes them to `IServerGameDLL::DLLInit` and `IBaseClientDLL::Init`. Both game
DLLs keep `gpGlobals` and read `curtime`, `frametime`, `tickcount`,
`interval_per_tick`, `maxClients`, `mapname` and the rest inline, every frame.

| Off | Field | i386 | Native before | Plan |
| ---: | --- | --- | --- | --- |
| 0–40 | `realtime` … `network_protocol` | scalars | same | unchanged |
| 44 | `pSaveData` | `CSaveRestoreData *` | 8-byte pointer | `gref<CSaveRestoreData>` |
| 48 | `m_bClient` | bool | | unchanged |
| 52, 56 | `nTimestampNetworkingBase`, `nTimestampRandomizeWindow` | int | | unchanged |
| 60 | `mapname` | `string_t` | 8 bytes | `gstr` |
| 64 | `mapversion` | int | | |
| 68 | `startspot` | `string_t` | 8 bytes | `gstr` |
| 72 | `eLoadType` | enum (int) | | |
| 76–79 | `bMapLoadFailed`, `deathmatch`, `coop`, `teamplay` | bool | | |
| 80, 84 | `maxEntities`, `serverCount` | int | | |

Done (`public/globalvars_base.h`, `public/edict.h`, `I386_LAYOUT_CHECK` blocks
next to each class). The engine's two objects are references to window objects,
`CGlobalVars &g_ServerGlobalVariables = *WindowNew<CGlobalVars>( false )`, so
existing code keeps its names and `&g_ServerGlobalVariables` is a window
address. `pSaveData` is a `gref<CSaveRestoreData>`. Save data comes from the
engine's `SaveAllocMemory`, which now carves a 32 MiB window block instead of a
`CMemoryStack`, or from the mod's `SaveInit` (guest memory); the engine's two
stack `currentLevelData` records became `CWindowScoped<CSaveRestoreData>`.
`mapname` and `startspot` are `gstring_t`: four bytes, converting to and from
`string_t`; assigning interns a window copy of the text (`GuestWindow_String`).
In client builds, which use `NO_STRING_T`, `gstring_t` is `gstr`.

### string_t: 4 bytes

`string_t` is a pointer wrapper. Game code uses it everywhere in entity fields,
with `MAKE_STRING` on literals and on the game's string pool, so the general
type stays a native pointer: converting it would force every native game string
into the window. Shared records use `gstr`, which has the i386 layout and
converts to and from `string_t`. Mod-owned `string_t` fields the engine reads
(save/restore of `FIELD_STRING`, entity key values) are guest addresses read
through the datamap views below.

### ConCommandBase, ConVar, ConCommand: 24, 72, 36 bytes

The mod gets engine cvars from `ICvar::FindVar`, `FindCommandBase` and
`GetCommands`, and through `ConVarRef`. Its static tier1 code then reads them
inline: `ConVar::GetFloat/GetInt/GetString/GetBool` read
`m_pParent->m_fValue/m_nValue/m_pszString`, `ConVarRef` reads the same through
`m_pConVarState`, `IsFlagSet` reads `m_nFlags` (through `m_pParent` for
ConVars), `GetName` reads `m_pszName`, and `GetNext` walks `m_pNext`. The engine
in turn links the mod's own `ConVar` and `ConCommand` objects into its list,
writes their `m_pParent` when a client and server cvar share a name, sets
`m_bRegistered`, and reads their values and flags.

i386 layout (vptrs are guest vftable addresses):

| Off | ConCommandBase | | Off | ConVar (cont.) | | Off | ConCommand (cont.) |
| ---: | --- | --- | ---: | --- | --- | ---: | --- |
| 0 | vptr `ConCommandBase` | | 24 | vptr `IConVar` | | 24 | command callback (fn or `ICommandCallback *`) |
| 4 | `m_pNext` | | 28 | `m_pParent` | | 28 | completion callback (fn or `ICommandCompletionCallback *`) |
| 8 | `m_bRegistered` | | 32 | `m_pszDefaultValue` | | 32 | bit flags: has-completion, new-callback, callback-interface |
| 12 | `m_pszName` | | 36 | `m_pszString` | | | |
| 16 | `m_pszHelpString` | | 40 | `m_StringLength` | | | |
| 20 | `m_nFlags` | | 44 | `m_fValue` | | | |
| | | | 48 | `m_nValue` | | | |
| | | | 52, 56 | `m_bHasMin`, `m_fMinVal` | | | |
| | | | 60, 64 | `m_bHasMax`, `m_fMaxVal` | | | |
| | | | 68 | `m_fnChangeCallback` | | | |

A native C++ object cannot carry a 4-byte vptr, so the record is split:

- The **body** is a plain struct with exactly the i386 layout above
  (`ConCommandBaseBody`, `ConVarBody`, `ConCommandBody` in
  `public/tier1/convar_body.h`). All state the mod can see is stored there and
  only there: name, help, flags, registration, next link, parent link, default,
  value string, numeric values, limits. Pointer fields are `gref`/`gstr`.
- The native `ConCommandBase`/`ConVar`/`ConCommand` object keeps its vtables, its
  native callbacks and a pointer to its body. Its accessors read and write the
  body. `m_pParent` and `m_pNext` are kept as native pointers too, for virtual
  dispatch, and every write updates both.
- Engine bodies are allocated from the window when the object is constructed,
  including statically declared ConVars (tier0 reserves the window on first
  use). A 16-byte prefix in front of each body holds the native object's address
  and a tag; `ConCommandBase::FromBody` maps an engine body back to its native
  object and returns NULL for anything outside tier0's arena (mod objects). The
  body's two vptr slots hold guest vftables that the adapter lane supplies per
  class (`SetGuestVTables`); until then they hold 0 and the mod cannot call
  virtuals on engine cvars.
- A mod's own ConVar is its own body: when the adapter lane registers a guest
  ConVar with the engine, it constructs a native proxy with
  `ConVar::AttachBody(guest address)`. Values the engine reads and writes then
  land in the mod's object, and `m_pParent` links work across the two sides.
- `m_fnChangeCallback` in an engine body is 0. Native change callbacks stay in
  the native object. A guest callback on a guest ConVar stays in the guest body
  and is called through the adapter lane.
- `m_pszString` points at a window buffer, reallocated with the window allocator
  when the value grows. A destructor frees it only for a body the engine owns.

Done (`public/tier1/convar.h`, `tier1/convar.cpp`, `vstdlib/cvar.cpp`). Code
reaches the fields through `Base()` and `Var()` (the body's field groups), the
links through `GetNext()`/`SetNext()` and `Parent()`/`SetParent()`, which keep
the native pointer and the body reference in step, and the native change
callback through `ChangeCallback()`. In the 32-bit build the field groups are
ordinary members, so the object keeps the SDK layout and `gref` is a pointer.
The `ConCommand` callback unions stay native in the 64-bit build; its body has
12 zero bytes there, which only matter for the mod's own commands.

### CCommand: 1288 bytes

The engine tokenizes a command line and calls `ConCommand::Dispatch(const
CCommand &)`. The mod's handlers read `ArgC()`, `Arg(i)`, `ArgS()` and
`operator[]` inline. Fields: `m_nArgc` 0, `m_nArgv0Size` 4,
`m_pArgSBuffer[512]` 8, `m_pArgvBuffer[512]` 520, `m_ppArgv[64]` 1032 (pointers
into the object's own buffers). Plan: `m_ppArgv` becomes `gref<const char>[64]`,
which makes the native layout identical. A `CCommand` that crosses to the mod
must then be in the window: the adapter copies the 1288 bytes into a per-thread
window scratch and rebases the 64 argv references by the copy's displacement
(they all point into the same object). The engine's own `CCommand` objects stay
where they are.

### CBaseEdict, edict_t and the edict array: 16, 20 bytes

The server DLL gets `edict_t *` from `CreateEdict`, `PEntityOfEntIndex` and
`gpGlobals`-relative arithmetic, and reads and writes `m_fStateFlags`
(`FL_EDICT_CHANGED`, `FL_EDICT_FREE`, `FL_EDICT_FULLCHECK` …),
`m_NetworkSerialNumber`, `m_EdictIndex`, `m_pNetworkable`, `m_pUnk` and
`freetime` inline. It computes indices by pointer subtraction with a 20-byte
stride.

| Off | Field | Plan |
| ---: | --- | --- |
| 0 | `m_fStateFlags` | unchanged |
| 4 | `m_NetworkSerialNumber` (short) | unchanged |
| 6 | `m_EdictIndex` (short) | unchanged |
| 8 | `m_pNetworkable` | 32-bit slot; host side table |
| 12 | `m_pUnk` | 32-bit slot; host side table |
| 16 | `freetime` | unchanged |

Done (`public/edict.h`, `engine/sv_main.cpp`, `engine/pr_edict.cpp`,
`engine/vengineserver_impl.cpp`). `m_pNetworkable` and `m_pUnk` are
`hostslot<IServerNetworkable>` and `hostslot<IServerUnknown>`, so `edict_t` is
20 bytes again and the inline accessors keep their source: a native game's
`SetEdict` and `edict()->m_pNetworkable = ...` store native pointers in the
shadows, and in a bridged game the mod's inline writes store its own guest
objects, which the engine resolves to the adapter lane's proxies on first read.
`SV_AllocateEdicts` allocates the edict array and the `IChangeInfoAccessor`
array from the window (freed at the next spawn, like the hunk allocations they
replace), so every `edict_t *` is a valid guest pointer as is.
`g_SharedEdictChangeInfo` is a window object.

### CSharedEdictChangeInfo, IChangeInfoAccessor: 4004, 4 bytes

`IVEngineServer::GetSharedEdictChangeInfo` returns the engine's global
`g_SharedEdictChangeInfo`, and `GetChangeAccessor(edict)` returns a pointer into
the engine's accessor array. The mod's `CBaseEdict::StateChanged` code updates
both inline. The layouts are already identical on both ABIs (only `unsigned
short` fields). Done: both are window allocations (see the edict array above).

### CCheckTransmitInfo: 8504 bytes

The engine builds one per client snapshot and passes it to
`IServerGameEnts::CheckTransmit`; the mod reads `m_pClientEnt`, `m_PVS`,
`m_nPVSSize`, `m_AreasNetworked`, `m_Areas`, `m_AreaFloodNums`, `m_nMapAreas`
and sets bits through `m_pTransmitEdict` and `m_pTransmitAlways`
(`GetPrevCheckTransmitInfo` also returns one).

| Off | Field | Plan |
| ---: | --- | --- |
| 0 | `m_pClientEnt` (`edict_t *`) | `gref<edict_t>` (edicts are in the window) |
| 4 | `m_PVS[8192]` | |
| 8196 | `m_nPVSSize` | |
| 8200 | `m_pTransmitEdict` (`CBitVec<2048> *`) | `gref`; bit vectors allocated in the window |
| 8204 | `m_pTransmitAlways` | `gref` |
| 8208 | `m_AreasNetworked` | |
| 8212 | `m_Areas[8]` | |
| 8244 | `m_AreaFloodNums[256]` | |
| 8500 | `m_nMapAreas` | |

Plan: the per-client transmit info and the bit vectors it points to are
allocated from the window by the frame snapshot code.

### bf_write, bf_read: 24 bytes each

`IVEngineServer::UserMessageBegin` and `EntityMessageBegin` return the engine's
message `bf_write`; the mod writes into it with its own tier1 bit writer.
`IBaseClientDLL::DispatchUserMessage`, `ProcessUsercmds`,
`IGameEventManager2::UnserializeEvent` and others hand the mod a `bf_read` to
consume inline, and `WriteUsercmdDeltaToBuffer` a `bf_write` to fill.

| Off | `bf_write` | `bf_read` | Plan |
| ---: | --- | --- | --- |
| 0 | `m_pData` (`unsigned long *`) | `m_pData` (`const unsigned char *`) | `gref<uint32>` / `gref<const unsigned char>` |
| 4 | `m_nDataBytes` | same | |
| 8 | `m_nDataBits` | same | |
| 12 | `m_iCurBit` | same | |
| 16, 17 | `m_bOverflow`, `m_bAssertOnOverflow` | same | |
| 20 | `m_pDebugName` | same | `gstr` |

The arm64 build already uses a 32-bit `bitbuf_ulong_t`, so the payload words
match. Plan: convert the field types; the engine's user-message and
entity-message writers and their payload buffers are window allocations (the
writers live in `CVEngineServer`, `CClientState` and the demo code). A
`bf_read`/`bf_write` that the engine builds on its stack over a native buffer is
copied by the adapter into a window descriptor over a window copy of the
payload, and the read position (`m_iCurBit`, `m_bOverflow`) copied back after
the call.

### KeyValues: 32 bytes

Shared both ways: the engine hands out KeyValues (game events,
`GetModelKeyValueText` consumers, VGUI messages, material and `gameinfo` data),
and the mod creates KeyValues whose memory comes from the engine's
`IKeyValuesSystem::AllocKeyValuesMemory` and passes them to the engine
(`ServerCommandKeyValues`, VGUI `PostMessage`). The mod's tier1 code walks them
inline and resolves key names through `KeyValuesSystem()->GetStringForSymbol`.

| Off | Field | Plan |
| ---: | --- | --- |
| 0 | `m_iKeyName` (24 bits) + `m_iKeyNameCaseSensitive1` (8 bits) | `int32` (native was `intp`) |
| 4 | `m_sValue` | `gref<char>` |
| 8 | `m_wsValue` (UTF-16) | `gref<uint16>`; native accessors convert to and from 4-byte `wchar_t` |
| 12 | union `m_iValue`/`m_flValue`/`m_pValue`/`m_Color` | `m_pValue` is a 32-bit slot |
| 16 | `m_iDataType` | |
| 17 | `m_bHasEscapeSequences` | |
| 18 | `m_iKeyNameCaseSensitive2` (Mapbase: `m_bEvaluateConditionals` + unused) | Mapbase variant |
| 20 | `m_pPeer` | `gref<KeyValues>` |
| 24 | `m_pSub` | `gref<KeyValues>` |
| 28 | `m_pChain` | `gref<KeyValues>` |

Plan: KeyValues nodes and their strings are allocated in the window through the
single shared `IKeyValuesSystem` (so the symbol table is shared), and
`AllocKeyValuesMemory` returns window memory. `m_pValue` (`TYPE_PTR`) holds a
32-bit value; native code that stores host pointers there goes through a host
side table keyed by the node. Wide strings are stored as UTF-16 in the window,
and native `GetWString` converts into a per-node cache.

### Studio model data: studiohdr_t 408, studiohdr2_t 256, mstudio* records

The client and server read model data inline through `studio.h` (bones,
sequences, animations, attachments, hitboxes, pose parameters, flex data), all
self-relative offsets from the header, and `CStudioHdr` reads
`virtualmodel_t` through `GetVirtualModel`. The pointers come from
`IVModelInfo::GetStudiomodel`, `IMDLCache::GetStudioHdr` and `LockStudioHdr`.

Plan: the MDL cache loads studio data into window memory, so the whole
self-relative image is valid for both sides. The header's runtime pointer slots
(`virtualModel`, `animblockModel`, `pVertexBase`, `pIndexBase`, and the
`studiohdr2_t` fields the arm64 build relocates) become 32-bit window
references in the i386 positions; `virtualmodel_t` (168), `virtualgroup_t` (144)
and their `CUtlVector`s get the i386 layout and window allocation. Vertex data
(`vertexFileHeader_t` 64, identical) is loaded into the window when the mod asks
for it. The mutexes in `virtualmodel_t` stay in a host-side shadow.

### vcollide_t: 12 bytes

`IVModelInfo::GetVCollide` returns the engine's per-model collision record; the
mod reads `solidCount`, `isPacked`, `descSize`, `solids[]` (4) and `pKeyValues`
(8). Plan: allocate the record and its `solids` array in the window, store
`CPhysCollide` as 32-bit tokens (the mod passes them back to vphysics), and copy
the key-value text into the window.

### surfacedata_t: 96 bytes

`IPhysicsSurfaceProps::GetSurfaceData` returns a pointer into vphysics' table,
read inline every footstep and impact. Layout identical. Done: each
`CSurface` in `vphysics/physics_material.cpp` keeps its `surfacedata_t` in the
window (a reference member, shared by copies of the surface).

### dlight_t: 64 bytes

`IVEfx::CL_AllocDlight`, `CL_AllocElight` and `GetElightByKey` return pointers
into the engine's `cl_dlights`/`cl_elights` arrays; the client writes origin,
radius, colour, die and decay inline. Pointer-free and identical. Done:
`cl_dlights` and `cl_elights` are references to window arrays
(`engine/cl_main.cpp`), so `sizeof` and indexing are unchanged.

### client_textmessage_t: 64 bytes

`IVEngineClient::TextMessageGet` returns an engine record whose
`pVGuiSchemeFontName` (36), `pName` (40), `pMessage` (44) and `pClearMessage`
(60) the HUD reads inline. Done: an i386 copy per engine record (type hook in
`bridge/runtime/sdk_conv.cpp`). The client also writes it: `CHudMessage::MsgFunc_HudMsg`
fills the `__NETMESSAGE__n` records and reads the text into `pMessage` with a length of
512 (the engine's `gNetworkTextMessageBuffer`), then gets the record again by name to draw
it. So each copy has its own text buffer of at least 512 bytes, and a crossing takes only
the fields the engine changed since the last one, keeping what the mod wrote. (An interned
`gstr` for the text was the string pool's shared `""`: a `game_text` overwrote the arena
after it, and the exit freed a `ConVar` string with a broken header.)

### MDL cache frame-unlock counters

`IMDLCache::GetFrameUnlockCounterPtr` and `IDataCache` equivalents return an
`int *` the mod polls every frame. Done: `CDataCacheSection::m_nFrameUnlockCounter`
is a reference to a window `int` (`datacache/datacache.h`).

### Engine-returned strings and user data

`GetGameDirectory`, `GetLevelName`, `GetModelName`, string table `GetString`
and `GetStringUserData`, `GetClientConVarValue`, `Key_LookupBinding`,
`GetMapEntitiesString` and similar return engine-owned `const char *` or
`const void *` that the mod keeps or reads after the call. Plan: the adapter
returns a window copy from an interned pool for stable strings. Network string
tables store their strings and user data in the window, so `GetString` and
`GetStringUserData` return them without a copy.

## Mod-owned records the engine reads or writes (M)

### datamap_t, typedescription_t: 24, 52 bytes

Two directions. The engine reads mod datamaps when it saves and restores
entities and when it prints or validates fields, and the engine passes *its own*
typedescription arrays (save headers, level lists, entity tables, `ADJACENCY`,
decal and music lists in `host_saverestore.cpp`) to the mod's
`SaveWriteFields`/`SaveReadFields`, which walk them inline.

| `datamap_t` off | Field | | `typedescription_t` off | Field |
| ---: | --- | --- | ---: | --- |
| 0 | `dataDesc` | | 0 | `fieldType` |
| 4 | `dataNumFields` | | 4 | `fieldName` |
| 8 | `dataClassName` | | 8 | `fieldOffset[2]` |
| 12 | `baseMap` | | 16 | `fieldSize` (ushort) |
| 16, 17 | `chains_validated`, `packed_offsets_computed` | | 18 | `flags` |
| 20 | `packed_size` | | 20 | `externalName` |
| | | | 24 | `pSaveRestoreOps` (vtable object) |
| | | | 28 | `inputFunc` (MSVC single-inheritance pmf, 4 bytes) |
| | | | 32 | `td` (`datamap_t *`) |
| | | | 36 | `fieldSizeInBytes` |
| | | | 40 | `override_field` |
| | | | 44 | `override_count` |
| | | | 48 | `fieldTolerance` |

Done in two places:

- **The engine's own tables** (`GAME_HEADER`, `SAVE_HEADER`, `levellist_t`,
  `SAVELIGHTSTYLE`, `decallist_t`, `musicsave_t`) go to the mod's
  `SaveWriteFields`/`SaveReadFields` as i386 tables built once in the window
  (`ForeignGame_GuestFields`, `engine/foreign_game.cpp`), with a window copy of the
  record around the call (`EngineFields` in `host_saverestore.cpp`). `levellist_t`
  holds an edict pointer, so it travels as `levellist_i386` with i386 offsets and
  four-byte pointer field sizes.
- **Native datamaps the mod walks** (vphysics's save templates through
  `ISave::WriteAll`/`IRestore::ReadAll`, `WriteFields`/`ReadFields`) are converted
  once per map in `bridge/runtime/datamap_conv.cpp`: embedded maps and base maps
  recursively, save/restore ops as guest proxies of the native `ISaveRestoreOps`
  objects. Field offsets stay native, because the mod reads a window copy of the
  native record made around the call (its extent is the furthest field end). The
  `typedescription_t` hook maps each converted entry back to the native one
  (`SaveRestoreFieldInfo_t::pTypeDesc`).

Field and block names reach the mod's symbol table, which keeps the pointers, so
they cross as interned window strings (`string kept=1`), never per-call scratch.

### CSaveRestoreData: 1440 bytes

The mod allocates it in `SaveInit`; the engine stores it in
`gpGlobals->pSaveData` and reads and writes it inline throughout
`host_saverestore.cpp` (buffer cursor, symbol table, entity table, level list,
landmark, time). Sub-records: `CSaveRestoreSegment` at 0 (24: `pBaseData`,
`pCurrentData`, `size`, `tokenCount`, `tokenSize`, `pTokens`), and
`CGameSaveRestoreInfo` at 24 (1412: `levelInfo`, `m_pEntityTable`,
`m_nEntityTableSize`, landmark and time fields), `bAsync` at 1436.

Done as a pair (`bridge/engine/saverestore.cpp`): the engine keeps its native
object and the mod an i386 twin in the window. A crossing that passes the object
copies the caller's side into the other one; h2g calls copy the mod's side back
afterwards (`TypeHooks::back`, `xb::Call::mirror`). Buffers are save memory in the
window and are shared; the symbol table (4-byte string references against 8-byte
pointers) and the entity table (`string_t` fields) are converted element by
element. The mod's `CUtlHash` entity index is never touched; a twin the bridge
allocates leaves it zeroed, which the mod reads as empty (it only builds the hash
for saves it starts itself). Where the mod reaches the object without a crossing
(`gpGlobals->pSaveData`, `BuildAdjacentMapList`), the engine syncs explicitly
(`ForeignGame_GuestSaveData`, `ForeignGame_SyncSaveData`), and twins are dropped
when save memory is reset (`ForeignGame_SaveMemoryFreed`). `X86B_DEBUG_SAVE=1`
logs every sync and the section sizes of each save and load.

### CPlayerState: 52 bytes

`IServerGameClients::GetPlayerState` returns the mod's object, which the engine
reads and writes inline (`fixangle`, `v_angle`, `anglechange`, `deadflag`,
`frags`, `hltv`, `replay`). `CPlayerState_i386` (`public/PlayerState.h`) is its
layout: vtable 0, `deadflag` 4, `v_angle` 8, `netname` 20, `fixangle` 24,
`anglechange` 28, `hltv` 40, `replay` 41, `frags` 44, `deaths` 48. Engine code goes
through `CPlayerStateRef`, which picks the layout from the object's address.

### SendTable, SendProp, ServerClass: 20, 80, 20 bytes

`IServerGameDLL::GetAllServerClasses` returns the mod's linked list; the engine
walks it, reads every `SendProp`, calls proxy functions, and writes the
precalc pointer and initialised flags back into the tables. See
[boundary.md](boundary.md) "Two engine paths require special care" for the
encode path.

| `SendProp` off | Field | Plan |
| ---: | --- | --- |
| 0 | vptr | not used by the engine |
| 4 | `m_pMatchingRecvProp` | engine-private; host side table |
| 8 | `m_Type` | |
| 12–20 | `m_nBits`, `m_fLowValue`, `m_fHighValue` | |
| 24 | `m_pArrayProp` | `gref` |
| 28 | `m_ArrayLengthProxy` | guest function, called through adapter |
| 32, 36 | `m_nElements`, `m_ElementStride` | |
| 40, 44, 48 | `m_pExcludeDTName`, `m_pParentArrayPropName`, `m_pVarName` | `gstr` |
| 52, 56 | `m_fHighLowMul`, `m_Flags` | |
| 60 | `m_ProxyFn` | guest function |
| 64 | `m_DataTableProxyFn` | guest function |
| 68 | `m_pDataTable` | `gref` |
| 72 | `m_Offset` | offset into the **guest** entity |
| 76 | `m_pExtraData` | `gref` |

`SendTable`: `m_pProps` 0, `m_nProps` 4, `m_pNetTableName` 8, `m_pPrecalc` 12
(engine-private: host side table), flag bits 16. `ServerClass`:
`m_pNetworkName` 0, `m_pTable` 4, `m_pNext` 8, `m_ClassID` 12,
`m_InstanceBaselineIndex` 16 (the engine writes the last two).

Plan: i386 views. The engine imports each table graph once into its native
`SendTable`s (the decoder and precalc structures stay native) and keeps a
two-way map so it writes `m_ClassID`/`m_InstanceBaselineIndex` back into the
guest `ServerClass`. Proxy and array-length calls go through the adapter lane's
guest-call path with the guest entity address.

### RecvTable, RecvProp, ClientClass: 20, 60, 24 bytes

`IBaseClientDLL::GetAllClasses` returns the mod's linked list; the engine reads
it to build decoders, calls `m_pCreateFn`/`m_pCreateEventFn` and the receive
proxies, and writes `m_ClassID`, `m_pDecoder`, `m_bInitialized` and
`m_bInMainList`.

`RecvProp`: `m_pVarName` 0, `m_RecvType` 4, `m_Flags` 8, `m_StringBufferSize`
12, `m_bInsideArray` 16, `m_pExtraData` 20, `m_pArrayProp` 24,
`m_ArrayLengthProxy` 28, `m_ProxyFn` 32, `m_DataTableProxyFn` 36,
`m_pDataTable` 40, `m_Offset` 44, `m_ElementStride` 48, `m_nElements` 52,
`m_pParentArrayPropName` 56. `RecvTable`: `m_pProps` 0, `m_nProps` 4,
`m_pDecoder` 8 (host side table), `m_pNetTableName` 12, `m_bInitialized` 16,
`m_bInMainList` 17. `ClientClass`: `m_pCreateFn` 0, `m_pCreateEventFn` 4,
`m_pNetworkName` 8, `m_pRecvTable` 12, `m_pNext` 16, `m_ClassID` 20.

Plan: same as the send side. The engine passes guest `CRecvProxyData` built in
a window scratch to guest proxies.

### CStandardSendProxies, CStandardRecvProxies: 44, 20 bytes

The mod returns tables of its own standard proxy function addresses; the engine
compares prop proxies against them to pick fast paths. Plan: i386 views holding
guest function addresses; the comparison uses the view when the table is a
guest table.

### PVSInfo_t: 32 bytes

Lives inside the mod's `CServerNetworkProperty`. The engine reads it through
`IServerNetworkable::GetPVSInfo()` during snapshots and fills it in
`IVEngineServer::BuildEntityClusterList`, which sets `m_pClusters` to the inline
array or a heap list. Offsets: `m_nHeadNode` 0, `m_nClusterCount` 2,
`m_pClusters` 4, `m_nAreaNum` 8, `m_nAreaNum2` 10, `m_vCenter` 12,
`m_pClustersInline[4]` 24. Plan: convert `m_pClusters` to
`gref<unsigned short>`; that makes the native layout identical, so one engine
code path reads both. A cluster list longer than four entries is allocated with
the window allocator. Native game objects embed the same converted struct.

### CUtlMemory, CUtlVector, CUtlString, CUtlBuffer: 12, 20, 16, 48 bytes

These cross where an interface takes a container by reference and the engine
fills it: `IFileSystem::ReadFile`/`ReadToBuffer`/`WriteFile` with a
`CUtlBuffer &`, `IEngineSound::GetActiveSounds(CUtlVector<SndInfo_t> &)`,
`IVEngineClient`/`IVEngineServer` methods with `CUtlVector` outputs, and the
`virtualmodel_t` vectors above. Growing a guest container must use the guest's
allocator and the i386 growth rules.

| Type | Offsets |
| --- | --- |
| `CUtlMemory<T>` | `m_pMemory` 0, `m_nAllocationCount` 4, `m_nGrowSize` 8 |
| `CUtlVector<T>` | `m_Memory` 0, `m_Size` 12, `m_pElements` 16 |
| `CUtlString` | `CUtlBinaryBlock`: `CUtlMemory<unsigned char>` 0, `m_nActualLength` 12 |
| `CUtlBuffer` | `m_Memory` 0, `m_Get` 12, `m_Put` 16, `m_Error` 20, `m_Flags` 21, `m_Reserved` 22, `m_nTab` 24, `m_nMaxPut` 28, `m_nOffset` 32, `m_GetOverflowFunc` 36, `m_PutOverflowFunc` 40 (MSVC pmfs), `m_Byteswap` 44 |

Done: `public/tier1/utl_i386.h` has `CUtlMemory_i386<T>`, `CUtlVector_i386<T>`
and `CUtlBuffer_i386` with the i386 layout (static_asserts), tier1's growth
rules (`UtlMemory_CalcNewAllocationCount`, `Grow`, `ConvertToGrowableMemory`,
`EnsureCapacity`) and the buffer's `CheckPut`/`PutOverflow`/`Put`/
`AddNullTermination` path. They allocate from the mod's own heap through
`public/tier0/guestheap.h` (`GuestHeap_Alloc/Realloc/Free`), which the host
library installs from the PE layer's guest heap (`x86bp_heap_*`), so the mod
can later grow or free the memory itself. `CUtlBuffer_i386::Put` assumes the
default overflow function; a buffer with a custom one (the overflow slots hold
MSVC member function pointers into the mod) needs a guest call. Native
containers keep their layout.

### CUserCmd: 84 bytes with HL2 game flags

Built, predicted and serialised by the mod itself. The engine only carries
`bf_write`/`bf_read` streams through `WriteUsercmdDeltaToBuffer` and
`ProcessUsercmds`. No storage change.

## Per-call records (C)

The adapter lane copies and converts these at the call; listed so nothing is
missed.

- `Ray_t` (80, align 16): identical; pass the guest's bytes.
- `trace_t`/`CGameTrace` (84) with `csurface_t` (8): `surface.name` (60) becomes
  a window string, `m_pEnt` (76) maps native entity → guest entity pointer.
- `FlashlightState_t`: Mapbase i386 layout as its game DLLs are built (with
  `ASW_PROJECTED_TEXTURES`), 160 bytes. `m_pSpotlightTexture` at 72 is a guest
  `ITexture` proxy; after `m_nShadowQuality` (108) come `m_bOrtho` and the four ortho
  bounds (112–131), `m_FarZAtten`, `m_fBrightnessScale`, `m_bGlobalLight` (140),
  `m_bAlwaysDraw` (141), then `m_bScissor` (142) and the scissor rectangle (144–159).
  The engine gets a native `FlashlightState_t` (136 bytes) with the texture mapped
  back and the fields both layouts share; the ortho, far-attenuation, brightness,
  global-light and always-draw fields have no native counterpart and are dropped.
  (Until 2026-12-01 the guest view lacked `ASW_PROJECTED_TEXTURES`, so the scissor
  fields were read from the ortho bounds.)
- `DVariant` (16), `CRecvProxyData` (28), `CSendProxyRecipients` (32, identical).
- `CViewSetup` (200), `player_info_t` (132), `InputEvent_t` (20),
  `vgui::Vertex_t` (16), `Vector`, `QAngle`, `matrix3x4_t`, `VMatrix`,
  `cplane_t`, `Frustum_t`, `BrushVertex_t`: identical.
- `SndInfo_t` (52), `EmitSound_t` (72), `SpatializationInfo_t`,
  `FileAsyncRequest_t` (44), `DrawModelState_t` (28), `ModelRenderInfo_t` (68),
  `StaticPropRenderInfo_t` (20), `DrawModelInfo_t` (468), `MeshDesc_t` (180),
  `VertexDesc_t` (164), `IndexDesc_t` (16), `objectparams_t` (44),
  `vcollisionevent_t` (32), `VisibleFogVolumeInfo_t` (24), `SurfInfo` (216):
  pointer fields converted per call.
- `CBaseHandle` (4): `m_Index` was `unsigned long`/`uintp`, 8 bytes on arm64.
  Done: `uint32` on every platform (`public/basehandle.h`, static_assert); the
  value encoding is unchanged and handles inside shared records match.
- `vgui::VPANEL`, `vgui::HFont`, `wchar_t`, `long`: width differences handled
  by value at the call.

## Handles (H)

- `model_t *`: opaque to the mod, compared and passed back. Plan: a 16-byte
  window token per loaded model, allocated with the model, holding the native
  `model_t *` in its header; the engine maps both ways.
- `CPhysCollide *`, `MDLHandle_t` (already 16-bit), `ClientShadowHandle_t`,
  `ClientRenderHandle_t`, `FileFindHandle_t`, `HKeySymbol`: tokens or identical
  integers.

## Shared-surface changes for the other lane

- `include/x86bridge.h` gains `x86b_use_window(void *base)`, called before
  `x86b_init` to adopt a window reserved by tier0 instead of reserving one, and
  `x86b_claim(addr, size, prot)`, which records an already-mapped guest range as
  in use (the tier0 arena) without touching its memory. Both are additive.
- The x86bridge host library (`x86bridge/host/`) exports the load, export
  lookup and raw `CreateInterface` entry points (`x86bh_*`), and the core and
  loader C APIs (`x86b_*`, `x86bp_*`) for adapters linked into the engine
  ([../host/NOTES.md](../host/NOTES.md)). The adapter lane plugs its factory
  adapter in with `x86bh_set_factory_adapter`.
- `x86b_symbolize(addr, out, len)` (core, additive): names a guest address
  through the installed symbolizer (`client.dll+0x1234`).
- `x86bp_heap_alloc/realloc/free/size` (PE, additive): the heap behind the
  guest's `g_pMemAlloc` shim, also reachable through tier0's `GuestHeap_*`.
- Guest vftables for engine bodies: bodies of `ConCommandBase`, `ConVar` (with
  its `IConVar` base at 24) and `ConCommand` start with 0 in their vptr slots.
  The adapter lane fills them per object with
  `ConCommandBase::SetGuestVTables(vftable, iconvar_vftable)`: once for every
  registered command when it attaches (walk `ICvar::GetCommands()`), and in its
  `RegisterConCommand` path afterwards. Its thunks map a body back with
  `ConCommandBase::FromBody`.
- `GuestWindow_SetResolver(fn)` (tier0): the adapter lane's mapping from a guest
  object written into a `hostslot` (`edict_t::m_pUnk`, `m_pNetworkable`) to its
  native proxy. The type argument is the reading slot's `__PRETTY_FUNCTION__`,
  which names the pointee after `T = `. `hostslot<T>::SetGuest(guest, native)`
  stores both at once when the adapter already knows them.
- Mod ConVars and ConCommands registered with the engine: the adapter's native
  proxy calls `AttachBody(guest object)` so the engine reads and writes the
  mod's own record, including `m_pParent` links across client and server.
