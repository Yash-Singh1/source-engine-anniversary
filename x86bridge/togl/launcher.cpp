#include <SDL.h>
#include <OpenGL/OpenGL.h>
#include "native_gl.h"

#include "togl/linuxwin/dxabstract.h"
#include "appframework/ilaunchermgr.h"
#include "tier0/icommandline.h"
#include <dlfcn.h>

namespace {
class BridgeLauncher final : public ILauncherMgr {
public:
    SDL_Window *window = nullptr;
    PseudoGLContextPtr context = nullptr;
    uint renderedWidth = 0, renderedHeight = 0;
    int swapInterval = -2;
    GLMDisplayDB display;

    bool Connect(CreateInterfaceFn) override { return true; }
    void Disconnect() override {}
    void *QueryInterface(const char *) override { return nullptr; }
    InitReturnVal_t Init() override { return INIT_OK; }
    void Shutdown() override {}

    bool CreateGameWindow(const char *, bool, int, int) override { return false; }
    void IncWindowRefCount() override {}
    void DecWindowRefCount() override {}

    int GetEvents(CCocoaEvent *, int, bool) override { return 0; }
    void SetCursorPosition(int, int) override {}
    void SetWindowFullScreen(bool, int, int) override {}
    bool IsWindowFullScreen() override { return false; }
    void MoveWindow(int, int) override {}
    void SizeWindow(int, int) override {}
    void PumpWindowsMessageLoop() override {}
    void DestroyGameWindow() override {}
    void SetApplicationIcon(const char *) override {}
    void GetMouseDelta(int &x, int &y, bool) override { x = y = 0; }

    void GetNativeDisplayInfo(int index, uint &width, uint &height, uint &refresh) override {
        SDL_DisplayMode mode{};
        SDL_GetDesktopDisplayMode(index, &mode);
        width = mode.w;
        height = mode.h;
        refresh = mode.refresh_rate;
    }

    void RenderedSize(uint &width, uint &height, bool set) override {
        if (set) {
            renderedWidth = width;
            renderedHeight = height;
        } else {
            width = renderedWidth;
            height = renderedHeight;
        }
    }

    void DisplayedSize(uint &width, uint &height) override {
        int w = 0, h = 0;
        SDL_GetWindowSize(window, &w, &h);
        width = w;
        height = h;
    }

    PseudoGLContextPtr GetMainContext() override { return context; }
    PseudoGLContextPtr GetGLContextForWindow(void *) override { return context; }
    PseudoGLContextPtr CreateExtraContext() override { return nullptr; }
    void DeleteContext(PseudoGLContextPtr) override {}
    bool MakeContextCurrent(PseudoGLContextPtr next) override {
        if (x86b_platform::glMakeCurrent(window, x86b_gptr(reinterpret_cast<uintptr_t>(next))) == 0) return true;
        fprintf(stderr, "x86bridge native togl: SDL_GL_MakeCurrent: %s\n", SDL_GetError());
        return false;
    }
    GLMDisplayDB *GetDisplayDB() override { return &display; }
    void GetDesiredPixelFormatAttribsAndRendererInfo(uint **attributes, uint *count,
                                                    GLMRendererInfoFields *info) override {
        if (attributes) *attributes = nullptr;
        if (count) *count = 0;
        if (info) display.GetRendererInfo(0, info);
    }

    void ShowPixels(CShowPixelsParams *params) override {
        if (params->m_onlySyncView) return;
        const int interval = params->m_vsyncEnable ? 1 : 0;
        if (swapInterval != interval) {
            SDL_GL_SetSwapInterval(interval);
            swapInterval = interval;
        }
        // GLMContext::Present blits to GL_BACK with gl_blitmode set.
        x86b_platform::swapWindow(window);
    }

    void GetStackCrawl(CStackCrawlParams *params) override { params->m_frameCount = 0; }
    void WaitUntilUserInput(int) override {}
    void *GetWindowRef() override { return window; }
    void SetMouseVisible(bool) override {}
    void SetMouseCursor(SDL_Cursor *) override {}
    void SetForbidMouseGrab(bool) override {}
    void OnFrameRendered() override {}
    void SetGammaRamp(const uint16 *red, const uint16 *green, const uint16 *blue) override {
        if (!x86b_platform::backgroundMode()) SDL_SetWindowGammaRamp(window, red, green, blue);
    }
    double GetPrevGLSwapWindowTime() override { return 0; }
};

BridgeLauncher *launcher;
CreateInterfaceFn vstdlibFactory;

void *factory(const char *name, int *status) {
    if (strcmp(name, SDLMGR_INTERFACE_VERSION) == 0) {
        if (status) *status = IFACE_OK;
        return launcher;
    }
    return vstdlibFactory(name, status);
}

void *lookup(const char *name, bool &, bool, void *) {
    return x86b_platform::glNativeProc(name);
}
} // namespace


bool initNativeToGL() {
    if (launcher) return true;
    const auto binding = x86b_platform::glCurrentBinding();
    if (!binding.window || !binding.context) return false;
    void *vstdlib = dlopen("@rpath/libvstdlib.dylib", RTLD_LAZY | RTLD_NOLOAD);
    if (!vstdlib) return false;
    vstdlibFactory = reinterpret_cast<CreateInterfaceFn>(dlsym(vstdlib, "CreateInterface"));
    dlclose(vstdlib);
    if (!vstdlibFactory) return false;

    launcher = new BridgeLauncher;
    launcher->window = binding.window;
    launcher->context = reinterpret_cast<PseudoGLContextPtr>(uintptr_t(binding.context));
    const auto context = CGLGetCurrentContext();
    GetOpenGLEntryPoints(lookup);
    ToGLConnectLibraries(factory);
    launcher->display.Populate();

    // The macOS display probes can leave a temporary CGL context current.
    // SDL still tracks the original context and can elide a redundant bind.
    return CGLGetCurrentContext() == context || CGLSetCurrentContext(context) == kCGLNoError;
}

bool useToGLWindow(const SDL_Window *window) {
    return launcher && launcher->window == window;
}

GLMDisplayMode::GLMDisplayMode(uint width, uint height, uint refresh) {
    Init(width, height, refresh);
}
GLMDisplayMode::~GLMDisplayMode() = default;
void GLMDisplayMode::Init(uint width, uint height, uint refresh) {
    m_info.m_modePixelWidth = width;
    m_info.m_modePixelHeight = height;
    m_info.m_modeRefreshHz = refresh;
}
void GLMDisplayMode::Dump(int) {}

void CheckGLError(int line) {
    const auto error = glGetError();
    if (error != GL_NO_ERROR)
        fprintf(stderr, "x86bridge native togl: display probe GL error 0x%x at line %d\n", error, line);
}

// The bridge stores the SDL context token. GLM calls this after MakeCurrent.
CGLContextObj GetCGLContextFromNSGL(PseudoNSGLContextPtr) {
    return CGLGetCurrentContext();
}
