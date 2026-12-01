// CSaveRestoreData crosses as a pair of objects: the engine's native one and an i386 twin in
// the window that the mod reads and writes inline. Each crossing that passes the object copies
// the caller's side into the other one, and h2g calls copy the mod's side back afterwards
// (TypeHooks::back). Save buffers are window memory shared by both; the symbol table and the
// entity table are converted element by element, strings interned into the window. The mod's
// entity hash (CUtlHash, i386 layout) is never touched: a twin the bridge allocates leaves it
// zeroed, which the mod reads as empty. See ../../docs/native-abi-layouts.md, "CSaveRestoreData".
#include "sdk_headers.h"
#include "xb.h"
#include "saverestoretypes.h"
#include "tier0/guestwindow.h"

#include <cstddef>
#include <cstdlib>
#include <mutex>
#include <unordered_map>

namespace {

// ---- i386 layouts --------------------------------------------------------------------------
struct Seg32 {
    uint32_t base, cur;
    int32_t size, bufferSize, tokenCount;
    uint32_t tokens;
};
static_assert(sizeof(Seg32) == 24, "i386 CSaveRestoreSegment");
struct Level32 {
    char mapName[MAX_MAP_NAME_SAVE];
    char landmarkName[32];
    uint32_t pentLandmark;
    float vecLandmarkOrigin[3];
};
static_assert(sizeof(Level32) == 80, "i386 levellist_t");
struct LevelInfo32 {
    int32_t connectionCount;
    Level32 levelList[MAX_LEVEL_CONNECTIONS];
    int32_t fUseLandmark;
    char szLandmarkName[20];
    float vecLandmarkOffset[3];
    float time;
    char szCurrentMapName[MAX_MAP_NAME_SAVE];
    int32_t mapVersion;
};
static_assert(sizeof(LevelInfo32) == 1360, "i386 saverestorelevelinfo_t");
struct Ent32 {
    int32_t id, edictindex, saveentityindex, restoreentityindex;
    uint32_t hEnt;
    int32_t location, size, flags;
    uint32_t classname, globalname;
    float landmarkModelSpace[3];
    uint32_t modelname;
};
static_assert(sizeof(Ent32) == 56, "i386 entitytable_t");
struct SRD32 {
    Seg32 seg;
    LevelInfo32 levelInfo;
    float modelSpaceOffset[3];
    int32_t tableCount;
    uint32_t pTable;
    uint32_t currentEntity;
    uint8_t entityHash[28]; // CUtlHash: the mod's own
    uint8_t bAsync, pad[3];
};
static_assert(sizeof(SRD32) == 1440 && offsetof(SRD32, bAsync) == 1436, "i386 CSaveRestoreData");

// ---- the engine's private fields -----------------------------------------------------------
struct SegView {
    char *base, *cur;
    int size, bufferSize, tokenCount;
    char **tokens;
};
static_assert(sizeof(SegView) == sizeof(CSaveRestoreSegment), "native CSaveRestoreSegment");
struct InfoView {
    saverestorelevelinfo_t levelInfo;
    Vector modelSpaceOffset;
    int tableCount;
    entitytable_t *pTable;
    void *currentEntity;
};
static_assert(offsetof(InfoView, modelSpaceOffset) == offsetof(CGameSaveRestoreInfo, modelSpaceOffset),
              "native CGameSaveRestoreInfo");

SegView &seg(CSaveRestoreData *p) { return *reinterpret_cast<SegView *>(static_cast<CSaveRestoreSegment *>(p)); }
InfoView &info(CSaveRestoreData *p) { return *reinterpret_cast<InfoView *>(static_cast<CGameSaveRestoreInfo *>(p)); }

x86b_gptr windowRef(const void *p) { return p ? x86b_guest(p) : 0; }
x86b_gptr stringRef(const char *s) {
    if (!s || !*s) return 0;
    if (x86b_gptr g = x86b_guest(s)) return g;
    return x86b_guest(GuestWindow_String(s));
}
const char *hostString(x86b_gptr g) { return g ? static_cast<const char *>(x86b_host(g)) : nullptr; }

// A native array paired with its i386 copy; whichever side the pair was made from owns
// its array, the bridge owns the other.
template <class H> struct ArrayPair {
    H *host = nullptr;
    x86b_gptr guest = 0;
    bool bridgeOwnsHost = false, bridgeOwnsGuest = false;
    int capacity = 0;
};

struct Twin {
    CSaveRestoreData *host = nullptr;
    SRD32 *guest = nullptr;
    bool bridgeOwnsHost = false, bridgeOwnsGuest = false;
    ArrayPair<char *> tokens;
    ArrayPair<entitytable_t> table;
};

std::recursive_mutex g_lock;
std::unordered_map<const CSaveRestoreData *, Twin *> g_byHost;
std::unordered_map<x86b_gptr, Twin *> g_byGuest;

void releaseArrays(Twin &t) {
    if (t.tokens.bridgeOwnsHost) free(t.tokens.host);
    if (t.tokens.bridgeOwnsGuest && t.tokens.guest) GuestWindow_Free(x86b_host(t.tokens.guest));
    if (t.table.bridgeOwnsHost) free(t.table.host);
    if (t.table.bridgeOwnsGuest && t.table.guest) GuestWindow_Free(x86b_host(t.table.guest));
    t.tokens = {};
    t.table = {};
}

// The engine side changed its array (or the pair is new): pair it with a guest copy.
template <class H, size_t G> x86b_gptr pairFromHost(ArrayPair<H> &a, H *host, int count) {
    if (!host) return 0;
    if (a.host == host && a.guest && a.capacity >= count) return a.guest;
    if (a.host == host && !a.bridgeOwnsGuest && a.guest) return a.guest; // the mod's own array
    if (a.bridgeOwnsGuest && a.guest) GuestWindow_Free(x86b_host(a.guest));
    if (a.bridgeOwnsHost && a.host != host) free(a.host);
    a.host = host;
    a.bridgeOwnsHost = false;
    a.capacity = count;
    void *block = GuestWindow_Alloc(G * size_t(count > 0 ? count : 1));
    memset(block, 0, G * size_t(count > 0 ? count : 1));
    a.guest = x86b_guest(block);
    a.bridgeOwnsGuest = true;
    return a.guest;
}

template <class H> H *pairFromGuest(ArrayPair<H> &a, x86b_gptr guest, int count) {
    if (!guest) return nullptr;
    if (a.guest == guest && a.host && a.capacity >= count) return a.host;
    if (a.guest == guest && !a.bridgeOwnsHost && a.host) return a.host; // the engine's own array
    if (a.bridgeOwnsHost) free(a.host);
    if (a.bridgeOwnsGuest && a.guest && a.guest != guest) GuestWindow_Free(x86b_host(a.guest));
    a.guest = guest;
    a.bridgeOwnsGuest = false;
    a.capacity = count;
    a.host = static_cast<H *>(calloc(size_t(count > 0 ? count : 1), sizeof(H)));
    a.bridgeOwnsHost = true;
    return a.host;
}

bool debugSave() {
    static const bool on = getenv("X86B_DEBUG_SAVE") != nullptr;
    return on;
}

void toGuest(Twin &t) {
    CSaveRestoreData *h = t.host;
    SRD32 &g = *t.guest;
    SegView &s = seg(h);
    if (debugSave())
        xb::log("save data to guest: host %p guest 0x%08x base %p cur +%d size %d/%d tokens %d (%p) table %d",
                (void *)h, x86b_guest(t.guest), (void *)s.base, int(s.cur - s.base), s.size, s.bufferSize,
                s.tokenCount, (void *)s.tokens, info(h).tableCount);
    g.seg.base = windowRef(s.base);
    g.seg.cur = windowRef(s.cur);
    g.seg.size = s.size;
    g.seg.bufferSize = s.bufferSize;
    g.seg.tokenCount = s.tokenCount;
    g.seg.tokens = pairFromHost<char *, 4>(t.tokens, s.tokens, s.tokenCount);
    if (g.seg.tokens) {
        auto *out = static_cast<uint32_t *>(x86b_host(g.seg.tokens));
        for (int i = 0; i < s.tokenCount; ++i) out[i] = stringRef(s.tokens[i]);
        if (debugSave()) {
            int bad = 0, used = 0;
            for (int i = 0; i < s.tokenCount; ++i) {
                const char *a = s.tokens[i], *b = hostString(out[i]);
                used += a != nullptr;
                if ((a && *a) != (b && *b) || (a && b && *a && strcmp(a, b))) {
                    if (bad++ < 4) xb::log("  token %d: host '%s' guest '%s'", i, a ? a : "(null)", b ? b : "(null)");
                }
            }
            xb::log("  tokens used %d, mismatched %d; host[0xddf] '%s'", used, bad,
                    s.tokenCount > 0xddf && s.tokens[0xddf] ? s.tokens[0xddf] : "(null)");
        }
    }

    const saverestorelevelinfo_t &l = h->levelInfo;
    LevelInfo32 &gl = g.levelInfo;
    gl.connectionCount = l.connectionCount;
    for (int i = 0; i < MAX_LEVEL_CONNECTIONS; ++i) {
        memcpy(gl.levelList[i].mapName, l.levelList[i].mapName, sizeof(gl.levelList[i].mapName));
        memcpy(gl.levelList[i].landmarkName, l.levelList[i].landmarkName, sizeof(gl.levelList[i].landmarkName));
        gl.levelList[i].pentLandmark = windowRef(l.levelList[i].pentLandmark);
        memcpy(gl.levelList[i].vecLandmarkOrigin, &l.levelList[i].vecLandmarkOrigin, 12);
    }
    gl.fUseLandmark = l.fUseLandmark;
    memcpy(gl.szLandmarkName, l.szLandmarkName, sizeof(gl.szLandmarkName));
    memcpy(gl.vecLandmarkOffset, &l.vecLandmarkOffset, 12);
    gl.time = l.time;
    memcpy(gl.szCurrentMapName, l.szCurrentMapName, sizeof(gl.szCurrentMapName));
    gl.mapVersion = l.mapVersion;
    memcpy(g.modelSpaceOffset, &h->modelSpaceOffset, 12);

    InfoView &v = info(h);
    g.tableCount = v.tableCount;
    g.pTable = pairFromHost<entitytable_t, sizeof(Ent32)>(t.table, v.pTable, v.tableCount);
    if (g.pTable) {
        auto *out = static_cast<Ent32 *>(x86b_host(g.pTable));
        for (int i = 0; i < v.tableCount; ++i) {
            const entitytable_t &e = v.pTable[i];
            Ent32 &o = out[i];
            o.id = e.id;
            o.edictindex = e.edictindex;
            o.saveentityindex = e.saveentityindex;
            o.restoreentityindex = e.restoreentityindex;
            memcpy(&o.hEnt, &e.hEnt, 4);
            o.location = e.location;
            o.size = e.size;
            o.flags = e.flags;
            o.classname = stringRef(e.classname.ToCStr());
            o.globalname = stringRef(e.globalname.ToCStr());
            memcpy(o.landmarkModelSpace, &e.landmarkModelSpace, 12);
            o.modelname = stringRef(e.modelname.ToCStr());
        }
    }
    g.bAsync = h->bAsync;
}

void toHost(Twin &t) {
    CSaveRestoreData *h = t.host;
    const SRD32 &g = *t.guest;
    SegView &s = seg(h);
    if (debugSave())
        xb::log("save data to host: host %p guest 0x%08x base 0x%08x cur +%d size %d/%d tokens %d (0x%08x) table %d",
                (void *)h, x86b_guest(t.guest), g.seg.base, int(g.seg.cur - g.seg.base), g.seg.size,
                g.seg.bufferSize, g.seg.tokenCount, g.seg.tokens, g.tableCount);
    s.base = static_cast<char *>(g.seg.base ? x86b_host(g.seg.base) : nullptr);
    s.cur = static_cast<char *>(g.seg.cur ? x86b_host(g.seg.cur) : nullptr);
    s.size = g.seg.size;
    s.bufferSize = g.seg.bufferSize;
    s.tokenCount = g.seg.tokenCount;
    s.tokens = pairFromGuest(t.tokens, g.seg.tokens, g.seg.tokenCount);
    if (s.tokens) {
        auto *in = static_cast<const uint32_t *>(x86b_host(g.seg.tokens));
        for (int i = 0; i < g.seg.tokenCount; ++i) s.tokens[i] = const_cast<char *>(hostString(in[i]));
    }

    saverestorelevelinfo_t &l = h->levelInfo;
    const LevelInfo32 &gl = g.levelInfo;
    l.connectionCount = gl.connectionCount;
    for (int i = 0; i < MAX_LEVEL_CONNECTIONS; ++i) {
        memcpy(l.levelList[i].mapName, gl.levelList[i].mapName, sizeof(l.levelList[i].mapName));
        memcpy(l.levelList[i].landmarkName, gl.levelList[i].landmarkName, sizeof(l.levelList[i].landmarkName));
        l.levelList[i].pentLandmark =
            gl.levelList[i].pentLandmark ? static_cast<edict_t *>(x86b_host(gl.levelList[i].pentLandmark)) : nullptr;
        memcpy(&l.levelList[i].vecLandmarkOrigin, gl.levelList[i].vecLandmarkOrigin, 12);
    }
    l.fUseLandmark = gl.fUseLandmark;
    memcpy(l.szLandmarkName, gl.szLandmarkName, sizeof(l.szLandmarkName));
    memcpy(&l.vecLandmarkOffset, gl.vecLandmarkOffset, 12);
    l.time = gl.time;
    memcpy(l.szCurrentMapName, gl.szCurrentMapName, sizeof(l.szCurrentMapName));
    l.mapVersion = gl.mapVersion;
    memcpy(&h->modelSpaceOffset, g.modelSpaceOffset, 12);

    InfoView &v = info(h);
    v.tableCount = g.tableCount;
    v.pTable = pairFromGuest(t.table, g.pTable, g.tableCount);
    if (v.pTable) {
        auto *in = static_cast<const Ent32 *>(x86b_host(g.pTable));
        for (int i = 0; i < g.tableCount; ++i) {
            const Ent32 &e = in[i];
            entitytable_t &o = v.pTable[i];
            o.id = e.id;
            o.edictindex = e.edictindex;
            o.saveentityindex = e.saveentityindex;
            o.restoreentityindex = e.restoreentityindex;
            memcpy(&o.hEnt, &e.hEnt, 4);
            o.location = e.location;
            o.size = e.size;
            o.flags = e.flags;
            o.classname = e.classname ? MAKE_STRING(hostString(e.classname)) : NULL_STRING;
            o.globalname = e.globalname ? MAKE_STRING(hostString(e.globalname)) : NULL_STRING;
            memcpy(&o.landmarkModelSpace, e.landmarkModelSpace, 12);
            o.modelname = e.modelname ? MAKE_STRING(hostString(e.modelname)) : NULL_STRING;
        }
    }
    h->bAsync = g.bAsync != 0;
}

Twin *twinOfHost(CSaveRestoreData *host) {
    auto it = g_byHost.find(host);
    if (it != g_byHost.end()) return it->second;
    auto *t = new Twin;
    t->host = host;
    t->guest = static_cast<SRD32 *>(GuestWindow_Alloc(sizeof(SRD32)));
    memset(t->guest, 0, sizeof(SRD32));
    t->bridgeOwnsGuest = true;
    g_byHost[host] = t;
    g_byGuest[x86b_guest(t->guest)] = t;
    return t;
}

Twin *twinOfGuest(x86b_gptr guest) {
    auto it = g_byGuest.find(guest);
    if (it != g_byGuest.end()) return it->second;
    auto *t = new Twin;
    t->guest = static_cast<SRD32 *>(x86b_host(guest));
    t->host = new CSaveRestoreData;
    t->bridgeOwnsHost = true;
    g_byHost[t->host] = t;
    g_byGuest[guest] = t;
    return t;
}

x86b_gptr saveToGuest(const void *host) {
    std::lock_guard guard(g_lock);
    Twin *t = twinOfHost(const_cast<CSaveRestoreData *>(static_cast<const CSaveRestoreData *>(host)));
    toGuest(*t);
    return x86b_guest(t->guest);
}

void *saveToHost(x86b_gptr guest) {
    std::lock_guard guard(g_lock);
    Twin *t = twinOfGuest(guest);
    toHost(*t);
    return t->host;
}

void saveBack(void *host, x86b_gptr) {
    std::lock_guard guard(g_lock);
    auto it = g_byHost.find(static_cast<CSaveRestoreData *>(host));
    if (it != g_byHost.end()) toHost(*it->second);
}

} // namespace

namespace xbabi {
void install_saverestore_hooks() {
    auto *h = xb::type_hooks("CSaveRestoreData");
    h->to_guest.store(saveToGuest);
    h->to_host.store(saveToHost);
    h->back.store(saveBack);
}
} // namespace xbabi

// Engine entry points (engine/foreign_game.cpp).
extern "C" __attribute__((visibility("default"))) void *x86babi_save_data_guest(CSaveRestoreData *host) {
    return host ? x86b_host(saveToGuest(host)) : nullptr;
}

extern "C" __attribute__((visibility("default"))) void x86babi_save_data_sync(CSaveRestoreData *host, int toTheGuest) {
    if (!host) return;
    std::lock_guard guard(g_lock);
    Twin *t = toTheGuest ? twinOfHost(host) : nullptr;
    if (!t) {
        auto it = g_byHost.find(host);
        if (it == g_byHost.end()) return;
        t = it->second;
    }
    if (toTheGuest) toGuest(*t);
    else toHost(*t);
}

// Save memory was reset: every twin's buffers and tables are gone.
extern "C" __attribute__((visibility("default"))) void x86babi_save_data_forget() {
    std::lock_guard guard(g_lock);
    if (debugSave()) xb::log("save data: forget %zu twins", g_byHost.size());
    for (auto &[host, t] : g_byHost) {
        releaseArrays(*t);
        if (t->bridgeOwnsHost) delete t->host;
        if (t->bridgeOwnsGuest) GuestWindow_Free(t->guest);
        delete t;
    }
    g_byHost.clear();
    g_byGuest.clear();
}
