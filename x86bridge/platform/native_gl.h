#pragma once

#include "x86bridge.h"

struct SDL_Window;

namespace x86b_platform {
struct GLBinding {
    SDL_Window *window;
    x86b_gptr context;
};
GLBinding glCurrentBinding();
void *glNativeProc(const char *name);
int glMakeCurrent(SDL_Window *window, x86b_gptr context);
void swapWindow(SDL_Window *window);
bool backgroundMode();
void *getHandle(char kind, x86b_gptr token);
extern thread_local uint64_t glCalls;
extern thread_local uint64_t d3dCalls;
// Native togl installs a barrier for guest GL calls on its shared context.
extern void (*beforeGuestGL)();
inline void guestGLBarrier() {
    if (beforeGuestGL) beforeGuestGL();
}
} // namespace x86b_platform
