// x86bridge inside the native engine process. See ../DESIGN.md.
#include "x86bridge_host.h"
#include "guestwindow.h"
#include "x86bridge_pe.h"
#include "x86bwine.h"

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

// The engine console's Msg, when the library runs inside the engine.
void (*engineMsg)(const char *, ...);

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
    if (engineMsg)
        engineMsg("x86bridge: %s\n", line);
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

// The engine's command line after the launcher's changes (a linked -game directory),
// without the program name. tier0 keeps it for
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

// This library's directory, which also holds libx86bridge_abi.dylib and x86bwine/.
fs::path libraryDirectory() {
    Dl_info self{};
    if (!dladdr(reinterpret_cast<void *>(&libraryDirectory), &self) || !self.dli_fname) return {};
    return fs::path(self.dli_fname).parent_path();
}

// The Wine prefix: WINEPREFIX, or the bridge's own, made from x86bwine/prefix on first use.
fs::path winePrefix() {
    if (const char *prefix = getenv("WINEPREFIX"); prefix && *prefix) return prefix;
    const char *home = getenv("HOME");
    const auto prefix = fs::path(home ? home : "/tmp") / "Library/Application Support/x86bridge/wine";
    setenv("WINEPREFIX", prefix.c_str(), 1);
    return prefix;
}

// The generated interface adapters live in libx86bridge_abi.dylib next to this library
// (bridge/engine/abi_module.cpp). Without them every factory lookup fails.
void attachAdapters() {
    const auto path = libraryDirectory() / "libx86bridge_abi.dylib";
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

// GameUI for the mod's LoadLibrary("GameUI"): a module whose CreateInterface is the native one's.
void provideNativeModules() {
    if (!hasNativeModule || !nativeModuleExport || !hasNativeModule("gameui.dll")) return;
    const char *name = "CreateInterface";
    const x86b_gptr factory = nativeModuleExport("gameui.dll", name, 0);
    if (!factory || !x86bp_builtin("gameui.dll", &name, &factory, 1)) logLine("cannot provide gameui.dll");
}

bool start(const fs::path &dll) {
    if (started) return true;
    engineMsg = reinterpret_cast<void (*)(const char *, ...)>(dlsym(RTLD_DEFAULT, "Msg"));
    x86b_set_log(logLine);

    uint8_t *window = GuestWindow_Base();
    if (!window || x86b_use_window(window) != 0) {
        logLine("cannot reserve the guest window");
        return false;
    }
    if (x86b_init() != 0) {
        logLine("cannot start FEX");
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
    const char *wineDirectory = x86bwine_directory();
    if (!wineDirectory) {
        logLine("cannot find libx86bwine's directory");
        return false;
    }
    const auto image = (fs::path(wineDirectory) / "x86bhost.exe").string();
    // The mod sees the game's Windows executable as its process image, as on Windows.
    const auto processImage = ((ec ? bin.parent_path().parent_path() : root) / "hl2.exe").string();
    const auto stubs = (winePrefix() / "x86bridge").string();
    const auto words = engineArguments();
    std::vector<const char *> arguments;
    for (const auto &word : words) arguments.push_back(word.c_str());
    const std::string binString = bin.string(), cwdString = (ec ? bin.parent_path() : root).string();
    x86bp_config config{};
    config.main_image = image.c_str();
    config.process_image = processImage.c_str();
    config.arguments = arguments.data();
    config.argument_count = unsigned(arguments.size());
    config.bin_directory = binString.c_str();
    config.current_directory = cwdString.c_str();
    config.stub_directory = stubs.c_str();
    config.log = logLine;
    if (x86bp_init(&config) != 0) {
        logf("cannot start Wine: %s", x86bp_error());
        return false;
    }
    // The window allocator's arena, committed memory Wine keeps out of.
    const x86b_gptr arena = x86b_map(0, GuestWindow_ArenaSize(), X86B_PROT_R | X86B_PROT_W);
    if (!arena) {
        logLine("cannot reserve the bridge's arena in the guest window");
        return false;
    }
    GuestWindow_SetArena(arena);
    started = true;
    // As ExitProcess would: the guest's own threads end before its DLLs' process detach. The
    // mods' calls are over by then and the adapters' state may be destroyed already, so the
    // guest runs without their transition hook.
    atexit([] {
        x86b_set_transition_hook(nullptr);
        x86bp_shutdown();
    });
    logf("guest window at %p, bridge arena 0x%08x-0x%08zx", static_cast<void *>(x86b_base()), arena,
         arena + GuestWindow_ArenaSize());
    attachAdapters();
    provideNativeModules();
    return true;
}

ForeignModule *find(void *handle) {
    for (auto &module : modules)
        if (module.get() == handle) return module.get();
    return nullptr;
}

// Scratch for a factory call: the name and the return code, in the window.
struct Scratch {
    explicit Scratch(size_t size) : host(GuestWindow_Alloc(size)) {}
    ~Scratch() { GuestWindow_Free(host); }
    void *host;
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

x86bh_create_interface_fn x86bh_factory(void *handle) {
    std::lock_guard guard(lock);
    auto *module = find(handle);
    return module && module->factory ? thunks[module->slot] : nullptr;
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

} // extern "C"
