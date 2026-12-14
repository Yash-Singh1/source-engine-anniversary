// libx86bwine.dylib: Wine in the guest window (wine/). LGPL; the bridge loads it at run time.
#pragma once
#include "x86bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

// After x86b_init: starts Wine in the guest window, as process `argv[0]` (a Windows path
// to an i386 image, the process's main module) with the rest of argv as its command line.
// The calling thread becomes the process's first thread, initialized and ready for x86b_call.
int x86bwine_start(int argc, char *argv[]);
// The i386 ntdll, for finding its exports.
x86b_gptr x86bwine_ntdll(void);

#ifdef __cplusplus
}
#endif
