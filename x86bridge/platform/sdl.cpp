#include "platform_internal.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace x86b_platform {
thread_local uint64_t d3dCalls;
namespace {
bool background = false;
} // namespace

bool backgroundMode() { return background; }

namespace {

bool onMainThread() {
    if (pthread_main_np()) return true;
    SDL_SetError("SDL video operations need the macOS main thread");
    return false;
}

template<class... Args, size_t... I>
auto decode(x86b_thread *t, std::index_sequence<I...>) {
    constexpr std::array<unsigned, sizeof...(Args) + 1> widths{0, words<Args>...};
    constexpr auto indices = [](auto lengths) {
        for (size_t i = 1; i < lengths.size(); ++i) lengths[i] += lengths[i - 1];
        return lengths;
    }(widths);
    return std::tuple<Args...>{arg<Args>(t, indices[I])...};
}

// A dropped call can look like a rendering or input fault, so name it once.
void reportOffThread(const void *function) {
    Dl_info info{};
    const char *name = dladdr(function, &info) && info.dli_sname ? info.dli_sname : "?";
    fprintf(stderr, "x86bridge: %s ignored off the main thread\n", name);
}

template<auto Fn, bool Main = false, char Destroy = 0> struct SDLThunk;

template<class R, class... Args, R (*Fn)(Args...), bool Main, char Destroy>
struct SDLThunk<Fn, Main, Destroy> {
    static uint32_t call(x86b_thread *t, void *) {
        if constexpr (Main) {
            if (!onMainThread()) {
                static std::once_flag warning;
                std::call_once(warning, [] { reportOffThread(reinterpret_cast<const void *>(Fn)); });
                if constexpr (std::is_same_v<R, int>) result(t, -1);
                else result(t, 0);
                return 0;
            }
        }
        auto args = decode<Args...>(t, std::index_sequence_for<Args...>{});
        if constexpr (std::is_void_v<R>)
            std::apply(Fn, args);
        else {
            auto value = std::apply(Fn, args);
            if constexpr (handleKind<R>)
                result(t, saveHandle(handleKind<R>, value));
            else if constexpr (std::is_same_v<R, const char *>)
                result(t, stableString(value));
            else
                scalarResult(t, value);
        }
        if constexpr (Destroy) forgetHandle(Destroy, x86b_arg(t, 0));
        return 0;
    }
};

// Calls that would reach into the user's session answer with a fixed value instead.
template<uint32_t Quiet, auto Fn> uint32_t sessionCall(x86b_thread *t, void *context) {
    if (!background) return SDLThunk<Fn, true>::call(t, context);
    result(t, Quiet);
    return 0;
}

uint32_t init(x86b_thread *t, void *) {
    const auto flags = x86b_arg(t, 0);
    result(t, (flags & SDL_INIT_VIDEO) && !onMainThread() ? -1 : SDL_InitSubSystem(flags));
    return 0;
}

uint32_t quitSubsystem(x86b_thread *t, void *) {
    const auto flags = x86b_arg(t, 0);
    if ((flags & SDL_INIT_VIDEO) && !onMainThread()) return 0;
    SDL_QuitSubSystem(flags);
    if ((flags & SDL_INIT_AUDIO) && !SDL_WasInit(SDL_INIT_AUDIO)) clearAudioDevices();
    if ((flags & SDL_INIT_VIDEO) && !SDL_WasInit(SDL_INIT_VIDEO)) {
        glShutdown();
        clearHandles("wcd");
    }
    if ((flags & SDL_INIT_JOYSTICK) && !SDL_WasInit(SDL_INIT_JOYSTICK)) clearHandles("gj");
    if ((flags & SDL_INIT_HAPTIC) && !SDL_WasInit(SDL_INIT_HAPTIC)) clearHandles("h");
    return 0;
}

void quitSDL() {
    closeAudioDevices();
    detachCallbacks();
    glShutdown();
    SDL_Quit();
    clearHandles("wcgjhrsd");
}

uint32_t quit(x86b_thread *, void *) {
    if (onMainThread()) quitSDL();
    return 0;
}

struct DisplayMode32 {
    uint32_t format;
    int32_t w, h, refresh;
    x86b_gptr driverdata;
};
static_assert(sizeof(DisplayMode32) == 20);

template<int (*Fn)(int, SDL_DisplayMode *)>
uint32_t getDisplayMode(x86b_thread *t, void *) {
    auto *out = arg<DisplayMode32 *>(t, 1);
    SDL_DisplayMode mode{};
    const int status = onMainThread() && out ? Fn(arg<int>(t, 0), &mode) : -1;
    if (!status) *out = {mode.format, mode.w, mode.h, mode.refresh_rate, saveHandle('d', mode.driverdata)};
    result(t, status);
    return 0;
}

uint32_t setDisplayMode(x86b_thread *t, void *) {
    const auto *mode = arg<const DisplayMode32 *>(t, 1);
    const SDL_DisplayMode native = mode ?
        SDL_DisplayMode{mode->format, mode->w, mode->h, mode->refresh, getHandle('d', mode->driverdata)} :
        SDL_DisplayMode{};
    result(t, onMainThread() ? SDL_SetWindowDisplayMode(arg<SDL_Window *>(t, 0), mode ? &native : nullptr) : -1);
    return 0;
}

struct WinInfo32 {
    SDL_version version;
    int32_t subsystem;
    uint32_t window, dc, instance;
};
static_assert(offsetof(WinInfo32, window) == 8);

uint32_t windowWMInfo(x86b_thread *t, void *) {
    auto *info = arg<WinInfo32 *>(t, 1);
    if (onMainThread() && info && info->version.major == 2 && arg<SDL_Window *>(t, 0)) {
        // The guest selects the Windows arm of SDL_SysWMinfo. Reuse the
        // logical window token for HWND so Win32 adapters can give it meaning.
        info->subsystem = 1; // SDL_SYSWM_WINDOWS
        info->window = x86b_arg(t, 0);
        info->dc = info->instance = 0;
        result(t, SDL_TRUE);
    } else {
        SDL_SetError("Invalid SDL window or Windows SDL_SysWMinfo version");
        result(t, SDL_FALSE);
    }
    return 0;
}

uint32_t joystickGUID(x86b_thread *t, void *) {
    // MSVC i386 cdecl returns the 16-byte GUID through a hidden first argument.
    const auto out = x86b_arg(t, 0);
    if (out) {
        const auto guid = SDL_JoystickGetDeviceGUID(arg<int>(t, 1));
        static_assert(sizeof(guid) == 16);
        std::memcpy(x86b_host(out), &guid, sizeof(guid));
    }
    result(t, out);
    return 0;
}

uint32_t joystickGUIDString(x86b_thread *t, void *) {
    SDL_JoystickGUID guid;
    for (unsigned i = 0; i < 4; ++i) {
        const auto word = x86b_arg(t, i);
        std::memcpy(guid.data + i * 4, &word, sizeof(word));
    }
    SDL_JoystickGetGUIDString(guid, arg<char *>(t, 4), arg<int>(t, 5));
    return 0;
}

uint32_t clipboard(x86b_thread *t, void *) {
    if (background) {
        result(t, ownedString("", 0));
        return 0;
    }
    char *text = onMainThread() ? SDL_GetClipboardText() : nullptr;
    result(t, text ? ownedString(text, std::strlen(text)) : 0);
    SDL_free(text);
    return 0;
}

uint32_t fillMemory(x86b_thread *t, void *) {
    const auto address = x86b_arg(t, 0);
    const auto size = x86b_arg(t, 2);
    if (size) std::memset(x86b_host(address), arg<int>(t, 1), size);
    result(t, address);
    return 0;
}

uint32_t freeMemory(x86b_thread *t, void *) {
    freeOwned(x86b_arg(t, 0));
    return 0;
}

uint32_t rwFromFile(x86b_thread *t, void *) {
    const auto *filename = arg<const char *>(t, 0);
    std::string path = filename ? filename : "";
    std::replace(path.begin(), path.end(), '\\', '/');
    if (path.starts_with("//?/")) path.erase(0, 4);
    // The PE filesystem exposes native absolute paths through the Z: drive.
    if (path.size() >= 3 && (path[0] == 'Z' || path[0] == 'z') && path[1] == ':' && path[2] == '/')
        path.erase(0, 2);
    result(t, saveHandle('r', SDL_RWFromFile(path.c_str(), arg<const char *>(t, 1))));
    return 0;
}

uint32_t rwClose(x86b_thread *t, void *) {
    auto *rw = arg<SDL_RWops *>(t, 0);
    result(t, rw ? SDL_RWclose(rw) : -1);
    forgetHandle('r', x86b_arg(t, 0));
    return 0;
}

uint32_t loadBMP(x86b_thread *t, void *) {
    auto *rw = arg<SDL_RWops *>(t, 0);
    const int owned = arg<int>(t, 1);
    result(t, saveHandle('s', rw ? SDL_LoadBMP_RW(rw, owned) : nullptr));
    if (owned) forgetHandle('r', x86b_arg(t, 0));
    return 0;
}

struct MessageBox32 {
    uint32_t flags;
    x86b_gptr window, title, message;
    int32_t count;
    x86b_gptr buttons, colors;
};
struct MessageButton32 {
    uint32_t flags;
    int32_t id;
    x86b_gptr text;
};
static_assert(sizeof(SDL_MessageBoxColorScheme) == 15);

uint32_t simpleMessageBox(x86b_thread *t, void *context) {
    if (!background) return SDLThunk<SDL_ShowSimpleMessageBox, true>::call(t, context);
    const auto *title = arg<const char *>(t, 1), *message = arg<const char *>(t, 2);
    SDL_Log("suppressed message box: %s: %s", title ? title : "", message ? message : "");
    result(t, 0);
    return 0;
}

uint32_t messageBox(x86b_thread *t, void *) {
    const auto *box = arg<const MessageBox32 *>(t, 0);
    if (!onMainThread() || !box || box->count < 0 || (box->count && !box->buttons)) {
        result(t, SDL_SetError("Invalid SDL message box"));
        return 0;
    }
    std::vector<SDL_MessageBoxButtonData> buttons;
    const auto *src = pointerArg<const MessageButton32 *>(box->buttons);
    for (int i = 0; i < box->count; ++i)
        buttons.push_back({src[i].flags, src[i].id, pointerArg<const char *>(src[i].text)});
    const SDL_MessageBoxData native{box->flags, pointerArg<SDL_Window *>(box->window),
        pointerArg<const char *>(box->title), pointerArg<const char *>(box->message), box->count,
        buttons.data(), pointerArg<const SDL_MessageBoxColorScheme *>(box->colors)};
    if (background) {
        SDL_Log("suppressed message box: %s: %s", native.title ? native.title : "",
                native.message ? native.message : "");
        // Leave the choice unmade, as closing the dialog would.
        if (auto *chosen = arg<int *>(t, 1)) *chosen = -1;
        result(t, 0);
        return 0;
    }
    result(t, SDL_ShowMessageBox(&native, arg<int *>(t, 1)));
    return 0;
}

uint32_t createWindow(x86b_thread *t, void *) {
    SDL_Window *window = nullptr;
    if (onMainThread()) {
        auto flags = x86b_arg(t, 5);
        if (background)
            flags &= ~uint32_t(SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_INPUT_GRABBED |
                               SDL_WINDOW_MOUSE_CAPTURE | SDL_WINDOW_ALWAYS_ON_TOP);
        const bool offscreen = glOffscreen();
        constexpr char externalContext[] = "SDL_VIDEO_EXTERNAL_CONTEXT";
        std::optional<std::string> prior;
        if (offscreen) {
            flags = (flags & ~SDL_WINDOW_OPENGL) | SDL_WINDOW_HIDDEN;
            if (const auto *value = SDL_GetHint(externalContext)) prior.emplace(value);
            SDL_SetHintWithPriority(externalContext, "1", SDL_HINT_OVERRIDE);
        }
        window = SDL_CreateWindow(arg<const char *>(t, 0), arg<int>(t, 1), arg<int>(t, 2),
                                  arg<int>(t, 3), arg<int>(t, 4), flags);
        if (offscreen) {
            SDL_ResetHint(externalContext);
            if (prior) SDL_SetHint(externalContext, prior->c_str());
        }
    }
    result(t, saveHandle('w', window));
    return 0;
}

uint32_t glCreateContext(x86b_thread *t, void *) {
    guestGLBarrier();
    result(t, onMainThread() ? glCreate(arg<SDL_Window *>(t, 0)) : 0);
    return 0;
}

uint32_t glMakeContextCurrent(x86b_thread *t, void *) {
    guestGLBarrier();
    result(t, glMakeCurrent(arg<SDL_Window *>(t, 0), x86b_arg(t, 1)));
    return 0;
}

uint32_t glDeleteContext(x86b_thread *t, void *) {
    guestGLBarrier();
    if (onMainThread()) glDelete(x86b_arg(t, 0));
    return 0;
}

uint32_t glLoadLibrary(x86b_thread *t, void *) {
    result(t, !onMainThread() ? -1 : glOffscreen() ? 0 : SDL_GL_LoadLibrary(arg<const char *>(t, 0)));
    return 0;
}

uint32_t glUnloadLibrary(x86b_thread *, void *) {
    if (onMainThread() && !glOffscreen()) SDL_GL_UnloadLibrary();
    return 0;
}

// The queued material system renders on a worker thread: it asks for the drawable
// size, sets the swap interval and swaps its current context there, as it does natively.
uint32_t glDrawableSize(x86b_thread *t, void *) {
    const auto size = glOffscreen() ? SDL_GetWindowSize : SDL_GL_GetDrawableSize;
    size(arg<SDL_Window *>(t, 0), arg<int *>(t, 1), arg<int *>(t, 2));
    return 0;
}

// With X86B_FRAME_STATS=<seconds>, report the frame times between buffer swaps.
// "swap" is the time inside the native swap, where a CPU waits for the GPU.
void frameStats(std::chrono::steady_clock::time_point before) {
    static const double interval = [] {
        const char *value = std::getenv("X86B_FRAME_STATS");
        return value ? std::atof(value) : 0.0;
    }();
    if (interval <= 0) return;
    using Clock = std::chrono::steady_clock;
    static Clock::time_point start, last;
    static std::vector<double> frames;
    static double swapping = 0;
    static uint64_t hostCount, glCount, d3dCount;
    thread_local uint64_t lastHost, lastGL, lastD3D;
    thread_local bool haveCounts;
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    const auto now = Clock::now();
    const auto host = x86b_host_calls(x86b_current_thread());
    if (haveCounts) {
        hostCount += host - lastHost;
        glCount += glCalls - lastGL;
        d3dCount += d3dCalls - lastD3D;
    }
    lastHost = host;
    lastGL = glCalls;
    lastD3D = d3dCalls;
    haveCounts = true;
    const auto milliseconds = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    if (last == Clock::time_point{}) {
        start = last = now;
        return;
    }
    frames.push_back(milliseconds(now - last));
    swapping += milliseconds(now - before);
    last = now;
    const double elapsed = milliseconds(now - start);
    if (elapsed < interval * 1000) return;
    std::sort(frames.begin(), frames.end());
    const auto at = [&](double fraction) { return frames[size_t(fraction * (frames.size() - 1))]; };
    fprintf(stderr, "x86bridge frames: %zu in %.1f s = %.1f fps, ms p50 %.2f p95 %.2f p99 %.2f max %.1f, swap %.2f\n",
            frames.size(), elapsed / 1000, frames.size() * 1000 / elapsed, at(.5), at(.95), at(.99),
            frames.back(), swapping / frames.size());
    fprintf(stderr, "x86bridge crossings/frame: host %.0f, GL %.0f, D3D9 %.0f\n",
            double(hostCount) / frames.size(), double(glCount) / frames.size(), double(d3dCount) / frames.size());
    hostCount = glCount = d3dCount = 0;
    frames.clear();
    swapping = 0;
    start = now;
}

uint32_t glSwapWindow(x86b_thread *t, void *) {
    guestGLBarrier();
    swapWindow(arg<SDL_Window *>(t, 0));
    return 0;
}

uint32_t glSwapInterval(x86b_thread *t, void *) {
    guestGLBarrier();
    result(t, glOffscreen() ? 0 : SDL_GL_SetSwapInterval(arg<int>(t, 0)));
    return 0;
}

uint32_t glSetAttribute(x86b_thread *t, void *) {
    if (!onMainThread()) {
        result(t, -1);
        return 0;
    }
    const auto key = arg<SDL_GLattr>(t, 0);
    const auto value = arg<int>(t, 1);
    const int status = SDL_GL_SetAttribute(key, value);
    if (!status) glRecordAttribute(key, value);
    result(t, status);
    return 0;
}

uint32_t glGetProcAddress(x86b_thread *t, void *) {
    result(t, glProc(arg<const char *>(t, 0)));
    return 0;
}

#define DIRECT(fn) {#fn, SDLThunk<fn>::call}
#define MAIN(fn) {#fn, SDLThunk<fn, true>::call}
#define DESTROY(fn, main, kind) {#fn, SDLThunk<fn, main, kind>::call}
#define SESSION(fn, quiet) {#fn, sessionCall<quiet, fn>}
Entry sdlEntries[] = {
    {"SDL_Init", init},
    {"SDL_InitSubSystem", init},
    {"SDL_QuitSubSystem", quitSubsystem},
    {"SDL_Quit", quit},
    DIRECT(SDL_SetMainReady), DIRECT(SDL_WasInit), DIRECT(SDL_SetHint), DIRECT(SDL_GetHint), DIRECT(SDL_setenv),
    DIRECT(SDL_GetError), DIRECT(SDL_ClearError), DIRECT(SDL_GetRevision), DIRECT(SDL_GetVersion),
    DIRECT(SDL_GetTicks), DIRECT(SDL_Delay), DIRECT(SDL_GetPerformanceCounter), DIRECT(SDL_GetPerformanceFrequency),
    MAIN(SDL_GetNumVideoDisplays), MAIN(SDL_GetCurrentVideoDriver),
    MAIN(SDL_GetDisplayBounds), MAIN(SDL_GetDisplayUsableBounds),
    {"SDL_GetDesktopDisplayMode", getDisplayMode<SDL_GetDesktopDisplayMode>},
    {"SDL_GetCurrentDisplayMode", getDisplayMode<SDL_GetCurrentDisplayMode>},
    {"SDL_SetWindowDisplayMode", setDisplayMode},
    {"SDL_GetWindowWMInfo", windowWMInfo},
    {"SDL_CreateWindow", createWindow},
    DESTROY(SDL_DestroyWindow, true, 'w'),
    MAIN(SDL_GetWindowDisplayIndex), DIRECT(SDL_GetWindowFlags), DIRECT(SDL_GetWindowGrab),
    DIRECT(SDL_GetWindowPosition), DIRECT(SDL_GetWindowSize), DIRECT(SDL_GetWindowID),
    MAIN(SDL_HideWindow), SESSION(SDL_RaiseWindow, 0), MAIN(SDL_ShowWindow),
    SESSION(SDL_SetWindowFullscreen, 0), MAIN(SDL_SetWindowBordered), SESSION(SDL_SetWindowGrab, 0),
    MAIN(SDL_SetWindowPosition), MAIN(SDL_SetWindowSize), MAIN(SDL_SetWindowTitle), MAIN(SDL_SetWindowGammaRamp),
    SESSION(SDL_SetRelativeMouseMode, 0), DIRECT(SDL_GetMouseState), SESSION(SDL_ShowCursor, 1),
    MAIN(SDL_CreateSystemCursor), DESTROY(SDL_FreeCursor, true, 'c'), SESSION(SDL_SetCursor, 0),
    SESSION(SDL_WarpMouseInWindow, 0),
    SESSION(SDL_HasClipboardText, 0), SESSION(SDL_SetClipboardText, 0), {"SDL_GetClipboardText", clipboard},
    {"SDL_free", freeMemory}, {"SDL_memset", fillMemory}, {"SDL_ShowSimpleMessageBox", simpleMessageBox},
    {"SDL_ShowMessageBox", messageBox}, SESSION(SDL_OpenURL, 0),
    {"SDL_RWFromFile", rwFromFile}, {"SDL_RWclose", rwClose}, {"SDL_LoadBMP_RW", loadBMP},
    DESTROY(SDL_FreeSurface, false, 's'), MAIN(SDL_SetWindowIcon),
    {"SDL_GL_CreateContext", glCreateContext}, {"SDL_GL_DeleteContext", glDeleteContext},
    {"SDL_GL_MakeCurrent", glMakeContextCurrent}, {"SDL_GL_GetProcAddress", glGetProcAddress},
    {"SDL_GL_GetDrawableSize", glDrawableSize}, {"SDL_GL_LoadLibrary", glLoadLibrary},
    {"SDL_GL_UnloadLibrary", glUnloadLibrary}, {"SDL_GL_SwapWindow", glSwapWindow},
    {"SDL_GL_SetSwapInterval", glSwapInterval}, {"SDL_GL_SetAttribute", glSetAttribute}, DIRECT(SDL_GL_GetAttribute),
    DIRECT(SDL_NumJoysticks), DIRECT(SDL_IsGameController), DIRECT(SDL_GameControllerOpen),
    DIRECT(SDL_GameControllerGetJoystick), DESTROY(SDL_GameControllerClose, false, 'g'),
    DIRECT(SDL_JoystickOpen), DESTROY(SDL_JoystickClose, false, 'j'), DIRECT(SDL_JoystickInstanceID),
    DIRECT(SDL_JoystickNameForIndex), {"SDL_JoystickGetDeviceGUID", joystickGUID},
    {"SDL_JoystickGetGUIDString", joystickGUIDString},
    DIRECT(SDL_HapticOpenFromJoystick), DESTROY(SDL_HapticClose, false, 'h'),
    DIRECT(SDL_HapticRumbleInit), DIRECT(SDL_HapticRumblePlay), DIRECT(SDL_HapticRumbleStop),
    {}
};
#undef DIRECT
#undef MAIN
#undef DESTROY
#undef SESSION

Entry *const tables[]{sdlEntries, audioEntries, eventEntries};
std::mutex lookupMutex;
bool active = false;
} // namespace

void swapWindow(SDL_Window *window) {
    if (glOffscreen()) return;
    const auto before = std::chrono::steady_clock::now();
    SDL_GL_SwapWindow(window);
    frameStats(before);
}
} // namespace x86b_platform

using namespace x86b_platform;

int x86b_platform_init(void) {
    if (!pthread_main_np() || !x86b_base() || active) return -1;
    SDL_SetMainReady();
    active = true;
    return 0;
}

void x86b_platform_set_background(void) {
    background = true;
    // sdl2-compat forwards these to SDL3. Override guest and environment values.
    for (const auto &[hint, value] : {std::pair{"SDL_MAC_BACKGROUND_APP", "1"},
             std::pair{"SDL_WINDOW_ACTIVATE_WHEN_RAISED", "0"},
             std::pair{"SDL_WINDOW_ACTIVATE_WHEN_SHOWN", "0"},
             std::pair{"SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS", "0"},
             // The silent driver, under both the SDL2 and SDL3 hint names.
             std::pair{"SDL_AUDIODRIVER", "dummy"}, std::pair{"SDL_AUDIO_DRIVER", "dummy"}})
        SDL_SetHintWithPriority(hint, value, SDL_HINT_OVERRIDE);
}

int x86b_platform_has_module(const char *dll, void *) {
    return active && dll && strcasecmp(dll, "sdl2.dll") == 0;
}

x86b_gptr x86b_platform_resolve(const char *dll, const char *name, unsigned, void *user) {
    if (!name || !x86b_platform_has_module(dll, user)) return 0;
    std::lock_guard lock(lookupMutex);
    for (auto *table : tables) {
        for (auto *entry = table; entry->name; ++entry) {
            if (std::strcmp(entry->name, name) != 0) continue;
            if (!entry->guest) entry->guest = x86b_make_host_stub(entry->call, nullptr, entry->name);
            return entry->guest;
        }
    }
    return 0;
}

void x86b_platform_quiesce(void) {
    if (!active || !pthread_main_np()) return;
    closeAudioDevices();
    detachCallbacks();
}

void x86b_platform_shutdown(void) {
    if (!active || !pthread_main_np()) return;
    quitSDL();
    clearHandles("d");
    clearGuestStorage();
    for (auto *table : tables)
        for (auto *entry = table; entry->name; ++entry) entry->guest = 0;
    active = false;
}
