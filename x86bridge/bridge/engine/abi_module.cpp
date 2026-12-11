// libx86bridge_abi.dylib: the generated interface adapters inside the native engine.
//
// libx86bridge_host.dylib loads this module from its own directory when the bridge
// starts and calls x86babi_attach(). Attaching registers the factory names, installs
// the factory adapter (so Sys_GetFactory on a mod DLL returns native interfaces),
// installs the type hooks for the engine records the mod sees in i386 layout, and
// gives tier0 the resolver for guest objects the mod writes into edicts.
#include "sdk_headers.h"
#include "xb.h"
#include "xbgen.h"
#include "sdk_conv.h"
#include "x86bridge_host.h"
#include "xbabi.h"
#include "tier0/guestwindow.h"
#include "tier1/convar.h"
#include "icvar.h"
#include "tier1/convar_serverbounded.h"

#include <mutex>
#include <string>
#include <unordered_map>

#define XBABI_EXPORT extern "C" __attribute__((visibility("default")))

extern "C" void *VStdLib_GetICVarFactory();

namespace {
x86b_gptr bfWriterToGuest(const void *host);
}
namespace xbabi {
void install_datatable_hooks(); // datatables.cpp
void install_model_hooks();     // models.cpp
void install_material_hooks();  // materials.cpp
void install_saverestore_hooks(); // saverestore.cpp
void install_speech_hooks();    // speech.cpp
void note_game_object(const char *version, x86b_gptr guest);
} // namespace xbabi

namespace {

void logLine(const char *line) { Msg("x86bridge: %s\n", line); }

// ---- console variables and commands ---------------------------------------------------------
//
// Engine cvars keep their state in window bodies with the i386 layout; the mod reads them
// inline and calls their virtuals through guest vftables (the generated mirror classes).
// The mod's own cvars are guest objects. When the mod registers one, the engine gets a
// native stand-in whose body is the mod's object and whose value-changing virtuals run the
// mod's code, so the mod's allocator and change callbacks stay in charge of its record.
//
// Guest MSVC vftable slots of the SDK 2013 tier1 classes (sdk-guest.json):
//   ConCommandBase: 1 IsCommand, 7 GetDLLIdentifier
//   ConVar:         10 InternalSetValue(const char *), 11 InternalSetFloatValue,
//                   12 InternalSetIntValue; IConVar at +24: 0 SetValue(int),
//                   1 SetValue(float), 2 SetValue(const char *)
//   ConCommand:     11 CanAutoComplete, 12 Dispatch(const CCommand &)
constexpr uint32_t SlotIsCommand = 1, SlotGetDLLIdentifier = 7;
constexpr uint32_t SlotInternalSetValue = 10, SlotInternalSetFloat = 11, SlotInternalSetInt = 12;
constexpr uint32_t IConVarOffset = 24, SlotSetInt = 0, SlotSetFloat = 1, SlotSetString = 2;
constexpr uint32_t SlotDispatch = 12;

uint32_t guestBody(const ConCommandBase *p) { return GuestWindow_ToGuest(p->GetBody()); }

// Value changes run the mod's own code (its allocator, its change callback).
template <class Base> class GuestConVarT : public Base {
public:
    explicit GuestConVarT(ConCommandBaseBody *body, CVarDLLIdentifier_t id) : Base(body), m_id(id) {}
    bool IsCommand() const override { return false; }
    CVarDLLIdentifier_t GetDLLIdentifier() const override { return m_id; }
    void SetValue(const char *value) override {
        xb::Scratch scratch;
        xb::Call c(guestBody(this) + IConVarOffset, SlotSetString, "ConVar::SetValue(const char *)");
        c.ptr(c.str(value));
        c.run(X86B_RET_NONE);
    }
    void SetValue(float value) override {
        xb::Call c(guestBody(this) + IConVarOffset, SlotSetFloat, "ConVar::SetValue(float)");
        c.f32(value);
        c.run(X86B_RET_NONE);
    }
    void SetValue(int value) override {
        xb::Call c(guestBody(this) + IConVarOffset, SlotSetInt, "ConVar::SetValue(int)");
        c.u32(uint32_t(value));
        c.run(X86B_RET_NONE);
    }

private:
    void InternalSetValue(const char *value) override {
        xb::Scratch scratch;
        xb::Call c(guestBody(this), SlotInternalSetValue, "ConVar::InternalSetValue");
        c.ptr(c.str(value));
        c.run(X86B_RET_NONE);
    }
    void InternalSetFloatValue(float value) override {
        xb::Call c(guestBody(this), SlotInternalSetFloat, "ConVar::InternalSetFloatValue");
        c.f32(value);
        c.run(X86B_RET_NONE);
    }
    void InternalSetIntValue(int value) override {
        xb::Call c(guestBody(this), SlotInternalSetInt, "ConVar::InternalSetIntValue");
        c.u32(uint32_t(value));
        c.run(X86B_RET_NONE);
    }
    CVarDLLIdentifier_t m_id;
};
using GuestConVar = GuestConVarT<ConVar>;

// ConVar_ServerBounded (cl_interp_ratio and friends): the engine calls its virtual GetFloat.
// MSVC slots after ConVar's 16: 16 GetFloat, 17 GetInt, 18 GetBool.
class GuestBoundedConVar final : public GuestConVarT<ConVar_ServerBounded> {
public:
    using GuestConVarT::GuestConVarT;
    float GetFloat() const override {
        xb::Call c(guestBody(this), 16u, "ConVar_ServerBounded::GetFloat");
        return c.run(X86B_RET_FLOAT).f;
    }
    int GetInt() const override {
        xb::Call c(guestBody(this), 17u, "ConVar_ServerBounded::GetInt");
        return int(c.run(X86B_RET_U32).u32);
    }
    bool GetBool() const override {
        xb::Call c(guestBody(this), 18u, "ConVar_ServerBounded::GetBool");
        return (c.run(X86B_RET_U32).u32 & 0xff) != 0;
    }
};

class GuestConCommand final : public ConCommand {
public:
    explicit GuestConCommand(ConCommandBaseBody *body, CVarDLLIdentifier_t id) : ConCommand(body), m_id(id) {}
    bool IsCommand() const override { return true; }
    CVarDLLIdentifier_t GetDLLIdentifier() const override { return m_id; }
    bool CanAutoComplete() override { return false; }
    int AutoCompleteSuggest(const char *, CUtlVector<CUtlString> &) override { return 0; }
    void Dispatch(const CCommand &command) override {
        xb::Scratch scratch;
        xb::Call c(guestBody(this), SlotDispatch, "ConCommand::Dispatch");
        c.ptr(xbsdk::ccommand_to_guest(c, const_cast<CCommand *>(&command)));
        c.run(X86B_RET_NONE);
    }

private:
    CVarDLLIdentifier_t m_id;
};

std::mutex g_cvarLock;
std::unordered_map<uint32_t, ConCommandBase *> g_guestCvars; // guest body -> stand-in

// Native object for a body: the engine's own object, or a stand-in for the mod's.
ConCommandBase *cvarForBody(uint32_t g) {
    if (!g) return nullptr;
    auto *body = static_cast<ConCommandBaseBody *>(GuestWindow_ToHost(g));
    if (ConCommandBase *native = ConCommandBase::FromBody(body)) return native;
    std::lock_guard guard(g_cvarLock);
    auto it = g_guestCvars.find(g);
    if (it != g_guestCvars.end()) return it->second;
    xb::Call isCommand(g, SlotIsCommand, "ConCommandBase::IsCommand");
    const bool command = (isCommand.run(X86B_RET_U32).u32 & 0xff) != 0;
    xb::Call identifier(g, SlotGetDLLIdentifier, "ConCommandBase::GetDLLIdentifier");
    const auto id = CVarDLLIdentifier_t(identifier.run(X86B_RET_U32).u32);
    ConCommandBase *native;
    if (command) native = new GuestConCommand(body, id);
    else if (xb::guest_rtti_derives(g, ".?AVConVar_ServerBounded@@")) native = new GuestBoundedConVar(body, id);
    else native = new GuestConVar(body, id);
    g_guestCvars.emplace(g, native);
    return native;
}

uint32_t g_vtConCommandBase, g_vtConVar, g_vtConVarIConVar, g_vtConCommand;

// Engine bodies carry guest vftables so the mod can call their virtuals.
void giveGuestVTables(ConCommandBase *p) {
    if (!p || !p->OwnsBody()) return;
    if (p->GetBody()->m_GuestVTable) return;
    if (p->IsCommand())
        p->SetGuestVTables(g_vtConCommand); // a bare ConCommandBase only lacks the last slots
    else
        p->SetGuestVTables(g_vtConVar, g_vtConVarIConVar);
}

x86b_gptr cvarToGuest(const void *host) {
    auto *p = static_cast<ConCommandBase *>(const_cast<void *>(host));
    giveGuestVTables(p);
    return guestBody(p);
}
void *cvarToHost(x86b_gptr g) { return cvarForBody(g); }

x86b_gptr iconvarToGuest(const void *host) {
    auto *var = static_cast<ConVar *>(static_cast<IConVar *>(const_cast<void *>(host)));
    giveGuestVTables(var);
    return guestBody(var) + IConVarOffset;
}
void *iconvarToHost(x86b_gptr g) {
    ConCommandBase *p = g ? cvarForBody(g - IConVarOffset) : nullptr;
    if (!p || p->IsCommand()) return nullptr;
    return static_cast<IConVar *>(static_cast<ConVar *>(p));
}

void installCvarHooks() {
    g_vtConCommandBase = xb::guest_vtable(&xbgen::IF_ConCommandBase, 0);
    g_vtConVar = xb::guest_vtable(&xbgen::IF_ConVar, 0);
    g_vtConVarIConVar = xb::guest_vtable(&xbgen::IF_ConVar, 1);
    g_vtConCommand = xb::guest_vtable(&xbgen::IF_ConCommand, 0);
    for (const char *name : {"ConCommandBase", "ConVar", "ConCommand"}) {
        auto *hooks = xb::type_hooks(name);
        hooks->to_guest.store(cvarToGuest);
        hooks->to_host.store(cvarToHost);
    }
    auto *hooks = xb::type_hooks("IConVar");
    hooks->to_guest.store(iconvarToGuest);
    hooks->to_host.store(iconvarToHost);

    auto factory = reinterpret_cast<CreateInterfaceFn>(VStdLib_GetICVarFactory());
    auto *cvar = factory ? static_cast<ICvar *>(factory(CVAR_INTERFACE_VERSION, nullptr)) : nullptr;
    int count = 0;
    if (cvar)
        for (ConCommandBase *p = cvar->GetCommands(); p; p = p->GetNext(), ++count) giveGuestVTables(p);
    xb::log("guest vftables for %d engine console commands and variables", count);
}

// ---- guest objects in hostslots (edict_t::m_pUnk, m_pNetworkable) ---------------------------
void *resolveGuest(uint32 guest, const char *type) {
    if (!guest || !type) return nullptr;
    const char *t = strstr(type, "T = ");
    if (!t) return nullptr;
    t += 4;
    size_t n = strcspn(t, ";]");
    char name[128];
    if (n >= sizeof(name)) return nullptr;
    memcpy(name, t, n);
    name[n] = 0;
    const xb::IfaceInfo *info = xbgen::iface_by_name(name);
    if (!info) {
        xb::log("no adapter for guest %s 0x%08x in an engine slot", name, guest);
        return nullptr;
    }
    return xb::host_of_for_slot(guest, info);
}

// ---- modules the mod loads --------------------------------------------------------------------
// IFileSystem::LoadModule returns tier1's CSysModule *. For a Windows module (the mod's own
// gamepadui.dll) that is the host library's handle, which the mod's statically linked tier1 then
// hands to Win32 GetProcAddress and FreeLibrary (Sys_GetFactory, Sys_UnloadModule). The mod gets
// the module's image base instead, its HMODULE as the PE loader knows it, and UnloadModule maps it
// back. Native modules keep the default opaque token.
std::mutex g_moduleLock;
std::unordered_map<x86b_gptr, void *> g_moduleByBase;

x86b_gptr sysModuleToGuest(const void *host) {
    if (Plat_IsForeignModule(host)) {
        if (x86b_gptr base = x86bh_module_base(const_cast<void *>(host))) {
            std::lock_guard lock(g_moduleLock);
            g_moduleByBase[base] = const_cast<void *>(host);
            return base;
        }
    }
    return xb::opaque_to_guest(host);
}

void *sysModuleToHost(x86b_gptr guest) {
    if (!guest) return nullptr;
    void *host = nullptr;
    {
        std::lock_guard lock(g_moduleLock);
        auto it = g_moduleByBase.find(guest);
        if (it != g_moduleByBase.end()) host = it->second;
    }
    // Checked outside g_moduleLock: the host library takes its own lock.
    if (host && Plat_IsForeignModule(host) && x86bh_module_base(host) == guest) return host;
    if (host) {
        std::lock_guard lock(g_moduleLock);
        auto it = g_moduleByBase.find(guest);
        if (it != g_moduleByBase.end() && it->second == host)
            g_moduleByBase.erase(it); // unloaded; the base may hold another module now
    }
    return xb::opaque_to_host(guest);
}

// Native engine libraries the mod loads with LoadLibrary. On Windows a game DLL can load one of
// the engine's own DLLs from <game>/bin and take its factory: GamepadUI and the bonus maps
// accessor find GameUI that way (CDllDemandLoader("GameUI")). The PE loader shows such a module
// as a built-in stub (x86bp_config.has_module) whose CreateInterface is a guest stub of the
// native factory; its results cross through the generated adapters by version name.
struct NativeModule {
    const char *dll;  // normalized PE name
    const char *name; // tier1 module name
    CSysModule *module;
    x86b_gptr factory;
    bool tried;
};
NativeModule g_nativeModules[] = {
    {"gameui.dll", "GameUI", nullptr, 0, false},
};

bool isNativeModuleName(const char *dll) {
    for (const auto &m : g_nativeModules)
        if (strcmp(dll, m.dll) == 0) return true;
    return false;
}

NativeModule *nativeModule(const char *dll) {
    for (auto &m : g_nativeModules) {
        if (strcmp(dll, m.dll) != 0) continue;
        if (!m.tried) {
            m.tried = true;
            CSysModule *module = Sys_LoadModule(m.name);
            if (module && !Plat_IsForeignModule(module)) {
                m.module = module;
                m.factory = xb::factory_to_guest(Sys_GetFactory(module));
            } else if (module) {
                Sys_UnloadModule(module);
            }
            xb::log("native %s for the mod's LoadLibrary(\"%s\"): %s", m.name, dll,
                    m.factory ? "found" : "not found");
        }
        return m.factory ? &m : nullptr;
    }
    return nullptr;
}

bool g_attached;

// The generated adapter, which also tells the datatable import about the game DLL objects.
void *factoryAdapter(const char *module, const char *name, x86b_gptr guest, void *user) {
    if (name) xbabi::note_game_object(name, guest);
    return xb_factory_adapter(module, name, guest, user);
}

} // namespace

XBABI_EXPORT int x86babi_attach(void) {
    if (g_attached) return 1;
    g_attached = true;
    xb::set_log(logLine);
    xbgen::register_versions();
    installCvarHooks();
    xbabi::install_transition_hook();
    xb::set_slot_retire_hook(GuestWindow_InvalidateResolved);
    GuestWindow_SetResolver(resolveGuest);
    xbabi::install_datatable_hooks();
    xbsdk::install_vcollide_hooks();
    xbsdk::install_checktransmit_hooks();
    xbabi::install_model_hooks();
    xbabi::install_material_hooks();
    xbabi::install_saverestore_hooks();
    xbabi::install_speech_hooks();
    xbabi::install_globals_hooks();
    xbsdk::install_datamap_hooks();
    xbsdk::install_textmessage_hooks();
    xbsdk::install_overlay_hooks();
    xb::type_hooks("bf_write")->to_guest.store(bfWriterToGuest);
    auto *sysModule = xb::type_hooks("CSysModule");
    sysModule->to_guest.store(sysModuleToGuest);
    sysModule->to_host.store(sysModuleToHost);
    x86bh_set_factory_adapter(factoryAdapter, nullptr);
    xb::log("interface adapters attached");
    return 1;
}

// The PE loader's view of native engine libraries (libx86bridge_host.dylib passes these to
// x86bp_config.has_module and resolve). Called with the loader's lock held.
XBABI_EXPORT int x86babi_has_native_module(const char *dll) {
    std::lock_guard lock(g_moduleLock);
    return dll && nativeModule(dll) != nullptr;
}

XBABI_EXPORT x86b_gptr x86babi_native_module_export(const char *dll, const char *name, unsigned ordinal) {
    if (!dll || !isNativeModuleName(dll)) return 0; // every import of every module asks
    std::lock_guard lock(g_moduleLock);
    NativeModule *m = nativeModule(dll);
    if (!m) return 0;
    // Source modules export CreateInterface by name (ordinal 1 in Valve's .def files).
    if (name ? strcmp(name, CREATEINTERFACE_PROCNAME) == 0 : ordinal == 1) return m->factory;
    return 0;
}

// Engine code that knows more about a type than the defaults (window address or token)
// installs its conversions here.
XBABI_EXPORT void x86babi_set_type_hooks(const char *name, x86b_gptr (*to_guest)(const void *),
                                         void *(*to_host)(x86b_gptr)) {
    auto *hooks = xb::type_hooks(name);
    hooks->to_guest.store(to_guest);
    hooks->to_host.store(to_host);
}

XBABI_EXPORT x86b_gptr x86babi_find_guest(void *host, const char *iface) {
    const xb::IfaceInfo *info = xbgen::iface_by_name(iface);
    return info ? xb::find_guest(host, info) : 0;
}

// The native object a guest address stands for, if the bridge knows it: a guest proxy of a
// native object ("ITexture": the textures Mapbase's client passes to the shaders as ints).
// Looked up by name (dlsym) by native libraries that may also run without the bridge
// (materialsystem/stdshaders_mapbase). Never makes a proxy; NULL when there is none.
XBABI_EXPORT void *x86bridge_guest_object_to_host(uint32_t guest, const char *iface) {
    const xb::IfaceInfo *info = iface ? xbgen::iface_by_name(iface) : nullptr;
    return info && guest ? xb::find_host(guest, info) : nullptr;
}

// ---- engine bit writers the mod fills across calls --------------------------------------------
// IVEngineServer::UserMessageBegin/EntityMessageBegin return the engine's message writer; the
// mod writes into it with its own tier1 until MessageEnd. The mod gets a window descriptor in
// the i386 layout over a window copy of the payload, kept per native writer; the engine copies
// the result back (x86babi_sync_bf_write) before it reads the writer.
namespace {
struct BitWriter32 {
    uint32_t data;
    int32_t bytes, bits, cur;
    uint8_t overflow, assert_on_overflow, pad[2];
    uint32_t debug_name;
};
static_assert(sizeof(BitWriter32) == 24, "i386 bf_write");
struct WindowWriter {
    BitWriter32 *desc;
    uint8_t *payload;
    int capacity;
    bool pending;
};
std::mutex g_writerLock;
std::unordered_map<const bf_write *, WindowWriter> g_writers;

x86b_gptr bfWriterToGuest(const void *host) {
    auto *buf = static_cast<bf_write *>(const_cast<void *>(host));
    if (x86b_gptr g = x86b_guest(buf)) return g;
    std::lock_guard guard(g_writerLock);
    WindowWriter &w = g_writers[buf];
    const int bytes = (buf->GetMaxNumBits() + 7) / 8;
    if (!w.desc || w.capacity < bytes) {
        GuestWindow_Free(w.payload);
        if (!w.desc) w.desc = static_cast<BitWriter32 *>(GuestWindow_Alloc(sizeof(BitWriter32)));
        w.payload = static_cast<uint8_t *>(GuestWindow_Alloc(size_t((bytes + 3) & ~3) + 4));
        w.capacity = bytes;
    }
    const int cur = buf->GetNumBitsWritten();
    if (buf->GetBasePointer()) memcpy(w.payload, buf->GetBasePointer(), size_t((cur + 7) / 8));
    w.desc->data = GuestWindow_ToGuest(w.payload);
    w.desc->bytes = bytes;
    w.desc->bits = buf->GetMaxNumBits();
    w.desc->cur = cur;
    w.desc->overflow = buf->IsOverflowed();
    w.desc->assert_on_overflow = 0;
    w.desc->debug_name = buf->GetDebugName() ? GuestWindow_ToGuest(GuestWindow_String(buf->GetDebugName())) : 0;
    w.pending = true;
    return GuestWindow_ToGuest(w.desc);
}
} // namespace

XBABI_EXPORT void x86babi_sync_bf_write(bf_write *buf) {
    std::lock_guard guard(g_writerLock);
    auto it = g_writers.find(buf);
    if (it == g_writers.end() || !it->second.pending) return;
    WindowWriter &w = it->second;
    w.pending = false;
    int cur = w.desc->cur;
    if (cur > buf->GetMaxNumBits()) cur = buf->GetMaxNumBits();
    if (buf->GetBasePointer()) memcpy(buf->GetBasePointer(), w.payload, size_t((cur + 7) / 8));
    buf->SeekToBit(cur);
    if (w.desc->overflow && !buf->IsOverflowed()) buf->SetOverflowFlag();
}
