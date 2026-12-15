// The guest's Steam, as under Proton. The mod loads its game's own Windows steam_api.dll,
// which finds the Steam client as on Windows, NotProton's macOS port of Proton's lsteamclient,
// whose Unix half (lsteamclient.so beside Wine's) loads Steam for Mac's steamclient.dylib from
// STEAM_COMPAT_CLIENT_INSTALL_PATH and converts between the Windows and macOS layouts. The
// guest is set up as Proton's steam.exe does it: C:\Program Files (x86)\Steam\steamclient.dll
// (x86bwine's, forwarding to the builtin lsteamclient.dll as Steam's legacycompat one does) and
// the HKCU\Software\Valve\Steam\ActiveProcess values that point steam_api.dll at it, with this
// process as the running Steam (SteamPID).
//
// The guest finds steam_api.dll where Windows does for a mod's DLLs: the mod's bin (Source
// loads them with LOAD_WITH_ALTERED_SEARCH_PATH), the game's root (hl2.exe's directory), then
// the root's bin (the launcher's PATH). As engine.dll does on Windows, the loader starts Steam in
// that steam_api.dll before any game DLL loads: SDK servers fill their CSteamAPIContext without
// calling SteamAPI_Init themselves. A game without one gets a generated steam_api.dll that
// behaves as steam_api does on Windows without Steam: SteamAPI_Init fails and every
// interface is NULL.
#include "internal.h"
#include "x86bwine.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace fs = std::filesystem;

namespace pe {
namespace {
constexpr uint32_t CurrentUser = 0x80000001, LocalMachine = 0x80000002, RegSz = 1, RegDword = 4;
constexpr const char *SteamDirectory = "C:\\Program Files (x86)\\Steam";

bool setValue(uint32_t root, const char *key, const char *name, uint32_t type, const void *data, size_t size) {
    const auto setter = win32("advapi32.dll", "RegSetKeyValueA");
    const auto keyName = copyA(key), valueName = copyA(name), value = heapAlloc(size);
    bool ok = setter && keyName && valueName && value;
    if (ok) {
        std::memcpy(x86b_host(value), data, size);
        ok = call(setter, X86B_STDCALL, X86B_RET_U32, {root, keyName, valueName, type, value, uint32_t(size)}).u32 == 0;
    }
    heapFree(keyName);
    heapFree(valueName);
    heapFree(value);
    return ok;
}

bool setString(uint32_t root, const char *key, const char *name, const std::string &text) {
    return setValue(root, key, name, RegSz, text.c_str(), text.size() + 1);
}

bool setEnvironment(const char *name, const std::string &value) {
    const auto nameText = copyA(name), valueText = copyA(value);
    const bool ok = nameText && valueText && kernel32("SetEnvironmentVariableA", {nameText, valueText});
    heapFree(nameText);
    heapFree(valueText);
    return ok;
}

// What Proton's steam.exe sets up before it starts the game.
bool setUpClient(const std::string &processImage) {
    const char *wine = x86bwine_directory();
    const char *prefix = getenv("WINEPREFIX");
    if (!wine || !prefix || !*prefix) return false;
    std::ifstream in(fs::path(wine) / "steamclient.dll", std::ios::binary);
    if (!in) {
        log("no steamclient.dll in x86bwine: the guest's Steam stays offline");
        return false;
    }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!store(fs::path(prefix) / "drive_c/Program Files (x86)/Steam/steamclient.dll", bytes)) {
        log("cannot write steamclient.dll into the Wine prefix");
        return false;
    }
    const std::string steam(SteamDirectory), steamExe = steam + "\\steam.exe";
    const char *active = "Software\\Valve\\Steam\\ActiveProcess";
    const uint32_t pid = kernel32("GetCurrentProcessId", {});
    std::string platformMutex = windowsPath(processImage);
    for (auto &c : platformMutex)
        if (c == '\\') c = '/';
    return setValue(CurrentUser, active, "pid", RegDword, &pid, 4) &&
           setString(CurrentUser, active, "SteamClientDll", steam + "\\steamclient.dll") &&
           setString(CurrentUser, active, "SteamClientDll64", steam + "\\steamclient64.dll") &&
           setString(CurrentUser, active, "SteamPath", steam) &&
           setString(CurrentUser, active, "Universe", "Public") &&
           setString(CurrentUser, "Software\\Valve\\Steam", "SteamPath", steam) &&
           setString(CurrentUser, "Software\\Valve\\Steam", "SteamExe", steamExe) &&
           setString(LocalMachine, "Software\\Valve\\Steam", "InstallPath", steam) &&
           setString(LocalMachine, "Software\\Wow6432Node\\Valve\\Steam", "InstallPath", steam) &&
           setEnvironment("SteamPath", steam) && setEnvironment("ValvePlatformMutex", platformMutex);
}

// The generated steam_api.dll: Windows without Steam.
uint32_t none(x86b_thread *thread, const Api &) {
    x86b_set_reg(thread, X86B_EDX, 0); // the high half of a uint64 result
    return 0;
}

uint32_t installPath(x86b_thread *, const Api &) {
    static const x86b_gptr empty = copyA("");
    return empty;
}

// Steamworks 1.4x accessors keep a static block { init function, counter, context } and call
// SteamInternal_ContextInit(block) each time: steam_api runs the init function (cdecl, given
// &block[2]) while the counter is stale and returns &block[2]. The init function looks up
// interfaces, which are all NULL here.
uint32_t contextInit(x86b_thread *thread, const Api &) {
    const auto block = arg(thread, 0);
    if (!block) return 0;
    auto &counter = at<uint32_t>(block, 4);
    if (counter != 1) {
        if (const auto init = at<x86b_gptr>(block, 0)) call(init, X86B_CDECL, X86B_RET_NONE, {block + 8});
        counter = 1;
    }
    return block + 8;
}

#define NONE(name) {name, 0, 0, X86B_CDECL, none, 0, 0}
constexpr Api fallback[] = {
    NONE("SteamAPI_Init"), NONE("SteamAPI_InitSafe"), NONE("SteamAPI_InitFlat"),
    NONE("SteamInternal_SteamAPI_Init"), NONE("SteamAPI_IsSteamRunning"), NONE("SteamAPI_RestartAppIfNecessary"),
    NONE("SteamAPI_GetHSteamPipe"), NONE("SteamAPI_GetHSteamUser"), NONE("GetHSteamPipe"), NONE("GetHSteamUser"),
    {"SteamAPI_GetSteamInstallPath", 0, 0, X86B_CDECL, installPath, 0, 0},
    NONE("SteamAPI_Shutdown"), NONE("SteamAPI_RunCallbacks"), NONE("SteamAPI_ReleaseCurrentThreadMemory"),
    NONE("SteamAPI_RegisterCallback"), NONE("SteamAPI_UnregisterCallback"), NONE("SteamAPI_RegisterCallResult"),
    NONE("SteamAPI_UnregisterCallResult"), NONE("SteamAPI_SetTryCatchCallbacks"), NONE("SteamAPI_SetBreakpadAppID"),
    NONE("SteamAPI_SetMiniDumpComment"), NONE("SteamAPI_UseBreakpadCrashHandler"), NONE("SteamAPI_WriteMiniDump"),
    NONE("SteamAPI_ManualDispatch_Init"), NONE("SteamAPI_ManualDispatch_RunFrame"),
    NONE("SteamAPI_ManualDispatch_GetNextCallback"), NONE("SteamAPI_ManualDispatch_FreeLastCallback"),
    NONE("SteamAPI_ManualDispatch_GetAPICallResult"),
    NONE("SteamAppList"), NONE("SteamApps"), NONE("SteamClient"), NONE("SteamController"), NONE("SteamFriends"),
    NONE("SteamHTMLSurface"), NONE("SteamHTTP"), NONE("SteamMatchmaking"), NONE("SteamMatchmakingServers"),
    NONE("SteamMusic"), NONE("SteamMusicRemote"), NONE("SteamNetworking"), NONE("SteamRemoteStorage"),
    NONE("SteamScreenshots"), NONE("SteamUGC"), NONE("SteamUnifiedMessages"), NONE("SteamUser"),
    NONE("SteamUserStats"), NONE("SteamUtils"),
    {"SteamInternal_ContextInit", 0, 1, X86B_CDECL, contextInit, 0, 0},
    NONE("SteamInternal_CreateInterface"), NONE("SteamInternal_FindOrCreateUserInterface"),
    NONE("SteamInternal_FindOrCreateGameServerInterface"), NONE("SteamInternal_GameServer_Init"),
    NONE("SteamGameServer_GetHSteamPipe"), NONE("SteamGameServer_GetHSteamUser"), NONE("SteamGameServer_BSecure"),
    NONE("SteamGameServer_GetSteamID"), NONE("SteamGameServer_Init"), NONE("SteamGameServer_InitSafe"),
    NONE("SteamGameServer_RunCallbacks"), NONE("SteamGameServer_Shutdown"), NONE("SteamGameServer"),
    NONE("SteamGameServerApps"), NONE("SteamGameServerHTTP"), NONE("SteamGameServerNetworking"),
    NONE("SteamGameServerStats"), NONE("SteamGameServerUtils"), NONE("SteamGameServerUGC"),
};
#undef NONE
} // namespace

ApiTable steamFallback() { return {fallback, std::size(fallback)}; }

bool loadSteamApi(const std::string &binDirectory, const std::string &processImage) {
    std::vector<fs::path> places;
    if (!binDirectory.empty()) places.push_back(binDirectory);
    if (!processImage.empty()) {
        const auto root = fs::path(processImage).parent_path();
        places.push_back(root);
        places.push_back(root / "bin");
    }
    std::error_code ec;
    for (const auto &place : places) {
        const auto dll = place / "steam_api.dll";
        if (!fs::is_regular_file(dll, ec)) continue;
        if (!setUpClient(processImage)) return false;
        const auto module = x86bp_load(dll.c_str());
        if (!module) {
            log("cannot load " + dll.string() + ": " + x86bp_error());
            return false;
        }
        auto init = x86bp_proc(module, "SteamAPI_InitSafe", 0);
        if (!init) init = x86bp_proc(module, "SteamAPI_Init", 0);
        const bool started = init && (call(init, X86B_CDECL, X86B_RET_U32, {}).u32 & 0xff);
        log("guest Steam: " + dll.string() + " through lsteamclient" + (started ? "" : "; SteamAPI_Init failed"));
        return true;
    }
    return false;
}

} // namespace pe
