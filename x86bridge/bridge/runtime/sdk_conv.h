// Hand-written host -> guest conversions for SDK records the generator cannot copy field by
// field (annotations: `type <T>* custom name=<name>`). Each copies a host object that is not
// in the guest window into per-call scratch in the mod's i386 layout and copies the
// guest's changes back after the call. Objects already in the window pass through.
#pragma once
#include "xb.h"
#include "utl_i386.h"
#include "mathlib/vector.h"
#include "tier1/utlvector.h"
#include "filesystem.h"

namespace vgui { class IPanel; class ISurface; }
class CCommand;
class bf_read;
class bf_write;
class CCheckTransmitInfo;
class KeyValues;
class IFileSystem;
class IBaseFileSystem;
class IVEngineServer;
class IVModelInfo;
class IGameUIFuncs;
class IGameUI;
class IVEngineClient013;
class IMatRenderContext;
class IPhysicsCollision;
class ISoundEmitterSystemBase;
class IShadowMgr;
class IShaderDynamicAPI;
class ITexture;
class IVRenderView;
class IStudioRender;
class IMesh;
class IVertexBuffer;
class IIndexBuffer;
class IVModelRender;
class IPhysicsEnvironment;
class IMDLCache;
class IClientRenderable;
class IStaticPropMgr;
class IStaticPropMgrClient;
class IDataCacheSection;
class INetworkStringTable;
class CEngineSprite;
struct SpatializationInfo_t;
class CTraceListData;
class CUtlBuffer;
struct DrawModelResults_t;
struct GetTriangles_Output_t;
struct CSoundParametersInternal;
class ICvar;
class ConCommand;
class IEngineSound;
class IVTFTexture;
class IQueuedLoader;
class IPlayerInfo;
class IBotController;
class CBotCmd;
class IAsyncFileFetch;
struct FileAsyncRequest_t;
class IThreadPool;
struct datamap_t;
struct typedescription_t;
class CSaveRestoreData;

namespace xbsdk {
// CUtlVector<T> & / * parameters (generator: UtlVectorConv): a native vector holding the guest
// vector's elements for the call; its contents then replace the guest's, which grows through
// the mod's heap. UtlVectorValues: elements of identical layout. UtlVectorIfaces: pointers to
// a bridged interface.
template <class T> class UtlVectorValues {
public:
    explicit UtlVectorValues(x86b_gptr guest) : guest_(guest) {
        if (!guest_) return;
        auto *v = xb::gptr<CUtlVector_i386<T>>(guest_);
        host_.EnsureCapacity(v->Count());
        for (int i = 0; i < v->Count(); ++i) host_.AddToTail((*v)[i]);
    }
    CUtlVector<T> *get() { return guest_ ? &host_ : nullptr; }
    void copy_back() {
        if (!guest_) return;
        auto *v = xb::gptr<CUtlVector_i386<T>>(guest_);
        v->RemoveAll();
        for (int i = 0; i < host_.Count(); ++i)
            if (v->AddToTail(host_[i]) < 0) break;
    }

private:
    x86b_gptr guest_;
    CUtlVector<T> host_;
};

template <class I> class UtlVectorIfaces {
public:
    UtlVectorIfaces(x86b_gptr guest, const xb::IfaceInfo &info) : guest_(guest), info_(info) {
        if (!guest_) return;
        auto *v = xb::gptr<CUtlVector_i386<uint32_t>>(guest_);
        host_.EnsureCapacity(v->Count());
        for (int i = 0; i < v->Count(); ++i) host_.AddToTail(xb::to_host<I>((*v)[i], info_));
    }
    CUtlVector<I *> *get() { return guest_ ? &host_ : nullptr; }
    void copy_back() {
        if (!guest_) return;
        auto *v = xb::gptr<CUtlVector_i386<uint32_t>>(guest_);
        v->RemoveAll();
        for (int i = 0; i < host_.Count(); ++i)
            if (v->AddToTail(xb::to_guest(host_[i], info_)) < 0) break;
    }

private:
    x86b_gptr guest_;
    const xb::IfaceInfo &info_;
    CUtlVector<I *> host_;
};

// Holders (annotation `holder name=`): a native stand-in for a guest object the engine reads or
// fills, built from the guest object before the call and written back into it after.
//
// CTraceListData & (IEngineTrace's leaf and entity lists): the guest's leaves and entities, its
// list capacities, and the engine's additions.
class TraceListParam {
public:
    explicit TraceListParam(x86b_gptr guest);
    ~TraceListParam();
    TraceListParam(const TraceListParam &) = delete;
    TraceListParam &operator=(const TraceListParam &) = delete;
    CTraceListData *get() { return host_; }
    void copy_back();

private:
    x86b_gptr guest_;
    CTraceListData *host_ = nullptr;
};

// CUtlBuffer & / *: the guest buffer's bytes and get/put positions; afterwards the guest takes
// what the engine wrote (grown through the mod's heap) and where it stopped reading.
class UtlBufferParam {
public:
    explicit UtlBufferParam(x86b_gptr guest);
    ~UtlBufferParam();
    UtlBufferParam(const UtlBufferParam &) = delete;
    UtlBufferParam &operator=(const UtlBufferParam &) = delete;
    CUtlBuffer *get() { return host_; }
    void copy_back();

private:
    x86b_gptr guest_;
    CUtlBuffer *host_ = nullptr;
    int end_ = 0; // bytes copied in
};

// DrawModelResults_t * (studiorender's statistics and the materials it drew with).
class DrawModelResultsParam {
public:
    explicit DrawModelResultsParam(x86b_gptr guest);
    ~DrawModelResultsParam();
    DrawModelResultsParam(const DrawModelResultsParam &) = delete;
    DrawModelResultsParam &operator=(const DrawModelResultsParam &) = delete;
    DrawModelResults_t *get() { return host_; }
    void copy_back();

private:
    x86b_gptr guest_;
    DrawModelResults_t *host_ = nullptr;
};

// GetTriangles_Output_t & (IStudioRender::GetTriangles): the engine's batches become the guest's,
// their vertex and index vectors in the mod's heap.
class GetTrianglesParam {
public:
    explicit GetTrianglesParam(x86b_gptr guest);
    ~GetTrianglesParam();
    GetTrianglesParam(const GetTrianglesParam &) = delete;
    GetTrianglesParam &operator=(const GetTrianglesParam &) = delete;
    GetTriangles_Output_t *get() { return host_; }
    void copy_back();

private:
    x86b_gptr guest_;
    GetTriangles_Output_t *host_ = nullptr;
};

// CSoundParametersInternal & (the sound emitter's script entries): sound names, converted names
// and the packed parameters; the guest's name lists are freed and replaced through the mod's
// heap when the engine changed them.
class SoundParamsParam {
public:
    explicit SoundParamsParam(x86b_gptr guest);
    ~SoundParamsParam();
    SoundParamsParam(const SoundParamsParam &) = delete;
    SoundParamsParam &operator=(const SoundParamsParam &) = delete;
    CSoundParametersInternal *get() { return host_; }
    void copy_back();

private:
    x86b_gptr guest_;
    CSoundParametersInternal *host_ = nullptr;
};

// The sound system only appends to this vector. The mod owns its existing elements
// and its backing storage, including any growth when the origins are copied back.
class VectorAppend {
public:
    explicit VectorAppend(x86b_gptr guest) : guest_(guest) {}
    CUtlVector<Vector> *get() { return guest_ ? &added_ : nullptr; }
    void copy_back();

private:
    x86b_gptr guest_;
    CUtlVector<Vector> added_;
};

x86b_gptr ccommand_to_guest(xb::Call &c, CCommand *cmd);
x86b_gptr bfread_to_guest(xb::Call &c, bf_read *buf);
x86b_gptr bfwrite_to_guest(xb::Call &c, bf_write *buf);
// The engine's per-client transmit state (8504 bytes in i386) with its two transmit bit
// vectors copied into scratch; the bits and areas the mod sets are copied back.
x86b_gptr checktransmit_to_guest(xb::Call &c, CCheckTransmitInfo *info);
// GetPrevCheckTransmitInfo: a window copy per engine record (type hook).
void install_checktransmit_hooks();

// KeyValues trees. The mod keeps its own symbol table and allocator (the PE layer's
// KeyValuesSystem shim and heap), so a tree crossing the boundary is copied:
//   kv_to_host / kv_to_guest     new copy on the other side (the source is untouched)
//   kv_assign_host / _guest      replace a tree's contents in place (inout parameters)
//   kv_free_host / kv_free_guest delete a tree (callee took ownership of the copy's source)
KeyValues *kv_to_host(x86b_gptr guest);
x86b_gptr kv_to_guest(const KeyValues *host);
void kv_assign_host(KeyValues *host, x86b_gptr guest);
void kv_assign_guest(x86b_gptr guest, const KeyValues *host);
void kv_free_host(const KeyValues *host);
void kv_free_guest(x86b_gptr guest);
// Trees the other side keeps (returned by reference): one copy per tree, never freed.
x86b_gptr kv_to_guest_cached(const KeyValues *host);
KeyValues *kv_to_host_cached(x86b_gptr guest);

// Hand-written guest -> host bodies (annotation `method custom name=...`): they read the
// guest arguments and set the return value. Read buffers the filesystem allocates for the
// mod come from the mod's heap, so its own free and FreeOptimalReadBuffer work on them.
void fs_read_file_ex(x86b_thread *t, IFileSystem *fs);
void fs_alloc_optimal_read_buffer(x86b_thread *t, IFileSystem *fs);
void fs_free_optimal_read_buffer(x86b_thread *t, IFileSystem *fs);
// CUtlBuffer & parameters: the mod's buffer is grown through its own heap (utl_i386.h).
void fs_read_file(x86b_thread *t, IBaseFileSystem *fs);
void fs_read_to_buffer(x86b_thread *t, IFileSystem *fs);
void fs_write_file(x86b_thread *t, IBaseFileSystem *fs);
void modelinfo_get_model_key_value(x86b_thread *t, IVModelInfo *info);
// Memory the engine allocates for the mod to use as its own (entity private data, render
// data): the mod's heap, so the mod sees real memory and the engine reads it in the window.
void engine_alloc_ent_private_data(x86b_thread *t, IVEngineServer *engine);
void engine_free_ent_private_data(x86b_thread *t, IVEngineServer *engine);
void render_lock_data(x86b_thread *t, IMatRenderContext *context);
void render_unlock_data(x86b_thread *t, IMatRenderContext *context);
// vcollide_t (12 bytes in i386): engine records the mod reads get a window copy per record
// (type hook "vcollide_t"); records the mod owns are filled and freed through these.
void install_vcollide_hooks();
// CSoundParametersInternal *InternalGetParametersForSound(int): a window copy in i386 layout
// per sound entry, refreshed on every call.
void sound_internal_parameters(x86b_thread *t, ISoundEmitterSystemBase *sounds);
// int GetAutoplayList(const studiohdr_t *, unsigned short **): the engine's list, copied into
// the window once per model.
void modelinfo_get_autoplay_list(x86b_thread *t, IVModelInfo *info);
// GetVideoModes of IGameUIFuncs (vmode_s **, int *) and IVEngineClient (int &, vmode_s *&):
// a window copy of the engine's mode list (vmode_s is four ints in both ABIs).
void gameuifuncs_get_video_modes(x86b_thread *t, IGameUIFuncs *funcs);
void engine_get_video_modes(x86b_thread *t, IVEngineClient013 *engine);
// const FlashlightState_t &GetFlashlightState(ShadowHandle_t): an i386 copy per shadow,
// refreshed on every call.
void shadow_get_flashlight_state(x86b_thread *t, IShadowMgr *shadows);
// void *GetResourceData(uint32 eDataType, size_t *pNumBytes): a window copy per texture and
// resource type (sheet data), refreshed on every call.
void texture_get_resource_data(x86b_thread *t, ITexture *texture);
// unsigned char **GetAreaBits(): a window slot holding a window copy of the area bits.
void render_get_area_bits(x86b_thread *t, IVRenderView *render);
// LockFlexWeights(int, float **, float **) / UnlockFlexWeights(): the mod fills window buffers,
// copied into studiorender's on unlock.
void studio_lock_bone_matrices(x86b_thread *t, IStudioRender *studio);
void studio_lock_flex_weights(x86b_thread *t, IStudioRender *studio);
void studio_unlock_flex_weights(x86b_thread *t, IStudioRender *studio);
// CUtlVector<VPANEL> &GetChildren(VPANEL): an i386 vector of guest panel handles per panel.
void panel_get_children(x86b_thread *t, ::vgui::IPanel *panels);
void surface_get_glyph(x86b_thread *t, vgui::ISurface *surface);
void surface_draw_glyph(x86b_thread *t, vgui::ISurface *surface);
// bool DrawModelSetup(ModelRenderInfo_t &, DrawModelState_t *, matrix3x4_t *, matrix3x4_t **):
// the bone-to-world matrices the engine sets up come back as a window copy (a per-frame ring),
// which the mod may scale and then hands to DrawModelExecute as its custom bones.
void modelrender_draw_model_setup(x86b_thread *t, IVModelRender *render);
// matrix3x4_t *DrawModelShadowSetup(IClientRenderable *, int body, int skin, DrawModelInfo_t *,
// matrix3x4_t *custom): the returned bone-to-world matrices are the whole skeleton, which the mod
// hands back to DrawModelShadow; a window copy of every bone (the same ring), not of one matrix.
void modelrender_draw_model_shadow_setup(x86b_thread *t, IVModelRender *render);
// Save/restore of native records through the mod's save code (datamap_conv.cpp): i386
// copies of native datamaps, the record in the window around the call.
void install_datamap_hooks();
// client_textmessage_t: i386 copies of the engine's text messages.
void install_textmessage_hooks();
// OverlayText_t: window copies of the engine's debug text list.
void install_overlay_hooks();
// IVEngineClient::SetOverlayBindProxy: the overlay's renderable is cleared when its host proxy
// is retired.
void engine_set_overlay_bind_proxy(x86b_thread *t, IVEngineClient013 *engine);
// IGameUI::ShowMessageDialog: a guest owner panel is passed as none.
void gameui_show_message_dialog(x86b_thread *t, IGameUI *ui);
// IFileSystem::AsyncWrite/AsyncAppend: with bFreeMemory, a host copy the filesystem may free.
void fs_async_read(x86b_thread *t, IFileSystem *fs);
void fs_async_read_credit(x86b_thread *t, IFileSystem *fs);
void fs_async_write(x86b_thread *t, IFileSystem *fs);
// IMatRenderContext::GetCallQueue: none for the mod (its functors are guest code).
void render_no_call_queue(x86b_thread *t, IMatRenderContext *context);
// IVModelRender::SetViewTarget: the mod's CStudioHdr through its studiohdr_t.
void modelrender_set_view_target(x86b_thread *t, IVModelRender *render);
// IPhysicsCollision::CreateDebugMesh/DestroyDebugMesh: a window copy of vphysics's vertices.
void physics_create_debug_mesh(x86b_thread *t, IPhysicsCollision *collision);
void physics_destroy_debug_mesh(x86b_thread *t, IPhysicsCollision *collision);
void fs_async_append(x86b_thread *t, IFileSystem *fs);
int save_write_all(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, const void *leaf,
                   datamap_t *map);
int save_write_fields(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, const char *name,
                      const void *base, datamap_t *map, typedescription_t *fields, int count);
int restore_read_all(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, void *leaf,
                     datamap_t *map);
int restore_read_fields(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, const char *name,
                        void *base, datamap_t *map, typedescription_t *fields, int count);
// IClientEntity::GetSoundSpatialization (h2g): SpatializationInfo_t in its i386 layout, the
// requested outputs (pOrigin, pAngles, pflRadius) in scratch and copied back.
bool entity_get_sound_spatialization(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                                     SpatializationInfo_t &info);
// IServerGameDLL / IBaseClientDLL::SaveWriteFields and SaveReadFields: the engine's own records
// (GAME_HEADER, levellist_t, ...) as window copies with native offsets.
void dll_save_write_fields(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                           CSaveRestoreData *save, const char *name, void *base, datamap_t *map,
                           typedescription_t *fields, int count);
void dll_save_read_fields(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                          CSaveRestoreData *save, const char *name, void *base, datamap_t *map,
                          typedescription_t *fields, int count);
// shader_conv.cpp: a mod's shader library. IMaterialVar's inline value and the shaders'
// per-material state (CBasePerMaterialContextData) cross with their objects.
void install_shader_hooks();
// IShaderDynamicAPI::ExecuteCommandBuffer: the shader's i386 command buffer in the host layout.
void shaderapi_execute_command_buffer(x86b_thread *t, IShaderDynamicAPI *api);
// aliases.cpp: host memory the mod reaches by address, mapped a second time into the window:
// the VM region around it, or the pages of a record of `record` bytes. alias_to_host maps an
// alias address back to the engine's own address (others unchanged).
x86b_gptr alias_to_guest(const void *host, size_t record = 0);
void *alias_to_host(x86b_gptr guest);
// modeldata.cpp: studio headers, vertex files and anim blocks as window copies; sprite storage.
void mdlcache_vertex_data(x86b_thread *t, IMDLCache *cache);
void mdlcache_anim_block(x86b_thread *t, IMDLCache *cache);
void modelinfo_anim_block(x86b_thread *t, IVModelInfo *info);
void modelinfo_model_extra_data(x86b_thread *t, IVModelInfo *info);
void client_frame_stage_notify(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                               int stage);
void client_shutdown_sprite(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, CEngineSprite *sprite);
void install_model_data_hooks();
// engine_refs.cpp: render handle references, static prop calls, frame unlock counters and
// string table user data. refs_to_host runs when guest code returns to or calls native code,
// counters_to_guest when guest code starts or resumes.
void renderable_render_handle(x86b_thread *t, IClientRenderable *renderable);
void refs_to_host();
void staticprops_draw(x86b_thread *t, IStaticPropMgrClient *props);
void staticprops_add_shadow(x86b_thread *t, IStaticPropMgrClient *props);
void staticprops_remove_shadows(x86b_thread *t, IStaticPropMgrClient *props);
void datacache_frame_unlock_counter(x86b_thread *t, IDataCacheSection *section);
void counters_to_guest();
void stringtable_user_data(x86b_thread *t, INetworkStringTable *table);
void stringtable_set_changed_callback(x86b_thread *t, INetworkStringTable *table);
void renderview_build_world_lists(x86b_thread *t, IVRenderView *view);
// IVEngineServer::MessageEnd: the message writer the mod filled goes back first (sdk_conv.cpp).
void engine_message_end(x86b_thread *t, IVEngineServer *engine);
void install_bitwriter_hooks();
// IVEngineServer / IVEngineClient::SaveAllocMemory and SaveFreeMemory (aliases.cpp): save memory
// reaches the mod through its window alias.
void save_alloc_memory(x86b_thread *t, IVEngineServer *engine);
void save_alloc_memory(x86b_thread *t, IVEngineClient013 *engine);
void save_free_memory(x86b_thread *t, IVEngineServer *engine);
void save_free_memory(x86b_thread *t, IVEngineClient013 *engine);
// IPhysicsEnvironment::Save/Restore/PreRestore: params records holding typed physics objects.
void physenv_save(x86b_thread *t, IPhysicsEnvironment *env);
void physenv_restore(x86b_thread *t, IPhysicsEnvironment *env);
void physenv_pre_restore(x86b_thread *t, IPhysicsEnvironment *env);
// Mesh and buffer locks (mesh_conv.cpp): the mod writes through window mirrors of the
// locked ranges, copied into the native buffers on unlock and modify-end.
void mesh_lock(x86b_thread *t, IMesh *mesh);
void mesh_unlock(x86b_thread *t, IMesh *mesh);
void mesh_modify_begin(x86b_thread *t, IMesh *mesh);
void mesh_modify_begin_ex(x86b_thread *t, IMesh *mesh);
void mesh_modify_end(x86b_thread *t, IMesh *mesh);
void vertexbuffer_lock(x86b_thread *t, IVertexBuffer *vb);
void vertexbuffer_unlock(x86b_thread *t, IVertexBuffer *vb);
void indexbuffer_lock(x86b_thread *t, IIndexBuffer *ib);
void indexbuffer_unlock(x86b_thread *t, IIndexBuffer *ib);
void indexbuffer_modify_begin(x86b_thread *t, IIndexBuffer *ib);
void indexbuffer_modify_end(x86b_thread *t, IIndexBuffer *ib);
// Spew and ValidateData on a locked descriptor read the mirrors.
void mesh_spew(x86b_thread *t, IMesh *mesh);
void mesh_validate_data(x86b_thread *t, IMesh *mesh);
void vertexbuffer_spew(x86b_thread *t, IVertexBuffer *vb);
void vertexbuffer_validate_data(x86b_thread *t, IVertexBuffer *vb);
void indexbuffer_spew(x86b_thread *t, IIndexBuffer *ib);
void indexbuffer_validate_data(x86b_thread *t, IIndexBuffer *ib);

// void * parameters whose record the call they are made in names (TypedVoidConv): vphysics'
// key parser calls (annotation `method record type=`) and static prop physics.
class RecordScope {
public:
    explicit RecordScope(const char *type);
    ~RecordScope();
    RecordScope(const RecordScope &) = delete;
    RecordScope &operator=(const RecordScope &) = delete;

private:
    const char *prev_;
};
void staticprops_create_vphysics(x86b_thread *t, IStaticPropMgr *props);
struct TypedRecord {
    const char *name;
    uint32_t guest_size, host_size;
    void (*to_guest)(const void *host, x86b_gptr guest); // null: identical layout
    void (*to_host)(x86b_gptr guest, void *host);
};
x86b_gptr typed_to_guest(xb::Call &c, void *host, const TypedRecord *table, bool out_only);
void physics_vcollide_load(x86b_thread *t, IPhysicsCollision *collision);
// ICvar::FactoryInternalIterator: a guest iterator object over the engine's command list, freed
// by the mod's delete (its virtual destructor).
void cvar_factory_internal_iterator(x86b_thread *t, ICvar *cvar);
// ConCommand::AutoCompleteSuggest on an engine command: the suggestions as the mod's CUtlStrings.
void concommand_autocomplete_suggest(x86b_thread *t, ConCommand *command);
// IEngineSound::GetActiveSounds: SndInfo_t in i386 layout; origins and directions are window
// copies valid until the thread's next call.
void sound_get_active_sounds(x86b_thread *t, IEngineSound *sound);
// IFileSystem::OpenEx: the resolved name (strdup'd by the filesystem) in the mod's heap.
void fs_open_ex(x86b_thread *t, IFileSystem *fs);
// IFileSystem::AsyncWriteFile: a native copy of the guest buffer the write job frees; with
// bFreeMemory the guest's buffer goes back to the mod heap now.
void fs_async_write_file(x86b_thread *t, IFileSystem *fs);
// IFileSystem::RegisterMemoryFile / UnregisterMemoryFile: a native CMemoryFileBacking per guest
// one, reading the guest's name and data in place and holding one of its references.
void fs_register_memory_file(x86b_thread *t, IFileSystem *fs);
void fs_unregister_memory_file(x86b_thread *t, IFileSystem *fs);
// IFileSystem::GetFilesystemStatistics: the counters (five 32-bit words) in the return ring.
void fs_get_statistics(x86b_thread *t, IFileSystem *fs);
// IMDLCache::GetAutoplayList: a window copy of the model's list, as IVModelInfo's.
void mdlcache_get_autoplay_list(x86b_thread *t, IMDLCache *cache);
// IVTFTexture::GetResourceData: a window copy per texture and resource type, refreshed per call.
void vtf_get_resource_data(x86b_thread *t, IVTFTexture *texture);
// IQueuedLoader::QueueDynamicLoadFunctor: a native CFunctor running the mod's functor.
void queuedloader_queue_dynamic_load_functor(x86b_thread *t, IQueuedLoader *loader);
// IPlayerInfo::GetLastUserCommand / IBotController::RunPlayerMove (h2g): CBotCmd in i386 layout.
CBotCmd playerinfo_get_last_user_command(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method);
void botcontroller_run_player_move(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                                   CBotCmd *cmd);
// IAsyncFileFetch::Start (h2g): the request in i386 layout in the window until the mod's fetcher
// calls its callback; the read lands in a window buffer copied to the native one then.
FSAsyncStatus_t asyncfetch_start(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                                 const FileAsyncRequest_t &request, void **handle, IThreadPool *pool);
// IAsyncFileFetch::Abort (h2g): an aborted request gets no callback; its window copy goes now.
FSAsyncStatus_t asyncfetch_abort(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, void *handle);
void physics_vcollide_unload(x86b_thread *t, IPhysicsCollision *collision);
} // namespace xbsdk
