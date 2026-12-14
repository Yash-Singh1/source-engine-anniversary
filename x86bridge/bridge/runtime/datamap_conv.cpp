// Native datamaps the mod's save code walks (vphysics's save templates): i386 copies in the
// window, converted once per map, with the native record copied into the window around each
// call. Field offsets stay native: the mod reads and writes the window copy of the native
// record. Save/restore ops in the maps cross as guest proxies of the native ops objects, so
// the mod calls them back.
#include "sdk_headers.h"
#include "sdk_conv.h"
#include "xbgen.h"
#include "datamap.h"
#include "isaverestore.h"
#include "vphysics_interface.h"
#include "guestwindow.h"

#include <algorithm>
#include <dlfcn.h>
#include <mutex>
#include <unordered_map>

namespace xbsdk {
namespace {

struct TypeDesc32 {
    int32_t fieldType;
    uint32_t fieldName;
    int32_t fieldOffset[TD_OFFSET_COUNT];
    uint16_t fieldSize;
    int16_t flags;
    uint32_t externalName;
    uint32_t pSaveRestoreOps;
    uint32_t inputFunc;
    uint32_t td;
    int32_t fieldSizeInBytes;
    uint32_t override_field;
    int32_t override_count;
    float fieldTolerance;
};
static_assert(sizeof(TypeDesc32) == 52, "i386 typedescription_t");
struct DataMap32 {
    uint32_t dataDesc;
    int32_t dataNumFields;
    uint32_t dataClassName;
    uint32_t baseMap;
    uint8_t chains_validated, packed_offsets_computed, pad[2];
    int32_t packed_size;
};
static_assert(sizeof(DataMap32) == 24, "i386 datamap_t");

std::recursive_mutex g_lock;
std::unordered_map<const datamap_t *, x86b_gptr> g_maps;             // native map -> i386 copy
std::unordered_map<x86b_gptr, const datamap_t *> g_mapsBack;
std::unordered_map<const typedescription_t *, x86b_gptr> g_tables;   // native table -> i386 copy
std::unordered_map<x86b_gptr, const typedescription_t *> g_fieldsBack; // each i386 entry -> native entry
std::unordered_map<const typedescription_t *, x86b_gptr> g_fieldsFwd;  // each native entry -> i386 entry

x86b_gptr guestString(const char *s) {
    if (!s) return 0;
    if (x86b_gptr g = x86b_guest(s)) return g;
    return x86b_guest(GuestWindow_String(s));
}

x86b_gptr mapToGuest(const datamap_t *map);

x86b_gptr tableToGuest(const typedescription_t *fields, int count) {
    if (!fields) return 0;
    if (x86b_gptr g = x86b_guest(fields)) return g; // already in the mod's layout
    auto it = g_tables.find(fields);
    if (it != g_tables.end()) return it->second;
    const size_t bytes = sizeof(TypeDesc32) * size_t((std::max)(count, 1));
    auto *out = static_cast<TypeDesc32 *>(GuestWindow_Alloc(bytes));
    memset(out, 0, bytes);
    const x86b_gptr g = x86b_guest(out);
    g_tables[fields] = g;
    for (int i = 0; i < count; ++i) {
        g_fieldsBack[g + x86b_gptr(i * sizeof(TypeDesc32))] = &fields[i];
        g_fieldsFwd[&fields[i]] = g + x86b_gptr(i * sizeof(TypeDesc32));
    }
    for (int i = 0; i < count; ++i) {
        const typedescription_t &in = fields[i];
        TypeDesc32 &o = out[i];
        o.fieldType = in.fieldType;
        o.fieldName = guestString(in.fieldName);
        for (int k = 0; k < TD_OFFSET_COUNT; ++k) o.fieldOffset[k] = in.fieldOffset[k];
        o.fieldSize = in.fieldSize;
        o.flags = in.flags;
        o.externalName = guestString(in.externalName);
        o.pSaveRestoreOps = in.pSaveRestoreOps ? xb::to_guest(in.pSaveRestoreOps, xbgen::IF_ISaveRestoreOps) : 0;
        o.td = mapToGuest(in.td);
        // edictFields packs FIELD_EDICT to the mod's 32-bit pointers, the size the mod's save
        // code checks the field against (levellist_t::pentLandmark).
        o.fieldSizeInBytes = in.fieldType == FIELD_EDICT ? int32_t(4 * (std::max)(int(in.fieldSize), 1))
                                                         : in.fieldSizeInBytes;
        o.override_count = in.override_count;
        o.fieldTolerance = in.fieldTolerance;
        if (in.override_field) {
            if (in.override_field >= fields && in.override_field < fields + count)
                o.override_field = g + x86b_gptr((in.override_field - fields) * sizeof(TypeDesc32));
            else
                xb::log("datamap: %s.%s overrides a field of another table; dropped", "?", in.fieldName ? in.fieldName : "?");
        }
    }
    return g;
}

x86b_gptr mapToGuest(const datamap_t *map) {
    if (!map) return 0;
    if (x86b_gptr g = x86b_guest(map)) return g;
    auto it = g_maps.find(map);
    if (it != g_maps.end()) return it->second;
    auto *out = static_cast<DataMap32 *>(GuestWindow_Alloc(sizeof(DataMap32)));
    memset(out, 0, sizeof(DataMap32));
    const x86b_gptr g = x86b_guest(out);
    g_maps[map] = g;
    g_mapsBack[g] = map;
    out->dataDesc = tableToGuest(map->dataDesc, map->dataNumFields);
    out->dataNumFields = map->dataNumFields;
    out->dataClassName = guestString(map->dataClassName);
    out->baseMap = mapToGuest(map->baseMap);
    out->chains_validated = map->chains_validated;
    out->packed_offsets_computed = map->packed_offsets_computed;
    out->packed_size = map->packed_size;
    return g;
}

// Bytes of the native record a table describes: the furthest field end. DEFINE_CUSTOM_FIELD
// and its kind (vphysics' DEFINE_VPHYSPTR) leave fieldSizeInBytes 0: such a field reaches the
// next field in memory (fields are not listed in memory order), or, last in memory, is taken
// as fieldSize pointers. A record cut short there saved the field as zero: a hinge's
// attached object, the last field of vphysics_save_cphysicsconstraint_t, restored as NULL.
size_t tableExtent(const typedescription_t *fields, int count) {
    size_t end = 0;
    for (int i = 0; i < count; ++i) {
        const typedescription_t &f = fields[i];
        const size_t offset = size_t(f.fieldOffset[TD_OFFSET_NORMAL]);
        size_t bytes = size_t(f.fieldSizeInBytes);
        if (!bytes) {
            size_t next = SIZE_MAX;
            for (int j = 0; j < count; ++j) {
                const size_t o = size_t(fields[j].fieldOffset[TD_OFFSET_NORMAL]);
                if (o > offset) next = (std::min)(next, o);
            }
            const size_t guess = size_t((std::max)(int(f.fieldSize), 1)) * (f.fieldType == FIELD_EMBEDDED ? 4 : sizeof(void *));
            bytes = next != SIZE_MAX ? next - offset : guess;
        }
        end = (std::max)(end, offset + bytes);
    }
    return end;
}

size_t mapExtent(const datamap_t *map) {
    size_t end = 0;
    for (; map; map = map->baseMap) end = (std::max)(end, tableExtent(map->dataDesc, map->dataNumFields));
    return end;
}

// The native record in the window for the length of a guest call.
struct WindowRecord {
    void *host;
    void *copy = nullptr;
    size_t bytes;
    WindowRecord(const void *record, size_t extent) : host(const_cast<void *>(record)), bytes(extent) {
        if (!record || x86b_guest(record) || !bytes) return;
        copy = GuestWindow_Alloc(bytes);
        memcpy(copy, record, bytes);
    }
    x86b_gptr guest() const { return copy ? x86b_guest(copy) : (host ? x86b_guest(host) : 0); }
    void back() const {
        if (copy) memcpy(host, copy, bytes);
    }
    ~WindowRecord() {
        if (copy) GuestWindow_Free(copy);
    }
};

x86b_gptr datamapHookToGuest(const void *host) {
    std::lock_guard guard(g_lock);
    return mapToGuest(static_cast<const datamap_t *>(host));
}

void *datamapHookToHost(x86b_gptr g) {
    std::lock_guard guard(g_lock);
    auto it = g_mapsBack.find(g);
    return it != g_mapsBack.end() ? const_cast<datamap_t *>(it->second) : x86b_host(g);
}

// A single typedescription_t pointer (SaveRestoreFieldInfo_t::pTypeDesc): an entry of a
// converted table maps back to the native entry; the mod's own entries pass through.
x86b_gptr fieldHookToGuest(const void *host) {
    if (x86b_gptr g = x86b_guest(host)) return g;
    std::lock_guard guard(g_lock);
    auto it = g_fieldsFwd.find(static_cast<const typedescription_t *>(host));
    if (it != g_fieldsFwd.end()) return it->second;
    xb::log("typedescription_t %p is not part of a converted table", host);
    return 0;
}

void *fieldHookToHost(x86b_gptr g) {
    std::lock_guard guard(g_lock);
    auto it = g_fieldsBack.find(g);
    return it != g_fieldsBack.end() ? const_cast<typedescription_t *>(it->second) : x86b_host(g);
}

// vphysics objects behind physsaveparams_t::pObject and physrestoreparams_t::ppObject.
const xb::IfaceInfo *physIface(int type) {
    switch (type) {
    case PIID_IPHYSICSOBJECT: return &xbgen::IF_IPhysicsObject;
    case PIID_IPHYSICSFLUIDCONTROLLER: return &xbgen::IF_IPhysicsFluidController;
    case PIID_IPHYSICSSPRING: return &xbgen::IF_IPhysicsSpring;
    case PIID_IPHYSICSCONSTRAINTGROUP: return &xbgen::IF_IPhysicsConstraintGroup;
    case PIID_IPHYSICSCONSTRAINT: return &xbgen::IF_IPhysicsConstraint;
    case PIID_IPHYSICSSHADOWCONTROLLER: return &xbgen::IF_IPhysicsShadowController;
    case PIID_IPHYSICSPLAYERCONTROLLER: return &xbgen::IF_IPhysicsPlayerController;
    case PIID_IPHYSICSMOTIONCONTROLLER: return &xbgen::IF_IPhysicsMotionController;
    case PIID_IPHYSICSVEHICLECONTROLLER: return &xbgen::IF_IPhysicsVehicleController;
    default: return nullptr;
    }
}

void *physToHost(x86b_gptr g, int type) {
    if (!g) return nullptr;
    const xb::IfaceInfo *info = physIface(type);
    if (!info) {
        xb::log("physics save/restore: unknown object type %d", type);
        return nullptr;
    }
    switch (type) {
    case PIID_IPHYSICSOBJECT: return xb::to_host<IPhysicsObject>(g, *info);
    case PIID_IPHYSICSFLUIDCONTROLLER: return xb::to_host<IPhysicsFluidController>(g, *info);
    case PIID_IPHYSICSSPRING: return xb::to_host<IPhysicsSpring>(g, *info);
    case PIID_IPHYSICSCONSTRAINTGROUP: return xb::to_host<IPhysicsConstraintGroup>(g, *info);
    case PIID_IPHYSICSCONSTRAINT: return xb::to_host<IPhysicsConstraint>(g, *info);
    case PIID_IPHYSICSSHADOWCONTROLLER: return xb::to_host<IPhysicsShadowController>(g, *info);
    case PIID_IPHYSICSPLAYERCONTROLLER: return xb::to_host<IPhysicsPlayerController>(g, *info);
    case PIID_IPHYSICSMOTIONCONTROLLER: return xb::to_host<IPhysicsMotionController>(g, *info);
    default: return xb::to_host<IPhysicsVehicleController>(g, *info);
    }
}

x86b_gptr physToGuest(void *host, int type) {
    if (!host) return 0;
    const xb::IfaceInfo *info = physIface(type);
    if (!info) return 0;
    switch (type) {
    case PIID_IPHYSICSOBJECT: return xb::to_guest(static_cast<IPhysicsObject *>(host), *info);
    case PIID_IPHYSICSFLUIDCONTROLLER: return xb::to_guest(static_cast<IPhysicsFluidController *>(host), *info);
    case PIID_IPHYSICSSPRING: return xb::to_guest(static_cast<IPhysicsSpring *>(host), *info);
    case PIID_IPHYSICSCONSTRAINTGROUP: return xb::to_guest(static_cast<IPhysicsConstraintGroup *>(host), *info);
    case PIID_IPHYSICSCONSTRAINT: return xb::to_guest(static_cast<IPhysicsConstraint *>(host), *info);
    case PIID_IPHYSICSSHADOWCONTROLLER: return xb::to_guest(static_cast<IPhysicsShadowController *>(host), *info);
    case PIID_IPHYSICSPLAYERCONTROLLER: return xb::to_guest(static_cast<IPhysicsPlayerController *>(host), *info);
    case PIID_IPHYSICSMOTIONCONTROLLER: return xb::to_guest(static_cast<IPhysicsMotionController *>(host), *info);
    default: return xb::to_guest(static_cast<IPhysicsVehicleController *>(host), *info);
    }
}

// Old objects named in a saved game are keys only: vphysics writes one for each object
// and pointer it saves, and the mod names the objects it recreates (the world object) in
// physprerestoreparams_t by its proxy's address. vphysics asks for the mod's name for
// every object it saves (VPhysics_SetSaveKeyFunc), so the keys agree in any process.
void *physSaveKey(void *host) {
    static const xb::IfaceInfo *const order[] = {
        &xbgen::IF_IPhysicsObject, &xbgen::IF_IPhysicsConstraint, &xbgen::IF_IPhysicsConstraintGroup,
        &xbgen::IF_IPhysicsSpring, &xbgen::IF_IPhysicsFluidController, &xbgen::IF_IPhysicsShadowController,
        &xbgen::IF_IPhysicsPlayerController, &xbgen::IF_IPhysicsMotionController,
        &xbgen::IF_IPhysicsVehicleController,
    };
    static const bool debug = getenv("X86B_DEBUG_SAVE") != nullptr;
    for (const xb::IfaceInfo *info : order)
        if (x86b_gptr g = xb::find_guest(host, info)) {
            if (debug) xb::log("physics save key: %p -> 0x%08x (%s)", host, g, info->name);
            return reinterpret_cast<void *>(uintptr_t(g));
        }
    if (debug) xb::log("physics save key: %p (no proxy)", host);
    return host; // never seen by the mod: native pointers lie above 4 GiB, so no key collides
}

void usePhysSaveKeys() {
    static std::once_flag once;
    std::call_once(once, [] {
        using SetFn = void (*)(void *(*)(void *));
        if (auto set = reinterpret_cast<SetFn>(dlsym(RTLD_DEFAULT, "VPhysics_SetSaveKeyFunc")))
            set(physSaveKey);
        else
            xb::log("physics save/restore: vphysics has no VPhysics_SetSaveKeyFunc; saves load only in this process");
    });
}

} // namespace

void install_datamap_hooks() {
    auto *m = xb::type_hooks("datamap_t");
    m->to_guest.store(datamapHookToGuest);
    m->to_host.store(datamapHookToHost);
    auto *f = xb::type_hooks("typedescription_t");
    f->to_guest.store(fieldHookToGuest);
    f->to_host.store(fieldHookToHost);
}

// ---- ISave / IRestore (h2g): native records through the mod's save code ------------------
int save_write_all(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, const void *leaf,
                   datamap_t *map) {
    x86b_gptr mapG;
    size_t extent;
    {
        std::lock_guard guard(g_lock);
        mapG = mapToGuest(map);
        extent = mapExtent(map);
    }
    WindowRecord rec(leaf, extent);
    xb::Call c(p, off, slot, method, false);
    c.u32(rec.guest());
    c.u32(mapG);
    return int(c.run(X86B_RET_U32).u32);
}

int save_write_fields(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, const char *name,
                      const void *base, datamap_t *map, typedescription_t *fields, int count) {
    x86b_gptr mapG, fieldsG;
    size_t extent;
    {
        std::lock_guard guard(g_lock);
        mapG = mapToGuest(map);
        fieldsG = tableToGuest(fields, count);
        extent = tableExtent(fields, count);
    }
    WindowRecord rec(base, extent);
    xb::Call c(p, off, slot, method, false);
    c.u32(name ? (x86b_guest(name) ? x86b_guest(name) : xb::intern(name)) : 0u); // kept in the symbol table
    c.u32(rec.guest());
    c.u32(mapG);
    c.u32(fieldsG);
    c.u32(uint32_t(count));
    return int(c.run(X86B_RET_U32).u32);
}

int restore_read_all(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, void *leaf,
                     datamap_t *map) {
    x86b_gptr mapG;
    size_t extent;
    {
        std::lock_guard guard(g_lock);
        mapG = mapToGuest(map);
        extent = mapExtent(map);
    }
    WindowRecord rec(leaf, extent);
    xb::Call c(p, off, slot, method, false);
    c.u32(rec.guest());
    c.u32(mapG);
    const int r = int(c.run(X86B_RET_U32).u32);
    rec.back();
    return r;
}

int restore_read_fields(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, const char *name,
                        void *base, datamap_t *map, typedescription_t *fields, int count) {
    x86b_gptr mapG, fieldsG;
    size_t extent;
    {
        std::lock_guard guard(g_lock);
        mapG = mapToGuest(map);
        fieldsG = tableToGuest(fields, count);
        extent = tableExtent(fields, count);
    }
    WindowRecord rec(base, extent);
    xb::Call c(p, off, slot, method, false);
    c.u32(name ? (x86b_guest(name) ? x86b_guest(name) : xb::intern(name)) : 0u); // kept in the symbol table
    c.u32(rec.guest());
    c.u32(mapG);
    c.u32(fieldsG);
    c.u32(uint32_t(count));
    const int r = int(c.run(X86B_RET_U32).u32);
    rec.back();
    return r;
}

// ---- IServerGameDLL / IBaseClientDLL (h2g): the engine's own records ---------------------------
namespace {
// Edict pointers of a window record with native offsets: the mod's save code reads FIELD_EDICT
// as packed 32-bit pointers, so they go in as the mod's edicts and come back as the engine's.
void edictFields(char *record, const typedescription_t *fields, int count, bool toGuest) {
    for (int i = 0; i < count; ++i) {
        const typedescription_t &f = fields[i];
        if (f.fieldType != FIELD_EDICT) continue;
        char *at = record + f.fieldOffset[TD_OFFSET_NORMAL];
        const int n = (std::max)(int(f.fieldSize), 1);
        if (toGuest) {
            for (int k = 0; k < n; ++k) {
                void *h;
                memcpy(&h, at + k * sizeof(void *), sizeof(h));
                const uint32_t g = xb::mirror_to_guest(h, XB_TYPE("edict_t"));
                memcpy(at + k * 4, &g, 4);
            }
            memset(at + n * 4, 0, size_t(n) * (sizeof(void *) - 4));
        } else {
            for (int k = n - 1; k >= 0; --k) {
                uint32_t g;
                memcpy(&g, at + k * 4, 4);
                void *h = xb::mirror_to_host(g, XB_TYPE("edict_t"));
                memcpy(at + k * sizeof(void *), &h, sizeof(h));
            }
        }
    }
}

void dllSaveFields(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, CSaveRestoreData *save,
                   const char *name, void *base, datamap_t *map, typedescription_t *fields, int count, bool read) {
    x86b_gptr mapG, fieldsG;
    size_t extent;
    {
        std::lock_guard guard(g_lock);
        mapG = mapToGuest(map);
        fieldsG = tableToGuest(fields, count);
        extent = tableExtent(fields, count);
    }
    WindowRecord rec(base, extent);
    if (rec.copy) edictFields(static_cast<char *>(rec.copy), fields, count, true);
    xb::Call c(p, off, slot, method, false);
    c.u32(c.mirror(save, XB_TYPE("CSaveRestoreData")));
    c.u32(name ? (x86b_guest(name) ? x86b_guest(name) : xb::intern(name)) : 0u); // kept in the symbol table
    c.u32(rec.guest());
    c.u32(mapG);
    c.u32(fieldsG);
    c.u32(uint32_t(count));
    c.run(X86B_RET_NONE);
    if (read && rec.copy) {
        edictFields(static_cast<char *>(rec.copy), fields, count, false);
        rec.back();
    }
}
} // namespace

void dll_save_write_fields(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                           CSaveRestoreData *save, const char *name, void *base, datamap_t *map,
                           typedescription_t *fields, int count) {
    dllSaveFields(p, off, slot, method, save, name, base, map, fields, count, false);
}

void dll_save_read_fields(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                          CSaveRestoreData *save, const char *name, void *base, datamap_t *map,
                          typedescription_t *fields, int count) {
    dllSaveFields(p, off, slot, method, save, name, base, map, fields, count, true);
}

// ---- IPhysicsEnvironment (g2h): the params records hold typed physics objects ---------------
void physenv_save(x86b_thread *t, IPhysicsEnvironment *env) {
    struct Params32 {
        uint32_t save, object;
        int32_t type;
    };
    const auto *g = static_cast<const Params32 *>(x86b_host(x86b_arg(t, 0)));
    physsaveparams_t params;
    params.pSave = xb::to_host<ISave>(g->save, xbgen::IF_ISave);
    params.pObject = physToHost(g->object, g->type);
    params.type = PhysInterfaceId_t(g->type);
    usePhysSaveKeys();
    const bool ok = params.pSave && params.pObject && env->Save(params);
    static const bool debug = getenv("X86B_DEBUG_SAVE") != nullptr;
    if (debug) xb::log("physics save: type %d guest 0x%08x host %p key %p ok %d", g->type, g->object, params.pObject,
                       params.pObject ? physSaveKey(params.pObject) : nullptr, ok);
    x86b_set_reg(t, X86B_EAX, ok ? 1u : 0u);
}

void physenv_restore(x86b_thread *t, IPhysicsEnvironment *env) {
    struct Params32 {
        uint32_t restore, ppObject;
        int32_t type;
        uint32_t gameData, name, collisionModel, environment, gameTrace;
    };
    const auto *g = static_cast<const Params32 *>(x86b_host(x86b_arg(t, 0)));
    void *object = nullptr;
    physrestoreparams_t params;
    params.pRestore = xb::to_host<IRestore>(g->restore, xbgen::IF_IRestore);
    params.ppObject = &object;
    params.type = PhysInterfaceId_t(g->type);
    params.pGameData = xb::opaque_to_host(g->gameData, nullptr);
    params.pName = g->name ? static_cast<const char *>(x86b_host(g->name)) : nullptr;
    params.pCollisionModel = static_cast<const CPhysCollide *>(xb::opaque_to_host(g->collisionModel, XB_TYPE("CPhysCollide")));
    params.pEnvironment = xb::to_host<IPhysicsEnvironment>(g->environment, xbgen::IF_IPhysicsEnvironment);
    params.pGameTrace = xb::to_host<IPhysicsGameTrace>(g->gameTrace, xbgen::IF_IPhysicsGameTrace);
    usePhysSaveKeys();
    static const bool debugPre = getenv("X86B_DEBUG_SAVE") != nullptr;
    if (debugPre) xb::log("physics restore: type %d into 0x%08x (game data 0x%08x)", g->type, g->ppObject, g->gameData);
    const bool ok = params.pRestore && env->Restore(params);
    if (auto *out = static_cast<uint32_t *>(x86b_host(g->ppObject))) *out = physToGuest(object, g->type);
    static const bool debug = getenv("X86B_DEBUG_SAVE") != nullptr;
    if (debug) xb::log("physics restore: type %d -> host %p guest 0x%08x ok %d", g->type, object,
                       physToGuest(object, g->type), ok);
    x86b_set_reg(t, X86B_EAX, ok ? 1u : 0u);
}

void physenv_pre_restore(x86b_thread *t, IPhysicsEnvironment *env) {
    const auto *g = static_cast<const int32_t *>(x86b_host(x86b_arg(t, 0)));
    const int count = g[0];
    const auto *pairs = reinterpret_cast<const uint32_t *>(g + 1);
    const size_t bytes = sizeof(physprerestoreparams_t) + sizeof(physrecreateparams_t) * size_t((std::max)(count - 1, 0));
    auto *params = static_cast<physprerestoreparams_t *>(calloc(1, bytes));
    params->recreatedObjectCount = count;
    for (int i = 0; i < count; ++i) {
        // Recreated objects are physics objects (the mod's physics_saverestore.cpp); the old
        // one is the save key, the proxy address the mod saved.
        params->recreatedObjectList[i].pOldObject = reinterpret_cast<void *>(uintptr_t(pairs[2 * i]));
        params->recreatedObjectList[i].pNewObject = physToHost(pairs[2 * i + 1], PIID_IPHYSICSOBJECT);
    }
    usePhysSaveKeys();
    static const bool debug = getenv("X86B_DEBUG_SAVE") != nullptr;
    for (int i = 0; debug && i < count; ++i)
        xb::log("physics prerestore: old 0x%08x new %p", pairs[2 * i], params->recreatedObjectList[i].pNewObject);
    env->PreRestore(*params);
    free(params);
}

} // namespace xbsdk
