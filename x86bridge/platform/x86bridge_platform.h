#pragma once
#include "x86bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

// Initialize after x86b_init() on the macOS main thread. Wire resolve and
// has_module into x86bp_config, or call them from the parent's resolver.
int x86b_platform_init(void);
// Unattended runs on a desktop in use. Call right after init: windows stay
// windowed and inactive, and the guest cannot grab, warp or hide the pointer,
// read or write the clipboard, raise a window, open a URL or show a dialog.
void x86b_platform_set_background(void);
int x86b_platform_has_module(const char *dll, void *user);
x86b_gptr x86b_platform_resolve(const char *dll, const char *name, unsigned ordinal, void *user);

// On the main thread, after guest workers are joined and before guest DLL
// detach, close audio and remove callback registrations into guest modules.
void x86b_platform_quiesce(void);

// On the main thread after guest DLL detach and before x86b_shutdown().
// The platform owns SDL lifetime for this process.
void x86b_platform_shutdown(void);

#ifdef __cplusplus
}
#endif
