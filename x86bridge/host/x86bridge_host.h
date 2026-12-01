// x86bridge host library: run a mod's 32-bit Windows game DLLs inside the native
// arm64 engine. tier0 loads it on demand (public/tier0/guestwindow.h) and calls the
// x86bh_* entry points; see NOTES.md.
#pragma once
#include "x86bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

#define X86BH_EXPORT __attribute__((visibility("default")))

// Load a PE32 DLL (host path). The first load adopts tier0's guest window and
// starts the bridge. Returns an opaque handle, or NULL (the reason is logged).
// Loading the same DLL again returns the same handle with one more reference.
X86BH_EXPORT void *x86bh_load(const char *path);
// Drop one reference; the last one runs DLL_PROCESS_DETACH and unloads.
// Returns the references left.
X86BH_EXPORT int x86bh_unload(void *module);
// The module's guest base address, or 0.
X86BH_EXPORT x86b_gptr x86bh_module_base(void *module);
// A guest export by name, or by ordinal when name is NULL.
X86BH_EXPORT x86b_gptr x86bh_export(void *module, const char *name, unsigned ordinal);

// A host-callable CreateInterface for the module: void *(const char *, int *).
// It calls the guest factory and passes a non-null guest object to the factory
// adapter. Without an adapter it logs the raw pointer and fails the lookup.
typedef void *(*x86bh_create_interface_fn)(const char *name, int *return_code);
X86BH_EXPORT x86bh_create_interface_fn x86bh_factory(void *module);
// Call the guest CreateInterface directly; returns the raw guest pointer or 0.
X86BH_EXPORT x86b_gptr x86bh_create_interface_raw(void *module, const char *name, int *return_code);

// The adapter lane's hook: turn a guest interface object into a native one.
// module is the DLL's file name ("client.dll"), interface_name the requested
// version string. Return NULL to fail the lookup.
typedef void *(*x86bh_factory_adapter)(const char *module, const char *interface_name,
                                       x86b_gptr guest_object, void *user);
X86BH_EXPORT void x86bh_set_factory_adapter(x86bh_factory_adapter adapter, void *user);
X86BH_EXPORT int x86bh_factories_adapted(void);

// Unload every module and stop the bridge. No guest code may be running.
X86BH_EXPORT void x86bh_shutdown(void);

#ifdef __cplusplus
}
#endif
