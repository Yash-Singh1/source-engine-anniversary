# Native ABI audit

The bridge inventory covers the i686 MSVC Mapbase 7.0 interface view and the
arm64 macOS Anniversary view. It includes both call directions, the direction
each value travels, the actual guest vftable slots, and the layouts and policies
the generator uses. RTBR's two shipping DLLs and prior runs provide call evidence.

The audit found 5,523 call entries and 12,844 parameter and result entries,
including void returns and slots that have no implementation. It found 475
record types, 1,944 fields or base subobjects and 2,551 field-copy operations.
There are 182 generated interfaces. The inventory also includes 28 generated
callback direction entries and 13 hand-written callback direction entries. A
method inherited through two interfaces or exposed through two guest vfptrs can
occur more than once.

## Reproduce the inventory

Run this from the arm64 checkout.

```sh
scratch=/Volumes/Storage/sco/scratch-native-abi
mod=/Volumes/Storage/sco/mods/rtbr/RaisingTheBarRedux_Release
X86B_GEN_WORK="$scratch/abi-audit/generated" \
  "$scratch/with-build-lock.py" x86bridge/bridge/gen/regen.sh audit \
  --dll "$mod/bin/client.dll" --dll "$mod/bin/server.dll" --logs "$scratch"
```

Reports go under `$scratch/abi-audit/generated/audit/`. Drop `--dll` and
`--logs` to run with the SDK headers alone. The audit mode leaves the committed
adapter files untouched. When the ABI dumps already exist, `audit.py --help`
lists the inputs for rerunning the report without Clang.

| Report | Contents |
| --- | --- |
| `methods.tsv` | Interface, method, guest vfptr offset and slot, call direction, match quality, both calling conventions and declarations, emitted status and reason. |
| `crossings.tsv` | Each parameter and return, C++ types and primitive size/alignment, record references, actual converter, extent and copy-back policy. |
| `layouts.tsv` and `fields.tsv` | Guest and native record sizes and alignments, base offsets, field offsets in bits, field types and bit widths. These also include layouts reached only by hand-written converters. |
| `field-crossings.tsv` and `field-converters.tsv` | The converter operations at each crossing and by record. Join the offsets to `fields.tsv` for field names. Byte copies can cover several fields. |
| `inline.tsv` | Records the engine or mod reads without a virtual call, with the shared representation, assertion site and review status. |
| `risks.tsv` | Individual rule hits, ranked by observed or inferred likelihood times impact. |
| `dll-evidence.tsv` and `dll-vftables.tsv` | PE imports, exports, factory version strings, and primary vftable slots recovered from MSVC RTTI in known factory implementation classes. |
| `logs.tsv` | Historical trace, missing-factory and unsupported-call evidence with the log path, caller and slot where available. |

The generator still classifies against its regular SDK dumps. A second pair of
Clang parses supplies layouts for records the original headers only forward
declare, such as `CMouthInfo` and `CEngineSprite`. The tables keep the
supplemental layout evidence separate from the generator's decisions.

The installed DLLs declare 219 client imports and 209 server imports. The RTTI
probe recovered 174 primary vftable slots for the SDK factory classes it could
anchor in the binaries. A PE import proves a named import, and a version string
proves that the DLL contains the string. A trace with a caller RVA proves a call
was made. For overloaded trace names, use a stub's exact slot or inspect the
call site before attributing it to an overload. Existing logs span older builds
and include duplicates, so their line counts measure evidence rather than
runtime frequency. Indirect calls through factory pointers, callbacks and
external objects can execute without an import or a retained trace.

## Rule results

The post-fix inventory produced 3,450 rule hits. A crossing can hit more than
one rule. A rule hit is a review candidate. For example, a widened enum with
identical values needs neither a new converter nor a runtime probe.

| Rule | Hits | What to inspect |
| --- | ---: | --- |
| Alignment differs | 1,500 | Native vs guest alignment of the typed value or pointee. Check copies, shared storage and manual views. |
| Scalar width or signedness differs | 708 | Narrowing, enum encodings, `long`, `size_t`, `wchar_t` and typedefs. |
| Opaque record or untyped pointer | 402 | 210 named records and 192 untyped values. Check provenance, the receiving implementation and type hooks. |
| Shared or mirrored layout | 170 | Window allocation, static assertions, native views and copy-back hooks. |
| Coverage gap | 148 | Missing interface or slot, unsupported adapter or host-only method with no fallback. |
| Shallow pointee | 132 | A converted record whose nested pointer becomes one element, a string or a token. |
| Floating return | 114 | Guest x87 ST0 and native return type. |
| Extent candidate | 104 | A one-element temporary or returned snapshot with a possible array contract. |
| Wide argument | 70 | Stack words for 64-bit scalars and doubles, and alignment of pointed-to values. |
| Hidden struct return | 36 | MSVC instance method's hidden return pointer and caller's output storage. |
| Variadic | 33 | Guest cdecl stack and trailing printf-style format. |
| Possible missing copy-back | 20 | Output-looking argument with a one-way policy. |
| Union or bitfields | 7 | Active member and bit offsets for records copied as bytes or field by field. |
| Loose signature match | 5 | Slot labels agree by name and arity. Verify each changed type. |
| Pointer array pointee | 1 | Converted array of pointers to POD. Elements must already address guest-accessible storage. |

The matching rule found five loose matches, all around
`ISpatialQuery::EnumerateLeaves*` and `ISpatialLeafEnumerator::EnumerateLeaf`.
The guest's context is a 32-bit integer. The engine accepts `intp`, passes it
through, and returns the low 32 bits to the mod callback. The logged enumeration
callbacks agree with that path. Guest slots always come from the MSVC dump.
Anniversary additions affect native virtual layout and native-only methods,
including the achievement expansion methods. The existing bridge fixture uses
i686 DLLs to cover overload reordering, secondary vfptrs, bool in AL, x87 float
and double returns, EDX:EAX, variadic formatting and member struct returns.
Free-function struct returns are listed as unsupported when encountered.
[Guest call tests](../bridge/tests/bridge_tests.cpp)
[Guest stack implementation](../core/x86bridge.cpp)

## Reviewed crossings

Higher-impact paths with RTBR evidence come first. The inventory carries source and binary evidence for reviewed rows. The
other individual rule hits have `needs-runtime-check`.

| Crossing | Status | Evidence or change |
| --- | --- | --- |
| `IVEngineClient/Server::{Set,Get}AchievementMgr`, `IAchievementMgr`, `IAchievement` | fixed | RTBR registers both manager pointers. Native GameUI calls virtual methods on the manager and the achievement returned by index. Both now have native proxies. Mapbase has no expansion-filter callbacks, so the native proxy reports that its achievements are eligible without calling guest slots that do not exist. [GameUI calls](../../gameui/matchmaking/achievementsdialog.cpp) |
| `IFileSystem::AsyncReadMultiple` and credit overload | fixed | The muted RTBR probe called slot 37 at client RVA `0x16dd34` when requesting closed captions. The bridge now marshals the 44-byte request, passes the mod's buffer to the native job, and invokes the guest completion callback with an i386 request view. A targeted run reached the same caller and exited successfully. [Async converter](../bridge/runtime/sdk_conv.cpp) |
| `IEngineSound::EmitSound` and `EmitSentenceByIndex` origins | fixed | RTBR reached these slots in older runs. The former skip policy passed null for `pUtlVecOrigins`. The engine appends the emitted origins and Mapbase's caption logic reads them for distance culling. The converter appends the results to the existing guest vector using its allocator. [Server origin write](../../engine/sv_main.cpp) [Bridge converter](../bridge/runtime/sdk_conv.cpp) |
| `IVModelRender::DrawModelShadowSetup`, bone return ring, `IStudioRender::LockBoneMatrices` | fixed | RTBR calls shadow setup at client RVA `0x12679c`. The caller supplies an output record. The bridge now initializes the native output without interpreting guest stack pointers, and ring reservations no longer overlap at wrap. Direct locks return writable storage for all requested matrices. [Engine implementation](../../engine/l_studio.cpp) [Bone converters](../bridge/runtime/sdk_conv.cpp) |
| `vgui::ISurface::{DrawGetUnicodeCharRenderInfo,DrawRenderCharFromInfo}` | fixed | Mapbase's cropped HUD glyph path indexes both vertices and changes the crop before submitting the glyph. The bridge copies both vertices and applies the edits to the original engine batch. The guest record is 44 bytes with the vertex pointer at 8. [Engine glyph implementation](../../vguimatsurface/MatSystemSurface.cpp) |
| `IPhysicsCollision::{ConvexesFromConvexPolygon,GetConvexesUsedInCollideable}` | fixed | The receiver writes `iPointCount - 2` output pointers or up to `iOutputArrayLimit` respectively. Each temporary now uses the contract's extent. [Collision implementation](../../vphysics/physics_collide.cpp) |
| `IMaterialSystem::{GetShaders,GetSortInfo}` and stub inheritance | fixed | Shader outputs use `nMaxCount`. Sort records use `GetNumSortIDs()`. The engine indexes both output arrays. [Sort records](../../materialsystem/cmatlightmaps.cpp) [Shader output](../../materialsystem/shadersystem.cpp) |
| `ICollisionQuery::GetTriangleVerts`, `IDataCacheSection::{Add,AddEx}` | fixed | The query uses three vectors in either direction. The cache methods fill one handle and the adapter no longer reads that output before the call. [Collision implementation](../../vphysics/physics_collide.cpp) [Cache implementation](../../datacache/datacache.cpp) |
| `GetRenderClipPlane`, `GetVecValueInternal`, `GetEventData`, `GetAmbientLightDirections` | fixed | The return copies use four plane or vector floats, the input event count, or the light sample count, respectively. Already shared pointers still pass through. [Return counts](../bridge/gen/annotations.txt) |
| Return-slot copying | fixed | The old copy rounded the read length up to 16 bytes. The runtime now rounds only the slot stride and copies the requested size. A separate per-thread allocation handles snapshots larger than 64 KiB. [Runtime](../bridge/runtime/runtime.cpp) [Page-boundary check](../bridge/tests/bridge_tests.cpp) |
| `IBaseClientDLL::ClientAdjustStartSoundParams` | safe-because | RTBR's actual primary slot 74 at RVA `0x10ec50` is `ret 4`. The native record is 96 bytes. The mod's override returns without a load or store. This conclusion is specific to RTBR's current client DLL. |
| `IBaseClientDLL::{Init,Shutdown}Sprite` and sprite `GetModelExtraData` | safe-because | RTBR's slot 32 returns 92 bytes. The engine allocates the record from the mod heap and hands the same address to the mod, which writes its own layout. The native `CEngineSprite` is 144 bytes. `GetModelExtraData` returns the window sprite or a window studio header. [Model allocation](../../engine/modelloader.cpp) |
| `IClientEntity::GetMouth`, `IVEngineClient::GetSentence`, `GetSoundSpatialization` | safe-because | The mouth and sentence hooks run before opaque fallback. They convert the 64-byte mouth, 12-byte voice entries and 76-byte sentence, with separate phoneme and emphasis arrays. The spatialization converter uses an explicit i386 layout and copies its outputs back. [Speech hooks](../bridge/engine/speech.cpp) [Spatialization](../bridge/runtime/sdk_conv.cpp) |
| `ICollideable::GetCollisionModel`, `IClientRenderable::GetModel`, model and collision handles | safe-because | Mapbase uses the incomplete model and collision types as identities. The engine's trace code dereferences the original native object after the bridge unwraps its token. Game-created collision handles must come from native vphysics creation methods. [Trace consumers](../../engine/enginetrace.cpp) |
| `IVModelInfo::GetAnimBlock`, `IMDLCache::{GetAnimBlock,GetVertexData,GetFrameUnlockCounterPtr}` | safe-because | The MDL cache allocates animation and vertex blocks in the window. Counter storage is also in the window. The bridge returns the address of the full shared block. Check allocator fallback during stress or exhaustion. [Model cache](../../datacache/mdlcache.cpp) [Counter storage](../../datacache/datacache.h) |
| `IVRenderView::BuildWorldLists` leaf arrays | safe-because | The mod indexes both arrays using `m_LeafCount`. The render list publishes whole arrays in the window and owns their storage until the next build. The field converter forwards those addresses. [Render list](../../engine/gl_rsurf.cpp) |
| `INetworkStringTable` userdata and `GetDataTableBasePtr` | safe-because | The string table stores the supplied byte extent. Data table base pointers refer to guest entity memory, which imported send and receive tables address with guest field offsets. Custom userdata formats and proxy payloads remain follow-ups. [Data table bridge](../bridge/engine/datatables.cpp) [String tables](../../engine/networkstringtable.cpp) |
| `IPhysicsCollisionSolver` game data and object pair hash keys | safe-because | The physics engine carries the mod's entity address as game data and sends it back to the mod callback. Pair hashing uses pointer identity. Dereferencing a guest entity from native code still requires an interface proxy. |
| `vgui::IPanel::GetPanel` and `IClientPanel::GetPanel` | safe-because | The native implementation checks the module name before asking for the concrete pointer. A mod-owned panel can make that round trip while remaining in the mod's layout. [Panel implementation](../../vgui2/src/VPanelWrapper.cpp) |
| `CGamestatsData` | safe-because | Both engine methods store or return the same pointer. RTBR's client and server own and interpret the Mapbase object. [Client getter and setter](../../engine/cdll_engine_int.cpp) [Server getter and setter](../../engine/vengineserver_impl.cpp) |
| `SetupWeights` bone input | safe-because | The Mapbase flex helpers derive weights from entity and scene state. The bone pointer is unused. The weight outputs use the flex count, and the delayed output has the same count. Recheck the bone argument if a later mod override uses bone matrices. |
| `CGlobalVars`, `edict_t`, `ConVar`, `CBaseHandle` and core container views | safe-because | The 60/88-byte global records and 20-byte edicts have compiled size and pointer-slot assertions. ConVar has a 72-byte guest body with an `IConVar` vfptr at 24. Handles are four bytes. Asserted container views use the guest heap for growth. [Layout review](native-abi-layouts.md) [Exact reviewed storage](../bridge/gen/audit-inline.tsv) |

## Needs runtime confirmation

| Priority | Crossing | Target for the guard campaign |
| --- | --- | --- |
| High | `IVPhysicsKeyHandler::{ParseKeyValue,SetDefaults}` typed `void *` | Check that every active vphysics parser class registers its record type, including nested vehicle data and mod-static prop parsers. An unregistered pointer still takes the opaque path. |
| High | `DrawModelInfo_t::{m_pClientEntity,m_pColorMeshes,m_pHardwareData}`, `studiohwdata_t::m_pLODs` | Exercise studio shadows, static lighting and tool-only rendering. The usual shadow path returns native identities which the engine receives back. A caller that reads hardware or color-mesh members directly needs a nested view. |
| High | `ISaveRestoreOps`, `SaveRestoreFieldInfo_t::{pField,pOwner}`, typedescription payloads | Trace vphysics, custom save fields and native/guest record provenance through save, reload and level transitions. A raw data owner pointer is unsafe if the callee interprets it in the wrong layout. |
| High | Unsupported mesh locks, queued loader and `IStudioRender::{DrawModel,GetPerfStats,GetTriangles}` | Check active calls against the current coverage TSV. Layout, count and lifetime matter for locked memory, async callbacks and containers of material or triangle records. Direct studio draws with an output results record are still unsupported. |
| Medium | Filesystem async buffer-ownership variants | Caption requests use caller-owned buffers. Test allocator callbacks, native or guest ownership transfer, and retained buffers before extending support to those variants. |
| Medium | `IEngineSound::GetActiveSounds` | It would need the vector allocator, a 52-byte guest `SndInfo_t` per result and copies or views of the channel vectors. Search for active calls in the campaign before adding its ownership rules. |
| Medium | `IVTFTexture::{ImageData,LowResImageData}`, `IMatRenderContext::{SelectionBuffer,ReadPixelsAndStretch}` | Verify image extent and storage lifetime, including every mip, frame, face or stride on paths used by RTBR. Writable images and retained selection buffers need their full extent and lifetime. |
| Medium | VGUI IME language, conversion and sentence lists | The Windows implementation writes count-sized arrays whose records contain wide-character fields. Confirm whether RTBR reaches these methods with macOS IME enabled. |
| Medium | `IGameClientExports::CreateAchievementsPanel` and GameUI panel owners | The standard achievements dialog uses the manager proxy. The separate CS panel path passes a concrete native panel to the guest. Test the path before treating that pointer as a shareable panel. |
| Medium | `KeyValues::TYPE_PTR`, custom `DVariant`, `LoaderJob_t`, `CUtlBuffer` overflow callbacks | Check actual pointer payload types, whether consumers retain the data, and which side owns allocation and callback invocation. |
| Medium | `IShader` parameter arrays | These take arrays of material vars, several with no count. `ShaderDLL004` is deliberately unavailable to the mod's shader DLLs, so the current run uses native shaders. Re-audit parameter counts and lifetime before enabling guest shaders. |
| Low | Historical `IsDebugHeap`, `ThreadedLoadLibraryFunc`, `NumIdleThreads`, `GetMode`, `SuspendExecution` | These logs come from manual PE/tier0/thread-pool shims, outside the generated adapter count. Trace the callers if any becomes consequential. |
| Low | Missing replay, browser, Steam ID and tool/offline interfaces | Prior logs show some factory probes. Check the exact consumer before adding a proxy or concrete record view. |

The earlier logs include the former `EmitSound`, `SetViewTarget`,
`ConvexFromVerts`, `DrawModelSetup`, filesystem, GUI and physics stubs. The first
muted audit probe added evidence for the caption loader's `AsyncReadMultiple`
slot. That slot now has a converter. Use the inventory's evidence columns and
the runtime guard's call coverage to track the remaining gaps.
[Runtime guard](abi-guard.md)

The guard smoke run reported accesses to `GetDataTableBasePtr`,
`INetworkStringTable::AddString` userdata and `GetPlayerState`. Their observed
receivers use guest field offsets, an explicit byte count, and the asserted
52-byte i386 player-state view, respectively. Those accesses need the guest
address and layout. The guard's opaque alias can change the native path's
window-address test, so an alias-triggered fault alone does not establish an
ABI bug in one of these three paths.

## Verification

An isolated arm64 build compiled all 19 generated translation units and linked
the updated ABI module. The shared build lock was held by a full Waf build, so
this probe used a private scratch directory and a copy of the existing native
install. The rebuilt bridge fixture passed 48 checks, including the
page-boundary and oversized return copies. The SDK fixture passed six checks.
Separate fixtures used the generated gates to verify counted returns, convex
and material output arrays, both glyph vertices, shadow setup, bone-ring wrap
and appending sound origins. An i686 achievement fixture verified enumeration,
state changes, expansion fallbacks and pointer identity.

The shared Waf build and install completed, and CMake built the arm64 bridge.
All four bridge CTest cases passed, including the guard, SDK and link checks.

Three muted RTBR runs loaded `rtbr_d1_terminal`, printed the mute marker and
exited through their test configs. The first traced 5,685 model setup calls
and 318 sound emission calls. The second triggered the caption-loader caller
that previously reached the unsupported stub. The third recorded guest
`FSAsyncCallbackFunc_t` calls after the read submissions. The offline Steam stub
prevents the native achievements dialog from reaching its callbacks, so the
fixture covers that boundary instead.

The fresh Waf install ran `rtbr_d1_terminal` muted. The log records guest
`FSAsyncCallbackFunc_t` calls and normal unload of both mod DLLs. The native
HL2 run from the same install activated `d1_trainstation_01`, wrote both
test captures and shut down with mute loaded. An earlier native HL2 probe
from the copied install had received SIGTRAP after map activation. The fresh
install run used `run_native.py --lldb` to capture a trace if it recurred.
The logs are `rtbr-waf.log` and `hl2-waf.log` under
`/Volumes/Storage/sco/scratch-native-abi/abi-audit/`.
