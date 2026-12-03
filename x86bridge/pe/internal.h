#pragma once
#include "x86bridge_pe.h"

#include <array>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace pe {
constexpr size_t HostPage = 0x4000;
constexpr size_t SlotCount = 1024;
constexpr uint32_t Invalid = UINT32_MAX;

template<class T> T *guest(x86b_gptr address) {
    return static_cast<T *>(x86b_host(address));
}
template<class T> T &at(x86b_gptr address, size_t offset) {
    return *guest<T>(address + offset);
}
inline auto arg(x86b_thread *thread, unsigned index) { return x86b_arg(thread, index); }

struct Slot {
    bool used = false;
    x86b_gptr destructor = 0;
};
struct Thread {
    x86b_thread *core = nullptr;
    x86b_gptr teb = 0;
    x86b_gptr staticTls = 0;
    x86b_gptr tlsExpansion = 0;
    x86b_gptr socketScratch = 0;
    x86b_gptr crtScratch = 0;
    std::array<x86b_gptr, SlotCount> fls{};
};
struct Symbol {
    std::string name;
    unsigned ordinal = 0;
    x86b_gptr address = 0;
    std::string forwarder;
};
struct Import {
    std::string dll;
    Symbol symbol;
    x86bp_binding binding = X86BP_MISSING;
    x86b_gptr delayModule = 0;
    bool delayed = false;
};
struct Module {
    x86b_gptr base = 0;
    size_t size = 0;
    std::string name;
    std::filesystem::path path;
    x86b_gptr entry = 0;
    x86b_gptr ldr = 0;
    x86b_gptr tlsTemplate = 0;
    uint32_t tlsBytes = 0;
    uint32_t tlsZero = 0;
    uint32_t tlsIndex = Invalid;
    unsigned refs = 1;
    bool attached = false;
    bool disableThreadCalls = false;
    bool builtin = false;
    bool pinned = false;
    bool loading = false;
    bool executable = false;
    std::vector<uint32_t> pages;
    std::vector<x86b_gptr> callbacks;
    std::vector<x86b_gptr> dependencies;
    std::vector<Symbol> exports;
    std::vector<Import> imports;
};

extern std::recursive_mutex loaderLock;
extern std::vector<std::unique_ptr<Module>> modules;
extern std::vector<Thread *> threads;
extern std::array<Slot, SlotCount> tlsSlots, flsSlots;
extern std::string binDirectory, executable, commandLine;
extern std::filesystem::path currentDirectory;
extern x86b_gptr peb, mainModule;
extern bool inspectOnly;

void log(const std::string &message);
void error(const std::string &message);
// Runs the embedder's exit hook, which must not return.
[[noreturn]] void exitProcess(uint32_t code);
// Log the return addresses found on the calling thread's guest stack.
void logGuestStack();
// Up to `max` return addresses from the calling thread's guest stack.
unsigned captureGuestStack(uint32_t *out, unsigned max);
// "module.dll+0x1234" with the nearest export, or the bare address.
std::string describeAddress(x86b_gptr address);
std::string moduleName(std::string_view name);
std::filesystem::path hostPath(std::string_view name);
std::string windowsPath(const std::filesystem::path &path);
std::string readA(x86b_gptr pointer);
std::string readW(x86b_gptr pointer);
std::u16string wide(std::string_view string);
x86b_gptr copyA(std::string_view string);
x86b_gptr copyW(std::string_view string);
x86b_gptr allocate(size_t bytes);
x86b_gptr mapAligned(size_t bytes, int protection);
void release(x86b_gptr pointer);
uint32_t lastError(x86b_thread *thread);
void lastError(x86b_thread *thread, uint32_t code);
uint32_t slotAlloc(bool fls, x86b_gptr destructor = 0);
bool slotFree(bool fls, uint32_t index);
bool slotSet(x86b_thread *thread, bool fls, uint32_t index, x86b_gptr value);
bool slotGet(x86b_thread *thread, bool fls, uint32_t index, x86b_gptr &value);
Module *find(x86b_gptr base);
Module *find(std::string_view name);
Module *containing(x86b_gptr address);
Module *acquire(std::string_view name);
bool unload(Module &module);
bool loadImage(Module &module);
bool bindImports(Module &module);
bool protectImage(Module &module);
void rebuildLists();
x86b_gptr exportAddress(Module &module, const char *name, unsigned ordinal,
                        x86bp_binding &binding, unsigned depth = 0);

using Handler = uint32_t (*)(x86b_thread *, const struct Api &);
struct Api {
    const char *name;
    unsigned ordinal;
    uint8_t words;
    x86b_conv convention;
    Handler handler;
    uint32_t failure = 0;
    uint32_t error = 120;
    x86b_ret result = X86B_RET_U32;
};
struct ApiTable { const Api *data; size_t size; };
ApiTable win32Table(std::string_view dll);
x86b_gptr win32Data(std::string_view dll, std::string_view name);
ApiTable sourceTable(std::string_view dll);
x86b_gptr sourceData(std::string_view dll, std::string_view name);
bool builtin(std::string_view dll);
bool isDataImport(std::string_view name);
bool createStubImage(Module &module);
void clearShim();
void clearSource();
// steam.cpp: the guest's steam_api.dll (Steam running, offline user; docs/guest-steam.md).
ApiTable steamTable();
void clearSteam();
uint32_t raiseException(x86b_thread *, const Api &);
uint32_t rtlUnwind(x86b_thread *, const Api &);
bool installSeh();
void clearSeh();
uint32_t vectoredException(x86b_thread *, const Api &);
bool installThreadShim();
void abandonThreadMutexes();
x86b_gptr getUnhandledFilter();

x86b_value call(x86b_gptr fn, x86b_conv conv, x86b_ret result,
                std::initializer_list<uint32_t> words, x86b_gptr self = 0);
} // namespace pe

namespace pe {
x86b_gptr heapAlloc(size_t size, bool clear = false);
x86b_gptr heapRealloc(x86b_gptr pointer, size_t size, bool clear = false, bool inPlace = false);
bool heapFree(x86b_gptr pointer);
size_t heapSize(x86b_gptr pointer);
// X86B_HEAP_DEBUG: what the heap knows about an address, for fault reports.
std::string heapDescribe(x86b_gptr address);
uint32_t createEvent(bool manual, bool signaled);
bool setEvent(uint32_t handle, bool signaled);
uint32_t waitObjects(const uint32_t *handles, size_t count, bool all, uint32_t timeout);
bool closeHandle(uint32_t handle);
uint32_t createGuestThread(x86b_gptr fn, uint32_t parameter, uint32_t flags, x86b_gptr tid);
double elapsed();
std::string guestFormat(x86b_thread *thread, unsigned first, bool windowsPrintf = false);
} // namespace pe
