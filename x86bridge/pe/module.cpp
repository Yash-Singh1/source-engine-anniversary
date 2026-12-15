// x86bp_*: Windows modules and the process heap in the guest window, through the guest's
// own kernel32 and ntdll (Wine's, started by libx86bwine).
#include "internal.h"
#include "x86bwine.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

namespace pe {
namespace {

std::string lastError;
void (*logHook)(const char *);
const auto startTime = std::chrono::steady_clock::now();

struct Functions {
    x86b_gptr peb, heap;
    x86b_gptr allocate, reallocate, release, size;
    x86b_gptr loadLibrary, freeLibrary, procAddress, moduleHandle;
} api;

std::mutex exportsLock;
std::map<std::pair<std::string, std::string>, x86b_gptr> exports;

// An export of a module the loader has mapped, without forwarders: ntdll's, before
// anything else can be called.
x86b_gptr ownExport(x86b_gptr module, const char *name) {
    const auto pe = at<uint32_t>(module, 0x3c);
    const auto directory = at<uint32_t>(module, pe + 0x78);
    if (!directory) return 0;
    const auto count = at<uint32_t>(module, directory + 0x18);
    const auto functions = at<uint32_t>(module, directory + 0x1c);
    const auto names = at<uint32_t>(module, directory + 0x20);
    const auto ordinals = at<uint32_t>(module, directory + 0x24);
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(guest<const char>(module + at<uint32_t>(module, names + 4 * i)), name) != 0) continue;
        const auto ordinal = at<uint16_t>(module, ordinals + 2 * i);
        return module + at<uint32_t>(module, functions + 4 * ordinal);
    }
    return 0;
}

uint32_t lastErrorCode() { return at<uint32_t>(x86b_get_fs_base(x86b_current_thread()), 0x34); }

void fail(const std::string &message) { lastError = message; }

void failWin32(const std::string &message) {
    char code[32];
    snprintf(code, sizeof(code), " (error %u)", lastErrorCode());
    fail(message + code);
}

// A guest UNICODE_STRING and its buffer, for ntdll.
x86b_gptr unicodeString(std::string_view text) {
    const auto wide = widen(text);
    const auto string = heapAlloc(8 + (wide.size() + 1) * 2);
    if (!string) return 0;
    at<uint16_t>(string, 0) = uint16_t(wide.size() * 2);
    at<uint16_t>(string, 2) = uint16_t(wide.size() * 2 + 2);
    at<uint32_t>(string, 4) = string + 8;
    std::memcpy(x86b_host(string + 8), wide.c_str(), (wide.size() + 1) * 2);
    return string;
}

// LdrLoadDll and LdrGetProcedureAddress: usable before kernel32's functions are known.
x86b_gptr systemExport(const char *dll, const char *name) {
    const auto ntdll = x86bwine_ntdll();
    const auto load = ownExport(ntdll, "LdrLoadDll");
    const auto getProcedure = ownExport(ntdll, "LdrGetProcedureAddress");
    const auto dllName = unicodeString(dll);
    const size_t length = strlen(name);
    const auto scratch = heapAlloc(16 + length + 1, true);
    x86b_gptr address = 0;
    if (load && getProcedure && dllName && scratch &&
        !call(load, X86B_STDCALL, X86B_RET_U32, {0, 0, dllName, scratch}).u32) {
        const auto module = at<uint32_t>(scratch, 0);
        // An ANSI_STRING at +4, its text at +16, the result at +12.
        at<uint16_t>(scratch, 4) = uint16_t(length);
        at<uint16_t>(scratch, 6) = uint16_t(length + 1);
        at<uint32_t>(scratch, 8) = scratch + 16;
        std::memcpy(x86b_host(scratch + 16), name, length + 1);
        if (!call(getProcedure, X86B_STDCALL, X86B_RET_U32, {module, scratch + 4, 0, scratch + 12}).u32)
            address = at<uint32_t>(scratch, 12);
    }
    heapFree(dllName);
    heapFree(scratch);
    return address;
}

} // namespace

void log(const std::string &message) {
    if (logHook) logHook(message.c_str());
    else fprintf(stderr, "x86bridge: %s\n", message.c_str());
}

std::u16string widen(std::string_view text) {
    std::u16string result;
    for (size_t i = 0; i < text.size();) {
        uint32_t c = uint8_t(text[i++]);
        int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (extra) c &= 0x3f >> extra;
        while (extra-- > 0 && i < text.size()) c = (c << 6) | (uint8_t(text[i++]) & 0x3f);
        if (c >= 0x10000) {
            c -= 0x10000;
            result += char16_t(0xd800 + (c >> 10));
            result += char16_t(0xdc00 + (c & 0x3ff));
        } else {
            result += char16_t(c);
        }
    }
    return result;
}

std::string windowsPath(std::string_view path) {
    std::string result = "Z:";
    result += path;
    for (auto &c : result)
        if (c == '/') c = '\\';
    return result;
}

x86b_value call(x86b_gptr fn, x86b_conv conv, x86b_ret result, std::initializer_list<uint32_t> words,
                x86b_gptr self, bool interruptible) {
    const x86b_call_desc desc{conv, result, self, 0, 0, words.begin(), uint32_t(words.size())};
    return interruptible ? x86b_call_interruptible(fn, &desc) : x86b_call(fn, &desc);
}

// Every block keeps this many bytes after the requested size. On Windows a mod's block is
// followed by heap slack or the next block's header, so a mod that writes a few bytes past an
// allocation goes on; in Wine's heap the same write lands in the next block's header and
// corrupts the heap. Mapbase's Mapbase_GetChapterMaps copies each chapter name with
// sizeof(MODCHAPTER) (68) into a 64-byte field, 4 bytes past a full CUtlVector.
constexpr size_t BlockSlack = 8;

x86b_gptr heapAlloc(size_t size, bool clear) {
    constexpr uint32_t HeapZeroMemory = 8;
    return call(api.allocate, X86B_STDCALL, X86B_RET_U32,
                {api.heap, clear ? HeapZeroMemory : 0, uint32_t(size + BlockSlack)}).u32;
}

x86b_gptr heapRealloc(x86b_gptr pointer, size_t size) {
    if (!pointer) return heapAlloc(size);
    return call(api.reallocate, X86B_STDCALL, X86B_RET_U32, {api.heap, 0, pointer, uint32_t(size + BlockSlack)}).u32;
}

bool heapFree(x86b_gptr pointer) {
    return call(api.release, X86B_STDCALL, X86B_RET_U32, {api.heap, 0, pointer}).u32 & 0xff;
}

size_t heapSize(x86b_gptr pointer) {
    if (!pointer) return Invalid;
    const uint32_t size = call(api.size, X86B_STDCALL, X86B_RET_U32, {api.heap, 0, pointer}).u32;
    return size == UINT32_MAX || size < BlockSlack ? Invalid : size - BlockSlack;
}

x86b_gptr copyW(std::string_view text) {
    const auto wide = widen(text);
    const auto string = heapAlloc((wide.size() + 1) * 2);
    if (!string) return 0;
    std::memcpy(x86b_host(string), wide.c_str(), (wide.size() + 1) * 2);
    return string;
}

x86b_gptr copyA(std::string_view text) {
    const auto string = heapAlloc(text.size() + 1);
    if (!string) return 0;
    std::memcpy(x86b_host(string), text.data(), text.size());
    guest<char>(string)[text.size()] = 0;
    return string;
}

std::string readA(x86b_gptr pointer) { return pointer ? guest<const char>(pointer) : ""; }

x86b_gptr win32(const char *dll, const char *name) {
    std::lock_guard lock(exportsLock);
    auto &address = exports[{dll, name}];
    if (!address) address = systemExport(dll, name);
    return address;
}

uint32_t kernel32(const char *name, std::initializer_list<uint32_t> words) {
    const auto function = win32("kernel32.dll", name);
    if (!function) {
        log(std::string("kernel32 has no ") + name);
        return 0;
    }
    return call(function, X86B_STDCALL, X86B_RET_U32, words).u32;
}

// From the loader's module list (PEB_LDR_DATA in the guest): no guest code runs, so this
// also serves fault reports.
x86b_gptr moduleOf(x86b_gptr address, uint32_t *size, x86b_gptr *entryOut) {
    const auto ldr = api.peb ? at<uint32_t>(api.peb, 0x0c) : 0;
    if (!ldr) return 0;
    const x86b_gptr head = ldr + 0x0c; // InLoadOrderModuleList
    unsigned guard = 0;
    for (x86b_gptr entry = at<uint32_t>(head, 0); entry && entry != head && guard < 4096;
         entry = at<uint32_t>(entry, 0), ++guard) {
        const auto base = at<uint32_t>(entry, 0x18), length = at<uint32_t>(entry, 0x20);
        if (address - base >= length) continue;
        if (size) *size = length;
        if (entryOut) *entryOut = entry;
        return base;
    }
    return 0;
}

std::string describeAddress(x86b_gptr address) {
    char text[192];
    if (!x86bp_describe(address, text, sizeof(text))) snprintf(text, sizeof(text), "0x%08x", address);
    return text;
}

double elapsed() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count(); }

} // namespace pe

namespace {

// A new prefix is a copy of the template made at build time (wine/prefix.cpp): wineboot
// cannot run in an embedded process. Copied under a temporary name, then renamed, so a
// prefix is never half made.
bool makePrefix() {
    namespace fs = std::filesystem;
    const char *prefix = getenv("WINEPREFIX");
    const char *directory = x86bwine_directory();
    std::error_code ec;
    if (!prefix || !*prefix || !directory || fs::exists(prefix, ec)) return true;
    const fs::path source = fs::path(directory) / "prefix";
    if (!fs::exists(source / "system.reg", ec)) return true; // building the template
    const fs::path target(prefix);
    const fs::path temporary = target.parent_path() / (target.filename().string() + ".new-" + std::to_string(getpid()));
    fs::create_directories(target.parent_path(), ec);
    fs::copy(source, temporary, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
    if (!ec) fs::rename(temporary, target, ec);
    if (ec) {
        fs::remove_all(temporary, ec);
        return fs::exists(target / "system.reg", ec); // another process made it meanwhile
    }
    return true;
}

} // namespace

using namespace pe;

extern "C" {

void x86bp_shutdown(void) {
    if (!api.heap) return;
    // Not through logHook: at process exit the engine's console may be gone.
    const int threads = x86bwine_shutdown();
    if (threads >= 0) fprintf(stderr, "x86bridge: guest process detach done (%d guest threads ended first)\n", threads);
}

int x86bp_init(const x86bp_config *config) {
    if (api.heap) {
        fail("already started");
        return -1;
    }
    if (!config || !config->main_image) {
        fail("no main image");
        return -1;
    }
    logHook = config->log;
    std::vector<char *> argv{const_cast<char *>(config->main_image)};
    for (unsigned i = 0; i < config->argument_count; ++i) argv.push_back(const_cast<char *>(config->arguments[i]));
    if (!makePrefix()) {
        fail(std::string("cannot make the Wine prefix ") + getenv("WINEPREFIX"));
        return -1;
    }
    std::error_code ec;
    const auto image = config->process_image ? std::filesystem::absolute(config->process_image, ec).string() : std::string();
    if (x86bwine_start(int(argv.size()), argv.data(), image.empty() ? nullptr : image.c_str(),
                       config->message_box) != 0) {
        fail("cannot start Wine");
        return -1;
    }

    // ntdll's heap functions first: the lookups below need the heap for their strings.
    const auto ntdll = x86bwine_ntdll();
    api.peb = at<uint32_t>(x86b_get_fs_base(x86b_current_thread()), 0x30);
    api.heap = at<uint32_t>(api.peb, 0x18);
    api.allocate = ownExport(ntdll, "RtlAllocateHeap");
    api.reallocate = ownExport(ntdll, "RtlReAllocateHeap");
    api.release = ownExport(ntdll, "RtlFreeHeap");
    api.size = ownExport(ntdll, "RtlSizeHeap");
    if (!api.heap || !api.allocate || !api.reallocate || !api.release || !api.size) {
        fail("the guest's ntdll lacks a heap function");
        return -1;
    }
    api.loadLibrary = win32("kernel32.dll", "LoadLibraryExW");
    api.freeLibrary = win32("kernel32.dll", "FreeLibrary");
    api.procAddress = win32("kernel32.dll", "GetProcAddress");
    api.moduleHandle = win32("kernel32.dll", "GetModuleHandleW");
    if (!api.loadLibrary || !api.freeLibrary || !api.procAddress || !api.moduleHandle) {
        fail("the guest's kernel32 lacks a loader function");
        return -1;
    }
    x86b_set_symbolizer(x86bp_describe);

    const auto setDirectory = [](const char *function, const char *path) {
        const auto string = copyW(windowsPath(path));
        const bool ok = string && kernel32(function, {string});
        heapFree(string);
        return ok;
    };
    if (config->bin_directory && !setDirectory("SetDllDirectoryW", config->bin_directory)) {
        failWin32(std::string("cannot search ") + config->bin_directory);
        return -1;
    }
    if (config->current_directory && !setDirectory("SetCurrentDirectoryW", config->current_directory)) {
        failWin32(std::string("cannot change to ") + config->current_directory);
        return -1;
    }
    if (config->stub_directory) {
        setStubDirectory(config->stub_directory);
        if (!loadSourceModules(config->bin_directory ? config->bin_directory : "", image)) {
            fail("cannot load the modules the engine provides");
            return -1;
        }
    }
    return 0;
}

x86b_gptr x86bp_load(const char *path) {
    constexpr uint32_t LoadWithAlteredSearchPath = 8;
    if (!path) return 0;
    const auto name = copyW(path[0] == '/' ? windowsPath(path) : std::string(path));
    const x86b_gptr module = name ? call(api.loadLibrary, X86B_STDCALL, X86B_RET_U32,
                                         {name, 0, path[0] == '/' ? LoadWithAlteredSearchPath : 0}).u32 : 0;
    if (!module) failWin32(std::string("cannot load ") + path);
    heapFree(name);
    return module;
}

int x86bp_free(x86b_gptr module) {
    if (call(api.freeLibrary, X86B_STDCALL, X86B_RET_U32, {module}).u32) return 1;
    failWin32("FreeLibrary failed");
    return 0;
}

x86b_gptr x86bp_proc(x86b_gptr module, const char *name, unsigned ordinal) {
    const auto string = name ? copyA(name) : ordinal;
    const x86b_gptr address = string ? call(api.procAddress, X86B_STDCALL, X86B_RET_U32, {module, string}).u32 : 0;
    if (name) heapFree(string);
    if (!address) failWin32(name ? std::string("no export ") + name : "no export #" + std::to_string(ordinal));
    return address;
}

x86b_gptr x86bp_module(const char *name) {
    const auto string = copyW(name);
    const x86b_gptr module = string ? call(api.moduleHandle, X86B_STDCALL, X86B_RET_U32, {string}).u32 : 0;
    heapFree(string);
    return module;
}

const char *x86bp_error(void) { return lastError.c_str(); }

int x86bp_describe(x86b_gptr address, char *out, size_t size) {
    x86b_gptr entry = 0;
    if (!moduleOf(address, nullptr, &entry)) return 0;
    const auto nameLength = at<uint16_t>(entry, 0x2c) / 2;
    const auto *name = guest<const uint16_t>(at<uint32_t>(entry, 0x30));
    std::string text;
    for (unsigned i = 0; name && i < nameLength; ++i) text += name[i] < 0x80 ? char(name[i]) : '?';
    snprintf(out, size, "%s+0x%x", text.c_str(), address - at<uint32_t>(entry, 0x18));
    return 1;
}

x86b_gptr x86bp_heap_alloc(size_t size, int clear) { return heapAlloc(size, clear != 0); }
x86b_gptr x86bp_heap_realloc(x86b_gptr pointer, size_t size) { return heapRealloc(pointer, size); }
int x86bp_heap_free(x86b_gptr pointer) { return pointer && heapFree(pointer); }

size_t x86bp_heap_size(x86b_gptr pointer) {
    const auto size = heapSize(pointer);
    return size == Invalid ? 0 : size;
}

} // extern "C"
