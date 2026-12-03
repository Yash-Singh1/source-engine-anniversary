# Guest Steam: the mod's `steam_api.dll`

Mods built for Steam assume Steam is running. They fetch Steam interfaces and call
through them without NULL checks. Entropy : Zero 2 is an example:

- `CWorkshopMountSystem` (server DLLInit) calls
  `steamapicontext->SteamUGC()->GetSubscribedItems(buf, 128)`.
- The client links Blixibon's *Source 2013 Expanded Steam* (`CSource2013SteamInput`). That
  library is built against the current Steamworks SDK. Its accessors (`SteamUtils()`,
  `SteamInput()`) go through `SteamInternal_ContextInit` and then call the
  `SteamUtils010`/`SteamInput006` interface directly.

Both crashed while the guest's `SteamClient()` returned NULL. Some mods could start with
`-noworkshop`, but the client crash had no workaround.

## Phase A (built): Steam is running, the user is offline and owns nothing

`pe/steam.cpp` provides `steam_api.dll` to the guest:

| Call | Result |
| --- | --- |
| `SteamAPI_Init`, `SteamAPI_InitSafe`, `SteamAPI_IsSteamRunning` | true |
| `SteamAPI_GetHSteamPipe`, `SteamAPI_GetHSteamUser` | 1 |
| `SteamAPI_RestartAppIfNecessary` | false |
| `SteamClient()` and the SDK 2013 accessors (`SteamUser()`, `SteamUGC()`, ...) | the object for the version SDK 2013's `steam_api.dll` hands out (`SteamClient016`, `STEAMUGC_INTERFACE_VERSION003`, ...) |
| `SteamInternal_CreateInterface(ver)`, `SteamInternal_FindOrCreateUserInterface(user, ver)`, `ISteamClient::GetISteamXxx(..., pchVersion)` | the object for `ver` |
| `SteamInternal_ContextInit(block)` | Runs the accessor's init function (cdecl, `&block[2]`) when the block's counter is stale, as `steam_api` does, then returns `&block[2]` |
| `SteamAPI_RegisterCallback`/`CallResult` and their `Unregister` | No-op. No call ever starts and no callback is ever posted. |
| `SteamAPI_RunCallbacks`, `SteamAPI_Shutdown` | No-op |
| Game server: `SteamGameServer_*`, `SteamInternal_FindOrCreateGameServerInterface` | 0. The engine owns the game server. `g_pSteamClientGameServer` stays NULL. |

### What every interface method returns

Each method returns the default for its return type:

- `0`, `false` or NULL.
- `""` for a `const char *`.
- A zeroed record through the hidden return pointer (`CSteamID`, ...).
- `0.0` in ST0 for floating-point returns.
- `k_uAPICallInvalid` (0) in edx:eax for a `SteamAPICall_t`.

So the user is not logged on, has no friends and no subscribed items, achievements and stats
are unavailable (`RequestCurrentStats` is false), and `IsSteamRunningOnSteamDeck` and
`IsOverlayEnabled` are false. Expanded Steam therefore never initialises Steam Input.

A few methods return something else. `bridge/gen/steam/overrides.txt` lists them, and they
apply to every version of the class:

- The pipe and user handles are 1.
- The UI and game languages are `english`.
- The universe is Public.
- The persona name is `Player`.

### The vtables are generated, never typed

MSVC `thiscall` is callee-cleanup, and member functions that return a class use a hidden
return pointer. So every method needs its exact i386 stack size and return convention.
`bridge/gen/steam/regen.sh` produces them:

1. It compiles each Steamworks header set for `i686-pc-windows-msvc` with `abidump --calls`:
   - `sdk2013`: Source SDK 2013's `public/steam`, which is what every SDK 2013 mod links
     against.
   - `current`: this tree's `public/steam`, the current SDK, which Expanded Steam uses.

   `--calls` asks clang's own code generator (`CodeGen::arrangeCXXMethodType`) how each
   virtual method is called:
   - the stack bytes the callee pops (`this` goes in ECX, a hidden return pointer counts);
   - how the result comes back: eax, edx:eax, st0 or a hidden return pointer (`sret`).
2. `steamabi.py` keys each class by its `#define STEAMXXX_INTERFACE_VERSION "..."`. The
   class must be the one defined just above that define, in the same header, and the
   compiler must have seen it. That rule skips `STEAMTIMELINE_INTERFACE_V001`, whose class
   sits in an inactive `#if` branch.

   The script then writes `pe/steam_abi.inc`: for each version, its vftable in slot order
   and, for each method, the stack bytes, return kind, record size and the value to
   return. A version found in both sets must have the same machine layout in both, and the
   generator checks this.

   The result has 46 versions and 19 accessors. The one fixed rule is MSVC's virtual
   deleting destructor (`ISteamHTMLSurface`): thiscall, one int argument, returns `this`.
3. A version that is in neither set gets NULL and one log line, never another version's
   layout:

   ```
   guest Steam: unsupported interface version "..." (not in steam_abi.inc); returning NULL
   ```

   To support it, add the header set that defines it to `regen.sh`.

`X86B_STEAM_TRACE=1` logs every guest Steam method call with its result.

Entropy : Zero 2 asks for these versions:

- SteamClient016, SteamUser017, SteamFriends014, SteamUtils007 and SteamUtils010,
  SteamMatchMaking009, SteamMatchMakingServers002, SteamNetworking005, SteamInput006.
- `STEAM*_INTERFACE_VERSION`: USERSTATS011, APPS006, REMOTESTORAGE012, SCREENSHOTS002,
  HTTP002, UNIFIEDMESSAGES001, CONTROLLER, UGC003, APPLIST001, MUSIC001, MUSICREMOTE001,
  HTMLSURFACE_002.

RTBR asks for the SDK 2013 subset.

## Phase B (design only): bridge to the host's Steam when the user plays with Steam open

### Goal

Achievements, workshop items and Steam Input work for a mod run from Steam. Test runs keep
using the offline stub (`host/steam_offline.cpp`). When the host's `SteamAPI_Init` fails,
every guest object stays as in phase A.

### Host side

The engine's `libsteam_api` uses the current SDK (`public/steam`: SteamClient021,
SteamUserStats013, SteamUGC020, SteamInput006, SteamUtils010, ...). After the engine's
`SteamAPI_Init` succeeds, `pe/steam.cpp` asks the host library for each interface. Use
`SteamInternal_FindOrCreateUserInterface(SteamAPI_GetHSteamUser(), host_version)` from the
native `libsteam_api` through `dlsym`, so the guest layer does not link Steam.

Achievements count for the app that Steam thinks is running. The host must therefore
initialise with the mod's app ID: `SteamAppId` in `gameinfo.txt` (1583720 for Entropy :
Zero 2), set through `SteamAppId`/`SteamGameId` in the environment before `SteamAPI_Init`.
Steam sets these when it starts the game.

### Forwarders, generated as in phase A

`steamabi.py` gets a third input: the host (arm64) dump of the current headers. For each
guest version and method, it looks for a method with the same name and the same canonical
parameter list in the newest host version of the class:

- **A match** becomes a forwarder. The forwarder reads the guest arguments by the guest
  layout, converts them and calls the host vtable.
  - Pointers to guest memory become host pointers into the window.
  - `const char *` arguments pass through as they are.
  - `uint64` handles pass through by value.
  - Records passed in and out are converted field by field, using the two dumps' layouts.
- **No match** (a method removed or changed since that version) keeps the phase A value.
  The generator lists these.

The method's semantics then decide what is safe to forward:

| Class | Forward? |
| --- | --- |
| `ISteamUserStats` | Yes. `RequestCurrentStats` is gone from new SDKs, because stats sync automatically; the forwarder returns true. |
| `ISteamUGC` | Yes, for `GetNumSubscribedItems`, `GetSubscribedItems`, `GetItemState` and `GetItemInstallInfo`. |
| `ISteamInput` | Yes. SteamInput006 is the same on both sides. |
| `ISteamUtils` | Yes |
| `ISteamFriends`, `ISteamUser` | Read-only parts only |
| `ISteamRemoteStorage` | No. The guest must not write Steam Cloud files behind the engine's back. |
| `ISteamNetworking`, `ISteamMatchmaking`, `ISteamHTTP`, `ISteamHTMLSurface` | No (single-player) |

Paths cross in both directions:

- Workshop install folders from `GetItemInstallInfo` become the guest's Windows paths, using
  `pe::windowsPath` (the form the Win32 shim maps back).
- The Steam Input action manifest path (`SetInputActionManifestFilePath`) goes through
  `pe::hostPath`.

### Callbacks and call results

The guest registers `CCallbackBase` objects. Their MSVC vftable is:

- `Run(void *, bool, SteamAPICall_t)`
- `Run(void *)`
- `GetCallbackSizeBytes()`

Overloads are reversed in MSVC's vftable. Take the order from abidump, never write it by
hand.

Registration:

- `SteamAPI_RegisterCallback(cb, id)` adds `cb` to a host-side list for `id`. For each `id`
  in use, the host registers one native proxy `CCallbackBase` (or uses
  `SteamAPI_ManualDispatch_*`).
- `SteamAPI_RegisterCallResult(cb, hCall)` maps `hCall` to `cb`.

The registration call must also set `k_ECallbackFlagsRegistered` in `cb->m_nCallbackFlags`
(guest layout), as real `steam_api` does. Otherwise the guest's `Unregister` paths would
skip the unregister call.

Delivery stays on the guest's thread. Payloads that arrive from the host's
`SteamAPI_RunCallbacks` (the engine calls it every frame) are converted and queued. The
guest's own `SteamAPI_RunCallbacks` drains the queue by calling `Run` through `x86b_call`
(thiscall). Call results use the three-argument `Run`, with `bIOFailure` and the 64-bit
handle.

### Payload packing

Both sides compile the callback structs under `VALVE_CALLBACK_PACK_*`:

- Windows uses `#pragma pack(8)` (`VALVE_CALLBACK_PACK_LARGE`).
- macOS uses `#pragma pack(4)` (`VALVE_CALLBACK_PACK_SMALL`).

Layouts differ only where an 8-byte member (`uint64`, `CSteamID`, `PublishedFileId_t`,
`double`) follows a member that ends on a 4-byte boundary. Two examples:

- `UserStatsReceived_t` { `uint64 m_nGameID`; `EResult`; `CSteamID` }
- `RemoteStorageEnumerateUserSubscribedFilesResult_t`

So each payload is converted field by field:

1. abidump gives the guest layout, with `--layout-roots` set to every struct that has a
   `k_iCallback` enum, compiled as i686 MSVC from the guest's header set.
2. abidump gives the host layout, from the current headers as arm64 macOS.
3. Fields are matched by name.

A struct that is in the guest's set but not the host's, or the other way round, is never
delivered. The guest's `GetCallbackSizeBytes()` must equal the guest layout's size; check
it once per callback ID, and skip and log the callback on a mismatch.

The `k_iCallback` IDs are the same on both sides. The IDs come from Steamworks' callback base
plus an offset, so a version change that keeps the ID also keeps the field names.

### Testing without the user's Steam

- **Offline (tests):** `run_native.py` refuses anything but the offline stub. Phase B
  therefore only ever runs when the user starts the game themselves.
- **Unit-level:** the forwarders and payload converters can be tested against a fake host
  `libsteam_api` (a dylib with the same exports that records calls and posts scripted
  callbacks). Use it in `tests/`, never Steam itself.
