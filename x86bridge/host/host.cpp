// x86bridge inside the native engine process. See ../DESIGN.md.
#include "x86bridge_host.h"
#include "guestwindow.h"
#include "x86bridge_pe.h"
#include "x86bwine.h"

#include <CoreFoundation/CoreFoundation.h>
#include <SDL_messagebox.h>
#include <crt_externs.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <pthread.h>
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

struct BoxButton {
    int id; // IDOK...
    const char *label;
};

// The buttons of a MessageBox style (MB_TYPEMASK), and which one Return chooses.
std::vector<BoxButton> boxButtons(unsigned style, size_t &defaultButton) {
    std::vector<BoxButton> buttons;
    switch (style & 0xf) {
    case 1: buttons = {{1, "OK"}, {2, "Cancel"}}; break;
    case 2: buttons = {{3, "Abort"}, {4, "Retry"}, {5, "Ignore"}}; break;
    case 3: buttons = {{6, "Yes"}, {7, "No"}, {2, "Cancel"}}; break;
    case 4: buttons = {{6, "Yes"}, {7, "No"}}; break;
    case 5: buttons = {{4, "Retry"}, {2, "Cancel"}}; break;
    case 6: buttons = {{2, "Cancel"}, {10, "Try Again"}, {11, "Continue"}}; break;
    default: buttons = {{1, "OK"}}; break;
    }
    defaultButton = (style >> 8) & 0xf; // MB_DEFBUTTON1..4
    if (defaultButton >= buttons.size()) defaultButton = 0;
    return buttons;
}

// On the main thread, through the engine's SDL: an alert over the game window, also in
// full screen. 0 if SDL has no video.
int sdlMessageBox(const char *text, const char *caption, unsigned style, const std::vector<BoxButton> &buttons,
                  size_t defaultButton) {
    using ShowFn = int (*)(const SDL_MessageBoxData *, int *);
    using WasInitFn = Uint32 (*)(Uint32);
    using WindowFn = SDL_Window *(*)();
    const auto show = reinterpret_cast<ShowFn>(dlsym(RTLD_DEFAULT, "SDL_ShowMessageBox"));
    const auto wasInit = reinterpret_cast<WasInitFn>(dlsym(RTLD_DEFAULT, "SDL_WasInit"));
    const auto window = reinterpret_cast<WindowFn>(dlsym(RTLD_DEFAULT, "SDL_GL_GetCurrentWindow"));
    if (!show || !wasInit || !wasInit(0x20 /* SDL_INIT_VIDEO */)) return 0;
    std::vector<SDL_MessageBoxButtonData> data;
    for (size_t i = 0; i < buttons.size(); ++i) {
        Uint32 flags = i == defaultButton ? SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT : 0;
        if (buttons[i].id == 2 || buttons.size() == 1) flags |= SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
        data.push_back({flags, buttons[i].id, buttons[i].label});
    }
    const unsigned icon = style & 0xf0; // MB_ICONERROR, MB_ICONQUESTION, MB_ICONWARNING, MB_ICONINFORMATION
    SDL_MessageBoxData box{};
    box.flags = (icon == 0x10 ? SDL_MESSAGEBOX_ERROR : icon == 0x30 ? SDL_MESSAGEBOX_WARNING : SDL_MESSAGEBOX_INFORMATION) |
                SDL_MESSAGEBOX_BUTTONS_LEFT_TO_RIGHT;
    box.window = window ? window() : nullptr;
    box.title = caption;
    box.message = text;
    box.numbuttons = int(data.size());
    box.buttons = data.data();
    int chosen = 0;
    return show(&box, &chosen) == 0 ? chosen : 0;
}

// On other threads: SDL would wait for the main thread, which may be waiting for this one.
// A user notification needs no run loop. 0 if it could not be shown.
int notificationMessageBox(const char *text, const char *caption, const std::vector<BoxButton> &buttons,
                           size_t defaultButton) {
    std::vector<BoxButton> order{buttons[defaultButton]}; // default, alternate, other
    for (size_t i = 0; i < buttons.size() && order.size() < 3; ++i)
        if (i != defaultButton) order.push_back(buttons[i]);
    auto string = [](const char *value) {
        return value ? CFStringCreateWithCString(nullptr, value, kCFStringEncodingUTF8) : nullptr;
    };
    CFStringRef title = string(caption), message = string(text), labels[3]{};
    for (size_t i = 0; i < order.size(); ++i) labels[i] = string(order[i].label);
    CFOptionFlags response = 0;
    const SInt32 failed = CFUserNotificationDisplayAlert(0, kCFUserNotificationStopAlertLevel, nullptr, nullptr, nullptr,
                                                         title, message, labels[0], labels[1], labels[2], &response);
    for (CFStringRef value : {title, message, labels[0], labels[1], labels[2]})
        if (value) CFRelease(value);
    if (failed) return 0;
    const size_t index = response & 3; // kCFUserNotificationDefaultResponse, Alternate, Other
    return index < order.size() ? order[index].id : 0;
}

// A message box the mod opens (MessageBox, also the C runtime's error boxes). Logged, then
// shown unless the run is unattended (X86B_NO_DIALOG), where it gets its default button.
int messageBox(const char *text, const char *caption, unsigned style) {
    size_t defaultButton;
    const auto buttons = boxButtons(style, defaultButton);
    logf("message box \"%s\": %s", caption, text);
    int chosen = 0;
    if (!getenv("X86B_NO_DIALOG")) {
        chosen = pthread_main_np() ? sdlMessageBox(text, caption, style, buttons, defaultButton) : 0;
        if (!chosen) chosen = notificationMessageBox(text, caption, buttons, defaultButton);
    }
    if (!chosen) chosen = buttons[defaultButton].id;
    for (const auto &button : buttons)
        if (button.id == chosen) logf("message box answered %s", button.label);
    return chosen;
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
    config.message_box = messageBox;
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

void x86bh_run_steam_callbacks(int gameServer) {
    static x86b_gptr run[2];
    if (!run[gameServer != 0]) {
        const x86b_gptr steamApi = x86bp_module("steam_api.dll");
        if (!steamApi) return;
        run[gameServer != 0] = x86bp_proc(steamApi, gameServer ? "SteamGameServer_RunCallbacks" : "SteamAPI_RunCallbacks", 0);
        if (!run[gameServer != 0]) return;
    }
    const x86b_call_desc call{X86B_CDECL, X86B_RET_NONE, 0, 0, 0, nullptr, 0};
    x86b_call(run[gameServer != 0], &call);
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
