// Network datatables of a bridged mod: the engine reads the mod's ClientClass/RecvTable and
// ServerClass/SendTable graphs, which are i386 records in guest memory. Each graph is
// imported once into native records the engine's datatable code uses unchanged:
//
//   * names point at the guest's strings (they are in the window), offsets are the guest's,
//     so the engine reads and writes entity fields at their i386 offsets in guest memory;
//   * the mod's standard proxies (GetStandardSendProxies/GetStandardRecvProxies) become
//     native functions with the same 32-bit semantics, so most props never cross;
//   * every other proxy runs the mod's function through a host trampoline that converts
//     CRecvProxyData, DVariant and the out pointers;
//   * create functions and array-length proxies, which carry no prop, get one trampoline per
//     distinct guest function from fixed pools;
//   * the engine encodes a server entity from edict->GetUnknown(), the host proxy of the mod's
//     entity, so every send proxy first moves the base (and the data pointer with it) from a
//     host proxy to the guest entity it stands for (entityBase). With these proxies the
//     engine's local transfer never takes its fast copy path, which reads the base directly.
//
// The type hooks map the guest records to the native copies and back (ClientClass,
// ServerClass, RecvTable, SendTable, CStandardSendProxies, CStandardRecvProxies). Class
// IDs the engine assigns are written back into the guest classes (class_ids_to_guest).
#include "sdk_headers.h"
#include "xb.h"
#include "xbgen.h"
#include "xbabi.h"
#include "dt_send.h"
#include "dt_recv.h"
#include "server_class.h"
#include "client_class.h"

#include <array>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>


namespace {

// ---- i386 records ---------------------------------------------------------------------------
struct RecvProp32 {
    uint32_t m_pVarName;
    int32_t m_RecvType, m_Flags, m_StringBufferSize;
    uint8_t m_bInsideArray, pad[3];
    uint32_t m_pExtraData, m_pArrayProp, m_ArrayLengthProxy, m_ProxyFn, m_DataTableProxyFn, m_pDataTable;
    int32_t m_Offset, m_ElementStride, m_nElements;
    uint32_t m_pParentArrayPropName;
};
static_assert(sizeof(RecvProp32) == 60, "i386 RecvProp");
struct RecvTable32 {
    uint32_t m_pProps;
    int32_t m_nProps;
    uint32_t m_pDecoder, m_pNetTableName;
    uint8_t m_bInitialized, m_bInMainList, pad[2];
};
static_assert(sizeof(RecvTable32) == 20, "i386 RecvTable");
struct ClientClass32 {
    uint32_t m_pCreateFn, m_pCreateEventFn, m_pNetworkName, m_pRecvTable, m_pNext;
    int32_t m_ClassID;
};
static_assert(sizeof(ClientClass32) == 24, "i386 ClientClass");
struct SendProp32 {
    uint32_t vptr, m_pMatchingRecvProp;
    int32_t m_Type, m_nBits;
    float m_fLowValue, m_fHighValue;
    uint32_t m_pArrayProp, m_ArrayLengthProxy;
    int32_t m_nElements, m_ElementStride;
    uint32_t m_pExcludeDTName, m_pParentArrayPropName, m_pVarName;
    float m_fHighLowMul;
    int32_t m_Flags;
    uint32_t m_ProxyFn, m_DataTableProxyFn, m_pDataTable;
    int32_t m_Offset;
    uint32_t m_pExtraData;
};
static_assert(sizeof(SendProp32) == 80, "i386 SendProp");
struct SendTable32 {
    uint32_t m_pProps;
    int32_t m_nProps;
    uint32_t m_pNetTableName, m_pPrecalc;
    uint8_t flags, pad[3];
};
static_assert(sizeof(SendTable32) == 20, "i386 SendTable");
struct ServerClass32 {
    uint32_t m_pNetworkName, m_pTable, m_pNext;
    int32_t m_ClassID, m_InstanceBaselineIndex;
};
static_assert(sizeof(ServerClass32) == 20, "i386 ServerClass");
struct StdSendProxies32 {
    uint32_t m_Int8ToInt32, m_Int16ToInt32, m_Int32ToInt32, m_UInt8ToInt32, m_UInt16ToInt32, m_UInt32ToInt32,
        m_FloatToFloat, m_VectorToVector, m_DataTableToDataTable, m_SendLocalDataTable,
        m_ppNonModifiedPointerProxies;
};
static_assert(sizeof(StdSendProxies32) == 44, "i386 CStandardSendProxies");
struct NonModifiedPointerProxy32 {
    uint32_t m_Fn, m_pNext;
};
struct StdRecvProxies32 {
    uint32_t m_Int32ToInt8, m_Int32ToInt16, m_Int32ToInt32, m_FloatToFloat, m_VectorToVector;
};
static_assert(sizeof(StdRecvProxies32) == 20, "i386 CStandardRecvProxies");
// DVariant: a 12-byte union (float, int, pointer, float[3]) and m_Type.
struct DVariant32 {
    union {
        float m_Float;
        int32_t m_Int;
        uint32_t m_Ptr;
        float m_Vector[3];
    };
    int32_t m_Type;
};
static_assert(sizeof(DVariant32) == 16, "i386 DVariant");
struct CRecvProxyData32 {
    uint32_t m_pRecvProp;
    DVariant32 m_Value;
    int32_t m_iElement, m_ObjectID;
};
static_assert(sizeof(CRecvProxyData32) == 28, "i386 CRecvProxyData");

template <class T> T *host(uint32_t g) { return static_cast<T *>(x86b_host(g)); }
uint32_t guest(const void *p) { return p ? x86b_guest(p) : 0; }
const char *guestString(uint32_t g) { return g ? host<const char>(g) : nullptr; }

uint32_t callGuest(uint32_t fn, std::initializer_list<uint32_t> args, x86b_ret ret = X86B_RET_U32) {
    const x86b_call_desc d{X86B_CDECL, ret, 0, 0, 0, args.begin(), uint32_t(args.size())};
    return x86b_call(fn, &d).u32;
}

std::recursive_mutex g_lock;

// ---- entity bases ----------------------------------------------------------------------------
// A base outside the window is the host proxy of a guest entity (edict->GetUnknown()); a base
// in the window (a nested table's, the mod's own objects) passes unchanged. The guest entity's
// IServerUnknown is its CBaseEntity, at offset 0 (MSVC puts the first base there).
thread_local const void *t_lastHost;
thread_local const char *t_lastGuest;
thread_local uint32_t t_lastEpoch;

const char *entityBase(const void *base) {
    if (!base || x86b_guest(base)) return static_cast<const char *>(base);
    const uint32_t epoch = xb::host_epoch();
    if (base == t_lastHost && epoch == t_lastEpoch) return t_lastGuest;
    const x86b_gptr g = xb::find_guest(const_cast<void *>(base), &xbgen::IF_IServerUnknown);
    if (!g) return static_cast<const char *>(base);
    t_lastHost = base, t_lastEpoch = epoch;
    t_lastGuest = static_cast<const char *>(x86b_host(g));
    return t_lastGuest;
}

// The data pointer at the same distance from the moved base.
const void *moved(const char *base, const void *oldBase, const void *data) {
    return base + (static_cast<const char *>(data) - static_cast<const char *>(oldBase));
}

// ---- native standard proxies (32-bit semantics on guest memory) -----------------------------
void SP_Int8ToInt32(const SendProp *, const void *, const void *d, DVariant *o, int, int) { o->m_Int = *(const int8 *)d; }
void SP_Int16ToInt32(const SendProp *, const void *, const void *d, DVariant *o, int, int) { o->m_Int = *(const int16 *)d; }
void SP_Int32ToInt32(const SendProp *, const void *, const void *d, DVariant *o, int, int) { o->m_Int = *(const int32 *)d; }
void SP_UInt8ToInt32(const SendProp *, const void *, const void *d, DVariant *o, int, int) { o->m_Int = *(const uint8 *)d; }
void SP_UInt16ToInt32(const SendProp *, const void *, const void *d, DVariant *o, int, int) { o->m_Int = *(const uint16 *)d; }
void SP_UInt32ToInt32(const SendProp *, const void *, const void *d, DVariant *o, int, int) { memcpy(&o->m_Int, d, 4); }
void SP_FloatToFloat(const SendProp *, const void *, const void *d, DVariant *o, int, int) { o->m_Float = *(const float *)d; }
void SP_VectorToVector(const SendProp *, const void *, const void *d, DVariant *o, int, int) {
    memcpy(o->m_Vector, d, 12);
}
template <SendVarProxyFn F>
void onEntity(const SendProp *pProp, const void *pStructBase, const void *pData, DVariant *pOut, int iElement,
              int objectID) {
    const char *base = entityBase(pStructBase);
    F(pProp, base, base == pStructBase ? pData : moved(base, pStructBase, pData), pOut, iElement, objectID);
}

void *SP_DataTableToDataTable(const SendProp *, const void *, const void *d, CSendProxyRecipients *, int) {
    return const_cast<void *>(d);
}
void *SP_SendLocalDataTable(const SendProp *, const void *, const void *d, CSendProxyRecipients *r, int objectID) {
    r->SetOnly(objectID - 1);
    return const_cast<void *>(d);
}
void RP_Int32ToInt8(const CRecvProxyData *p, void *, void *o) { *(uint8 *)o = uint8(p->m_Value.m_Int); }
void RP_Int32ToInt16(const CRecvProxyData *p, void *, void *o) { *(uint16 *)o = uint16(p->m_Value.m_Int); }
void RP_Int32ToInt32(const CRecvProxyData *p, void *, void *o) { *(uint32 *)o = uint32(p->m_Value.m_Int); }
void RP_FloatToFloat(const CRecvProxyData *p, void *, void *o) { *(float *)o = p->m_Value.m_Float; }
void RP_VectorToVector(const CRecvProxyData *p, void *, void *o) { memcpy(o, p->m_Value.m_Vector, 12); }

// Guest standard proxy -> native one. Filled from the mod's standard tables before any
// table is imported (the engine asks for them first; importing asks too, see below).
std::unordered_map<uint32_t, SendVarProxyFn> g_stdSend;
std::unordered_map<uint32_t, RecvVarProxyFn> g_stdRecv;

// ---- trampoline pools: one host function per distinct guest function -----------------------
template <class Fn, size_t N> struct Pool {
    std::array<uint32_t, N> guest{};
    std::unordered_map<uint32_t, Fn> byGuest;
    size_t used = 0;
    const char *what;
    const std::array<Fn, N> *fns;
    Fn get(uint32_t g) {
        if (!g) return nullptr;
        auto it = byGuest.find(g);
        if (it != byGuest.end()) return it->second;
        if (used == N) {
            xb::log("%s: more than %zu distinct guest functions", what, N);
            return nullptr;
        }
        guest[used] = g;
        Fn f = (*fns)[used++];
        byGuest.emplace(g, f);
        return f;
    }
};
template <template <size_t> class T, size_t... I>
constexpr auto makeFns(std::index_sequence<I...>) {
    return std::array<decltype(&T<0>::fn), sizeof...(I)>{&T<I>::fn...};
}

constexpr size_t CreatePool = 2048, EventPool = 512, LengthPool = 256, TablePool = 512;
extern Pool<CreateClientClassFn, CreatePool> g_create;
extern Pool<CreateEventFn, EventPool> g_createEvent;
extern Pool<ArrayLengthRecvProxyFn, LengthPool> g_recvLength;
extern Pool<ArrayLengthSendProxyFn, LengthPool> g_sendLength;
extern Pool<SendTableProxyFn, TablePool> g_sendTable;

IClientNetworkable *toNetworkable(uint32_t g) {
    return g ? xb::to_host<IClientNetworkable>(g, xbgen::IF_IClientNetworkable) : nullptr;
}
template <size_t I> struct CreateT {
    static IClientNetworkable *fn(int entnum, int serial) {
        return toNetworkable(callGuest(g_create.guest[I], {uint32_t(entnum), uint32_t(serial)}));
    }
};
template <size_t I> struct EventT {
    static IClientNetworkable *fn() { return toNetworkable(callGuest(g_createEvent.guest[I], {})); }
};
template <size_t I> struct RecvLengthT {
    static void fn(void *pStruct, int objectID, int length) {
        callGuest(g_recvLength.guest[I], {guest(pStruct), uint32_t(objectID), uint32_t(length)}, X86B_RET_NONE);
    }
};
template <size_t I> struct SendLengthT {
    static int fn(const void *pStruct, int objectID) {
        return int(callGuest(g_sendLength.guest[I], {guest(entityBase(pStruct)), uint32_t(objectID)}));
    }
};

// The guest prop of a native prop lives in its extra data (the engine never reads it; the
// mod's own proxies read the guest prop's).
uint32_t guestPropOf(const void *extra) { return uint32_t(uintptr_t(extra)); }

void *sendTableCall(uint32_t fn, const SendProp *pProp, const void *pStructBase, const void *pData,
                    CSendProxyRecipients *pRecipients, int objectID) {
    if (const char *base = entityBase(pStructBase); base != pStructBase) {
        pData = moved(base, pStructBase, pData);
        pStructBase = base;
    }
    xb::Scratch scratch;
    uint32_t recipients = 0;
    if (pRecipients) {
        recipients = xb::Scratch::alloc(sizeof(CSendProxyRecipients), 4);
        memcpy(host<void>(recipients), pRecipients, sizeof(CSendProxyRecipients));
    }
    uint32_t r = callGuest(fn, {guestPropOf(pProp->GetExtraData()), guest(pStructBase), guest(pData), recipients,
                                uint32_t(objectID)});
    if (pRecipients) memcpy(pRecipients, host<void>(recipients), sizeof(CSendProxyRecipients));
    return r ? host<void>(r) : nullptr;
}
template <size_t I> struct SendTableT {
    static void *fn(const SendProp *pProp, const void *pStructBase, const void *pData, CSendProxyRecipients *r,
                    int objectID) {
        return sendTableCall(g_sendTable.guest[I], pProp, pStructBase, pData, r, objectID);
    }
};

const auto kCreateFns = makeFns<CreateT>(std::make_index_sequence<CreatePool>{});
const auto kEventFns = makeFns<EventT>(std::make_index_sequence<EventPool>{});
const auto kRecvLengthFns = makeFns<RecvLengthT>(std::make_index_sequence<LengthPool>{});
const auto kSendLengthFns = makeFns<SendLengthT>(std::make_index_sequence<LengthPool>{});
const auto kSendTableFns = makeFns<SendTableT>(std::make_index_sequence<TablePool>{});
Pool<CreateClientClassFn, CreatePool> g_create{{}, {}, 0, "ClientClass create functions", &kCreateFns};
Pool<CreateEventFn, EventPool> g_createEvent{{}, {}, 0, "ClientClass event create functions", &kEventFns};
Pool<ArrayLengthRecvProxyFn, LengthPool> g_recvLength{{}, {}, 0, "RecvProp array length proxies", &kRecvLengthFns};
Pool<ArrayLengthSendProxyFn, LengthPool> g_sendLength{{}, {}, 0, "SendProp array length proxies", &kSendLengthFns};
Pool<SendTableProxyFn, TablePool> g_sendTable{{}, {}, 0, "SendProp datatable proxies", &kSendTableFns};

// ---- generic proxies: the guest function comes from the guest prop --------------------------
void guestRecvProxy(const CRecvProxyData *pData, void *pStruct, void *pOut) {
    const uint32_t gprop = guestPropOf(pData->m_pRecvProp->GetExtraData());
    const auto *prop = host<RecvProp32>(gprop);
    xb::Scratch scratch;
    const uint32_t gdata = xb::Scratch::alloc(sizeof(CRecvProxyData32), 4);
    auto *d = host<CRecvProxyData32>(gdata);
    memset(d, 0, sizeof(*d));
    d->m_pRecvProp = gprop;
    d->m_Value.m_Type = pData->m_Value.m_Type;
    switch (pData->m_Value.m_Type) {
    case DPT_String: {
        const char *s = pData->m_Value.m_pString;
        if (s && !x86b_guest(s)) {
            size_t n = strlen(s) + 1;
            uint32_t g = xb::Scratch::alloc(n, 1);
            memcpy(host<void>(g), s, n);
            d->m_Value.m_Ptr = g;
        } else {
            d->m_Value.m_Ptr = guest(s);
        }
        break;
    }
    case DPT_DataTable:
        d->m_Value.m_Ptr = guest(pData->m_Value.m_pData);
        break;
    default:
        memcpy(d->m_Value.m_Vector, pData->m_Value.m_Vector, 12);
        break;
    }
    d->m_iElement = pData->m_iElement;
    d->m_ObjectID = pData->m_ObjectID;
    callGuest(prop->m_ProxyFn, {gdata, guest(pStruct), guest(pOut)}, X86B_RET_NONE);
}

void guestRecvTableProxy(const RecvProp *pProp, void **pOut, void *pData, int objectID) {
    const uint32_t gprop = guestPropOf(pProp->GetExtraData());
    const auto *prop = host<RecvProp32>(gprop);
    xb::Scratch scratch;
    const uint32_t out = xb::Scratch::alloc(4, 4);
    *host<uint32_t>(out) = guest(*pOut);
    callGuest(prop->m_DataTableProxyFn, {gprop, out, guest(pData), uint32_t(objectID)}, X86B_RET_NONE);
    *pOut = host<void>(*host<uint32_t>(out));
}

void guestSendProxy(const SendProp *pProp, const void *pStructBase, const void *pData, DVariant *pOut, int iElement,
                    int objectID) {
    if (const char *base = entityBase(pStructBase); base != pStructBase) {
        pData = moved(base, pStructBase, pData);
        pStructBase = base;
    }
    const uint32_t gprop = guestPropOf(pProp->GetExtraData());
    const auto *prop = host<SendProp32>(gprop);
    xb::Scratch scratch;
    const uint32_t gout = xb::Scratch::alloc(sizeof(DVariant32), 4);
    auto *v = host<DVariant32>(gout);
    memset(v, 0, sizeof(*v));
    v->m_Type = pOut->m_Type;
    callGuest(prop->m_ProxyFn, {gprop, guest(pStructBase), guest(pData), gout, uint32_t(iElement), uint32_t(objectID)},
              X86B_RET_NONE);
    if (pProp->GetType() == DPT_String)
        pOut->m_pString = guestString(v->m_Ptr);
    else
        memcpy(pOut->m_Vector, v->m_Vector, 12);
}

// ---- import ---------------------------------------------------------------------------------
std::unordered_map<uint32_t, RecvTable *> g_recvTables;
std::unordered_map<uint32_t, ClientClass *> g_clientClasses;
std::unordered_map<const void *, uint32_t> g_toGuest; // native class/table -> guest
std::unordered_map<uint32_t, SendTable *> g_sendTables;
std::unordered_map<uint32_t, ServerClass *> g_serverClasses;

RecvTable *importRecvTable(uint32_t g);

RecvVarProxyFn recvProxyFor(uint32_t fn) {
    if (!fn) return nullptr;
    auto it = g_stdRecv.find(fn);
    return it != g_stdRecv.end() ? it->second : guestRecvProxy;
}

void importRecvProp(const RecvProp32 &s, RecvProp &d, uint32_t gprop, RecvProp *nativeArrayProp) {
    d.m_pVarName = guestString(s.m_pVarName);
    d.m_RecvType = SendPropType(s.m_RecvType);
    d.m_Flags = s.m_Flags;
    d.m_StringBufferSize = s.m_StringBufferSize;
    if (s.m_bInsideArray) d.SetInsideArray();
    d.SetExtraData(reinterpret_cast<const void *>(uintptr_t(gprop)));
    d.SetArrayProp(nativeArrayProp);
    d.SetArrayLengthProxy(g_recvLength.get(s.m_ArrayLengthProxy));
    d.SetProxyFn(recvProxyFor(s.m_ProxyFn));
    d.SetDataTableProxyFn(s.m_DataTableProxyFn ? guestRecvTableProxy : nullptr);
    d.SetDataTable(s.m_pDataTable ? importRecvTable(s.m_pDataTable) : nullptr);
    d.SetOffset(s.m_Offset);
    d.SetElementStride(s.m_ElementStride);
    d.SetNumElements(s.m_nElements);
    d.SetParentArrayPropName(const_cast<char *>(guestString(s.m_pParentArrayPropName)));
}

RecvTable *importRecvTable(uint32_t g) {
    if (!g) return nullptr;
    auto it = g_recvTables.find(g);
    if (it != g_recvTables.end()) return it->second;
    const auto *s = host<RecvTable32>(g);
    auto *t = new RecvTable;
    g_recvTables.emplace(g, t);
    g_toGuest.emplace(t, g);
    t->m_pNetTableName = guestString(s->m_pNetTableName);
    t->m_nProps = s->m_nProps;
    t->m_pProps = s->m_nProps ? new RecvProp[s->m_nProps] : nullptr;
    const auto *props = host<RecvProp32>(s->m_pProps);
    for (int i = 0; i < s->m_nProps; ++i) {
        RecvProp *arrayProp = nullptr;
        if (uint32_t ga = props[i].m_pArrayProp) {
            // RecvPropArray: the element is the previous prop; otherwise a separate prop.
            if (ga >= s->m_pProps && ga < s->m_pProps + uint32_t(s->m_nProps) * sizeof(RecvProp32)) {
                arrayProp = &t->m_pProps[(ga - s->m_pProps) / sizeof(RecvProp32)];
            } else {
                arrayProp = new RecvProp;
                importRecvProp(*host<RecvProp32>(ga), *arrayProp, ga, nullptr);
            }
        }
        importRecvProp(props[i], t->m_pProps[i], s->m_pProps + i * sizeof(RecvProp32), arrayProp);
    }
    return t;
}

ClientClass *importClientClasses(uint32_t head) {
    std::lock_guard guard(g_lock);
    ClientClass *first = nullptr, *prev = nullptr;
    int count = 0;
    for (uint32_t g = head; g;) {
        auto it = g_clientClasses.find(g);
        ClientClass *c;
        const auto *s = host<ClientClass32>(g);
        if (it != g_clientClasses.end()) {
            c = it->second;
        } else {
            c = static_cast<ClientClass *>(calloc(1, sizeof(ClientClass)));
            c->m_pCreateFn = g_create.get(s->m_pCreateFn);
            c->m_pCreateEventFn = g_createEvent.get(s->m_pCreateEventFn);
            c->m_pNetworkName = const_cast<char *>(guestString(s->m_pNetworkName));
            c->m_pRecvTable = importRecvTable(s->m_pRecvTable);
            c->m_ClassID = s->m_ClassID;
            g_clientClasses.emplace(g, c);
            g_toGuest.emplace(c, g);
            ++count;
        }
        if (prev && !prev->m_pNext) prev->m_pNext = c;
        if (!first) first = c;
        if (it != g_clientClasses.end() && c->m_pNext) break; // rest of the chain already imported
        prev = c;
        g = s->m_pNext;
    }
    if (count) xb::log("imported %d client classes (%zu receive tables)", count, g_recvTables.size());
    return first;
}

// Send side.
SendTable *importSendTable(uint32_t g);
void importSendProp(uint32_t gprop, SendProp &d, const SendTable32 *s, SendTable *t);

SendVarProxyFn sendProxyFor(uint32_t fn) {
    if (!fn) return nullptr;
    auto it = g_stdSend.find(fn);
    return it != g_stdSend.end() ? it->second : guestSendProxy;
}

void importSendProp(uint32_t gprop, SendProp &d, const SendTable32 *s, SendTable *t) {
    const SendProp32 &p = *host<SendProp32>(gprop);
    d.m_Type = SendPropType(p.m_Type);
    d.m_nBits = p.m_nBits;
    d.m_fLowValue = p.m_fLowValue;
    d.m_fHighValue = p.m_fHighValue;
    if (uint32_t ga = p.m_pArrayProp) {
        // SendPropArray: the element is the previous prop of the table. SendPropArray3: a
        // separately allocated prop.
        if (ga >= s->m_pProps && ga < s->m_pProps + uint32_t(s->m_nProps) * sizeof(SendProp32)) {
            d.SetArrayProp(&t->m_pProps[(ga - s->m_pProps) / sizeof(SendProp32)]);
        } else {
            auto *element = new SendProp;
            importSendProp(ga, *element, s, t);
            d.SetArrayProp(element);
        }
    }
    d.SetArrayLengthProxy(g_sendLength.get(p.m_ArrayLengthProxy));
    d.SetNumElements(p.m_nElements);
    d.m_ElementStride = p.m_ElementStride;
    d.m_pExcludeDTName = guestString(p.m_pExcludeDTName);
    d.m_pParentArrayPropName = guestString(p.m_pParentArrayPropName);
    d.m_pVarName = guestString(p.m_pVarName);
    d.m_fHighLowMul = p.m_fHighLowMul;
    d.SetFlags(p.m_Flags);
    d.SetProxyFn(sendProxyFor(p.m_ProxyFn));
    d.SetDataTableProxyFn(g_sendTable.get(p.m_DataTableProxyFn));
    d.SetDataTable(p.m_pDataTable ? importSendTable(p.m_pDataTable) : nullptr);
    d.SetOffset(p.m_Offset);
    d.SetExtraData(reinterpret_cast<const void *>(uintptr_t(gprop)));
}

SendTable *importSendTable(uint32_t g) {
    if (!g) return nullptr;
    auto it = g_sendTables.find(g);
    if (it != g_sendTables.end()) return it->second;
    const auto *s = host<SendTable32>(g);
    auto *t = new SendTable;
    g_sendTables.emplace(g, t);
    g_toGuest.emplace(t, g);
    t->m_pNetTableName = guestString(s->m_pNetTableName);
    t->m_nProps = s->m_nProps;
    t->m_pPrecalc = nullptr;
    t->m_pProps = s->m_nProps ? new SendProp[s->m_nProps] : nullptr;
    for (int i = 0; i < s->m_nProps; ++i)
        importSendProp(s->m_pProps + i * sizeof(SendProp32), t->m_pProps[i], s, t);
    return t;
}

ServerClass *importServerClasses(uint32_t head) {
    std::lock_guard guard(g_lock);
    ServerClass *first = nullptr, *prev = nullptr;
    int count = 0;
    for (uint32_t g = head; g;) {
        auto it = g_serverClasses.find(g);
        ServerClass *c;
        const auto *s = host<ServerClass32>(g);
        if (it != g_serverClasses.end()) {
            c = it->second;
        } else {
            c = static_cast<ServerClass *>(calloc(1, sizeof(ServerClass)));
            c->m_pNetworkName = guestString(s->m_pNetworkName);
            c->m_pTable = importSendTable(s->m_pTable);
            c->m_ClassID = s->m_ClassID;
            c->m_InstanceBaselineIndex = s->m_InstanceBaselineIndex;
            g_serverClasses.emplace(g, c);
            g_toGuest.emplace(c, g);
            ++count;
        }
        if (prev && !prev->m_pNext) prev->m_pNext = c;
        if (!first) first = c;
        if (it != g_serverClasses.end() && c->m_pNext) break;
        prev = c;
        g = s->m_pNext;
    }
    if (count) xb::log("imported %d server classes (%zu send tables)", count, g_sendTables.size());
    return first;
}

// ---- standard proxy tables ------------------------------------------------------------------
CStandardSendProxies g_nativeSendProxies;
CStandardRecvProxies g_nativeRecvProxies;
std::vector<CNonModifiedPointerProxy *> g_nonModified;
CNonModifiedPointerProxy *g_nonModifiedHead;
uint32_t g_guestSendProxies, g_guestRecvProxies;

CStandardSendProxies *importSendProxies(uint32_t g) {
    std::lock_guard guard(g_lock);
    if (g_guestSendProxies == g) return &g_nativeSendProxies;
    g_guestSendProxies = g;
    const auto *s = host<StdSendProxies32>(g);
    auto &n = g_nativeSendProxies;
    const std::pair<uint32_t, SendVarProxyFn> vars[] = {
        {s->m_Int8ToInt32, onEntity<SP_Int8ToInt32>},   {s->m_Int16ToInt32, onEntity<SP_Int16ToInt32>},
        {s->m_Int32ToInt32, onEntity<SP_Int32ToInt32>}, {s->m_UInt8ToInt32, onEntity<SP_UInt8ToInt32>},
        {s->m_UInt16ToInt32, onEntity<SP_UInt16ToInt32>}, {s->m_UInt32ToInt32, onEntity<SP_UInt32ToInt32>},
        {s->m_FloatToFloat, onEntity<SP_FloatToFloat>}, {s->m_VectorToVector, onEntity<SP_VectorToVector>}};
    for (auto &[guestFn, nativeFn] : vars)
        if (guestFn) g_stdSend[guestFn] = nativeFn;
    n.m_Int8ToInt32 = SP_Int8ToInt32;
    n.m_Int16ToInt32 = SP_Int16ToInt32;
    n.m_Int32ToInt32 = SP_Int32ToInt32;
    n.m_UInt8ToInt32 = SP_UInt8ToInt32;
    n.m_UInt16ToInt32 = SP_UInt16ToInt32;
    n.m_UInt32ToInt32 = SP_UInt32ToInt32;
    n.m_FloatToFloat = SP_FloatToFloat;
    n.m_VectorToVector = SP_VectorToVector;
    // Datatable proxies keep one trampoline per guest function, so the engine's pointer
    // comparisons (IsNonPointerModifyingProxy, local transfer) see the same values as props.
    n.m_DataTableToDataTable = g_sendTable.get(s->m_DataTableToDataTable);
    n.m_SendLocalDataTable = g_sendTable.get(s->m_SendLocalDataTable);
    g_nonModifiedHead = nullptr;
    CNonModifiedPointerProxy **tail = &g_nonModifiedHead;
    uint32_t list = s->m_ppNonModifiedPointerProxies ? *host<uint32_t>(s->m_ppNonModifiedPointerProxies) : 0;
    for (int guard = 0; list && guard < 4096; ++guard) {
        const auto *e = host<NonModifiedPointerProxy32>(list);
        auto *p = static_cast<CNonModifiedPointerProxy *>(calloc(1, sizeof(CNonModifiedPointerProxy)));
        p->m_Fn = g_sendTable.get(e->m_Fn);
        *tail = p;
        tail = &p->m_pNext;
        list = e->m_pNext;
    }
    n.m_ppNonModifiedPointerProxies = &g_nonModifiedHead;
    xb::log("standard send proxies mapped to native ones");
    return &n;
}

CStandardRecvProxies *importRecvProxies(uint32_t g) {
    std::lock_guard guard(g_lock);
    if (g_guestRecvProxies == g) return &g_nativeRecvProxies;
    g_guestRecvProxies = g;
    const auto *s = host<StdRecvProxies32>(g);
    const std::pair<uint32_t, RecvVarProxyFn> vars[] = {{s->m_Int32ToInt8, RP_Int32ToInt8},
                                                         {s->m_Int32ToInt16, RP_Int32ToInt16},
                                                         {s->m_Int32ToInt32, RP_Int32ToInt32},
                                                         {s->m_FloatToFloat, RP_FloatToFloat},
                                                         {s->m_VectorToVector, RP_VectorToVector}};
    for (auto &[guestFn, nativeFn] : vars)
        if (guestFn) g_stdRecv[guestFn] = nativeFn;
    auto &n = g_nativeRecvProxies;
    n.m_Int32ToInt8 = RP_Int32ToInt8;
    n.m_Int32ToInt16 = RP_Int32ToInt16;
    n.m_Int32ToInt32 = RP_Int32ToInt32;
    n.m_FloatToFloat = RP_FloatToFloat;
    n.m_VectorToVector = RP_VectorToVector;
    xb::log("standard receive proxies mapped to native ones");
    return &n;
}

// The standard tables must be known before props are imported. The engine asks for the
// server's before importing its classes, but asks the client for its classes first, so
// importing looks the client's table up through the client DLL itself.
x86b_gptr g_clientDLL; // guest IBaseClientDLL, set when the engine gets it
x86b_gptr g_serverDLL;

void ensureRecvProxies() {
    if (g_guestRecvProxies || !g_clientDLL) return;
    // IBaseClientDLL::GetStandardRecvProxies through the generated host proxy.
    auto *dll = static_cast<IBaseClientDLL *>(xb::find_host(g_clientDLL, &xbgen::IF_IBaseClientDLL));
    if (dll) dll->GetStandardRecvProxies();
}
void ensureSendProxies() {
    if (g_guestSendProxies || !g_serverDLL) return;
    auto *dll = static_cast<IServerGameDLL *>(xb::find_host(g_serverDLL, &xbgen::IF_IServerGameDLL));
    if (dll) dll->GetStandardSendProxies();
}

// ---- type hooks -----------------------------------------------------------------------------
x86b_gptr nativeToGuest(const void *native) {
    std::lock_guard guard(g_lock);
    auto it = g_toGuest.find(native);
    if (it != g_toGuest.end()) return it->second;
    return x86b_guest(native);
}
void *clientClassToHost(x86b_gptr g) {
    ensureRecvProxies();
    return importClientClasses(g);
}
void *serverClassToHost(x86b_gptr g) {
    ensureSendProxies();
    return importServerClasses(g);
}
void *recvTableToHost(x86b_gptr g) {
    ensureRecvProxies();
    std::lock_guard guard(g_lock);
    return importRecvTable(g);
}
void *sendTableToHost(x86b_gptr g) {
    ensureSendProxies();
    std::lock_guard guard(g_lock);
    return importSendTable(g);
}
void *sendProxiesToHost(x86b_gptr g) { return g ? importSendProxies(g) : nullptr; }
void *recvProxiesToHost(x86b_gptr g) { return g ? importRecvProxies(g) : nullptr; }
x86b_gptr sendProxiesToGuest(const void *) { return g_guestSendProxies; }
x86b_gptr recvProxiesToGuest(const void *) { return g_guestRecvProxies; }

void hook(const char *name, x86b_gptr (*to_guest)(const void *), void *(*to_host)(x86b_gptr)) {
    auto *h = xb::type_hooks(name);
    h->to_guest.store(to_guest);
    h->to_host.store(to_host);
}

} // namespace

namespace xbabi {
void install_datatable_hooks() {
    hook("ClientClass", nativeToGuest, clientClassToHost);
    hook("ServerClass", nativeToGuest, serverClassToHost);
    hook("RecvTable", nativeToGuest, recvTableToHost);
    hook("SendTable", nativeToGuest, sendTableToHost);
    hook("CStandardSendProxies", sendProxiesToGuest, sendProxiesToHost);
    hook("CStandardRecvProxies", recvProxiesToGuest, recvProxiesToHost);
}
// The factory adapter tells us the game DLL objects, so importing can ask them for their
// standard proxy tables.
void note_game_object(const char *version, x86b_gptr g) {
    if (!strcmp(version, CLIENT_DLL_INTERFACE_VERSION)) g_clientDLL = g;
    else if (!strcmp(version, INTERFACEVERSION_SERVERGAMEDLL)) g_serverDLL = g;
}
} // namespace xbabi

namespace xbabi {
// The engine assigns class IDs (and baseline indices) to the native copies when it links the
// classes; the mod reads them from its own records, refreshed at its top-level calls.
void class_ids_to_guest(bool server) {
    std::lock_guard guard(g_lock);
    if (!server) {
        for (auto &[g, c] : g_clientClasses)
            if (host<ClientClass32>(g)->m_ClassID != c->m_ClassID) host<ClientClass32>(g)->m_ClassID = c->m_ClassID;
        return;
    }
    for (auto &[g, c] : g_serverClasses) {
        auto *s = host<ServerClass32>(g);
        if (s->m_ClassID != c->m_ClassID) s->m_ClassID = c->m_ClassID;
        if (s->m_InstanceBaselineIndex != c->m_InstanceBaselineIndex) s->m_InstanceBaselineIndex = c->m_InstanceBaselineIndex;
    }
}
} // namespace xbabi
