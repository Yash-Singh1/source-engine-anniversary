// Hand-written host -> guest conversions for SDK records the generator cannot copy field by
// field (annotations: `type <T>* custom name=<name>`). Each copies a host object that is not
// in the guest window into per-call scratch in the mod's i386 layout and copies the
// guest's changes back after the call. Objects already in the window pass through.
// See docs/native-abi-layouts.md for the layouts.
#pragma once
#include "xb.h"

class CCommand;
class bf_read;
class bf_write;

namespace xbsdk {
x86b_gptr ccommand_to_guest(xb::Call &c, CCommand *cmd);
x86b_gptr bfread_to_guest(xb::Call &c, bf_read *buf);
x86b_gptr bfwrite_to_guest(xb::Call &c, bf_write *buf);
} // namespace xbsdk
