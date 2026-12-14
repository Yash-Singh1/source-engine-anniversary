// libx86bwine.dylib: Wine in the guest window (wine/). LGPL; the bridge loads it at run time.
#pragma once
#include "x86bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

// Shows a message box of the guest (MessageBox): UTF-8 text and caption, the MB_* style.
// Returns the ID* of the button chosen. Called on the guest thread that opened the box.
typedef int (*x86bwine_message_box_fn)(const char *text, const char *caption, unsigned style);

// After x86b_init: starts Wine in the guest window, as process `argv[0]` (a host path to
// an i386 image, the process's main module) with the rest of argv as its command line.
// image_name, if set, is the host path the process reports as its main image instead
// (GetModuleFileName(NULL)); the file need not exist. message_box, if set, shows the
// guest's message boxes, which nobody sees otherwise. The calling thread becomes the
// process's first thread, initialized and ready for x86b_call.
int x86bwine_start(int argc, char *argv[], const char *image_name, x86bwine_message_box_fn message_box);
// What ExitProcess does after the guest's last call, without ending the host: ends the
// threads the guest created, then runs every DLL's process detach. Once; returns how many
// guest threads there were, or -1.
int x86bwine_shutdown(void);
// The directory of libx86bwine.dylib, which holds Wine's runtime, the process image
// (x86bhost.exe) and the prefix template (prefix/).
const char *x86bwine_directory(void);
// The i386 ntdll, for finding its exports.
x86b_gptr x86bwine_ntdll(void);

#ifdef __cplusplus
}
#endif
