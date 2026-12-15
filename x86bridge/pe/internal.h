#pragma once
#include "x86bridge_pe.h"

#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace pe {
constexpr uint32_t Invalid = UINT32_MAX;

template<class T> T *guest(x86b_gptr address) {
    return static_cast<T *>(x86b_host(address));
}
template<class T> T &at(x86b_gptr address, size_t offset) {
    return *guest<T>(address + offset);
}
inline uint32_t arg(x86b_thread *thread, unsigned index) { return x86b_arg(thread, index); }

void log(const std::string &message);
std::u16string widen(std::string_view text);
// "Z:\..." for a host path: Wine maps Z: to the host root.
std::string windowsPath(std::string_view path);
// interruptible: the caller holds nothing the thread's end would leave held (x86b_call_interruptible).
x86b_value call(x86b_gptr fn, x86b_conv conv, x86b_ret result, std::initializer_list<uint32_t> words,
                x86b_gptr self = 0, bool interruptible = false);

// The guest process heap.
x86b_gptr heapAlloc(size_t size, bool clear = false);
x86b_gptr heapRealloc(x86b_gptr pointer, size_t size);
bool heapFree(x86b_gptr pointer);
size_t heapSize(x86b_gptr pointer);
// Strings on the guest heap, and back.
x86b_gptr copyA(std::string_view text);
x86b_gptr copyW(std::string_view text);
std::string readA(x86b_gptr pointer);

// An export of a system DLL, loaded on first use (0 if missing), and a stdcall to one of
// kernel32's.
x86b_gptr win32(const char *dll, const char *name);
uint32_t kernel32(const char *name, std::initializer_list<uint32_t> words);

// The base of the loaded module holding an address (0 if none), and its size.
x86b_gptr moduleOf(x86b_gptr address, uint32_t *size = nullptr, x86b_gptr *entry = nullptr);
// "module.dll+0x1234", or the bare address.
std::string describeAddress(x86b_gptr address);
// Seconds since the bridge started.
double elapsed();

// Functions of the modules the engine provides (tier0, vstdlib, steam_api without Steam): host handlers
// behind guest stubs, in DLLs that builtin.cpp generates.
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
ApiTable sourceTable(std::string_view dll);
ApiTable steamFallback();
// The data exports of a source module, and their contents once loaded.
std::vector<const char *> sourceData(std::string_view dll);
bool initSourceData(std::string_view name, x86b_gptr address);

// A generated i386 DLL: function exports jump through slots the host fills, and data exports
// of DataSize bytes each, zeroed.
constexpr uint32_t DataSize = 4096;
struct Builtin {
    x86b_gptr base = 0;
    std::vector<x86b_gptr> slots; // per function, the slot to fill
    std::vector<x86b_gptr> data;  // per data export
};
// Writes bytes to path unless it already holds them; a rename never changes a file another
// process has mapped.
bool store(const std::filesystem::path &path, const std::vector<uint8_t> &bytes);
void setStubDirectory(const std::string &directory);
bool loadBuiltin(const std::string &dll, const std::vector<std::string> &functions,
                 const std::vector<const char *> &data, Builtin &out);
// tier0, vstdlib, steam_api and discord-rpc, before any mod DLL.
bool loadSourceModules(const std::string &binDirectory, const std::string &processImage);
// The game's own steam_api.dll, set up to reach Steam through lsteamclient (steamclient.cpp);
// false if the game has none, and the guest gets steamFallback().
bool loadSteamApi(const std::string &binDirectory, const std::string &processImage);
} // namespace pe
