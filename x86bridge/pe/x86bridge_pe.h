#pragma once
#include "x86bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

// Windows modules in the guest window, through Wine's own loader (wine/).
typedef struct {
    // The i386 image the process starts from (a host path) and the arguments after it,
    // which make the guest's command line.
    const char *main_image;
    const char *const *arguments;
    unsigned argument_count;
    // Optional: where the guest looks for the DLLs it loads by name, after the
    // directory of the module that loads them (a host path).
    const char *bin_directory;
    // Optional initial guest working directory (a host path). The default is the host's.
    const char *current_directory;
    void (*log)(const char *);
} x86bp_config;

// Once, after x86b_init: starts Wine. Strings are copied.
int x86bp_init(const x86bp_config *config);
x86b_gptr x86bp_load(const char *path);
int x86bp_free(x86b_gptr module);
// A NULL name and nonzero ordinal request an ordinal export.
x86b_gptr x86bp_proc(x86b_gptr module, const char *name, unsigned ordinal);
x86b_gptr x86bp_module(const char *name);
const char *x86bp_error(void);
// "module.dll+0x1234", or 0 if the address is in no module.
int x86bp_describe(x86b_gptr address, char *out, size_t size);

// The guest process heap, which the mod's allocator also uses: engine code that grows or
// frees a container the mod owns uses it.
x86b_gptr x86bp_heap_alloc(size_t size, int clear);
x86b_gptr x86bp_heap_realloc(x86b_gptr pointer, size_t size);
int       x86bp_heap_free(x86b_gptr pointer);
size_t    x86bp_heap_size(x86b_gptr pointer);

#ifdef __cplusplus
}
#endif
