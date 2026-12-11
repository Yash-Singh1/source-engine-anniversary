// Records inside the mod's objects that the engine reads and writes through a pointer the mod
// hands it. The engine gets a native twin kept per guest record and uses it right away, never
// keeping the pointer. The mod's record gets the engine's changes back when the host stub it was
// handed over in returns to guest code; guest code the engine calls meanwhile (BuildEntityClusterList
// asks the entity for its bounds) still sees the old record. A record handed over outside a
// stub goes back when guest code next runs on the game thread.
//
//  - CPlayerState (IServerGameClients::GetPlayerState): the engine reads the view angles and
//    frags and writes fixangle, anglechange, hltv and replay.
//  - PVSInfo_t (IVEngineServer::BuildEntityClusterList, CleanUpEntityClusterList,
//    IServerNetworkable::GetPVSInfo): the engine fills it, and owns the cluster lists longer
//    than MAX_FAST_ENT_CLUSTERS (its pool); the mod reads a window copy of them.
//
// Engine records the mod reads (and writes) inline at the address it is given:
//
//  - dlight_t (IVEfx): the engine's static light arrays, same layout on both sides, mapped into
//    the window (runtime/aliases.cpp), so both sides use the same memory.
//  - surfacedata_t (IPhysicsSurfaceProps::GetSurfaceData): same layout; a window copy per
//    native record, refreshed on every call (vphysics adds surfaces as it parses them).
#include "sdk_headers.h"
#include "xb.h"
#include "xbabi.h"
#include "PlayerState.h"
#include "iservernetworkable.h"
#include "sdk_conv.h"
#include "vphysics_interface.h"
#include "tier0/guestwindow.h"

#include <atomic>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

namespace {

// ---- CPlayerState ----------------------------------------------------------------------------
struct PlayerState32 {
    uint32_t vtable;
    uint8_t deadflag, pad0[3];
    float v_angle[3];
    uint32_t netname;
    int32_t fixangle;
    float anglechange[3];
    uint8_t hltv, replay, pad1[2];
    int32_t frags, deaths;
};
static_assert(sizeof(PlayerState32) == 52 && offsetof(PlayerState32, fixangle) == 24 &&
              offsetof(PlayerState32, hltv) == 40 && offsetof(PlayerState32, frags) == 44, "i386 CPlayerState");

struct PlayerTwin {
    x86b_gptr guest;
    CPlayerState native;
    PlayerState32 given; // what the engine was given, to tell its writes
};

std::mutex g_lock;
std::unordered_map<x86b_gptr, PlayerTwin *> g_players;
// Twins handed to the engine and not yet given back, with the call depth of the host stub they
// were handed over in (0: none).
std::vector<std::pair<PlayerTwin *, unsigned>> g_playersOut;
std::vector<std::pair<x86b_gptr, unsigned>> g_pvsOut;
std::atomic<bool> g_out{false};
// Call depths of the synced host stubs running on the game thread, innermost last.
thread_local std::vector<unsigned> t_stubs;

unsigned handoverDepth() { return t_stubs.empty() ? 0 : t_stubs.back(); }

void toNative(const PlayerState32 &g, CPlayerState *n) {
    n->deadflag = g.deadflag != 0;
    n->v_angle.Init(g.v_angle[0], g.v_angle[1], g.v_angle[2]);
    n->netname = MAKE_STRING(g.netname ? static_cast<const char *>(x86b_host(g.netname)) : nullptr);
    n->fixangle = g.fixangle;
    n->anglechange.Init(g.anglechange[0], g.anglechange[1], g.anglechange[2]);
    n->hltv = g.hltv != 0;
    n->replay = g.replay != 0;
    n->frags = g.frags;
    n->deaths = g.deaths;
}

void *playerStateToHost(x86b_gptr g) {
    if (!g) return nullptr;
    std::lock_guard guard(g_lock);
    PlayerTwin *&t = g_players[g];
    if (!t) {
        t = new PlayerTwin();
        t->guest = g;
    }
    const auto *s = static_cast<const PlayerState32 *>(x86b_host(g));
    t->given = *s;
    toNative(*s, &t->native);
    g_playersOut.emplace_back(t, handoverDepth());
    g_out.store(true, std::memory_order_release);
    return &t->native;
}

// Fields the engine changed since it was given the record go to the mod's.
void playerBack(PlayerTwin *t) {
    auto *s = static_cast<PlayerState32 *>(x86b_host(t->guest));
    CPlayerState *n = &t->native;
    PlayerState32 &was = t->given;
    if (n->fixangle != was.fixangle) s->fixangle = was.fixangle = n->fixangle;
    for (int i = 0; i < 3; ++i) {
        if (n->anglechange[i] != was.anglechange[i]) s->anglechange[i] = was.anglechange[i] = n->anglechange[i];
        if (n->v_angle[i] != was.v_angle[i]) s->v_angle[i] = was.v_angle[i] = n->v_angle[i];
    }
    if (uint8_t(n->hltv) != was.hltv) s->hltv = was.hltv = n->hltv;
    if (uint8_t(n->replay) != was.replay) s->replay = was.replay = n->replay;
    if (n->frags != was.frags) s->frags = was.frags = n->frags;
    if (n->deaths != was.deaths) s->deaths = was.deaths = n->deaths;
}

// ---- PVSInfo_t ---------------------------------------------------------------------------------
struct PVSInfo32 {
    int16_t headNode, clusterCount;
    uint32_t clusters;
    int16_t areaNum, areaNum2;
    float center[3];
    uint16_t inlineClusters[MAX_FAST_ENT_CLUSTERS];
};
static_assert(sizeof(PVSInfo32) == 32 && offsetof(PVSInfo32, inlineClusters) == 24, "i386 PVSInfo_t");

struct PVSTwin {
    PVSInfo_t native;        // the engine's record; its long cluster lists are the engine's
    uint16_t *window = nullptr; // the mod's copy of a long list
};
std::unordered_map<x86b_gptr, PVSTwin *> g_pvs;

uint16_t *inlineOf(PVSInfo_t *p) { return reinterpret_cast<uint16_t *>(reinterpret_cast<char *>(p) + offsetof(PVSInfo_t, m_vCenter) + sizeof(p->m_vCenter)); }

void *pvsToHost(x86b_gptr g) {
    if (!g) return nullptr;
    std::lock_guard guard(g_lock);
    PVSTwin *&t = g_pvs[g];
    const auto *s = static_cast<const PVSInfo32 *>(x86b_host(g));
    if (!t) {
        t = new PVSTwin();
        memset(&t->native, 0, sizeof(t->native));
    }
    PVSInfo_t &n = t->native;
    n.m_nHeadNode = s->headNode;
    n.m_nAreaNum = s->areaNum;
    n.m_nAreaNum2 = s->areaNum2;
    memcpy(n.m_vCenter, s->center, sizeof(n.m_vCenter));
    // The cluster list is the engine's: short lists inline, long ones from its pool.
    if (n.m_nClusterCount <= MAX_FAST_ENT_CLUSTERS) {
        n.m_nClusterCount = s->clusterCount <= MAX_FAST_ENT_CLUSTERS ? s->clusterCount : 0;
        memcpy(inlineOf(&n), s->inlineClusters, sizeof(s->inlineClusters));
        n.m_pClusters = n.m_nClusterCount > 0 ? inlineOf(&n) : nullptr;
    }
    g_pvsOut.emplace_back(g, handoverDepth());
    g_out.store(true, std::memory_order_release);
    return &n;
}

void pvsBack(x86b_gptr g) {
    auto it = g_pvs.find(g);
    if (it == g_pvs.end()) return;
    PVSTwin *t = it->second;
    const PVSInfo_t &n = t->native;
    auto *s = static_cast<PVSInfo32 *>(x86b_host(g));
    s->headNode = n.m_nHeadNode;
    s->clusterCount = n.m_nClusterCount;
    s->areaNum = n.m_nAreaNum;
    s->areaNum2 = n.m_nAreaNum2;
    memcpy(s->center, n.m_vCenter, sizeof(s->center));
    memcpy(s->inlineClusters, inlineOf(const_cast<PVSInfo_t *>(&n)), sizeof(s->inlineClusters));
    if (!n.m_pClusters) {
        s->clusters = 0;
    } else if (n.m_nClusterCount <= MAX_FAST_ENT_CLUSTERS) {
        s->clusters = g + offsetof(PVSInfo32, inlineClusters);
    } else {
        if (!t->window) t->window = static_cast<uint16_t *>(xbabi::window_alloc(MAX_ENT_CLUSTERS * sizeof(uint16_t)));
        memcpy(t->window, n.m_pClusters, size_t(n.m_nClusterCount) * sizeof(uint16_t));
        s->clusters = x86b_guest(t->window);
    }
}

// ---- dlight_t, surfacedata_t ------------------------------------------------------------------
x86b_gptr dlightToGuest(const void *host) { return xbsdk::alias_to_guest(host); }
void *dlightToHost(x86b_gptr g) { return xbsdk::alias_to_host(g); }

std::mutex g_surfaceLock;
std::unordered_map<const void *, surfacedata_t *> g_surfaces;
std::unordered_map<x86b_gptr, const void *> g_surfaceHosts;

x86b_gptr surfaceToGuest(const void *host) {
    if (!host) return 0;
    if (x86b_gptr g = x86b_guest(host)) return g;
    std::lock_guard guard(g_surfaceLock);
    surfacedata_t *&copy = g_surfaces[host];
    if (!copy) {
        copy = static_cast<surfacedata_t *>(xbabi::window_alloc(sizeof(surfacedata_t)));
        g_surfaceHosts[x86b_guest(copy)] = host;
    }
    memcpy(copy, host, sizeof(surfacedata_t));
    return x86b_guest(copy);
}

void *surfaceToHost(x86b_gptr g) {
    if (!g) return nullptr;
    std::lock_guard guard(g_surfaceLock);
    auto it = g_surfaceHosts.find(g);
    return const_cast<void *>(it != g_surfaceHosts.end() ? it->second : x86b_host(g));
}

} // namespace

namespace xbabi {

void records_stub_entered(unsigned depth) { t_stubs.push_back(depth); }

// call: guest code the host calls starts; otherwise the stub entered at `depth` returns.
void records_to_guest(bool call, unsigned depth) {
    const bool stubReturns = !call && !t_stubs.empty() && t_stubs.back() == depth;
    if (stubReturns) t_stubs.pop_back();
    if (!g_out.load(std::memory_order_acquire)) return;
    const auto done = [&](unsigned handover) { return handover == 0 || (stubReturns && handover >= depth); };
    std::lock_guard guard(g_lock);
    size_t open = 0;
    for (auto &e : g_pvsOut) {
        if (done(e.second)) pvsBack(e.first);
        else g_pvsOut[open++] = e;
    }
    g_pvsOut.resize(open);
    open = 0;
    for (auto &e : g_playersOut) {
        if (done(e.second)) playerBack(e.first);
        else g_playersOut[open++] = e;
    }
    g_playersOut.resize(open);
    if (g_pvsOut.empty() && g_playersOut.empty()) g_out.store(false, std::memory_order_relaxed);
}

void install_record_hooks() {
    xb::type_hooks("CPlayerState")->to_host.store(playerStateToHost);
    xb::type_hooks("PVSInfo_t")->to_host.store(pvsToHost);
    auto *d = xb::type_hooks("dlight_t");
    d->to_guest.store(dlightToGuest);
    d->to_host.store(dlightToHost);
    auto *f = xb::type_hooks("surfacedata_t");
    f->to_guest.store(surfaceToGuest);
    f->to_host.store(surfaceToHost);
}

} // namespace xbabi
