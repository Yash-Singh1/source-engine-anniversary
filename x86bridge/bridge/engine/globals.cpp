// The engine's CGlobalVars (server) and CGlobalVarsBase (client). The mod keeps the pointer it
// gets from IServerGameDLL::DLLInit and IBaseClientDLL::Init and reads and writes the record
// inline (curtime, frametime, tickcount, mapname ...), so the bridge hands it an i386 copy it
// owns in the window. On the thread that runs the game, every transition between host and
// guest code brings the side that is about to run up to date (sync.cpp).
#include "sdk_headers.h"
#include "xb.h"
#include "xbabi.h"
#include "edict.h"

#include <cstddef>
#include <mutex>

namespace {

struct Base32 {
    float realtime;
    int32_t framecount;
    float absoluteframetime, curtime, frametime;
    int32_t maxClients, tickcount;
    float interval_per_tick, interpolation_amount;
    int32_t simTicksThisFrame, network_protocol;
    uint32_t pSaveData;
    uint8_t m_bClient, pad[3];
    int32_t nTimestampNetworkingBase, nTimestampRandomizeWindow;
};
static_assert(sizeof(Base32) == 60 && offsetof(Base32, pSaveData) == 44 && offsetof(Base32, m_bClient) == 48,
              "i386 CGlobalVarsBase");
struct Globals32 : Base32 {
    uint32_t mapname;
    int32_t mapversion;
    uint32_t startspot;
    int32_t eLoadType;
    uint8_t bMapLoadFailed, deathmatch, coop, teamplay;
    int32_t maxEntities, serverCount;
};
static_assert(sizeof(Globals32) == 88 && offsetof(Globals32, mapname) == 60 && offsetof(Globals32, eLoadType) == 72 &&
              offsetof(Globals32, serverCount) == 84, "i386 CGlobalVars");

// The engine's layout, including CGlobalVarsBase's private tail.
struct BaseView {
    float realtime;
    int framecount;
    float absoluteframetime, curtime, frametime;
    int maxClients, tickcount;
    float interval_per_tick, interpolation_amount;
    int simTicksThisFrame, network_protocol;
    CSaveRestoreData *pSaveData;
    bool m_bClient;
    int nTimestampNetworkingBase, nTimestampRandomizeWindow;
};
static_assert(sizeof(BaseView) == sizeof(CGlobalVarsBase) &&
              offsetof(BaseView, pSaveData) == offsetof(CGlobalVarsBase, pSaveData) &&
              offsetof(BaseView, network_protocol) == offsetof(CGlobalVarsBase, network_protocol),
              "native CGlobalVarsBase");
// realtime .. network_protocol: the same eleven 4-byte fields at the same offsets on both sides.
constexpr size_t ScalarHead = offsetof(Base32, pSaveData);
static_assert(ScalarHead == offsetof(BaseView, network_protocol) + sizeof(int), "shared scalar head");

struct Pair {
    BaseView *host = nullptr;
    Base32 *guest = nullptr;
    bool server = false;
    // Pointer fields as last synced: a conversion runs only when one side changed them.
    CSaveRestoreData *saveHost = nullptr;
    uint32_t saveGuest = 0;
    // The save data both sides hold, while the engine's save memory still has it (saveEpoch),
    // and its bytes on each side as last synced.
    bool saveLive = false;
    uint32_t saveEpoch = 0;
    alignas(CSaveRestoreData) unsigned char saveHostBytes[sizeof(CSaveRestoreData)];
    unsigned char saveGuestBytes[xbabi::SaveDataGuestSize];
    const char *mapHost = nullptr, *spotHost = nullptr;
    uint32_t mapGuest = 0, spotGuest = 0;
};

std::mutex g_lock;
Pair g_pairs[2]; // server, client
std::atomic<int> g_count{0};

uint32_t stringToGuest(const char *s) {
    return s && *s ? xb::intern(s) : 0;
}

// Host string_t for a guest string: the window text itself (interned, never freed, or the
// mod's own, which the mod keeps alive while gpGlobals names it).
const char *stringToHost(uint32_t g) { return g ? static_cast<const char *>(x86b_host(g)) : nullptr; }

void syncString(const char *&lastHost, uint32_t &lastGuest, const string_t &host, uint32_t &guest, bool outermost) {
    const char *h = STRING(host);
    // The engine reuses its map name buffers, so at the outermost transitions (the engine
    // changes maps outside the mod's calls) equal pointers are compared by content too.
    if (h == lastHost && guest == lastGuest &&
        (!outermost || strcmp(h ? h : "", lastGuest ? stringToHost(lastGuest) : "") == 0))
        return;
    guest = stringToGuest(h);
    lastHost = h;
    lastGuest = guest;
}

// gpGlobals->pSaveData: the engine's CSaveRestoreData and its i386 twin (saverestore.cpp).
// Besides a new pointer on either side, every transition carries changes to the record itself
// while it is live: the mod fills it during BuildAdjacentMapList, which passes nothing and which
// the engine also calls from inside the mod's LevelInit (IVEngineServer::LoadAdjacentEnts).
void saveSnapshot(Pair &p) {
    memcpy(p.saveHostBytes, p.saveHost, sizeof(p.saveHostBytes));
    memcpy(p.saveGuestBytes, x86b_host(p.saveGuest), sizeof(p.saveGuestBytes));
}

void saveExpire(Pair &p) {
    const uint32_t epoch = xbabi::save_data_epoch();
    if (epoch != p.saveEpoch) {
        p.saveEpoch = epoch;
        p.saveLive = false; // the engine reset its save memory: what both sides point at is gone
    }
}

void pushSave(Pair &p) {
    saveExpire(p);
    CSaveRestoreData *h = p.host->pSaveData;
    if (h != p.saveHost) {
        p.saveHost = h;
        p.saveGuest = xb::mirror_to_guest(h, XB_TYPE("CSaveRestoreData"));
        p.saveLive = h && p.saveGuest;
        if (p.saveLive) saveSnapshot(p);
    } else if (p.saveLive && memcmp(p.saveHostBytes, h, sizeof(p.saveHostBytes)) != 0) {
        xb::mirror_to_guest(h, XB_TYPE("CSaveRestoreData"));
        saveSnapshot(p);
    }
    p.guest->pSaveData = p.saveGuest;
}

void pullSave(Pair &p) {
    saveExpire(p);
    const uint32_t g = p.guest->pSaveData;
    if (g != p.saveGuest) {
        p.saveGuest = g;
        p.saveHost = static_cast<CSaveRestoreData *>(xb::mirror_to_host(g, XB_TYPE("CSaveRestoreData")));
        p.saveLive = g && p.saveHost;
        if (p.saveLive) saveSnapshot(p);
    } else if (p.saveLive && memcmp(p.saveGuestBytes, x86b_host(g), sizeof(p.saveGuestBytes)) != 0) {
        if (auto back = XB_TYPE("CSaveRestoreData")->back.load(std::memory_order_acquire)) back(p.saveHost, g);
        saveSnapshot(p);
    }
    p.host->pSaveData = p.saveHost;
}

void pushPair(Pair &p, bool outermost) {
    memcpy(p.guest, p.host, ScalarHead);
    pushSave(p);
    p.guest->m_bClient = p.host->m_bClient;
    p.guest->nTimestampNetworkingBase = p.host->nTimestampNetworkingBase;
    p.guest->nTimestampRandomizeWindow = p.host->nTimestampRandomizeWindow;
    if (!p.server) return;
    auto *h = reinterpret_cast<CGlobalVars *>(p.host);
    auto *g = static_cast<Globals32 *>(p.guest);
    syncString(p.mapHost, p.mapGuest, h->mapname, g->mapname, outermost);
    syncString(p.spotHost, p.spotGuest, h->startspot, g->startspot, outermost);
    g->mapversion = h->mapversion;
    g->eLoadType = h->eLoadType;
    g->bMapLoadFailed = h->bMapLoadFailed;
    g->deathmatch = h->deathmatch;
    g->coop = h->coop;
    g->teamplay = h->teamplay;
    g->maxEntities = h->maxEntities;
    g->serverCount = h->serverCount;
}

void pullString(const char *&lastHost, uint32_t &lastGuest, string_t &host, uint32_t guest) {
    if (guest == lastGuest) return;
    lastGuest = guest;
    lastHost = stringToHost(guest);
    host = MAKE_STRING(lastHost);
}

void pullPair(Pair &p) {
    memcpy(p.host, p.guest, ScalarHead);
    pullSave(p);
    p.host->m_bClient = p.guest->m_bClient;
    p.host->nTimestampNetworkingBase = p.guest->nTimestampNetworkingBase;
    p.host->nTimestampRandomizeWindow = p.guest->nTimestampRandomizeWindow;
    if (!p.server) return;
    auto *h = reinterpret_cast<CGlobalVars *>(p.host);
    auto *g = static_cast<const Globals32 *>(p.guest);
    pullString(p.mapHost, p.mapGuest, h->mapname, g->mapname);
    pullString(p.spotHost, p.spotGuest, h->startspot, g->startspot);
    h->mapversion = g->mapversion;
    h->eLoadType = MapLoadType_t(g->eLoadType);
    h->bMapLoadFailed = g->bMapLoadFailed;
    h->deathmatch = g->deathmatch;
    h->coop = g->coop;
    h->teamplay = g->teamplay;
    h->maxEntities = g->maxEntities;
    h->serverCount = g->serverCount;
}

Pair *pairFor(const void *host, bool server) {
    std::lock_guard lock(g_lock);
    int n = g_count.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i)
        if (g_pairs[i].host == host) return &g_pairs[i];
    if (n == 2) {
        xb::log("a third globals record %p crosses; the mod sees it unsynchronised", host);
        return nullptr;
    }
    Pair &p = g_pairs[n];
    p.host = static_cast<BaseView *>(const_cast<void *>(host));
    p.server = server;
    const size_t size = server ? sizeof(Globals32) : sizeof(Base32);
    p.guest = static_cast<Base32 *>(xbabi::window_alloc(size));
    p.saveEpoch = xbabi::save_data_epoch();
    pushPair(p, true);
    xbabi::note_game_thread();
    g_count.store(n + 1, std::memory_order_release);
    return &p;
}

x86b_gptr serverToGuest(const void *host) {
    Pair *p = pairFor(host, true);
    return p ? x86b_guest(p->guest) : 0;
}
x86b_gptr clientToGuest(const void *host) {
    Pair *p = pairFor(host, false);
    return p ? x86b_guest(p->guest) : 0;
}
void *globalsToHost(x86b_gptr g) {
    int n = g_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (x86b_guest(g_pairs[i].guest) == g) return g_pairs[i].host;
    xb::log("guest globals 0x%08x are not the engine's", g);
    return nullptr;
}

} // namespace

namespace xbabi {

void globals_to_guest(bool outermost) {
    int n = g_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) pushPair(g_pairs[i], outermost);
}

void globals_to_host() {
    int n = g_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) pullPair(g_pairs[i]);
}

void install_globals_hooks() {
    auto *server = xb::type_hooks("CGlobalVars");
    server->to_guest.store(serverToGuest);
    server->to_host.store(globalsToHost);
    auto *client = xb::type_hooks("CGlobalVarsBase");
    client->to_guest.store(clientToGuest);
    client->to_host.store(globalsToHost);
}

} // namespace xbabi
