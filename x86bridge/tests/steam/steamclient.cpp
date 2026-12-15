// A stand-in for Steam for Mac's steamclient.dylib, for tests only: lsteamclient's Unix half
// loads it from STEAM_COMPAT_CLIENT_INSTALL_PATH, so a test reaches the whole guest Steam path
// (steam_api.dll, lsteamclient's steamclient.dll, its Unix half) without the real client.
//
// It answers as a client whose user is logged on: SteamClient0xx with a pipe and a user,
// SteamUser, SteamUtils and SteamUGC of any version, and one callback per pipe, a
// MicroTxnAuthorizationResponse_t in the macOS layout (#pragma pack(4): the order ID at 4,
// 16 bytes; Windows has it at 8, 24 bytes). Methods are Itanium vtable slots in the
// Steamworks headers' order; any slot it does not implement returns 0 and is logged, as is
// every call, on stderr ("fake steamclient: ...").
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#define EXPORT extern "C" __attribute__((visibility("default")))

namespace {
constexpr int32_t Pipe = 7, User = 3;
constexpr uint64_t SteamId = 0x0110000100abcdefull;
constexpr uint32_t AppId = 243730;
constexpr uint64_t QueryHandle = 0x1122334455667788ull, OrderId = 0x0123456789abcdefull;
constexpr int Slots = 96;

std::mutex lock;
std::set<int32_t> pipes, delivered;

void say(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    fprintf(stderr, "fake steamclient: %s\n", text);
}

struct Object {
    void **vtable;
    std::string version;
};

template<int N> uint64_t unimplemented(Object *self) {
    say("%s slot %d is not implemented, returns 0", self->version.c_str(), N);
    return 0;
}

template<int... N> void fill(void **table, std::integer_sequence<int, N...>) {
    ((table[N] = reinterpret_cast<void *>(&unimplemented<N>)), ...);
}

Object *make(const std::string &version, const std::vector<std::pair<int, void *>> &methods) {
    auto **table = new void *[Slots];
    fill(table, std::make_integer_sequence<int, Slots>());
    for (const auto &[slot, function] : methods) table[slot] = function;
    return new Object{table, version};
}

bool prefix(const char *text, const char *start) { return text && !strncmp(text, start, strlen(start)); }

// ISteamUser: GetHSteamUser, BLoggedOn, GetSteamID (CSteamID in x0: 8 trivially copyable bytes).
int32_t userHandle(Object *) { return User; }
bool loggedOn(Object *) { return true; }
uint64_t steamId(Object *self) {
    say("%s GetSteamID", self->version.c_str());
    return SteamId;
}

// ISteamUtils slot 9: GetAppID.
uint32_t appId(Object *self) {
    say("%s GetAppID", self->version.c_str());
    return AppId;
}

// ISteamUGC slot 1: CreateQueryAllUGCRequest(EUGCQuery, EUGCMatchingUGCType, AppId_t creator,
// AppId_t consumer, uint32 page); the handle only for the arguments the test passes.
uint64_t queryAll(Object *self, uint32_t query, uint32_t type, uint32_t creator, uint32_t consumer, uint32_t page) {
    say("%s CreateQueryAllUGCRequest(%u, %u, %u, %u, %u)", self->version.c_str(), query, type, creator, consumer, page);
    return query == 1 && type == 2 && creator == AppId && consumer == AppId && page == 3 ? QueryHandle : 0;
}

Object *interface(int32_t user, int32_t pipe, const char *version) {
    static std::mutex made;
    static std::set<std::pair<std::string, Object *>> objects;
    std::lock_guard guard(made);
    if (!pipes.count(pipe) || (user && user != User) || !version) {
        say("no interface %s for user %d on pipe %d", version ? version : "(null)", user, pipe);
        return nullptr;
    }
    for (const auto &[name, object] : objects)
        if (name == version) return object;
    Object *object = nullptr;
    if (prefix(version, "SteamUser"))
        object = make(version, {{0, (void *)&userHandle}, {1, (void *)&loggedOn}, {2, (void *)&steamId}});
    else if (prefix(version, "SteamUtils"))
        object = make(version, {{9, (void *)&appId}});
    else if (prefix(version, "STEAMUGC_INTERFACE_VERSION"))
        object = make(version, {{1, (void *)&queryAll}});
    else
        object = make(version, {});
    objects.insert({version, object});
    say("%s for user %d on pipe %d", version, user, pipe);
    return object;
}

// ISteamClient, in the layout of SteamClient017 and the versions before it, and from 018 on with
// GetISteamGameSearch at 19, which moves every later slot down by one.
int32_t createPipe(Object *) {
    std::lock_guard guard(lock);
    pipes.insert(Pipe);
    say("CreateSteamPipe -> %d", Pipe);
    return Pipe;
}
bool releasePipe(Object *, int32_t pipe) {
    std::lock_guard guard(lock);
    say("BReleaseSteamPipe(%d)", pipe);
    return pipes.erase(pipe) != 0;
}
int32_t connectUser(Object *, int32_t pipe) {
    std::lock_guard guard(lock);
    say("ConnectToGlobalUser(%d)", pipe);
    return pipes.count(pipe) ? User : 0;
}
void releaseUser(Object *, int32_t pipe, int32_t user) { say("ReleaseUser(%d, %d)", pipe, user); }
void *userInterface(Object *, int32_t user, int32_t pipe, const char *version) {
    return interface(user, pipe, version);
}
void *pipeInterface(Object *, int32_t pipe, const char *version) { return interface(0, pipe, version); }
uint32_t ipcCalls(Object *) { return 1; }
void warningHook(Object *, void *) {}
bool shutdownIfClosed(Object *) { return false; }

void runFrame(Object *) {}

Object *client(const char *version) {
    static Object *objects[64];
    const int number = atoi(version + strlen("SteamClient"));
    if (number < 12 || number >= 64) return nullptr;
    std::lock_guard guard(lock);
    if (!objects[number]) {
        const int s = number >= 18;
        std::vector<std::pair<int, void *>> methods = {
            {0, (void *)&createPipe}, {1, (void *)&releasePipe}, {2, (void *)&connectUser}, {4, (void *)&releaseUser},
            {9, (void *)&pipeInterface}, {19 + s, (void *)&runFrame}, {20 + s, (void *)&ipcCalls},
            {21 + s, (void *)&warningHook}, {22 + s, (void *)&shutdownIfClosed}, {31 + s, (void *)&warningHook},
            {32 + s, (void *)&warningHook}, {33 + s, (void *)&warningHook}};
        // GetISteamUser .. GetISteamScreenshots, GetISteamGameSearch, GetISteamHTTP ..
        // GetISteamHTMLSurface, GetISteamInventory .. GetISteamParties.
        for (int slot : {5, 6, 8, 10, 11, 12, 13, 14, 15, 16, 17, 18}) methods.push_back({slot, (void *)&userInterface});
        if (s) methods.push_back({19, (void *)&userInterface});
        for (int slot = 23; slot <= 30; ++slot) methods.push_back({slot + s, (void *)&userInterface});
        for (int slot = 34; slot <= 36 + 2 * s; ++slot) methods.push_back({slot + s, (void *)&userInterface});
        objects[number] = make(version, methods);
    }
    return objects[number];
}

#pragma pack(push, 4)
struct CallbackMsg {
    int32_t user;
    int32_t callback;
    uint8_t *param;
    int32_t size;
};
struct MicroTxnAuthorizationResponse {
    uint32_t appId;
    uint64_t orderId;
    uint8_t authorized;
};
#pragma pack(pop)
static_assert(sizeof(MicroTxnAuthorizationResponse) == 16 && offsetof(MicroTxnAuthorizationResponse, orderId) == 4);
MicroTxnAuthorizationResponse response{AppId, OrderId, 1};
} // namespace

EXPORT int x86b_fake_steamclient() { return 1; }

EXPORT void *CreateInterface(const char *version, int *result) {
    void *object = prefix(version, "SteamClient") ? client(version) : nullptr;
    say("CreateInterface(%s) -> %s", version ? version : "(null)", object ? "object" : "NULL");
    if (result) *result = object ? 0 : 1;
    return object;
}

EXPORT bool Steam_BGetCallback(int32_t pipe, CallbackMsg *message, int32_t *call) {
    std::lock_guard guard(lock);
    if (!pipes.count(pipe) || delivered.count(pipe)) return false;
    delivered.insert(pipe);
    *message = {User, 152, reinterpret_cast<uint8_t *>(&response), int32_t(sizeof(response))};
    if (call) *call = 0;
    say("Steam_BGetCallback(%d) -> MicroTxnAuthorizationResponse_t, %zu bytes", pipe, sizeof(response));
    return true;
}

EXPORT bool Steam_FreeLastCallback(int32_t pipe) {
    say("Steam_FreeLastCallback(%d)", pipe);
    return true;
}

EXPORT bool Steam_GetAPICallResult(int32_t, uint64_t, void *, int, int, bool *failed) {
    if (failed) *failed = true;
    return false;
}

EXPORT void Steam_ReleaseThreadLocalMemory(int) {}
