// ABI guard (X86B_ABI_GUARD): runtime checks for layout and extent mistakes at the bridge.
// Internal to the runtime; generated code sees only xb::g_abi_guard and the record hooks in
// xb.h. See ../../docs/abi-guard.md.
#pragma once

#include "xb.h"

namespace xb {
namespace guard {

// Coverage: one call of `method` crossing guest -> host (h2g false) or host -> guest.
void count(const char *method, bool h2g);

// Scratch frames (xb::Scratch) and their allocations. alloc returns 0 when the allocation
// stays in the plain arena (too big, or no guard slot left).
void scratch_push();
void scratch_pop();
x86b_gptr scratch_alloc(size_t n, size_t align);
// What the next scratch allocation is for ("in", "inout", "sret", "str"...), for reports.
extern thread_local const char *t_alloc_kind;
// By-reference returns (ret_slot): a guarded ring. 0 when not available.
x86b_gptr ret_slot(size_t n);

// Opaque pointers. Guest -> host: a window address becomes its alias in an inaccessible host
// reservation (base + g; x86b_guest maps it back). Host -> guest: a host pointer outside the
// window becomes a token in an inaccessible guest region whose spacing leaves room for the
// offsets of a record.
void *alias_of(x86b_gptr g, TypeHooks *hooks);
x86b_gptr token_of(const void *host, TypeHooks *hooks); // 0 when the guard has no room
bool token_back(x86b_gptr g, void **host);              // true when g is a guard token

// An interface conversion of a guest address with no object (no RTTI) behind it.
void nonobject(x86b_gptr g, const IfaceInfo *iface, bool readable);

bool ready(); // regions and filters installed (after the core started)

} // namespace guard
} // namespace xb
