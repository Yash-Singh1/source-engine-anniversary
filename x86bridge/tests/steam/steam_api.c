/* A mod-style steam_api.dll for the Steam test: it finds steamclient.dll as Valve's
 * steam_api.dll does (HKCU\Software\Valve\Steam\ActiveProcess, a SteamPID that is running),
 * and calls lsteamclient through the Windows ABI: MSVC vtables, thiscall, a CSteamID through a
 * hidden return pointer, uint64 in edx:eax, a callback in the Windows layout. The engine's
 * tests call steam_chain and compare what comes back with the fake steamclient.dylib's values. */
#include <windows.h>
#include <shellapi.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef void *(__cdecl *CreateInterfaceFn)(const char *, int *);
typedef int8_t (__cdecl *BGetCallbackFn)(int32_t, void *, int32_t *);
typedef int8_t (__cdecl *FreeLastCallbackFn)(int32_t);

typedef struct { void **vtable; } Object;
#define SLOT(object, n) ((object)->vtable[n])

/* The Windows layouts (pack 8). */
typedef struct {
    int32_t user;
    int32_t callback;
    uint8_t *param;
    int32_t size;
} CallbackMsg;
typedef struct {
    uint32_t appId;
    uint64_t orderId;
    uint8_t authorized;
} MicroTxnAuthorizationResponse;
_Static_assert(sizeof(MicroTxnAuthorizationResponse) == 24 && offsetof(MicroTxnAuthorizationResponse, orderId) == 8,
               "the Windows layout");

struct results {
    int32_t step;          /* the first failed step, 0 when all passed */
    int32_t pipe, user;
    int32_t loggedOn;
    uint64_t steamId;
    uint32_t appId;
    uint64_t query;
    int32_t callback, callbackSize;
    uint32_t callbackAppId;
    uint64_t orderId;
    int32_t authorized;
    int32_t freed;
    int32_t launch;        /* ShellExecute of steam://run/243730: > 32 would mean it started */
    int32_t vtableInClient; /* ISteamClient's vtable lies in steamclient.dll, as on Windows */
    char clientDll[260];
};
_Static_assert(sizeof(struct results) == 344, "wine_tests.cpp's Results");

static HMODULE client;

__declspec(dllexport) int32_t __cdecl steam_chain(struct results *out)
{
    HKEY key;
    DWORD type, size = sizeof(out->clientDll), pid = 0;
    CreateInterfaceFn create;
    BGetCallbackFn getCallback;
    FreeLastCallbackFn freeCallback;
    Object *steamClient, *user, *utils, *ugc;
    CallbackMsg message;
    int32_t call = 0;
    HANDLE process;

    memset(out, 0, sizeof(*out));
    out->step = 1;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", 0, KEY_READ, &key)) return 0;
    if (RegQueryValueExA(key, "SteamClientDll", NULL, &type, (BYTE *)out->clientDll, &size) || type != REG_SZ) return 0;
    size = sizeof(pid);
    out->step = 2;
    if (RegQueryValueExA(key, "pid", NULL, &type, (BYTE *)&pid, &size) || type != REG_DWORD) return 0;
    RegCloseKey(key);
    out->step = 3;
    if (!(process = OpenProcess(SYNCHRONIZE, FALSE, pid))) return 0;
    CloseHandle(process);
    out->step = 4;
    if (!client && !(client = LoadLibraryExA(out->clientDll, NULL, LOAD_WITH_ALTERED_SEARCH_PATH))) return 0;
    create = (CreateInterfaceFn)GetProcAddress(client, "CreateInterface");
    getCallback = (BGetCallbackFn)GetProcAddress(client, "Steam_BGetCallback");
    freeCallback = (FreeLastCallbackFn)GetProcAddress(client, "Steam_FreeLastCallback");
    out->step = 5;
    if (!create || !getCallback || !freeCallback || !(steamClient = create("SteamClient017", NULL))) return 0;
    {
        const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const char *)client + ((const IMAGE_DOS_HEADER *)client)->e_lfanew);
        const char *vtable = (const char *)steamClient->vtable;
        out->vtableInClient = vtable >= (const char *)client && vtable < (const char *)client + nt->OptionalHeader.SizeOfImage;
    }

    /* ISteamClient017: CreateSteamPipe 0, ConnectToGlobalUser 2, GetISteamUser 5,
     * GetISteamUtils 9, GetISteamUGC 26. */
    out->pipe = ((int32_t (__thiscall *)(Object *))SLOT(steamClient, 0))(steamClient);
    out->user = ((int32_t (__thiscall *)(Object *, int32_t))SLOT(steamClient, 2))(steamClient, out->pipe);
    user = ((Object *(__thiscall *)(Object *, int32_t, int32_t, const char *))SLOT(steamClient, 5))(
        steamClient, out->user, out->pipe, "SteamUser017");
    utils = ((Object *(__thiscall *)(Object *, int32_t, const char *))SLOT(steamClient, 9))(
        steamClient, out->pipe, "SteamUtils007");
    ugc = ((Object *(__thiscall *)(Object *, int32_t, int32_t, const char *))SLOT(steamClient, 26))(
        steamClient, out->user, out->pipe, "STEAMUGC_INTERFACE_VERSION002");
    out->step = 6;
    if (!user || !utils || !ugc) return 0;

    /* ISteamUser017: BLoggedOn 1, GetSteamID 2 (CSteamID through a hidden pointer, callee pops it). */
    out->loggedOn = ((int8_t (__thiscall *)(Object *))SLOT(user, 1))(user);
    ((uint64_t *(__thiscall *)(Object *, uint64_t *))SLOT(user, 2))(user, &out->steamId);
    /* ISteamUtils007: GetAppID 9. */
    out->appId = ((uint32_t (__thiscall *)(Object *))SLOT(utils, 9))(utils);
    /* STEAMUGC_INTERFACE_VERSION002: CreateQueryAllUGCRequest 1, a UGCQueryHandle_t in edx:eax. */
    out->query = ((uint64_t (__thiscall *)(Object *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t))SLOT(ugc, 1))(
        ugc, 1, 2, 243730, 243730, 3);

    out->step = 7;
    if (!getCallback(out->pipe, &message, &call)) return 0;
    out->callback = message.callback;
    out->callbackSize = message.size;
    if (message.size >= (int32_t)sizeof(MicroTxnAuthorizationResponse)) {
        const MicroTxnAuthorizationResponse *response = (const MicroTxnAuthorizationResponse *)message.param;
        out->callbackAppId = response->appId;
        out->orderId = response->orderId;
        out->authorized = response->authorized;
    }
    out->freed = freeCallback(out->pipe);

    /* SteamAPI_RestartAppIfNecessary's way to start Steam: the prefix has no handler for it. */
    out->launch = (int32_t)(INT_PTR)ShellExecuteW(NULL, L"open", L"steam://run/243730", NULL, NULL, SW_SHOWNORMAL);
    out->step = 0;
    return 1;
}

/* What a mod imports from steam_api.dll; the test reaches the chain through steam_chain.
 * The loader starts Steam here before any game DLL, as engine.dll does: steam_started counts it. */
static int32_t started;
__declspec(dllexport) int8_t __cdecl SteamAPI_Init(void) { started++; return 1; }
__declspec(dllexport) int32_t __cdecl steam_started(void) { return started; }
