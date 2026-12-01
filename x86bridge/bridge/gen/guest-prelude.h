// Forced include for the guest (i686 MSVC ABI) parse of the SDK headers. The SDK expects
// MSVC's headers; the parse uses MinGW's C headers plus these shims. See ../../docs/boundary.md.
#include "tier0/platform.h"
#pragma push_macro("RESTRICT")
#undef RESTRICT
#define RESTRICT
#include "tier1/bitbuf.h"
#pragma pop_macro("RESTRICT")
#include "ssemath-probe.h"
