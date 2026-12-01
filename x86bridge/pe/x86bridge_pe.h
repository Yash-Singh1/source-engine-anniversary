#pragma once
#include "x86bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

enum x86bp_binding { X86BP_MISSING, X86BP_STUBBED, X86BP_RESOLVED };

// Configure once after x86b_init. Strings are copied. Paths are host paths.
typedef struct {
    const char *bin_directory;
    const char *executable;
    const char *command_line;
    // Optional engine bindings. Return 0 to use the loader's own resolver.
    x86b_gptr (*resolve)(const char *dll, const char *name, unsigned ordinal, void *user);
    void *user;
    void (*log)(const char *);
    // Layout inspection only. Skip guest execution and leave missing IAT entries zero.
    int inspect_only;
    // Optional. Make a named engine module visible to LoadLibrary even when
    // there is no guest PE on disk. Its exports are supplied by resolve.
    int (*has_module)(const char *dll, void *user);
    // Optional G1 directory. Guest Source DLLs here precede the mod bin
    // directory and the built-in Source DLL shims.
    const char *guest_bin_directory;
    // Optional. Called when the guest ends the process (ExitProcess, or
    // TerminateProcess on itself). It must not return. The default aborts.
    void (*exit_process)(uint32_t code, void *user);
    // Optional initial guest working directory (a host path). The default is
    // the parent of bin_directory.
    const char *current_directory;
} x86bp_config;

int x86bp_init(const x86bp_config *config);
// Call after guest workers have exited, before x86b_shutdown.
void x86bp_shutdown(void);
x86b_gptr x86bp_load(const char *path);
// Map the configured executable from disk as the main module and return its
// entry point (the CRT startup routine, which takes no arguments and ends the
// process). Call once, after x86bp_init and before loading any DLL.
x86b_gptr x86bp_load_executable(void);
int x86bp_free(x86b_gptr module);
// A NULL name and nonzero ordinal request an ordinal export.
x86b_gptr x86bp_proc(x86b_gptr module, const char *name, unsigned ordinal);
x86b_gptr x86bp_module(const char *name);
const char *x86bp_error(void);

// The heap behind the guest's tier0 allocator (g_pMemAlloc, KeyValues memory)
// when the built-in Source shims are in use. Engine code that grows or frees a
// container the mod owns must use it.
x86b_gptr x86bp_heap_alloc(size_t size, int clear);
x86b_gptr x86bp_heap_realloc(x86b_gptr pointer, size_t size);
int       x86bp_heap_free(x86b_gptr pointer);
size_t    x86bp_heap_size(x86b_gptr pointer);
// The guest KeyValues symbol table behind the built-in KeyValuesSystem() shim:
// the symbol of a key name (-1 if absent and !create), and a symbol's name.
int       x86bp_keyvalues_symbol(const char *name, int create);
x86b_gptr x86bp_keyvalues_name(int symbol);

typedef void (*x86bp_import_visitor)(const char *dll, const char *name, unsigned ordinal,
                                     enum x86bp_binding binding, x86b_gptr address, void *user);
void x86bp_imports(x86b_gptr module, x86bp_import_visitor visit, void *user);

#ifdef __cplusplus
}
#endif
