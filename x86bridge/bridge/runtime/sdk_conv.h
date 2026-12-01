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
class KeyValues;
class IFileSystem;
class IBaseFileSystem;

namespace xbsdk {
x86b_gptr ccommand_to_guest(xb::Call &c, CCommand *cmd);
x86b_gptr bfread_to_guest(xb::Call &c, bf_read *buf);
x86b_gptr bfwrite_to_guest(xb::Call &c, bf_write *buf);

// KeyValues trees. The mod keeps its own symbol table and allocator (the PE layer's
// KeyValuesSystem shim and heap), so a tree crossing the boundary is copied:
//   kv_to_host / kv_to_guest     new copy on the other side (the source is untouched)
//   kv_assign_host / _guest      replace a tree's contents in place (inout parameters)
//   kv_free_host / kv_free_guest delete a tree (callee took ownership of the copy's source)
KeyValues *kv_to_host(x86b_gptr guest);
x86b_gptr kv_to_guest(const KeyValues *host);
void kv_assign_host(KeyValues *host, x86b_gptr guest);
void kv_assign_guest(x86b_gptr guest, const KeyValues *host);
void kv_free_host(const KeyValues *host);
void kv_free_guest(x86b_gptr guest);
// Trees the other side keeps (returned by reference): one copy per tree, never freed.
x86b_gptr kv_to_guest_cached(const KeyValues *host);
KeyValues *kv_to_host_cached(x86b_gptr guest);

// Hand-written guest -> host bodies (annotation `method custom name=...`): they read the
// guest arguments and set the return value. Read buffers the filesystem allocates for the
// mod come from the mod's heap, so its own free and FreeOptimalReadBuffer work on them.
void fs_read_file_ex(x86b_thread *t, IFileSystem *fs);
void fs_alloc_optimal_read_buffer(x86b_thread *t, IFileSystem *fs);
void fs_free_optimal_read_buffer(x86b_thread *t, IFileSystem *fs);
// CUtlBuffer & parameters: the mod's buffer is grown through its own heap (tier1/utl_i386.h).
void fs_read_file(x86b_thread *t, IBaseFileSystem *fs);
void fs_read_to_buffer(x86b_thread *t, IFileSystem *fs);
void fs_write_file(x86b_thread *t, IBaseFileSystem *fs);
} // namespace xbsdk
