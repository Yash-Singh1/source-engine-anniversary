// Guest Steam: the mod's steam_api.dll imports.
//
// Mods built for Steam assume Steam is running: they fetch interfaces and call through them
// without NULL checks (Entropy : Zero 2's workshop mounting calls SteamUGC()->
// GetSubscribedItems, its Steam Input layer SteamUtils()->IsOverlayEnabled()). So the guest
// sees Steam running with a user who is offline and owns nothing: SteamAPI_Init succeeds and
// every interface is a real object whose methods return 0, false, NULL, "" (const char *),
// a zeroed record or k_uAPICallInvalid, apart from the few values in
// bridge/gen/steam/overrides.txt. Callbacks never fire, as no call ever starts.
//
// The objects come from steam_abi.inc, generated from the Steamworks headers (SDK 2013's and
// the current ones) compiled for i686 MSVC: per interface version, the vftable in slot order
// with each method's stack bytes (thiscall: the callee pops them) and how it returns (eax,
// edx:eax, st0 or a hidden return pointer). A version not in the table gets NULL and a log
// line, never another version's layout. Design: docs/guest-steam.md.
#include "internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>

namespace pe {
namespace {
enum class Ret : uint8_t { Void, Eax, EdxEax, St0, Sret };
enum class Value : uint8_t {
    Zero,      // 0 / false / NULL / 0.0 / zeroed record
    Int,       // `arg` (overrides.txt)
    String,    // guest copy of `text`
    Interface, // the object for the version string in stack word `arg`
};
struct SteamMethod {
    const char *name;
    uint16_t stack; // argument bytes the callee pops (hidden return pointer included)
    Ret ret;
    uint16_t sretSize;
    Value value;
    uint32_t arg;
    const char *text;
};
struct SteamInterface {
    const char *version;
    const char *cls;
    const SteamMethod *methods;
    uint16_t count;
};
struct SteamAccessor {
    const char *name;
    const char *version;
};
#include "steam_abi.inc"

// The HSteamPipe / HSteamUser of the running Steam.
constexpr uint32_t Pipe = 1, User = 1;
// SteamInternal_ContextInit's counter: a context block whose counter differs is (re)filled.
constexpr uint32_t ContextCounter = 1;

std::recursive_mutex steamLock;
std::map<std::string, x86b_gptr, std::less<>> objects;
std::map<std::string, x86b_gptr, std::less<>> strings;
std::set<std::string, std::less<>> reported;
bool trace() {
    static const bool on = std::getenv("X86B_STEAM_TRACE") != nullptr;
    return on;
}

struct StubContext {
    const SteamInterface *iface;
    const SteamMethod *method;
};

x86b_gptr guestText(const char *text) {
    std::lock_guard lock(steamLock);
    auto &value = strings[text];
    if (!value) value = copyA(text);
    return value;
}

x86b_gptr object(std::string_view version);

uint32_t method(x86b_thread *t, void *data) {
    const auto &context = *static_cast<const StubContext *>(data);
    const auto &m = *context.method;
    uint32_t result = 0;
    switch (m.value) {
    case Value::Zero: break;
    case Value::Int: result = m.arg; break;
    case Value::String: result = guestText(m.text); break;
    case Value::Interface: {
        const auto name = arg(t, m.arg);
        result = name ? object(readA(name)) : 0;
        break;
    }
    }
    switch (m.ret) {
    case Ret::Void: break;
    case Ret::Eax: x86b_set_reg(t, X86B_EAX, result); break;
    case Ret::EdxEax:
        x86b_set_reg(t, X86B_EAX, result);
        x86b_set_reg(t, X86B_EDX, 0);
        break;
    case Ret::St0: x86b_set_st0(t, 0); break;
    case Ret::Sret: {
        const auto out = arg(t, 0);
        if (out) memset(x86b_host(out), 0, m.sretSize);
        x86b_set_reg(t, X86B_EAX, out);
        break;
    }
    }
    if (trace())
        fprintf(stderr, "guest Steam: %s::%s -> %08x\n", context.iface->version, m.name, result);
    return m.stack;
}

const SteamInterface *lookup(std::string_view version) {
    for (const auto &iface : steamInterfaces)
        if (version == iface.version) return &iface;
    return nullptr;
}

x86b_gptr build(const SteamInterface &iface) {
    // One allocation: the object (its vftable pointer), then the vftable.
    const auto address = allocate(4 + size_t(iface.count) * 4);
    if (!address) return 0;
    at<x86b_gptr>(address, 0) = address + 4;
    for (uint16_t i = 0; i < iface.count; ++i) {
        auto *context = new StubContext{&iface, &iface.methods[i]}; // lives as long as the stub
        const auto name = std::string("Steam ") + iface.version + "::" + iface.methods[i].name;
        const auto stub = x86b_make_host_stub(method, context, name.c_str());
        if (!stub) { release(address); return 0; }
        at<x86b_gptr>(address, 4 + i * 4) = stub;
    }
    return address;
}

x86b_gptr object(std::string_view version) {
    std::lock_guard lock(steamLock);
    if (auto it = objects.find(version); it != objects.end()) return it->second;
    const auto *iface = lookup(version);
    x86b_gptr address = iface ? build(*iface) : 0;
    if (!iface) {
        if (reported.insert(std::string(version)).second)
            log("guest Steam: unsupported interface version \"" + std::string(version) +
                "\" (not in steam_abi.inc); returning NULL");
        return 0;
    }
    if (address)
        log("guest Steam: " + std::string(version) + " (" + iface->cls + ", " +
            std::to_string(iface->count) + " methods)");
    objects.emplace(std::string(version), address);
    return address;
}

uint32_t accessor(x86b_thread *, const Api &api) {
    for (const auto &entry : steamAccessors)
        if (!strcmp(entry.name, api.name)) return object(entry.version);
    return 0;
}

uint32_t constant(x86b_thread *, const Api &api) { return api.failure; }

// Steamworks 1.4x accessors keep a static block { init function, counter, context } and
// call SteamInternal_ContextInit(block) each time. Real steam_api calls the init function
// (cdecl, given &block[2]) whenever the counter is stale, then returns &block[2]. The init
// function fills the context through SteamInternal_FindOrCreateUserInterface or
// SteamClient(), which land back here.
uint32_t contextInit(x86b_thread *t, const Api &) {
    const auto block = arg(t, 0);
    if (!block) return 0;
    std::lock_guard lock(steamLock);
    auto &counter = at<uint32_t>(block, 4);
    if (counter != ContextCounter) {
        if (const auto init = at<x86b_gptr>(block, 0))
            call(init, X86B_CDECL, X86B_RET_NONE, {block + 8});
        counter = ContextCounter;
    }
    return block + 8;
}

uint32_t createInterface(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    // SteamInternal_CreateInterface(version); SteamInternal_FindOrCreateUserInterface(user, version)
    const auto version = arg(t, name == "SteamInternal_CreateInterface" ? 0 : 1);
    return version ? object(readA(version)) : 0;
}

uint32_t installPath(x86b_thread *, const Api &) { return guestText(""); }

uint32_t noSteamId(x86b_thread *t, const Api &) { // uint64 in edx:eax
    x86b_set_reg(t, X86B_EDX, 0);
    return 0;
}

#define STEAM_CONST(name, words, value, ret) {name, 0, words, X86B_CDECL, constant, value, 0, ret}
#define STEAM_NONE(name, words) STEAM_CONST(name, words, 0, X86B_RET_NONE)
#define STEAM_ACCESSOR(name) {name, 0, 0, X86B_CDECL, accessor, 0, 0}
constexpr Api steam[] = {
    // Steam is running and initialises.
    STEAM_CONST("SteamAPI_Init", 0, 1, X86B_RET_U32),
    STEAM_CONST("SteamAPI_InitSafe", 0, 1, X86B_RET_U32),
    STEAM_CONST("SteamAPI_IsSteamRunning", 0, 1, X86B_RET_U32),
    STEAM_CONST("SteamAPI_RestartAppIfNecessary", 1, 0, X86B_RET_U32),
    STEAM_CONST("SteamAPI_GetHSteamPipe", 0, Pipe, X86B_RET_U32),
    STEAM_CONST("SteamAPI_GetHSteamUser", 0, User, X86B_RET_U32),
    STEAM_CONST("GetHSteamPipe", 0, Pipe, X86B_RET_U32),
    STEAM_CONST("GetHSteamUser", 0, User, X86B_RET_U32),
    {"SteamAPI_GetSteamInstallPath", 0, 0, X86B_CDECL, installPath, 0, 0},
    STEAM_NONE("SteamAPI_Shutdown", 0),
    STEAM_NONE("SteamAPI_RunCallbacks", 0),
    STEAM_NONE("SteamAPI_ReleaseCurrentThreadMemory", 0),
    // Callbacks and call results: nothing is ever posted, so registration is a no-op.
    STEAM_NONE("SteamAPI_RegisterCallback", 2),
    STEAM_NONE("SteamAPI_UnregisterCallback", 1),
    STEAM_NONE("SteamAPI_RegisterCallResult", 3),   // CCallbackBase *, SteamAPICall_t (8 bytes)
    STEAM_NONE("SteamAPI_UnregisterCallResult", 3),
    STEAM_NONE("SteamAPI_SetTryCatchCallbacks", 1),
    STEAM_NONE("SteamAPI_SetBreakpadAppID", 1),
    STEAM_NONE("SteamAPI_SetMiniDumpComment", 1),
    STEAM_NONE("SteamAPI_UseBreakpadCrashHandler", 6),
    STEAM_NONE("SteamAPI_WriteMiniDump", 3),
    // SDK 2013 accessors (steam_api.h) and the newer by-name lookups.
    STEAM_ACCESSOR("SteamAppList"), STEAM_ACCESSOR("SteamApps"), STEAM_ACCESSOR("SteamClient"),
    STEAM_ACCESSOR("SteamController"), STEAM_ACCESSOR("SteamFriends"),
    STEAM_ACCESSOR("SteamHTMLSurface"), STEAM_ACCESSOR("SteamHTTP"),
    STEAM_ACCESSOR("SteamMatchmaking"), STEAM_ACCESSOR("SteamMatchmakingServers"),
    STEAM_ACCESSOR("SteamMusic"), STEAM_ACCESSOR("SteamMusicRemote"),
    STEAM_ACCESSOR("SteamNetworking"), STEAM_ACCESSOR("SteamRemoteStorage"),
    STEAM_ACCESSOR("SteamScreenshots"), STEAM_ACCESSOR("SteamUGC"),
    STEAM_ACCESSOR("SteamUnifiedMessages"), STEAM_ACCESSOR("SteamUser"),
    STEAM_ACCESSOR("SteamUserStats"), STEAM_ACCESSOR("SteamUtils"),
    {"SteamInternal_ContextInit", 0, 1, X86B_CDECL, contextInit, 0, 0},
    {"SteamInternal_CreateInterface", 0, 1, X86B_CDECL, createInterface, 0, 0},
    {"SteamInternal_FindOrCreateUserInterface", 0, 2, X86B_CDECL, createInterface, 0, 0},
    // No game server runs in the guest (the engine owns it): its pipe, user and interfaces
    // are 0, and g_pSteamClientGameServer stays NULL.
    STEAM_CONST("SteamInternal_FindOrCreateGameServerInterface", 2, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServer_GetHSteamPipe", 0, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServer_GetHSteamUser", 0, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServer_BSecure", 0, 0, X86B_RET_U32),
    {"SteamGameServer_GetSteamID", 0, 0, X86B_CDECL, noSteamId, 0, 0},
    STEAM_CONST("SteamGameServer_Init", 6, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServer_InitSafe", 6, 0, X86B_RET_U32),
    STEAM_NONE("SteamGameServer_RunCallbacks", 0),
    STEAM_NONE("SteamGameServer_Shutdown", 0),
    STEAM_CONST("SteamGameServer", 0, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServerApps", 0, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServerHTTP", 0, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServerNetworking", 0, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServerStats", 0, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServerUtils", 0, 0, X86B_RET_U32),
    STEAM_CONST("SteamGameServerUGC", 0, 0, X86B_RET_U32),
};
#undef STEAM_CONST
#undef STEAM_NONE
#undef STEAM_ACCESSOR
} // namespace

ApiTable steamTable() { return {steam, std::size(steam)}; }

void clearSteam() {
    std::lock_guard lock(steamLock);
    objects.clear();
    strings.clear();
    reported.clear();
}
} // namespace pe
