#pragma once
#include "x86bridge.h"

bool x86b_togl_init(int argc, char **argv);
x86b_gptr x86b_togl_resolve(const char *dll, const char *name, unsigned ordinal, void *user);
