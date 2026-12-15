// Console variables and commands across the bridge.
//
// The mod's statically linked tier1 reads cvars inline (GetFloat reads m_pParent->m_fValue,
// GetNext walks m_pNext) and links its own ConVar objects into the engine's list, so every
// cvar the mod can see needs an object in the i386 layout:
//
//  - Engine cvars the mod obtains get a bridge-owned body in the window: guest vftables whose
//    slots run the native object, and a copy of its state. The engine's global change
//    callback, every crossing, and (for FCVAR_NEVER_AS_STRING, which skips the callback) each
//    outermost call into one of the mod's top-level interfaces refresh it.
//  - The mod's own cvars stay guest objects. The engine gets a native shadow built from it
//    whose value-changing virtuals run the mod's code, so the mod's allocator and change
//    callbacks stay in charge. The mod's tier1 reports its changes through
//    ICvar::CallGlobalChangeCallbacks, whose argument crossing refreshes the shadow;
//    FCVAR_NEVER_AS_STRING shadows are refreshed when such a top-level call returns.
//  - After the engine registers a shadow, the guest object gets what the engine wrote into
//    the native one: m_bRegistered, and m_pParent when it became a child of an earlier cvar.
#include "sdk_headers.h"
#include "xb.h"
#include "xbgen.h"
#include "sdk_conv.h"
#include "xbabi.h"
#include "tier1/convar.h"
#include "icvar.h"
#include "tier1/convar_serverbounded.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

extern "C" void *VStdLib_GetICVarFactory();

namespace {

// ---- private fields of the native classes ---------------------------------------------------
template <class Tag, typename Tag::type M> struct Rob {
    friend typename Tag::type field(Tag) { return M; }
};
#define XB_ROB(tag, cls, member, T)                                                             \
    struct tag {                                                                                \
        using type = T cls::*;                                                                  \
        friend type field(tag);                                                                 \
    };                                                                                          \
    template struct Rob<tag, &cls::member>;
XB_ROB(BaseNext, ConCommandBase, m_pNext, ConCommandBase *)
XB_ROB(BaseRegistered, ConCommandBase, m_bRegistered, bool)
XB_ROB(BaseName, ConCommandBase, m_pszName, const char *)
XB_ROB(BaseHelp, ConCommandBase, m_pszHelpString, const char *)
XB_ROB(BaseFlags, ConCommandBase, m_nFlags, int)
XB_ROB(VarParent, ConVar, m_pParent, ConVar *)
XB_ROB(VarDefault, ConVar, m_pszDefaultValue, const char *)
XB_ROB(VarString, ConVar, m_pszString, char *)
XB_ROB(VarLength, ConVar, m_StringLength, int)
XB_ROB(VarFloat, ConVar, m_fValue, float)
XB_ROB(VarInt, ConVar, m_nValue, int)
XB_ROB(VarHasMin, ConVar, m_bHasMin, bool)
XB_ROB(VarMin, ConVar, m_fMinVal, float)
XB_ROB(VarHasMax, ConVar, m_bHasMax, bool)
XB_ROB(VarMax, ConVar, m_fMaxVal, float)
#undef XB_ROB
template <class Tag, class T> auto &F(T *p) { return p->*field(Tag{}); }

// ---- the i386 layout (SDK 2013 tier1, MSVC) -------------------------------------------------
struct Base32 {
    uint32_t vtable, next;
    uint8_t registered, pad[3];
    uint32_t name, help;
    int32_t flags;
};
struct Var32 {
    Base32 base;
    uint32_t vtableIConVar, parent, defaultValue, string;
    int32_t length;
    float value;
    int32_t intValue;
    uint8_t hasMin, pad1[3];
    float minValue;
    uint8_t hasMax, pad2[3];
    float maxValue;
    uint32_t callback;
};
struct Command32 {
    Base32 base;
    uint32_t callback, completion, bits;
};
static_assert(sizeof(Base32) == 24 && offsetof(Base32, flags) == 20, "i386 ConCommandBase");
static_assert(sizeof(Var32) == 72 && offsetof(Var32, vtableIConVar) == 24 && offsetof(Var32, value) == 44 &&
              offsetof(Var32, callback) == 68, "i386 ConVar");
static_assert(sizeof(Command32) == 36, "i386 ConCommand");
constexpr uint32_t IConVarOffset = offsetof(Var32, vtableIConVar);

// Guest MSVC vftable slots of the SDK 2013 tier1 classes (sdk-guest.json):
//   ConCommandBase: 1 IsCommand, 7 GetDLLIdentifier
//   ConVar:         10 InternalSetValue(const char *), 11 InternalSetFloatValue,
//                   12 InternalSetIntValue; IConVar at +24: 0 SetValue(int),
//                   1 SetValue(float), 2 SetValue(const char *)
//   ConVar_ServerBounded: 16 GetFloat, 17 GetInt, 18 GetBool
//   ConCommand:     10 AutoCompleteSuggest, 11 CanAutoComplete, 12 Dispatch(const CCommand &)
constexpr uint32_t SlotIsCommand = 1, SlotGetDLLIdentifier = 7;
constexpr uint32_t SlotInternalSetValue = 10, SlotInternalSetFloat = 11, SlotInternalSetInt = 12;
constexpr uint32_t SlotSetInt = 0, SlotSetFloat = 1, SlotSetString = 2;
constexpr uint32_t SlotAutoCompleteSuggest = 10, SlotCanAutoComplete = 11, SlotDispatch = 12;

const char *gstr(uint32_t g) { return g ? static_cast<const char *>(x86b_host(g)) : ""; }

// ---- shadows of the mod's cvars ---------------------------------------------------------------
template <class Base> class GuestConVarT : public Base {
public:
    GuestConVarT(x86b_gptr guest, CVarDLLIdentifier_t id, const Var32 *g)
        : Base(gstr(g->base.name), gstr(g->defaultValue), g->base.flags | FCVAR_UNREGISTERED, gstr(g->base.help),
               g->hasMin != 0, g->minValue, g->hasMax != 0, g->maxValue),
          m_guest(guest), m_id(id) {}
    bool IsCommand() const override { return false; }
    CVarDLLIdentifier_t GetDLLIdentifier() const override { return m_id; }
    void SetValue(const char *value) override {
        xb::Scratch scratch;
        xb::Call c(m_guest + IConVarOffset, SlotSetString, "ConVar::SetValue(const char *)");
        c.ptr(c.str(value));
        c.run(X86B_RET_NONE);
    }
    void SetValue(float value) override {
        xb::Call c(m_guest + IConVarOffset, SlotSetFloat, "ConVar::SetValue(float)");
        c.f32(value);
        c.run(X86B_RET_NONE);
    }
    void SetValue(int value) override {
        xb::Call c(m_guest + IConVarOffset, SlotSetInt, "ConVar::SetValue(int)");
        c.u32(uint32_t(value));
        c.run(X86B_RET_NONE);
    }

protected:
    x86b_gptr m_guest;

private:
    void InternalSetValue(const char *value) override {
        xb::Scratch scratch;
        xb::Call c(m_guest, SlotInternalSetValue, "ConVar::InternalSetValue");
        c.ptr(c.str(value));
        c.run(X86B_RET_NONE);
    }
    void InternalSetFloatValue(float value) override {
        xb::Call c(m_guest, SlotInternalSetFloat, "ConVar::InternalSetFloatValue");
        c.f32(value);
        c.run(X86B_RET_NONE);
    }
    void InternalSetIntValue(int value) override {
        xb::Call c(m_guest, SlotInternalSetInt, "ConVar::InternalSetIntValue");
        c.u32(uint32_t(value));
        c.run(X86B_RET_NONE);
    }
    CVarDLLIdentifier_t m_id;
};
using GuestConVar = GuestConVarT<ConVar>;

// ConVar_ServerBounded (cl_interp_ratio and friends): the engine calls its virtual GetFloat.
class GuestBoundedConVar final : public GuestConVarT<ConVar_ServerBounded> {
public:
    using GuestConVarT::GuestConVarT;
    float GetFloat() const override {
        xb::Call c(m_guest, 16u, "ConVar_ServerBounded::GetFloat");
        return c.run(X86B_RET_FLOAT).f;
    }
    int GetInt() const override {
        xb::Call c(m_guest, 17u, "ConVar_ServerBounded::GetInt");
        return int(c.run(X86B_RET_U32).u32);
    }
    bool GetBool() const override {
        xb::Call c(m_guest, 18u, "ConVar_ServerBounded::GetBool");
        return (c.run(X86B_RET_U32).u32 & 0xff) != 0;
    }
};

void noCommand(const CCommand &) {}

class GuestConCommand final : public ConCommand {
public:
    GuestConCommand(x86b_gptr guest, CVarDLLIdentifier_t id, const Base32 *g)
        : ConCommand(gstr(g->name), noCommand, gstr(g->help), g->flags | FCVAR_UNREGISTERED),
          m_guest(guest), m_id(id) {}
    bool IsCommand() const override { return true; }
    CVarDLLIdentifier_t GetDLLIdentifier() const override { return m_id; }
    bool CanAutoComplete() override {
        xb::Call c(m_guest, SlotCanAutoComplete, "ConCommand::CanAutoComplete");
        return (c.run(X86B_RET_U32).u32 & 0xff) != 0;
    }
    // The mod fills a CUtlVector<CUtlString> of its own; its strings and storage go back to the
    // mod heap once copied.
    int AutoCompleteSuggest(const char *partial, CUtlVector<CUtlString> &commands) override {
        xb::Scratch scratch;
        const x86b_gptr listG = xb::Scratch::alloc(sizeof(CUtlVector_i386<CUtlString_i386>), 4);
        auto *list = xb::gptr<CUtlVector_i386<CUtlString_i386>>(listG);
        memset(static_cast<void *>(list), 0, sizeof(*list));
        int r;
        {
            xb::Call c(m_guest, SlotAutoCompleteSuggest, "ConCommand::AutoCompleteSuggest");
            c.ptr(c.str(partial));
            c.ptr(listG);
            r = int(c.run(X86B_RET_U32).u32);
        }
        for (int i = 0; i < list->Count(); ++i) {
            commands.AddToTail(CUtlString((*list)[i].Get()));
            (*list)[i].Purge();
        }
        if (!list->m_Memory.IsExternallyAllocated() && list->m_Memory.m_pMemory.Guest())
            GuestHeap_Free(list->m_Memory.m_pMemory.Guest());
        return r;
    }
    void Dispatch(const CCommand &command) override {
        xb::Scratch scratch;
        xb::Call c(m_guest, SlotDispatch, "ConCommand::Dispatch");
        c.ptr(xbsdk::ccommand_to_guest(c, const_cast<CCommand *>(&command)));
        c.run(X86B_RET_NONE);
    }

private:
    x86b_gptr m_guest;
    CVarDLLIdentifier_t m_id;
};

// ---- the pairs --------------------------------------------------------------------------------
struct Entry {
    ConCommandBase *native;
    x86b_gptr guest;
    bool engine;          // a window body of an engine cvar; else the mod's object and a shadow
    bool command;
    uint32_t text;        // engine bodies: window copy of the value string
    uint32_t capacity;
    const char *help;     // engine bodies: the help text interned last
};

std::recursive_mutex g_lock;
std::unordered_map<const ConCommandBase *, Entry *> g_byNative;
std::unordered_map<x86b_gptr, Entry *> g_byGuest;
std::vector<Entry *> g_neverAsString[2]; // [engine bodies, shadows]
std::atomic<bool> g_haveNeverAsString{false};
uint32_t g_vtConVar, g_vtConVarIConVar, g_vtConCommand;
ICvar *g_cvar;

// Mod objects the engine has been handed since the last switch into guest code; once the
// engine registered them, the guest objects get what it wrote into the shadows.
thread_local std::vector<Entry *> t_pending;
std::atomic<int> g_pending{0}; // entries in every thread's t_pending

Entry *guestEntryLocked(const ConCommandBase *native);
x86b_gptr guestOfLocked(const ConCommandBase *native);

void noteNeverAsString(Entry *e) {
    if (e->command || !(F<BaseFlags>(e->native) & FCVAR_NEVER_AS_STRING)) return;
    g_neverAsString[e->engine ? 0 : 1].push_back(e);
    g_haveNeverAsString.store(true, std::memory_order_relaxed);
}

// Engine cvar -> its body.
void pushValue(Entry *e) {
    auto *b = static_cast<Var32 *>(x86b_host(e->guest));
    auto *v = static_cast<ConVar *>(e->native);
    b->value = F<VarFloat>(v);
    b->intValue = F<VarInt>(v);
}

void pushBody(Entry *e) {
    auto *b = static_cast<Base32 *>(x86b_host(e->guest));
    ConCommandBase *n = e->native;
    b->registered = F<BaseRegistered>(n);
    b->flags = F<BaseFlags>(n);
    const char *help = F<BaseHelp>(n);
    if (help != e->help) {
        e->help = help;
        b->help = help ? xb::intern(help) : 0;
    }
    if (e->command) return;
    auto *v = static_cast<ConVar *>(n);
    auto *body = reinterpret_cast<Var32 *>(b);
    const char *s = F<VarString>(v);
    if (!s) s = "";
    char *text = static_cast<char *>(x86b_host(e->text));
    if (!text || strcmp(text, s) != 0) {
        const uint32_t length = uint32_t(strlen(s) + 1);
        if (length > e->capacity) {
            xbabi::window_free(text);
            e->capacity = (length + 15) & ~15u;
            text = static_cast<char *>(xbabi::window_alloc(e->capacity));
            e->text = x86b_guest(text);
        }
        memcpy(text, s, length);
        body->string = e->text;
        body->length = int32_t(length);
    }
    pushValue(e);
    body->hasMin = F<VarHasMin>(v);
    body->minValue = F<VarMin>(v);
    body->hasMax = F<VarHasMax>(v);
    body->maxValue = F<VarMax>(v);
    ConVar *parent = F<VarParent>(v);
    body->parent = parent && parent != v ? guestOfLocked(parent) : e->guest;
}

Entry *makeBodyLocked(ConCommandBase *native) {
    auto *e = new Entry{native, 0, true, native->IsCommand(), 0, 0, nullptr};
    if (e->command) {
        auto *b = static_cast<Command32 *>(xbabi::window_alloc(sizeof(Command32)));
        b->base.vtable = g_vtConCommand;
        e->guest = x86b_guest(b);
    } else {
        auto *b = static_cast<Var32 *>(xbabi::window_alloc(sizeof(Var32)));
        b->base.vtable = g_vtConVar;
        b->vtableIConVar = g_vtConVarIConVar;
        const char *def = F<VarDefault>(static_cast<ConVar *>(native));
        b->defaultValue = xb::intern(def ? def : "");
        e->guest = x86b_guest(b);
    }
    static_cast<Base32 *>(x86b_host(e->guest))->name = xb::intern(F<BaseName>(native));
    g_byNative.emplace(native, e);
    g_byGuest.emplace(e->guest, e);
    noteNeverAsString(e);
    pushBody(e);
    return e;
}

Entry *guestEntryLocked(const ConCommandBase *native) {
    auto it = g_byNative.find(native);
    if (it != g_byNative.end()) {
        if (it->second->engine) pushBody(it->second);
        return it->second;
    }
    return makeBodyLocked(const_cast<ConCommandBase *>(native));
}

x86b_gptr guestOfLocked(const ConCommandBase *native) {
    return native ? guestEntryLocked(native)->guest : 0;
}

// The mod walks the list with its inline GetNext: when the head crosses, every cvar gets its
// guest object and the guest links follow the engine's list.
void relinkLocked(ConCommandBase *head) {
    std::vector<Entry *> chain;
    for (ConCommandBase *p = head; p; p = F<BaseNext>(p)) chain.push_back(guestEntryLocked(p));
    for (size_t i = 0; i < chain.size(); ++i)
        static_cast<Base32 *>(x86b_host(chain[i]->guest))->next = i + 1 < chain.size() ? chain[i + 1]->guest : 0;
}

// The mod's object -> its shadow.
void pullShadow(Entry *e) {
    auto *b = static_cast<const Base32 *>(x86b_host(e->guest));
    F<BaseFlags>(e->native) = b->flags;
    if (e->command) return;
    auto *g = reinterpret_cast<const Var32 *>(b);
    auto *v = static_cast<ConVar *>(e->native);
    const char *s = g->string ? gstr(g->string) : "";
    char *&mine = F<VarString>(v);
    if (!mine || strcmp(mine, s) != 0) {
        const int length = int(strlen(s) + 1);
        if (length > F<VarLength>(v)) {
            delete[] mine;
            mine = new char[length];
            F<VarLength>(v) = length;
        }
        memcpy(mine, s, size_t(length));
    }
    F<VarFloat>(v) = g->value;
    F<VarInt>(v) = g->intValue;
    F<VarHasMin>(v) = g->hasMin != 0;
    F<VarMin>(v) = g->minValue;
    F<VarHasMax>(v) = g->hasMax != 0;
    F<VarMax>(v) = g->maxValue;
}

// What the engine's RegisterConCommand wrote into a shadow, for the guest object.
void afterRegisterLocked(Entry *e) {
    auto *b = static_cast<Base32 *>(x86b_host(e->guest));
    b->registered = F<BaseRegistered>(e->native);
    if (e->command || !b->registered) return;
    auto *v = static_cast<ConVar *>(e->native);
    ConVar *parent = F<VarParent>(v);
    if (!parent || parent == v) return;
    Entry *p = guestEntryLocked(parent);
    auto *g = reinterpret_cast<Var32 *>(b);
    g->parent = p->guest;
    if (p->engine) return;
    // A parent that is the mod's own: the engine absorbed flags into the shadow and takes the
    // child's change callback when the parent has none.
    auto *pg = static_cast<Var32 *>(x86b_host(p->guest));
    pg->base.flags = F<BaseFlags>(p->native);
    if (!pg->callback) pg->callback = g->callback;
}

Entry *shadowFor(x86b_gptr g) {
    {
        std::lock_guard guard(g_lock);
        auto it = g_byGuest.find(g);
        if (it != g_byGuest.end()) {
            if (!it->second->engine) pullShadow(it->second);
            return it->second;
        }
    }
    xb::Call isCommand(g, SlotIsCommand, "ConCommandBase::IsCommand");
    const bool command = (isCommand.run(X86B_RET_U32).u32 & 0xff) != 0;
    xb::Call identifier(g, SlotGetDLLIdentifier, "ConCommandBase::GetDLLIdentifier");
    const auto id = CVarDLLIdentifier_t(identifier.run(X86B_RET_U32).u32);
    const bool bounded = !command && xb::guest_rtti_derives(g, ".?AVConVar_ServerBounded@@");

    std::lock_guard guard(g_lock);
    auto it = g_byGuest.find(g);
    if (it != g_byGuest.end()) return it->second;
    auto *gv = static_cast<const Var32 *>(x86b_host(g));
    ConCommandBase *native;
    if (command) native = new GuestConCommand(g, id, &gv->base);
    else if (bounded) native = new GuestBoundedConVar(g, id, gv);
    else native = new GuestConVar(g, id, gv);
    auto *e = new Entry{native, g, false, command, 0, 0, nullptr};
    g_byNative.emplace(native, e);
    g_byGuest.emplace(g, e);
    pullShadow(e);
    noteNeverAsString(e);
    t_pending.push_back(e);
    g_pending.fetch_add(1, std::memory_order_relaxed);
    return e;
}

// ---- type hooks --------------------------------------------------------------------------------
x86b_gptr cvarToGuest(const void *host) {
    auto *p = static_cast<ConCommandBase *>(const_cast<void *>(host));
    if (!p) return 0;
    std::lock_guard guard(g_lock);
    if (g_cvar && p == g_cvar->GetCommands()) relinkLocked(p);
    return guestOfLocked(p);
}
void *cvarToHost(x86b_gptr g) { return g ? shadowFor(g)->native : nullptr; }

x86b_gptr iconvarToGuest(const void *host) {
    auto *var = static_cast<ConVar *>(static_cast<IConVar *>(const_cast<void *>(host)));
    const x86b_gptr g = cvarToGuest(var);
    return g ? g + IConVarOffset : 0;
}
void *iconvarToHost(x86b_gptr g) {
    if (!g) return nullptr;
    Entry *e = shadowFor(g - IConVarOffset);
    if (e->command) return nullptr;
    return static_cast<IConVar *>(static_cast<ConVar *>(e->native));
}

// Engine cvars changed by the engine (any thread).
void onGlobalChange(IConVar *var, const char *, float) {
    auto *v = static_cast<ConVar *>(var);
    std::lock_guard guard(g_lock);
    auto it = g_byNative.find(v);
    if (it != g_byNative.end() && it->second->engine) pushBody(it->second);
}

} // namespace

namespace xbabi {

void convars_transition(bool to_guest, bool top_level) {
    if (to_guest && g_pending.load(std::memory_order_relaxed) && !t_pending.empty()) {
        std::lock_guard guard(g_lock);
        for (Entry *e : t_pending) afterRegisterLocked(e);
        g_pending.fetch_sub(int(t_pending.size()), std::memory_order_relaxed);
        t_pending.clear();
    }
    if (!top_level || !g_haveNeverAsString.load(std::memory_order_relaxed)) return;
    std::lock_guard guard(g_lock);
    if (to_guest)
        for (Entry *e : g_neverAsString[0]) pushValue(e);
    else
        for (Entry *e : g_neverAsString[1]) pullShadow(e);
}

void install_convar_hooks() {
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
    g_cvar = factory ? static_cast<ICvar *>(factory(CVAR_INTERFACE_VERSION, nullptr)) : nullptr;
    if (g_cvar) g_cvar->InstallGlobalChangeCallback(onGlobalChange);
    else xb::log("no ICvar: engine cvar bodies are not refreshed");
}

} // namespace xbabi
