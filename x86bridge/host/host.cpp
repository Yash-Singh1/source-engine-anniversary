// x86bridge inside the native engine process. See NOTES.md.
#include "x86bridge_host.h"
#include "x86bridge_pe.h"

#include <crt_externs.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <unistd.h>

#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

// tier0's window API, found in the process at first use. Absent when the library
// runs outside the engine (tests); the core then reserves its own window.
struct Tier0 {
    uint8_t *(*base)();
    void *(*alloc)(size_t);
    void (*free)(void *);
    void (*arena)(uint32_t *, uint32_t *);
    void (*msg)(const char *, ...);
};
Tier0 tier0;

constexpr int Slots = 32;

struct ForeignModule {
    x86b_gptr base{};
    x86b_gptr factory{};
    int refs{};
    int slot{};
    std::string name; // file name, as the factory adapter sees it
};

std::recursive_mutex lock;
bool started;
std::array<ForeignModule *, Slots> slots{};
std::vector<std::unique_ptr<ForeignModule>> modules;
x86bh_factory_adapter adapter;
void *adapterUser;
// Native engine libraries the mod may LoadLibrary (GameUI), from the abi module.
int (*hasNativeModule)(const char *dll);
x86b_gptr (*nativeModuleExport)(const char *dll, const char *name, unsigned ordinal);

void logLine(const char *line) {
    if (tier0.msg)
        tier0.msg("x86bridge: %s\n", line);
    else
        fprintf(stderr, "x86bridge: %s\n", line);
}

__attribute__((format(printf, 1, 2))) void logf(const char *format, ...) {
    char line[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    logLine(line);
}

[[noreturn]] void exitProcess(uint32_t code, void *) {
    fflush(nullptr);
    _exit(static_cast<int>(code & 0xff));
}

// The engine's command line after the launcher's changes (a linked -game directory,
// -nogamepadui for mods), without the program name. tier0 keeps it for
// Plat_GetCommandLine; the process arguments are the fallback.
std::vector<std::string> engineArguments() {
    std::vector<std::string> words;
    using GetCommandLine = const char *(*)();
    // tier0 is a dependency of the launcher, which hl2_osx opens RTLD_LOCAL: look the
    // symbol up in the loaded image itself.
    GetCommandLine get = nullptr;
    for (uint32_t i = 0, count = _dyld_image_count(); i < count && !get; ++i) {
        const char *image = _dyld_get_image_name(i);
        const size_t length = image ? strlen(image) : 0;
        if (length < 15 || strcmp(image + length - 15, "/libtier0.dylib") != 0) continue;
        if (void *handle = dlopen(image, RTLD_LAZY | RTLD_NOLOAD)) {
            get = reinterpret_cast<GetCommandLine>(dlsym(handle, "Plat_GetCommandLine"));
            dlclose(handle);
        }
    }
    const char *text = get ? get() : nullptr;
    if (text && *text) {
        std::string word;
        bool quoted = false, any = false;
        for (const char *c = text;; ++c) {
            if (*c == '"') { quoted = !quoted; any = true; continue; }
            if (!*c || (!quoted && (*c == ' ' || *c == '\t'))) {
                if (any || !word.empty()) words.push_back(word);
                word.clear();
                any = false;
                if (!*c) break;
                continue;
            }
            word += *c;
        }
        if (!words.empty()) words.erase(words.begin());
        return words;
    }
    const int argc = *_NSGetArgc();
    char **argv = *_NSGetArgv();
    for (int i = 1; i < argc; ++i) words.emplace_back(argv[i]);
    return words;
}

// Quote one argument by the MSVC CRT's command-line rules.
std::string quote(const std::string &argument) {
    if (!argument.empty() && argument.find_first_of(" \t\"") == std::string::npos) return argument;
    std::string result = "\"";
    size_t slashes = 0;
    for (const char c : argument) {
        if (c == '\\') {
            ++slashes;
        } else {
            if (c == '"') result.append(slashes + 1, '\\');
            slashes = 0;
        }
        result += c;
    }
    result.append(slashes, '\\');
    return result + '"';
}

std::string windowsPath(const fs::path &path) {
    std::string result = "Z:" + path.string();
    for (auto &c : result)
        if (c == '/') c = '\\';
    return result;
}

// The generated interface adapters live in libx86bridge_abi.dylib next to this library
// (bridge/engine/abi_module.cpp). Without it, or with X86B_NO_ADAPTERS=1, factories return
// raw guest pointers only and the engine probes the mod instead of running it.
void attachAdapters() {
    if (const char *off = getenv("X86B_NO_ADAPTERS"); off && *off == '1') {
        logLine("interface adapters disabled (X86B_NO_ADAPTERS)");
        return;
    }
    Dl_info self{};
    if (!dladdr(reinterpret_cast<void *>(&attachAdapters), &self) || !self.dli_fname) return;
    const auto path = fs::path(self.dli_fname).parent_path() / "libx86bridge_abi.dylib";
    void *module = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL); // the engine finds x86babi_* by name
    if (!module) {
        logf("no interface adapters: %s", dlerror());
        return;
    }
    auto attach = reinterpret_cast<int (*)()>(dlsym(module, "x86babi_attach"));
    if (!attach || !attach()) {
        logf("%s did not attach", path.c_str());
        return;
    }
    hasNativeModule = reinterpret_cast<int (*)(const char *)>(dlsym(module, "x86babi_has_native_module"));
    nativeModuleExport = reinterpret_cast<x86b_gptr (*)(const char *, const char *, unsigned)>(
        dlsym(module, "x86babi_native_module_export"));
}

int hasModule(const char *dll, void *) { return hasNativeModule && hasNativeModule(dll); }

x86b_gptr resolveExport(const char *dll, const char *name, unsigned ordinal, void *) {
    return nativeModuleExport ? nativeModuleExport(dll, name, ordinal) : 0;
}

bool start(const fs::path &dll) {
    if (started) return true;
    tier0.base = reinterpret_cast<uint8_t *(*)()>(dlsym(RTLD_DEFAULT, "GuestWindow_Base"));
    tier0.alloc = reinterpret_cast<void *(*)(size_t)>(dlsym(RTLD_DEFAULT, "GuestWindow_Alloc"));
    tier0.free = reinterpret_cast<void (*)(void *)>(dlsym(RTLD_DEFAULT, "GuestWindow_Free"));
    tier0.arena = reinterpret_cast<void (*)(uint32_t *, uint32_t *)>(dlsym(RTLD_DEFAULT, "GuestWindow_ArenaRange"));
    tier0.msg = reinterpret_cast<void (*)(const char *, ...)>(dlsym(RTLD_DEFAULT, "Msg"));
    x86b_set_log(logLine);

    uint32_t arenaStart = 0, arenaEnd = 0;
    if (tier0.base && tier0.alloc && tier0.free && tier0.arena) {
        uint8_t *window = tier0.base();
        if (!window || x86b_use_window(window) != 0) {
            logLine("tier0's guest window is unusable");
            return false;
        }
        tier0.arena(&arenaStart, &arenaEnd);
    } else {
        tier0 = {};
    }
    if (x86b_init() != 0) {
        logLine("cannot start FEX");
        return false;
    }
    if (arenaEnd > arenaStart &&
        x86b_claim(arenaStart, arenaEnd - arenaStart, X86B_PROT_R | X86B_PROT_W) != 0) {
        logLine("cannot reserve tier0's arena in the guest window");
        x86b_shutdown();
        return false;
    }

    // The mod's bin directory holds its DLLs; the game root is the process's
    // working directory, as for the native engine.
    std::error_code ec;
    const auto bin = dll.parent_path();
    // Fault reports also go to ~/Library/Logs/x86bridge/<mod folder>-<time>.log: a game
    // started from Steam has no terminal for stderr.
    if (x86b_set_crash_log_for(bin.parent_path().filename().string().c_str()) != 0)
        logLine("no crash log folder: fault reports go to stderr only");
    const auto root = fs::current_path(ec);
    const auto executable = (ec ? bin.parent_path().parent_path() : root) / "hl2.exe";
    std::string commandLine = quote(windowsPath(executable));
    for (const auto &argument : engineArguments()) commandLine += ' ' + quote(argument);
    logLine(("command line: " + commandLine).c_str());
    const std::string binString = bin.string(), exeString = executable.string(),
                      cwdString = (ec ? bin.parent_path() : root).string();
    x86bp_config config{};
    config.bin_directory = binString.c_str();
    config.executable = exeString.c_str();
    config.command_line = commandLine.c_str();
    config.log = logLine;
    config.exit_process = exitProcess;
    config.current_directory = cwdString.c_str();
    config.has_module = hasModule;
    config.resolve = resolveExport;
    if (x86bp_init(&config) != 0) {
        logf("cannot start the PE loader: %s", x86bp_error());
        x86b_shutdown();
        return false;
    }
    // Engine code that grows a container the mod owns allocates from the
    // mod's own heap (public/tier0/guestheap.h).
    using InstallHeap = void (*)(const void *);
    if (auto install = reinterpret_cast<InstallHeap>(dlsym(RTLD_DEFAULT, "GuestHeap_Install"))) {
        static const struct {
            x86b_gptr (*alloc)(size_t, int);
            x86b_gptr (*realloc)(x86b_gptr, size_t);
            int (*free)(x86b_gptr);
            size_t (*size)(x86b_gptr);
        } heap{x86bp_heap_alloc, x86bp_heap_realloc, x86bp_heap_free, x86bp_heap_size};
        install(&heap);
    }
    started = true;
    logf("guest window at %p, engine arena 0x%08x-0x%08x", static_cast<void *>(x86b_base()), arenaStart,
         arenaEnd);
    attachAdapters();
    return true;
}

ForeignModule *find(void *handle) {
    for (auto &module : modules)
        if (module.get() == handle) return module.get();
    return nullptr;
}

// Scratch for a factory call: the name and the return code, in the window.
struct Scratch {
    explicit Scratch(size_t size) : size(size) {
        if (tier0.alloc) {
            host = tier0.alloc(size);
        } else {
            mapped = x86b_map(0, size, X86B_PROT_R | X86B_PROT_W);
            host = x86b_host(mapped);
        }
    }
    ~Scratch() {
        if (tier0.alloc) tier0.free(host);
        else if (mapped) x86b_unmap(mapped, size);
    }
    size_t size;
    x86b_gptr mapped{};
    void *host{};
};

x86b_gptr createRaw(ForeignModule &module, const char *name, int *returnCode) {
    if (returnCode) *returnCode = 1; // IFACE_FAILED
    if (!module.factory || !name) return 0;
    const size_t length = strlen(name) + 1;
    Scratch scratch(8 + length);
    if (!scratch.host) return 0;
    auto *bytes = static_cast<uint8_t *>(scratch.host);
    const int32_t failed = 1;
    memcpy(bytes, &failed, sizeof(failed));
    memcpy(bytes + 8, name, length);
    const x86b_gptr guestScratch = x86b_guest(bytes);
    const uint32_t args[]{guestScratch + 8, guestScratch};
    const x86b_call_desc call{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 2};
    const x86b_gptr result = x86b_call(module.factory, &call).u32;
    if (returnCode) memcpy(returnCode, bytes, sizeof(int32_t));
    return result;
}

void *create(int slot, const char *name, int *returnCode) {
    ForeignModule *module;
    x86bh_factory_adapter adapt;
    void *user;
    {
        std::lock_guard guard(lock);
        module = slots[slot];
        adapt = adapter;
        user = adapterUser;
    }
    if (returnCode) *returnCode = 1;
    if (!module) return nullptr;
    int code = 1;
    const x86b_gptr object = createRaw(*module, name, &code);
    if (!object) return nullptr;
    if (!adapt) {
        logf("%s: CreateInterface(%s) = guest 0x%08x; no interface adapter, lookup fails",
             module->name.c_str(), name, object);
        return nullptr;
    }
    void *native = adapt(module->name.c_str(), name, object, user);
    if (native && returnCode) *returnCode = 0; // IFACE_OK
    return native;
}

template <int Slot> void *factoryThunk(const char *name, int *returnCode) {
    return create(Slot, name, returnCode);
}

template <int... I> constexpr std::array<x86bh_create_interface_fn, sizeof...(I)>
makeThunks(std::integer_sequence<int, I...>) {
    return {&factoryThunk<I>...};
}
constexpr auto thunks = makeThunks(std::make_integer_sequence<int, Slots>{});

} // namespace

extern "C" {

void *x86bh_load(const char *path) {
    std::lock_guard guard(lock);
    if (!path) return nullptr;
    std::error_code ec;
    const fs::path dll = fs::absolute(path, ec).lexically_normal();
    if (!start(dll)) return nullptr;
    const x86b_gptr base = x86bp_load(dll.c_str());
    if (!base) {
        logf("cannot load %s: %s", dll.c_str(), x86bp_error());
        return nullptr;
    }
    for (auto &module : modules) {
        if (module->base == base) {
            ++module->refs;
            x86bp_free(base); // the loader counted this load too
            return module.get();
        }
    }
    int slot = 0;
    while (slot < Slots && slots[slot]) ++slot;
    if (slot == Slots) {
        logf("more than %d foreign modules", Slots);
        x86bp_free(base);
        return nullptr;
    }
    auto module = std::make_unique<ForeignModule>();
    module->base = base;
    module->refs = 1;
    module->slot = slot;
    module->name = dll.filename().string();
    module->factory = x86bp_proc(base, "CreateInterface", 0);
    slots[slot] = module.get();
    logf("loaded %s at guest 0x%08x (DllMain, TLS and CRT start-up done), CreateInterface at 0x%08x",
         dll.c_str(), base, module->factory);
    modules.push_back(std::move(module));
    return modules.back().get();
}

int x86bh_unload(void *handle) {
    std::lock_guard guard(lock);
    auto *module = find(handle);
    if (!module) return 0;
    if (--module->refs > 0) return module->refs;
    slots[module->slot] = nullptr;
    if (!x86bp_free(module->base)) logf("unloading %s failed: %s", module->name.c_str(), x86bp_error());
    else logf("unloaded %s", module->name.c_str());
    for (auto it = modules.begin(); it != modules.end(); ++it) {
        if (it->get() == module) {
            modules.erase(it);
            break;
        }
    }
    return 0;
}

x86b_gptr x86bh_module_base(void *handle) {
    std::lock_guard guard(lock);
    auto *module = find(handle);
    return module ? module->base : 0;
}

x86b_gptr x86bh_export(void *handle, const char *name, unsigned ordinal) {
    std::lock_guard guard(lock);
    auto *module = find(handle);
    return module ? x86bp_proc(module->base, name, ordinal) : 0;
}

x86bh_create_interface_fn x86bh_factory(void *handle) {
    std::lock_guard guard(lock);
    auto *module = find(handle);
    return module && module->factory ? thunks[module->slot] : nullptr;
}

x86b_gptr x86bh_create_interface_raw(void *handle, const char *name, int *returnCode) {
    ForeignModule *module;
    {
        std::lock_guard guard(lock);
        module = find(handle);
    }
    if (!module) {
        if (returnCode) *returnCode = 1;
        return 0;
    }
    return createRaw(*module, name, returnCode);
}

void x86bh_set_factory_adapter(x86bh_factory_adapter fn, void *user) {
    std::lock_guard guard(lock);
    adapter = fn;
    adapterUser = user;
}

int x86bh_factories_adapted(void) {
    std::lock_guard guard(lock);
    return adapter != nullptr;
}

void x86bh_shutdown(void) {
    std::lock_guard guard(lock);
    if (!started) return;
    while (!modules.empty()) {
        auto *module = modules.back().get();
        module->refs = 1;
        x86bh_unload(module);
    }
    if (auto install = reinterpret_cast<void (*)(const void *)>(dlsym(RTLD_DEFAULT, "GuestHeap_Install")))
        install(nullptr);
    x86bp_shutdown();
    x86b_shutdown();
    started = false;
    logLine("stopped");
}

} // extern "C"
