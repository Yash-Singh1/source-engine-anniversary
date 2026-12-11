// The server's edicts, as the mod sees them.
//
// Mod code reaches edicts by pointer, indexes them with the i386 stride (CheckTransmit walks
// PEntityOfEntIndex(0)[i]) and updates them inline: SetEdict writes m_pUnk and
// m_pNetworkable, StateChanged sets flags and fills the shared change info through the
// change accessors. So the bridge keeps a guest copy of the edict array, of the accessors
// and of CSharedEdictChangeInfo in the window, and merges the two sides against the state
// they last agreed on: a field one side changed goes to the other, and when both changed,
// the flags merge bit by bit and the guest wins the rest.
//
// Merges run
//  - for the whole array on entry to and return from the server DLL's top-level interfaces
//    (IServerGameDLL, IServerGameClients, IServerGameEnts), which is where the mod changes
//    edicts and the engine reads them back;
//  - for one edict whenever it crosses, and again when the call it crossed for returns.
// m_pUnk and m_pNetworkable hold guest objects on the guest side and their host proxies on
// the native side.
#include "sdk_headers.h"
#include "xb.h"
#include "xbgen.h"
#include "xbabi.h"
#include "edict.h"
#include "eiface.h"

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mutex>
#include <vector>

namespace {

struct Edict32 {
    int32_t flags;
    int16_t serial, index;
    uint32_t networkable, unknown;
    float freetime;
};
static_assert(sizeof(Edict32) == 20, "i386 edict_t");
static_assert(sizeof(IChangeInfoAccessor) == 4 && sizeof(CSharedEdictChangeInfo) == 4004,
              "change info has the same layout on both sides");

template <class Tag, typename Tag::type M> struct Rob {
    friend typename Tag::type field(Tag) { return M; }
};
struct EdictUnknown {
    using type = IServerUnknown *CBaseEdict::*;
    friend type field(EdictUnknown);
};
template struct Rob<EdictUnknown, &CBaseEdict::m_pUnk>;

struct Agreed {
    Edict32 guest;
    IServerNetworkable *networkable;
    IServerUnknown *unknown;
    IChangeInfoAccessor accessor;
};

IVEngineServer *g_engine;
edict_t *g_hostBase;
IChangeInfoAccessor *g_hostAccessors;
CSharedEdictChangeInfo *g_hostChangeInfo;
int g_max;
Edict32 *g_guest;
IChangeInfoAccessor *g_guestAccessors;
CSharedEdictChangeInfo *g_guestChangeInfo, *g_agreedChangeInfo;
std::vector<Agreed> g_agreed;
int g_high; // edicts below it have been merged at least once
uint32_t g_slotEpoch, g_seenSlotEpoch;

// Calls in progress and the edicts that crossed for them. Only the game thread converts edicts
// and runs edicts_transition, so this is plain global state. Each crossed edict carries the
// call level it belongs to; a level ends when its call (or engine stub) returns.
struct Crossed {
    int edict;
    uint32_t level;
};
std::vector<Crossed> g_crossed;
uint32_t g_level;
size_t g_fresh; // crossed since the last transition: the next call's arguments

void *nativeFactory(const char *leaf) {
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; ++i) {
        const char *path = _dyld_get_image_name(i);
        const char *slash = path ? strrchr(path, '/') : nullptr;
        if (!slash || strcmp(slash + 1, leaf) != 0) continue;
        void *lib = dlopen(path, RTLD_NOLOAD | RTLD_LAZY);
        void *fn = lib ? dlsym(lib, CREATEINTERFACE_PROCNAME) : nullptr;
        if (lib) dlclose(lib);
        return fn;
    }
    return nullptr;
}

IVEngineServer *engine() {
    if (!g_engine) {
        auto factory = reinterpret_cast<CreateInterfaceFn>(nativeFactory("libengine.dylib"));
        g_engine = factory ? static_cast<IVEngineServer *>(factory(INTERFACEVERSION_VENGINESERVER, nullptr)) : nullptr;
        if (!g_engine) xb::log("no native %s: edicts cannot cross", INTERFACEVERSION_VENGINESERVER);
    }
    return g_engine;
}

template <class T> T *allocWindow(size_t count) {
    return static_cast<T *>(xbabi::window_alloc(count * sizeof(T)));
}

void allocate() {
    if (g_guest) return;
    g_max = MAX_EDICTS;
    g_guest = allocWindow<Edict32>(size_t(g_max));
    g_guestAccessors = allocWindow<IChangeInfoAccessor>(size_t(g_max));
    g_guestChangeInfo = allocWindow<CSharedEdictChangeInfo>(1);
    g_agreedChangeInfo = new CSharedEdictChangeInfo();
    g_agreed.resize(size_t(g_max));
}

// The engine allocates its edicts (and accessors) at every server spawn.
bool attach(edict_t *any) {
    edict_t *base = any - any->m_EdictIndex;
    if (base == g_hostBase) return true;
    IVEngineServer *e = engine();
    if (!e) return false;
    allocate();
    memset(g_guest, 0, sizeof(Edict32) * size_t(g_max));
    memset(g_guestAccessors, 0, sizeof(IChangeInfoAccessor) * size_t(g_max));
    memset(g_agreed.data(), 0, sizeof(Agreed) * g_agreed.size());
    g_hostBase = base;
    g_hostAccessors = e->GetChangeAccessor(base);
    g_hostChangeInfo = e->GetSharedEdictChangeInfo();
    *g_guestChangeInfo = *g_hostChangeInfo;
    *g_agreedChangeInfo = *g_hostChangeInfo;
    g_high = 0;
    return true;
}

template <class T> bool take(T &host, T &guest, T &agreed) {
    if (guest != agreed) host = agreed = guest;
    else if (host != agreed) guest = agreed = host;
    else return false;
    return true;
}

IServerNetworkable *networkableOf(uint32_t g) {
    return g ? static_cast<IServerNetworkable *>(xb::host_of_for_slot(g, &xbgen::IF_IServerNetworkable)) : nullptr;
}
IServerUnknown *unknownOf(uint32_t g) {
    return g ? static_cast<IServerUnknown *>(xb::host_of_for_slot(g, &xbgen::IF_IServerUnknown)) : nullptr;
}

void merge(int i, bool proxiesRetired) {
    edict_t &h = g_hostBase[i];
    Edict32 &g = g_guest[i];
    Agreed &a = g_agreed[size_t(i)];
    if (h.m_fStateFlags != a.guest.flags || g.flags != a.guest.flags) {
        const int byHost = h.m_fStateFlags ^ a.guest.flags, byGuest = g.flags ^ a.guest.flags;
        const int flags = (a.guest.flags & ~(byHost | byGuest)) | (h.m_fStateFlags & byHost & ~byGuest) | (g.flags & byGuest);
        h.m_fStateFlags = g.flags = a.guest.flags = flags;
    }
    {
        short hs = h.m_NetworkSerialNumber, hi = h.m_EdictIndex;
        if (take(hs, g.serial, a.guest.serial)) {
            h.m_NetworkSerialNumber = hs;
            // Another entity: the networkable's cached ServerClass may be another's.
            if (g.networkable) xb::forget_answers(g.networkable, &xbgen::IF_IServerNetworkable);
        }
        if (take(hi, g.index, a.guest.index)) h.m_EdictIndex = hi;
    }
    take(h.freetime, g.freetime, a.guest.freetime);

    IServerNetworkable *&hn = h.m_pNetworkable;
    if (g.networkable != a.guest.networkable || (proxiesRetired && g.networkable)) {
        hn = a.networkable = networkableOf(g.networkable);
        a.guest.networkable = g.networkable;
    } else if (hn != a.networkable) {
        g.networkable = a.guest.networkable = hn ? xb::find_guest(hn, &xbgen::IF_IServerNetworkable) : 0;
        a.networkable = hn;
    }
    IServerUnknown *hu = h.GetUnknown();
    if (g.unknown != a.guest.unknown || (proxiesRetired && g.unknown)) {
        a.unknown = unknownOf(g.unknown);
        a.guest.unknown = g.unknown;
        h.*field(EdictUnknown{}) = a.unknown;
    } else if (hu != a.unknown) {
        g.unknown = a.guest.unknown = hu ? xb::find_guest(hu, &xbgen::IF_IServerUnknown) : 0;
        a.unknown = hu;
    }

    IChangeInfoAccessor &ha = g_hostAccessors[i], &ga = g_guestAccessors[i];
    uint32_t hv, gv, av;
    memcpy(&hv, &ha, 4), memcpy(&gv, &ga, 4), memcpy(&av, &a.accessor, 4);
    if (take(hv, gv, av)) {
        memcpy(&ha, &hv, 4), memcpy(&ga, &gv, 4), memcpy(&a.accessor, &av, 4);
    }
}

void mergeAll() {
    // The engine allocates new edicts at every server spawn; until the world exists there are
    // none the mod can have changed.
    IVEngineServer *e = engine();
    edict_t *world = e ? e->PEntityOfEntIndex(0) : nullptr;
    if (!world) {
        g_hostBase = nullptr;
        return;
    }
    if (!attach(world)) return;
    const uint32_t epoch = g_slotEpoch;
    const bool retired = epoch != g_seenSlotEpoch;
    g_seenSlotEpoch = epoch;
    int count = e->GetEntityCount();
    if (count > g_max) count = g_max;
    if (count < g_high) count = g_high;
    for (int i = 0; i < count; ++i) merge(i, retired);
    g_high = count;
    // The shared change info: whichever side changed it since the last merge.
    if (memcmp(g_guestChangeInfo, g_agreedChangeInfo, sizeof(CSharedEdictChangeInfo)) != 0)
        *g_hostChangeInfo = *g_agreedChangeInfo = *g_guestChangeInfo;
    else if (memcmp(g_hostChangeInfo, g_agreedChangeInfo, sizeof(CSharedEdictChangeInfo)) != 0)
        *g_guestChangeInfo = *g_agreedChangeInfo = *g_hostChangeInfo;
}

int indexOfHost(const edict_t *e) {
    if (!attach(const_cast<edict_t *>(e))) return -1;
    const ptrdiff_t i = e - g_hostBase;
    return i >= 0 && i < g_max ? int(i) : -1;
}

int indexOfGuest(x86b_gptr g) {
    const x86b_gptr base = x86b_guest(g_guest);
    if (!g_guest || g < base || (g - base) % sizeof(Edict32)) return -1;
    const uint32_t i = (g - base) / sizeof(Edict32);
    return i < uint32_t(g_max) ? int(i) : -1;
}

void crossed(int i) {
    merge(i, false);
    if (i >= g_high) g_high = i + 1;
    g_crossed.push_back({i, g_level});
}

x86b_gptr edictToGuest(const void *host) {
    if (!host || !xbabi::on_game_thread()) return 0;
    const int i = indexOfHost(static_cast<const edict_t *>(host));
    if (i < 0) return 0;
    crossed(i);
    return x86b_guest(&g_guest[i]);
}

void *edictToHost(x86b_gptr g) {
    if (!g || !xbabi::on_game_thread()) return nullptr;
    const int i = indexOfGuest(g);
    if (i < 0 || !g_hostBase) return nullptr;
    crossed(i);
    return &g_hostBase[i];
}

x86b_gptr accessorToGuest(const void *host) {
    if (!host || !g_hostAccessors) return 0;
    const ptrdiff_t i = static_cast<const IChangeInfoAccessor *>(host) - g_hostAccessors;
    return i >= 0 && i < g_max ? x86b_guest(&g_guestAccessors[i]) : 0;
}

// The mod's server DLL asks for the shared change info once, when it loads.
x86b_gptr changeInfoToGuest(const void *host) {
    if (!host) return 0;
    allocate();
    if (!g_hostChangeInfo) {
        g_hostChangeInfo = static_cast<CSharedEdictChangeInfo *>(const_cast<void *>(host));
        *g_guestChangeInfo = *g_agreedChangeInfo = *g_hostChangeInfo;
    }
    return host == g_hostChangeInfo ? x86b_guest(g_guestChangeInfo) : 0;
}

void slotRetired() { ++g_slotEpoch; }

} // namespace

namespace xbabi {

void edicts_transition(bool to_guest, bool call, bool server_entry) {
    if (to_guest == call) { // a call starts (to guest) or an engine stub is entered (to host)
        ++g_level;
        // Edicts converted for a call's arguments belong to it; a stub converts after entry.
        if (call)
            for (size_t k = g_fresh; k < g_crossed.size(); ++k) g_crossed[k].level = g_level;
        if (server_entry) mergeAll();
    } else {
        while (!g_crossed.empty() && g_crossed.back().level >= g_level) {
            merge(g_crossed.back().edict, false);
            g_crossed.pop_back();
        }
        if (g_level) --g_level;
        if (server_entry) mergeAll();
    }
    g_fresh = g_crossed.size();
}

void install_edict_hooks() {
    for (const char *name : {"edict_t", "CBaseEdict"}) {
        auto *hooks = xb::type_hooks(name);
        hooks->to_guest.store(edictToGuest);
        hooks->to_host.store(edictToHost);
    }
    xb::type_hooks("IChangeInfoAccessor")->to_guest.store(accessorToGuest);
    xb::type_hooks("CSharedEdictChangeInfo")->to_guest.store(changeInfoToGuest);
    xb::set_slot_retire_hook(slotRetired);
}

} // namespace xbabi
