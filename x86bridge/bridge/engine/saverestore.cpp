// CSaveRestoreData crosses as a pair of objects: the engine's native one and an i386 twin in
// the window that the mod reads and writes inline. Each crossing that passes the object copies
// the caller's side into the other one, and h2g calls copy the mod's side back afterwards
// (TypeHooks::back). Save buffers are the engine's save memory, which the mod reaches through
// a window alias (runtime/aliases.cpp); the symbol table and the entity table are converted element by
// element, strings interned into the window. Twins last as long as the process: the engine's
// save memory starts over at the same addresses, so the same twins serve again. The mod's
// entity hash (CUtlHash, i386 layout) is never touched: a twin the bridge allocates leaves it
// zeroed, which the mod reads as empty.
#include "sdk_headers.h"
#include "xb.h"
#include "xbabi.h"
#include "sdk_conv.h"
#include "saverestoretypes.h"
#include "tier0/guestwindow.h"

#include <cstddef>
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
static_assert(sizeof(SRD32) == xbabi::SaveDataGuestSize && offsetof(SRD32, bAsync) == 1436, "i386 CSaveRestoreData");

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

x86b_gptr windowRef(const void *p) { return xbsdk::alias_to_guest(p); }
char *hostRef(x86b_gptr g) { return static_cast<char *>(xbsdk::alias_to_host(g)); }
x86b_gptr stringRef(const char *s) {
    if (!s || !*s) return 0;
    if (x86b_gptr g = x86b_guest(s)) return g;
    return x86b_guest(GuestWindow_String(s));
}
const char *hostString(x86b_gptr g) { return hostRef(g); }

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
    bool stale = false; // the mod's record was last seen overwritten (toHost)
    ArrayPair<char *> tokens;
    ArrayPair<entitytable_t> table;
};

std::recursive_mutex g_lock;
std::unordered_map<const CSaveRestoreData *, Twin *> g_byHost;
std::unordered_map<x86b_gptr, Twin *> g_byGuest;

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

// The engine's record may sit in save memory that was reset and reused since it last crossed;
// convert it only while its pointers still lead somewhere.
bool plausible(const Twin &t) {
    const CSaveRestoreData *h = t.host;
    const SegView &s = seg(const_cast<CSaveRestoreData *>(h));
    const InfoView &v = info(const_cast<CSaveRestoreData *>(h));
    auto reachable = [](const void *p, const void *own) { return !p || p == own || xbsdk::alias_to_guest(p) != 0; };
    return s.tokenCount >= 0 && s.tokenCount <= (1 << 20) && v.tableCount >= 0 && v.tableCount <= (1 << 20) &&
           (!s.base || (s.cur >= s.base && s.cur <= s.base + s.bufferSize)) && reachable(s.base, nullptr) &&
           reachable(s.tokens, t.tokens.bridgeOwnsHost ? t.tokens.host : nullptr) &&
           reachable(v.pTable, t.table.bridgeOwnsHost ? t.table.host : nullptr);
}

void toGuest(Twin &t) {
    CSaveRestoreData *h = t.host;
    if (!plausible(t)) {
        xb::log("save data %p no longer holds a save: not converted", static_cast<void *>(h));
        return;
    }
    SRD32 &g = *t.guest;
    SegView &s = seg(h);
    g.seg.base = windowRef(s.base);
    g.seg.cur = windowRef(s.cur);
    g.seg.size = s.size;
    g.seg.bufferSize = s.bufferSize;
    g.seg.tokenCount = s.tokenCount;
    g.seg.tokens = pairFromHost<char *, 4>(t.tokens, s.tokens, s.tokenCount);
    if (g.seg.tokens) {
        auto *out = static_cast<uint32_t *>(x86b_host(g.seg.tokens));
        for (int i = 0; i < s.tokenCount; ++i) out[i] = stringRef(s.tokens[i]);
    }

    const saverestorelevelinfo_t &l = h->levelInfo;
    LevelInfo32 &gl = g.levelInfo;
    gl.connectionCount = l.connectionCount;
    for (int i = 0; i < MAX_LEVEL_CONNECTIONS; ++i) {
        memcpy(gl.levelList[i].mapName, l.levelList[i].mapName, sizeof(gl.levelList[i].mapName));
        memcpy(gl.levelList[i].landmarkName, l.levelList[i].landmarkName, sizeof(gl.levelList[i].landmarkName));
        gl.levelList[i].pentLandmark = xb::mirror_to_guest(l.levelList[i].pentLandmark, XB_TYPE("edict_t"));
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
            o.hEnt = uint32_t(e.hEnt.i);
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

// The same for the mod's side: a record of the mod's own in save memory is overwritten by the
// engine's native one when the engine reuses that memory, and the mod may still point at it.
bool plausibleGuest(const SRD32 &g) {
    const auto window = [](uint32_t p) { return p == 0 || (p & 3) == 0; };
    return g.seg.tokenCount >= 0 && g.seg.tokenCount <= (1 << 20) && g.tableCount >= 0 && g.tableCount <= (1 << 20) &&
           g.seg.bufferSize >= 0 && (!g.seg.base || (g.seg.cur >= g.seg.base && g.seg.cur - g.seg.base <= uint32_t(g.seg.bufferSize))) &&
           window(g.seg.tokens) && window(g.pTable) && (g.seg.tokens || !g.seg.tokenCount) && (g.pTable || !g.tableCount);
}

void toHost(Twin &t) {
    CSaveRestoreData *h = t.host;
    const SRD32 &g = *t.guest;
    if (!plausibleGuest(g)) {
        if (!t.stale) xb::log("save data 0x%08x no longer holds the mod's save: not converted", x86b_guest(t.guest));
        t.stale = true;
        return;
    }
    t.stale = false;
    SegView &s = seg(h);
    s.base = hostRef(g.seg.base);
    s.cur = hostRef(g.seg.cur);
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
            static_cast<edict_t *>(xb::mirror_to_host(gl.levelList[i].pentLandmark, XB_TYPE("edict_t")));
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
            o.hEnt.i = e.hEnt;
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
