// libsteam_api.dylib for test stages: offline, never reaches the Steam client.
//
// The engine's own libsteam_api (stub_steam/) loads steamclient from the Steam install, so a
// test run registered with the user's running Steam client as Half-Life 2 (AppID 220) or the
// mod (243730), and Steam Cloud then synced the stage's config.cfg. This library exports the
// same functions with nothing behind them: every init fails, every interface is NULL, and
// nothing is loaded or connected. stage_native.py installs it in every stage it builds and
// run_native.py refuses to start a stage whose libsteam_api lacks x86b_offline_steam.
#include <cstddef>
#include <cstdint>
#include <cstring>

#define S_API extern "C" __attribute__((visibility("default")))

// Marker run_native.py checks for.
S_API int x86b_offline_steam() { return 1; }

S_API void *g_pSteamClientGameServer = nullptr;

// Init entry points: Steam is not running.
S_API bool SteamAPI_InitSafe() { return false; }
S_API bool SteamInternal_SteamAPI_Init(const char *, char *err) {
    if (err) strcpy(err, "offline test stage");
    return false;
}
S_API int SteamAPI_InitFlat(char *err) { // ESteamAPIInitResult: 1 = failed
    if (err) strcpy(err, "offline test stage");
    return 1;
}
S_API bool SteamInternal_GameServer_Init_V2(uint32_t, uint16_t, uint16_t, int, const char *, const char *, char *err) {
    if (err) strcpy(err, "offline test stage");
    return false;
}
S_API bool SteamGameServer_InitSafe(uint32_t, uint16_t, uint16_t, uint16_t, int, const char *) { return false; }
S_API bool SteamAPI_IsSteamRunning() { return false; }
S_API bool SteamAPI_RestartAppIfNecessary(uint32_t) { return false; }
S_API const char *SteamAPI_GetSteamInstallPath() { return ""; }

// Shutdown and frame calls: nothing to do.
S_API void SteamAPI_Shutdown() {}
S_API void SteamGameServer_Shutdown() {}
S_API void SteamAPI_RunCallbacks() {}
S_API void SteamGameServer_RunCallbacks() {}
S_API void Steam_RunCallbacks(int, bool) {}
S_API void SteamAPI_ReleaseCurrentThreadMemory() {}
S_API void SteamAPI_ManualDispatch_Init() {}
S_API void SteamAPI_ManualDispatch_RunFrame(int) {}
S_API bool SteamAPI_ManualDispatch_GetNextCallback(int, void *) { return false; }
S_API void SteamAPI_ManualDispatch_FreeLastCallback(int) {}
S_API bool SteamAPI_ManualDispatch_GetAPICallResult(int, uint64_t, void *, int, int, bool *failed) {
    if (failed) *failed = true;
    return false;
}

// Callbacks register into nothing.
S_API void SteamAPI_RegisterCallback(void *, int) {}
S_API void SteamAPI_UnregisterCallback(void *) {}
S_API void SteamAPI_RegisterCallResult(void *, uint64_t) {}
S_API void SteamAPI_UnregisterCallResult(void *, uint64_t) {}

// Handles and interfaces: none.
S_API int SteamAPI_GetHSteamPipe() { return 0; }
S_API int SteamAPI_GetHSteamUser() { return 0; }
S_API int GetHSteamPipe() { return 0; }
S_API int GetHSteamUser() { return 0; }
S_API int SteamGameServer_GetHSteamPipe() { return 0; }
S_API int SteamGameServer_GetHSteamUser() { return 0; }
S_API int Steam_GetHSteamUserCurrent() { return 0; }
S_API uint32_t SteamGameServer_GetIPCCallCount() { return 0; }
S_API void *SteamInternal_CreateInterface(const char *) { return nullptr; }
S_API void *SteamInternal_FindOrCreateUserInterface(int, const char *) { return nullptr; }
S_API void *SteamInternal_FindOrCreateGameServerInterface(int, const char *) { return nullptr; }
S_API void Steam_RegisterInterfaceFuncs(void *) {}

// SteamClient(), SteamUser() ... read the pointer slot this returns: always NULL here.
S_API void *SteamInternal_ContextInit(void *data) {
    struct Context {
        void (*init)(void *);
        uintptr_t counter;
        void *ptr;
    };
    auto *c = static_cast<Context *>(data);
    c->ptr = nullptr;
    return &c->ptr;
}

// Crash reporting hooks.
S_API void SteamAPI_SetTryCatchCallbacks(bool) {}
S_API void SteamAPI_SetBreakpadAppID(uint32_t) {}
S_API void SteamAPI_SetMiniDumpComment(const char *) {}
S_API void SteamAPI_UseBreakpadCrashHandler(const char *, const char *, const char *, bool, void *, void *) {}
S_API void SteamAPI_WriteMiniDump(uint32_t, void *, uint32_t) {}
