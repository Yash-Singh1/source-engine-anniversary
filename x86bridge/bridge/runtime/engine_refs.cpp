// Engine memory the mod reaches by address that is neither a record nor model data:
//
//  - IClientRenderable::RenderHandle returns a reference the client's leaf system writes. A
//    native renderable's handle (CStaticProp) gets a window cell; what the mod writes there goes
//    into the engine's handle at this thread's next return to native code.
//  - IStaticPropMgrClient's draw and shadow calls cast every renderable to CStaticProp. The mod
//    can pass its own renderables (host proxies); those are dropped.
//  - IDataCacheSection::GetFrameUnlockCounterPtr: the mod polls the counter inline. It gets a
//    window cell per counter, refreshed whenever guest code starts or resumes.
//  - INetworkStringTable user data: a window copy per table entry, refreshed on every
//    GetStringUserData and before every change callback; a longer value gets a new block. The
//    mod's change callback is installed behind a native one that passes that copy.
//  - IVRenderView::BuildWorldLists fills WorldListInfo_t with the render list's leaf arrays: the
//    mod gets window copies the list keeps until its next build.
#include "sdk_headers.h"
#include "sdk_conv.h"
#include "xbgen.h"
#include "datacache/idatacache.h"
#include "engine/IStaticPropMgr.h"
#include "networkstringtabledefs.h"
#include "ivrenderview.h"
#include "tier0/guestwindow.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

// ---- render handles ----
struct HandleRef {
    ClientRenderHandle_t *native;
    ClientRenderHandle_t *cell;
};
constexpr int HandleCells = 16;
thread_local ClientRenderHandle_t *t_cells;
thread_local int t_nextCell;
thread_local std::vector<HandleRef> t_handles;
thread_local bool t_handlesPending;

// ---- frame unlock counters ----
struct Counter {
    const int *native;
    int *cell;
};
constexpr int MaxCounters = 32;
Counter g_counters[MaxCounters];
std::atomic<int> g_counterCount{0};
std::mutex g_counterLock;

// ---- string table user data ----
struct UserData {
    void *block;
    int capacity;
};
struct EntryKey {
    const void *table;
    int index;
    bool operator==(const EntryKey &o) const { return table == o.table && index == o.index; }
};
struct EntryHash {
    size_t operator()(const EntryKey &k) const { return std::hash<const void *>()(k.table) ^ (size_t(k.index) * 0x9e3779b97f4a7c15ull); }
};
std::mutex g_userLock;
std::unordered_map<EntryKey, UserData, EntryHash> g_userData;

x86b_gptr userDataToGuest(const INetworkStringTable *table, int index, const void *data, int length) {
    if (!data || x86b_guest(data)) return x86b_guest(data);
    std::lock_guard guard(g_userLock);
    UserData &u = g_userData[{table, index}];
    if (!u.block || u.capacity < length) {
        GuestWindow_Free(u.block);
        u.capacity = (std::max)(length, 16);
        u.block = GuestWindow_Alloc(size_t(u.capacity));
    }
    memcpy(u.block, data, size_t((std::max)(length, 0)));
    return x86b_guest(u.block);
}

// ---- string table change callbacks ----
struct ChangedCallback {
    x86b_gptr fn;
    x86b_gptr object;
};
std::mutex g_callbackLock;
std::unordered_map<const INetworkStringTable *, ChangedCallback> g_callbacks;

void stringChanged(void *, INetworkStringTable *table, int index, const char *string, const void *data) {
    ChangedCallback cb;
    {
        std::lock_guard guard(g_callbackLock);
        auto it = g_callbacks.find(table);
        if (it == g_callbacks.end()) return;
        cb = it->second;
    }
    int length = 0;
    const void *current = table->GetStringUserData(index, &length);
    if (data && data != current) xb::log("string table %s: change callback data is not entry %d's", table->GetTableName(), index);
    xb::Call c(cb.fn, false, "pfnStringChanged");
    c.u32(cb.object);
    c.u32(xb::to_guest(table, xbgen::IF_INetworkStringTable));
    c.u32(uint32_t(index));
    c.ptr(c.str(string));
    c.u32(data == current ? userDataToGuest(table, index, data, length) : 0);
    c.run(X86B_RET_NONE);
}

// ---- world list leaves ----
struct LeafCopy {
    LeafIndex_t *leaves;
    LeafFogVolume_t *fog;
    int capacity;
};
std::mutex g_leafLock;
std::unordered_map<const IWorldRenderList *, LeafCopy> g_leaves;

// The native renderables among the mod's: those it reaches through the bridge's guest proxies.
IClientRenderable *nativeRenderable(x86b_gptr g) {
    return g && xb::in_proxy_arena(g) ? xb::to_host<::IClientRenderable>(g, xbgen::IF_IClientRenderable) : nullptr;
}

} // namespace

namespace xbsdk {

// ClientRenderHandle_t &RenderHandle()
void renderable_render_handle(x86b_thread *t, IClientRenderable *renderable) {
    ClientRenderHandle_t &handle = renderable->RenderHandle();
    if (x86b_gptr g = x86b_guest(&handle)) {
        x86b_set_reg(t, X86B_EAX, g);
        return;
    }
    if (!t_cells) t_cells = static_cast<ClientRenderHandle_t *>(GuestWindow_Alloc(sizeof(ClientRenderHandle_t) * HandleCells));
    ClientRenderHandle_t *cell = &t_cells[t_nextCell++ % HandleCells];
    *cell = handle;
    t_handles.push_back({&handle, cell});
    t_handlesPending = true;
    x86b_set_reg(t, X86B_EAX, x86b_guest(cell));
}

void refs_to_host() {
    if (!t_handlesPending) return;
    for (const HandleRef &r : t_handles) *r.native = *r.cell;
    t_handles.clear();
    t_handlesPending = false;
}

// void DrawStaticProps(IClientRenderable **pProps, int count, bool bShadowDepth, bool drawVCollideWireframe)
void staticprops_draw(x86b_thread *t, IStaticPropMgrClient *props) {
    const auto *list = static_cast<const uint32_t *>(x86b_host(x86b_arg(t, 0)));
    const int count = int(x86b_arg(t, 1));
    if (!list || count <= 0) return;
    std::vector<IClientRenderable *> native;
    native.reserve(size_t(count));
    for (int i = 0; i < count; ++i)
        if (IClientRenderable *r = nativeRenderable(list[i])) native.push_back(r);
    if (!native.empty())
        props->DrawStaticProps(native.data(), int(native.size()), (x86b_arg(t, 2) & 0xff) != 0, (x86b_arg(t, 3) & 0xff) != 0);
}

// void AddShadowToStaticProp(unsigned short shadowHandle, IClientRenderable *pRenderable)
void staticprops_add_shadow(x86b_thread *t, IStaticPropMgrClient *props) {
    if (IClientRenderable *r = nativeRenderable(x86b_arg(t, 1))) props->AddShadowToStaticProp((unsigned short)x86b_arg(t, 0), r);
}

// void RemoveAllShadowsFromStaticProp(IClientRenderable *pRenderable)
void staticprops_remove_shadows(x86b_thread *t, IStaticPropMgrClient *props) {
    if (IClientRenderable *r = nativeRenderable(x86b_arg(t, 0))) props->RemoveAllShadowsFromStaticProp(r);
}

// int *GetFrameUnlockCounterPtr()
void datacache_frame_unlock_counter(x86b_thread *t, IDataCacheSection *section) {
    const int *native = section->GetFrameUnlockCounterPtr();
    if (!native || x86b_guest(native)) {
        x86b_set_reg(t, X86B_EAX, x86b_guest(native));
        return;
    }
    std::lock_guard guard(g_counterLock);
    const int n = g_counterCount.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i)
        if (g_counters[i].native == native) {
            x86b_set_reg(t, X86B_EAX, x86b_guest(g_counters[i].cell));
            return;
        }
    if (n == MaxCounters) {
        xb::log("IDataCacheSection::GetFrameUnlockCounterPtr: more than %d counters", MaxCounters);
        x86b_set_reg(t, X86B_EAX, 0);
        return;
    }
    int *cell = static_cast<int *>(GuestWindow_Alloc(sizeof(int)));
    *cell = *native;
    g_counters[n] = {native, cell};
    g_counterCount.store(n + 1, std::memory_order_release);
    x86b_set_reg(t, X86B_EAX, x86b_guest(cell));
}

void counters_to_guest() {
    const int n = g_counterCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) *g_counters[i].cell = *g_counters[i].native;
}

// const void *GetStringUserData(int stringNumber, int *length)
void stringtable_user_data(x86b_thread *t, INetworkStringTable *table) {
    const int index = int(x86b_arg(t, 0));
    auto *lengthOut = static_cast<int *>(x86b_host(x86b_arg(t, 1)));
    int length = 0;
    const void *data = table->GetStringUserData(index, &length);
    if (lengthOut) *lengthOut = length;
    x86b_set_reg(t, X86B_EAX, userDataToGuest(table, index, data, length));
}

// void SetStringChangedCallback(void *object, pfnStringChanged changeFunc)
void stringtable_set_changed_callback(x86b_thread *t, INetworkStringTable *table) {
    const x86b_gptr object = x86b_arg(t, 0), fn = x86b_arg(t, 1);
    {
        std::lock_guard guard(g_callbackLock);
        if (fn)
            g_callbacks[table] = {fn, object};
        else
            g_callbacks.erase(table);
    }
    table->SetStringChangedCallback(nullptr, fn ? &stringChanged : nullptr);
}

// void BuildWorldLists(IWorldRenderList *pList, WorldListInfo_t *pInfo, int iForceViewLeaf,
//                      const VisOverrideData_t *pVisData, bool bShadowDepth, float *pReflectionWaterHeight)
void renderview_build_world_lists(x86b_thread *t, IVRenderView *view) {
    struct Info32 {
        int32_t viewFog, leafCount;
        uint32_t leaves, fog;
    };
    auto *list = xb::to_host<::IWorldRenderList>(x86b_arg(t, 0), xbgen::IF_IWorldRenderList);
    auto *out = static_cast<Info32 *>(x86b_host(x86b_arg(t, 1)));
    WorldListInfo_t info = {};
    view->BuildWorldLists(list, out ? &info : nullptr, int(x86b_arg(t, 2)),
                          static_cast<const VisOverrideData_t *>(x86b_host(x86b_arg(t, 3))), (x86b_arg(t, 4) & 0xff) != 0,
                          static_cast<float *>(x86b_host(x86b_arg(t, 5))));
    if (!out) return;
    out->viewFog = info.m_ViewFogVolume;
    out->leafCount = info.m_LeafCount;
    const int count = (std::max)(info.m_LeafCount, 0);
    std::lock_guard guard(g_leafLock);
    LeafCopy &c = g_leaves[list];
    if (!c.leaves || c.capacity < count) {
        GuestWindow_Free(c.leaves);
        GuestWindow_Free(c.fog);
        c.capacity = (std::max)(count, 256);
        c.leaves = static_cast<LeafIndex_t *>(GuestWindow_Alloc(sizeof(LeafIndex_t) * size_t(c.capacity)));
        c.fog = static_cast<LeafFogVolume_t *>(GuestWindow_Alloc(sizeof(LeafFogVolume_t) * size_t(c.capacity)));
    }
    if (count && info.m_pLeafList) memcpy(c.leaves, info.m_pLeafList, sizeof(LeafIndex_t) * size_t(count));
    if (count && info.m_pLeafFogVolume) memcpy(c.fog, info.m_pLeafFogVolume, sizeof(LeafFogVolume_t) * size_t(count));
    out->leaves = x86b_guest(c.leaves);
    out->fog = x86b_guest(c.fog);
}

} // namespace xbsdk
