// x86bridge bridge runtime: the support library the generated Source interface adapters
// (bridge/generated, bridge/tests/generated) are written against. See ../../DESIGN.md.
//
// Two kinds of proxy exist:
//   * guest proxy  - a guest-memory object whose vfptrs point at guest vftables made of host
//                    stubs. It stands for a native (host) object the mod calls (g2h).
//   * host proxy   - a native C++ subclass of a host interface whose virtuals run the guest
//                    method with x86b_call. It stands for a mod (guest) object the engine
//                    calls (h2g).
// One registry maps (address, interface) in both directions, so wrapping the same object
// twice gives the same proxy and a round trip returns the original pointer.
#pragma once

#include "x86bridge.h"

#include <atomic>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <type_traits>

namespace xb {

// ---- logging --------------------------------------------------------------------------------
void log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void set_log(void (*fn)(const char *line));
// "client.dll+0x1234" for a guest code address, "0x..." when no module is known.
void describe_guest(x86b_gptr address, char *out, size_t length);
void describe_host(const void *address, char *out, size_t length);

// ---- ABI guard (X86B_ABI_GUARD) ----------------------------------------------------------------
// Set once at start-up from the environment; every check is behind it.
extern bool g_abi_guard;
// A field-copied record (records.cpp): the guest byte ranges its converters copy, and the
// guest's own fields for naming the bytes they leave alone.
struct GuardField {
    const char *name;
    uint16_t offset, size;
};
struct RecordGuard {
    const char *name;
    uint32_t guest_size;
    uint32_t ncopied;
    const uint16_t (*copied)[2]; // {guest offset, bytes}
    uint32_t nfields;
    const GuardField *fields;
};
// The converters call these when g_abi_guard is set: fill before writing a guest copy, back
// before reading one. A copy in this thread's scratch that the guest wrote outside the copied
// ranges is reported (the converter drops what the guest wrote there).
void guard_record_fill(x86b_gptr g, const RecordGuard *record);
void guard_record_back(x86b_gptr g, const RecordGuard *record);

// ---- interface descriptors (generated) -------------------------------------------------------
struct IfaceInfo;

struct GuestSlot {
    x86b_host_fn fn;
    const void *ctx;   // UnsupportedInfo for unsupported slots, else null
    const char *name;  // "IVEngineClient::GetScreenSize" (stub debug name)
};
struct GuestVTable {
    uint32_t offset;   // vfptr offset inside the guest object
    uint32_t count;
    const GuestSlot *slots;
};
struct BaseInfo {
    const IfaceInfo *iface;
    uint32_t guest_offset;          // base subobject offset in the guest layout
    void *(*host_cast)(void *self); // most-derived host pointer -> base host pointer
};
struct HostProxy;
struct IfaceState;
struct IfaceInfo {
    const char *name;
    uint32_t guest_size;       // bytes of vfptrs in a guest proxy object
    uint32_t nvtables;
    const GuestVTable *vtables; // null when there is no g2h adapter
    // h2g: new host proxy for a guest object; returns the interface pointer and its base.
    void *(*make_host)(x86b_gptr guest, HostProxy **base); // null when there is no h2g adapter
    void (*destroy_host)(HostProxy *base);
    uint32_t nbases;
    const BaseInfo *bases;
    IfaceState *state;
};
struct IfaceState {
    std::atomic<int> built{0};
    x86b_gptr vtables[16];
    std::atomic<uint32_t> g2h_calls{0}, h2g_calls{0};
    // For interfaces whose class has data members the mod reads inline (IMaterialVar's
    // m_Type, m_intVal, m_VecVal): copies them from the native object into the guest proxy,
    // after its vfptrs in the i386 layout, whenever the proxy is handed to the mod or called.
    std::atomic<void (*)(const void *host, x86b_gptr proxy)> sync_data{nullptr};
};
// Factory name -> interface. A name starting with '*' matches as a suffix
// ("*_IMaterialProxy003"). An entry with a record function names an engine record (not an
// interface) that reaches the mod as the guest pointer it returns.
struct VersionEntry {
    const char *version;
    const IfaceInfo *iface;
    x86b_gptr (*record)(const void *host) = nullptr;
};
void register_versions(const VersionEntry *entries, size_t count);
// Every generated interface (for choosing the most derived proxy of a guest object).
void register_ifaces(const IfaceInfo *const *list, size_t count);
const IfaceInfo *iface_for_version(const char *version);
const VersionEntry *version_entry(const char *version);

// Describes a slot the generator could not marshal. Calls log and return zero.
enum RetKind : uint8_t { RET_NONE, RET_U32, RET_U64, RET_FLOAT, RET_DOUBLE, RET_SRET };
struct UnsupportedInfo {
    const char *iface;
    const char *method;
    const char *reason;
    uint16_t slot;
    uint16_t pop;     // bytes the callee pops (thiscall args incl. hidden sret)
    RetKind ret;
    bool variadic;    // cdecl: this on the stack, caller pops
    std::atomic<uint32_t> *count;
};
uint32_t g2h_unsupported(x86b_thread *t, void *ctx);
// Host-side counterpart: a host proxy method the guest version lacks or that cannot be
// marshalled. Logs once per method with the host caller.
void h2g_unsupported(const char *iface, const char *method, const char *reason, const void *caller);

// True when the guest object (pointer to its first vfptr) has MSVC RTTI naming `mangled`
// (".?AVConVar_ServerBounded@@") as its class or one of its bases.
bool guest_rtti_derives(x86b_gptr object, const char *mangled);

// ---- registry -------------------------------------------------------------------------------
// Pointer the guest should see for a native object of static type `iface` (exact subobject
// pointer). Creates a guest proxy when needed. `version` is recorded for diagnostics.
x86b_gptr guest_of(void *host, const IfaceInfo *iface, const char *version = nullptr);
// Native pointer (static type `iface`) for a guest object pointer. Creates a host proxy.
void *host_of(x86b_gptr guest, const IfaceInfo *iface);
// Lookups without creating.
x86b_gptr find_guest(void *host, const IfaceInfo *iface);
void *find_host(x86b_gptr guest, const IfaceInfo *iface);
// Object death. retire_native: a native object the guest has a proxy for was destroyed.
// retire_guest: a guest object the host has a proxy for was destroyed (deletes the proxy).
void retire_native(void *host, const IfaceInfo *iface);
void retire_guest(x86b_gptr guest, const IfaceInfo *iface);
// host_of for a native slot that keeps the result (the engine's edict_t::m_pUnk and
// m_pNetworkable, bridge/engine/edicts.cpp). Retiring a host proxy handed out this way calls
// the slot retire hook, so every such slot is converted again before the proxy is freed.
void *host_of_for_slot(x86b_gptr guest, const IfaceInfo *iface);
// The guest object behind the host proxy for (guest, iface) may have been replaced by another
// of the same class: drop the answers its per=object method caches keep.
void forget_answers(x86b_gptr guest, const IfaceInfo *iface);
void set_slot_retire_hook(void (*hook)());
// Advances whenever a host proxy leaves the registry (buried, retired or deleted by the engine).
// Native pointers to host proxies kept across calls (generated method caches) are good only
// for the epoch they were made in.
extern std::atomic<uint32_t> g_host_epoch;
inline uint32_t host_epoch() { return g_host_epoch.load(std::memory_order_acquire); }
// Engine code that keeps native pointers to host proxies hears when one leaves the registry
// (buried, retired or deleted by the engine), before it can be freed. Up to 8 listeners.
void add_host_retire_listener(void (*fn)(const HostProxy *proxy));
// True when `address` is the proxy as its own interface or as one of that interface's bases.
bool host_proxy_is(const HostProxy *proxy, const void *address);
// Buries the host proxy registered for (guest, iface) as if its object had changed class
// (tests and diagnostics). Returns false when there is none.
bool bury_host(x86b_gptr guest, const IfaceInfo *iface, const char *why);
// A guest module (e.g. "bt_sdk_guest.dll") whose IHandleEntity objects without RTTI are taken
// as server (IServerEntity) or client (IClientEntity) entities, like server.dll and client.dll.
void add_entity_module(const char *module, bool server);
struct RegistryStats {
    size_t guest_proxies, host_proxies, entries, retired;
};
RegistryStats registry_stats();

// After a call on a native object whose guest proxy carries a copy of its data members
// (IfaceState::sync_data): refreshes that copy.
void resync(const void *host, const IfaceInfo &info);

template <class T> inline x86b_gptr to_guest(T *p, const IfaceInfo &info, const char *version = nullptr) {
    return p ? guest_of(const_cast<void *>(static_cast<const void *>(p)), &info, version) : 0;
}
template <class T> inline T *to_host(x86b_gptr g, const IfaceInfo &info) {
    return g ? static_cast<T *>(host_of(g, &info)) : nullptr;
}

// Guest proxy record, stored as a 64-bit host pointer just before the proxy's first vfptr.
struct ProxyRecord {
    uint64_t magic;
    void *native;            // static type: the interface the proxy was made for
    const IfaceInfo *iface;
    const char *version;
    x86b_gptr guest;         // complete guest proxy object
    bool dead;
};
ProxyRecord *record_of(x86b_gptr complete_object);
// True for window memory of the bridge's proxy arena: the guest proxies of native objects
// (and interned data), never an object of the mod's.
bool in_proxy_arena(x86b_gptr g);
// The client started a frame (IBaseClientDLL::FrameStageNotify FRAME_START): X86B_FRAME_STATS.
void frame_started();

struct HostProxy;
// ---- proxy guard (proxy_guard.cpp) ------------------------------------------------------------
// Buried and retired host proxies get a trap vtable; freed ones stay quarantined, so a native
// pointer that outlived its proxy reports instead of calling through freed memory.
namespace pguard {
// A buried proxy (still allocated for the grace period): calls are logged and forwarded.
void buried(HostProxy *p, const char *why);
// A proxy about to be deleted (retired, or deleted by the engine): its memory is kept and
// every call through it is fatal, with a report.
void destroying(HostProxy *p, const char *why);
// The grace period of a buried proxy is over: true when the guard keeps it (do not delete it).
bool keep_buried(HostProxy *p);
void release(void *object); // HostProxy::operator delete
struct Stats {
    size_t buried, quarantined, quarantined_now, quarantined_bytes, evicted, fired;
};
Stats stats();
// For fault reports: what a host value is, if a proxy the guard knows. Never blocks.
bool describe(uint64_t value, char *out, size_t length);
} // namespace pguard
// "class CBaseEntity" (its RTTI) or the module symbol for a guest address; false when unreadable.
bool describe_guest_object(x86b_gptr object, char *out, size_t length);

// Base class of every generated host proxy.
struct HostProxy {
    x86b_gptr guest_;          // guest address of the wrapped interface subobject
    const IfaceInfo *iface_;
    void *host_ = nullptr;     // the proxy as iface_ (its complete object), set by host_of
    bool retired_ = false;
    std::atomic<bool> in_slot_{false}; // handed to a native slot cache (host_of_for_slot)
    uint32_t answers_ = 1;     // method caches per=object keep answers while this is unchanged
    HostProxy(x86b_gptr guest, const IfaceInfo *iface) : guest_(guest), iface_(iface) {}
    // Deleted proxies go through the proxy guard (quarantine) instead of straight to free.
    static void operator delete(void *p) noexcept;
    // Called from the generated destructor: when the host deletes the proxy (not a retire),
    // run the guest's deleting destructor if it has one, then drop registry entries.
    void host_proxy_destroyed(void *self, int dtor_this_offset, int dtor_slot);
};

// ---- guest -> host stub helpers ---------------------------------------------------------------
inline uint32_t reg(x86b_thread *t, x86b_reg r) { return x86b_get_reg(t, r); }
inline uint32_t arg(x86b_thread *t, uint32_t i) { return x86b_arg(t, i); }
// Host address of stack dword i (by-value records).
inline void *arg_addr(x86b_thread *t, uint32_t i) {
    return x86b_host(x86b_get_reg(t, X86B_ESP) + 4 * (i + 1));
}
void *self_slow(x86b_thread *t, x86b_gptr this_ptr, uint32_t vfptr_offset, const char *method);
// `this` for a g2h stub: ECX (thiscall) or the first stack dword (variadic, cdecl).
template <class T> inline T *self(x86b_thread *t, uint32_t vfptr_offset, const char *method, bool variadic = false) {
    x86b_gptr g = variadic ? x86b_arg(t, 0) : x86b_get_reg(t, X86B_ECX);
    return static_cast<T *>(self_slow(t, g, vfptr_offset, method));
}
uint32_t bad_this(x86b_thread *t, const char *method, uint32_t pop, RetKind ret);
void exception_in_host(x86b_thread *t, const char *method);

template <class T> inline T load(const void *src) {
    alignas(T) unsigned char buf[sizeof(T)];
    memcpy(buf, src, sizeof(T));
    return *reinterpret_cast<T *>(buf);
}
template <class T> inline T *gptr(uint32_t g) { return static_cast<T *>(x86b_host(g)); }

inline void ret_u32(x86b_thread *t, uint32_t v) { x86b_set_reg(t, X86B_EAX, v); }
inline void ret_u64(x86b_thread *t, uint64_t v) {
    x86b_set_reg(t, X86B_EAX, uint32_t(v));
    x86b_set_reg(t, X86B_EDX, uint32_t(v >> 32));
}
inline void ret_fp(x86b_thread *t, double v) { x86b_set_st0(t, v); }
// Stable guest storage for a by-reference return (per thread ring).
x86b_gptr ret_slot(const void *value, size_t size);
// Host storage for a pointer array the guest returned, n elements and a null after them (per
// thread ring of 4; callers read the array before the next such return in practice).
void **ret_ptr_array(size_t n);
// Guest copy of a host string, interned by content; never freed.
x86b_gptr intern(const char *s);
x86b_gptr intern_w(const wchar_t *s); // UTF-16 copy

// Host wide string from a guest UTF-16 string (lives until the end of the stub).
class WStr {
public:
    explicit WStr(uint32_t guest);
    ~WStr();
    const wchar_t *get() const { return ptr_; }
    operator const wchar_t *() const { return ptr_; }
private:
    wchar_t *ptr_ = nullptr;
    wchar_t small_[128];
};
// Host wchar_t out-buffer for a guest UTF-16 buffer: converted back on destruction.
class WBuf {
public:
    WBuf(uint32_t guest, size_t units);
    ~WBuf();
    wchar_t *get() { return ptr_; }
    operator wchar_t *() { return ptr_; }
private:
    uint32_t guest_;
    size_t units_;
    wchar_t *ptr_ = nullptr;
};
size_t wlen16(const uint16_t *s);
const wchar_t *wstr_from_guest_ring(uint32_t guest); // h2g return of const wchar_t*

// Per-type conversion hooks the engine integration can install (by type name). Mirror
// types default to window address translation; opaque types default to tokens.
// Examples: "ConVar" maps a native ConVar to its window body and back; "model_t" maps a
// native model_t to the engine's window token.
struct TypeHooks {
    const char *name;
    std::atomic<x86b_gptr (*)(const void *host)> to_guest{nullptr};
    std::atomic<void *(*)(x86b_gptr guest)> to_host{nullptr};
    // Copies the guest's side back into the host object after an h2g call that passed it.
    std::atomic<void (*)(void *host, x86b_gptr guest)> back{nullptr};
};
TypeHooks *type_hooks(const char *name); // interned, never freed
#define XB_TYPE(n) ([] { static ::xb::TypeHooks *const h_ = ::xb::type_hooks(n); return h_; }())

// Opaque pointers (void* cookies, incomplete types, FileHandle_t): window addresses pass
// through, other host pointers get a stable 32-bit token that faults if the guest
// dereferences it.
x86b_gptr opaque_to_guest(const void *host, TypeHooks *hooks = nullptr);
void *opaque_to_host(x86b_gptr guest, TypeHooks *hooks = nullptr);
// Mirror types (kept in guest layout by the engine): the same object on both sides.
x86b_gptr mirror_to_guest(const void *host, TypeHooks *hooks);
void *mirror_to_host(x86b_gptr g, TypeHooks *hooks);
// `this` for guest vftables of engine objects kept in guest layout (ConVar bodies): the
// type's to_host hook maps the guest object to the native one.
void *mirror_self(x86b_thread *t, uint32_t vfptr_offset, TypeHooks *hooks, const char *method, bool variadic);
// Guest vftable `index` of a generated interface (built on first use). The engine stores it
// in objects it keeps in guest layout (ConCommandBase::SetGuestVTables).
x86b_gptr guest_vtable(const IfaceInfo *iface, unsigned index);

// Stable-enough storage for a by-reference return converted on the host side (per-thread
// ring of 16 values; callers copy the value immediately in practice).
template <class T> inline const T &ret_ring(const T &v) {
    thread_local T ring[16];
    thread_local unsigned next = 0;
    T &slot = ring[next++ & 15];
    slot = v;
    return slot;
}

// Classes that wrap one 32-bit integer which is wider on the host (CBaseHandle).
template <class T> inline T intlike_from(uint32_t v) { return T((unsigned long)v); }

// Small temporary array for pointer-array parameters.
template <class T> class Temp {
    using U = std::remove_const_t<T>;
public:
    explicit Temp(size_t n) : p_(n <= 8 ? small_ : new U[n]()) {}
    ~Temp() {
        if (p_ != small_) delete[] p_;
    }
    Temp(const Temp &) = delete;
    Temp &operator=(const Temp &) = delete;
    U &operator[](size_t i) { return p_[i]; }
    U *data() { return p_; }
private:
    U small_[8] = {};
    U *p_;
};

// Function pointers: a pool of host trampolines per function type (generated) bound to
// guest functions, and guest stubs bound to host functions.
void *fnptr_to_host(x86b_gptr guest_fn, std::atomic<x86b_gptr> *slots, void *const *table, const char *what);
x86b_gptr fnptr_to_guest(void *host_fn, std::atomic<x86b_gptr> *slots, void *const *table, x86b_host_fn stub,
                         const char *what);
// Integer handles wider on the host than in the guest (VPANEL, ...).
uint32_t handle_to_guest(uint64_t host, const char *domain);
uint64_t handle_to_host(uint32_t guest, const char *domain);
// Narrow a 64-bit host integer to the guest's 32-bit one, logging overflow once.
uint32_t narrow(uint64_t v, bool is_signed, const char *what);
inline uint64_t widen(uint32_t v) { return v == 0xFFFFFFFFu ? ~0ull : v; }

// CreateInterfaceFn in both directions. The guest-side callable wraps returned native
// objects in guest proxies by factory name and vice versa.
typedef void *(*CreateFn)(const char *name, int *rc);
x86b_gptr factory_to_guest(CreateFn host_fn);
CreateFn factory_to_host(x86b_gptr guest_fn);
// Wrap a native interface pointer for the guest by factory name (QueryInterface results).
x86b_gptr wrap_native_by_name(const char *name, void *native);
void *wrap_guest_by_name(const char *name, x86b_gptr guest);

// printf-style formatting of a guest (MSVC i386) variable argument list.
// `first` is the index of the first variadic stack dword.
int format_guest(char *out, size_t size, const char *fmt, x86b_thread *t, uint32_t first);

// ---- host -> guest calls -------------------------------------------------------------------
// Per-thread scratch arena inside the guest window for arguments that must live there.
class Scratch {
public:
    Scratch();
    ~Scratch();
    static x86b_gptr alloc(size_t n, size_t align = 8);
private:
    size_t mark_;
};

class Call {
public:
    // thiscall (variadic=false) or cdecl with `this` first (variadic=true).
    Call(const HostProxy *p, uint32_t this_offset, uint32_t slot, const char *method, bool variadic = false);
    // A plain guest function (cdecl or stdcall).
    Call(x86b_gptr fn, bool stdcall, const char *what);
    // thiscall on a guest object that has no host proxy (`this_ptr` is the vfptr's address).
    Call(x86b_gptr this_ptr, uint32_t slot, const char *method);
    // Run fn(host, guest) after the guest returns (copy-back of hand-converted records).
    void after(void (*fn)(void *host, x86b_gptr guest), void *host, x86b_gptr guest);
    // A mirrored record: its guest form, copied back after the call when its type has a back hook.
    x86b_gptr mirror(const void *host, TypeHooks *hooks);
    void u32(uint32_t v) { push(v); }
    void u64(uint64_t v) { push(uint32_t(v)); push(uint32_t(v >> 32)); }
    void f32(float v) { uint32_t u; memcpy(&u, &v, 4); push(u); }
    void f64(double v) { uint64_t u; memcpy(&u, &v, 8); u64(u); }
    void bytes(const void *p, size_t n);
    // Pointer arguments: window memory passes through; other host memory is copied into
    // scratch (in), copied back after the call (inout/out).
    x86b_gptr in(const void *p, size_t n);
    x86b_gptr inout(void *p, size_t n);
    x86b_gptr str(const char *s);
    x86b_gptr wstr(const wchar_t *s);
    x86b_gptr wbuf(wchar_t *p, size_t units, bool in);
    x86b_gptr sret(size_t n);
    void ptr(x86b_gptr g) { push(g); }
    x86b_value run(x86b_ret ret);
    bool ok() const { return target_ != 0; }
private:
    void push(uint32_t v);
    struct Post {
        void *host;
        x86b_gptr guest;
        uint32_t n;
        uint8_t kind; // 0 bytes, 1 wide, 2 callback
        void (*fn)(void *, x86b_gptr);
    };
    Scratch scratch_;
    x86b_gptr this_;
    x86b_gptr target_;
    const char *method_;
    x86b_conv conv_;
    uint32_t nargs_ = 0;
    uint32_t nposts_ = 0;
    uint32_t args_[96];
    Post posts_[16];
};

// Zero value of any return type for unsupported paths.
alignas(16) extern unsigned char zero_block[4096];
template <class T> struct Zero {
    static T get() {
        if constexpr (std::is_void<T>::value) return;
        else if constexpr (std::is_reference<T>::value) return *reinterpret_cast<std::remove_reference_t<T> *>(zero_block);
        else if constexpr (std::is_default_constructible<T>::value) return T{};
        else return *reinterpret_cast<T *>(zero_block);
    }
};

// Formats a host variadic call for a guest variadic method: the guest receives ("%s", text).
const char *vformat_tmp(const char *fmt, __builtin_va_list ap);

} // namespace xb

// For the host library's factory hook (x86bh_set_factory_adapter): wrap a guest object
// returned by a mod factory in the native proxy for `interface_name`.
extern "C" void *xb_factory_adapter(const char *module, const char *interface_name, x86b_gptr guest_object,
                                    void *user);

namespace xb {

} // namespace xb

#define XB_TRY try {
#define XB_CATCH(t, name) } catch (...) { ::xb::exception_in_host(t, name); }

// Spells a declarator-shaped type (function pointer, array) as a simple type name.
template <class T> using xb_id = T;
