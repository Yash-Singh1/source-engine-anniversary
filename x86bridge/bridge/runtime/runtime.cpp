// Bridge runtime: proxy registry, guest arenas, marshalling helpers, factories, logging.
#include "xb.h"
#include "abi_guard.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <dlfcn.h>
#include <time.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mutex>
#include <shared_mutex>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <strings.h>
#include <execinfo.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>


namespace xb {

alignas(16) unsigned char zero_block[4096];

// ---- logging --------------------------------------------------------------------------------
static std::atomic<void (*)(const char *)> g_log{nullptr};
void set_log(void (*fn)(const char *)) { g_log.store(fn); }

void log(const char *fmt, ...) {
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (auto fn = g_log.load()) fn(line);
    else fprintf(stderr, "x86bridge: %s\n", line);
}

void describe_guest(x86b_gptr address, char *out, size_t length) {
    if (!x86b_symbolize(address, out, length)) snprintf(out, length, "guest:0x%08x", address);
}

// Read guest memory that may be unmapped or protected (uninitialized out records) without
// faulting.
static bool guest_read(x86b_gptr g, void *out, size_t size) {
    if (!g) return false;
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(uintptr_t(x86b_host(g))), size,
                                  mach_vm_address_t(uintptr_t(out)), &got) == KERN_SUCCESS && got == size;
}

// MSVC RTTI type names of a guest object's class and all its bases, empty without RTTI.
// vftable[-1] -> CompleteObjectLocator { sig, offset, cdOffset, pTypeDescriptor, pClassDescriptor }
// ClassHierarchyDescriptor { sig, attributes, numBaseClasses, pBaseClassArray }
// BaseClassDescriptor { pTypeDescriptor, ... }; TypeDescriptor { pVFTable, spare, name[] }
// Per vftable, since the class behind a vftable never changes: the lookup symbolizes each
// RTTI pointer (to read only module memory), which is too slow for every proxy made or
// replaced (stack trace filters and enumerators reuse their addresses with other classes).
static const std::vector<std::string> &guest_rtti_bases(x86b_gptr object);
static std::vector<std::string> guest_rtti_bases_uncached(x86b_gptr vtable_holder);

static const std::vector<std::string> &guest_rtti_bases(x86b_gptr object) {
    static const std::vector<std::string> none;
    static std::shared_mutex lock;
    static std::unordered_map<uint32_t, std::vector<std::string>> cache; // vftable -> names (stable nodes)
    x86b_gptr vtable = 0;
    if (!guest_read(object, &vtable, 4) || !vtable) return none;
    {
        std::shared_lock read(lock);
        auto it = cache.find(vtable);
        if (it != cache.end()) return it->second;
    }
    std::vector<std::string> names = guest_rtti_bases_uncached(object);
    if (names.empty()) return none; // not a vftable in a module: nothing to remember
    std::unique_lock write(lock);
    return cache.emplace(vtable, std::move(names)).first->second;
}

static std::vector<std::string> guest_rtti_bases_uncached(x86b_gptr object) {
    std::vector<std::string> names;
    // Every RTTI record lives inside a loaded module image; read nothing else.
    auto in_module = [](x86b_gptr g) {
        char where[8];
        return g && x86b_symbolize(g, where, sizeof(where)) && x86b_symbolize(g + 3, where, sizeof(where));
    };
    auto word = [&](x86b_gptr g) -> uint32_t {
        uint32_t v = 0;
        if (in_module(g)) memcpy(&v, x86b_host(g), 4);
        return v;
    };
    // The object is a live guest object (heap or static); its vftable must be in a module.
    x86b_gptr vtable = 0;
    if (!guest_read(object, &vtable, 4) || !in_module(vtable)) return names;
    const x86b_gptr locator = vtable ? word(vtable - 4) : 0;
    const x86b_gptr hierarchy = locator ? word(locator + 16) : 0;
    if (!hierarchy) return names;
    const uint32_t count = word(hierarchy + 8);
    const x86b_gptr bases = word(hierarchy + 12);
    for (uint32_t i = 0; i < count && i < 64 && bases; ++i) {
        const x86b_gptr type = word(word(bases + 4 * i));
        if (type && in_module(type + 8)) names.emplace_back(static_cast<const char *>(x86b_host(type + 8)), 0, 255);
    }
    for (auto &n : names) n = n.c_str(); // stop at the terminator
    return names;
}

bool guest_rtti_derives(x86b_gptr object, const char *mangled) {
    for (const auto &n : guest_rtti_bases(object))
        if (n == mangled) return true;
    return false;
}

void describe_host(const void *address, char *out, size_t length) {
    Dl_info info{};
    if (address && dladdr(address, &info) && info.dli_fname) {
        const char *base = strrchr(info.dli_fname, '/');
        snprintf(out, length, "%s+0x%llx", base ? base + 1 : info.dli_fname,
                 (unsigned long long)((const char *)address - (const char *)info.dli_fbase));
    } else {
        snprintf(out, length, "%p", address);
    }
}

static x86b_gptr guest_return_address(x86b_thread *t) {
    return *static_cast<uint32_t *>(x86b_host(x86b_get_reg(t, X86B_ESP)));
}

// ---- guest arena (proxies, vtables, interned strings) ---------------------------------------
namespace {
constexpr size_t ArenaChunk = 1 << 20;
std::mutex g_arena_mutex;
struct Chunk {
    x86b_gptr base;
    size_t size;
};
std::vector<Chunk> g_chunks;
size_t g_arena_top = 0;
// Lock-free copy of the chunk list for the per-call `this` check.
constexpr size_t MaxChunks = 4096;
Chunk g_chunk_table[MaxChunks];
std::atomic<size_t> g_chunk_count{0};
constexpr uint64_t RecordMagic = 0x78627072786f7931ull; // "xbprxoy1"
std::atomic<uint64_t> g_proxy_low{~0ull}, g_proxy_high{0};

x86b_gptr arena_alloc_locked(size_t n, size_t align) {
    if (g_chunks.empty() || ((g_arena_top + align - 1) & ~(align - 1)) + n > g_chunks.back().size) {
        size_t size = n > ArenaChunk ? (n + 0xffff) & ~size_t(0xffff) : ArenaChunk;
        x86b_gptr base = x86b_map(0, size, X86B_PROT_R | X86B_PROT_W);
        if (!base) {
            log("guest arena: out of guest memory (%zu bytes)", size);
            abort();
        }
        g_chunks.push_back({base, size});
        g_arena_top = 0;
        size_t n = g_chunk_count.load(std::memory_order_relaxed);
        if (n < MaxChunks) {
            g_chunk_table[n] = {base, size};
            g_chunk_count.store(n + 1, std::memory_order_release);
        }
        uint64_t lo = g_proxy_low.load(), hi = g_proxy_high.load();
        if (base < lo) g_proxy_low.store(base);
        if (base + size > hi) g_proxy_high.store(uint64_t(base) + size);
    }
    g_arena_top = (g_arena_top + align - 1) & ~(align - 1);
    x86b_gptr g = g_chunks.back().base + x86b_gptr(g_arena_top);
    g_arena_top += n;
    return g;
}
} // namespace

static x86b_gptr arena_alloc(size_t n, size_t align = 8) {
    std::lock_guard lock(g_arena_mutex);
    return arena_alloc_locked(n, align);
}

static bool in_arena(x86b_gptr g) {
    if (g < g_proxy_low.load(std::memory_order_relaxed) || g >= g_proxy_high.load(std::memory_order_relaxed))
        return false;
    size_t n = g_chunk_count.load(std::memory_order_acquire);
    for (size_t i = n; i-- > 0;)
        if (g >= g_chunk_table[i].base && g - g_chunk_table[i].base < g_chunk_table[i].size) return true;
    return false;
}

// ---- versions ---------------------------------------------------------------------------------
static std::mutex g_versions_mutex;
static std::deque<VersionEntry> g_versions; // entries stay put: version_entry hands them out

void register_versions(const VersionEntry *entries, size_t count) {
    std::lock_guard lock(g_versions_mutex);
    g_versions.insert(g_versions.end(), entries, entries + count);
}

const VersionEntry *version_entry(const char *version) {
    if (!version) return nullptr;
    std::lock_guard lock(g_versions_mutex);
    size_t len = strlen(version);
    for (auto &e : g_versions)
        if (e.version[0] != '*' && strcmp(e.version, version) == 0) return &e;
    for (auto &e : g_versions) {
        if (e.version[0] != '*') continue;
        size_t suffix = strlen(e.version + 1);
        if (len > suffix && strcmp(version + len - suffix, e.version + 1) == 0) return &e;
    }
    return nullptr;
}

const IfaceInfo *iface_for_version(const char *version) {
    const VersionEntry *e = version_entry(version);
    return e ? e->iface : nullptr;
}

// ---- registry -------------------------------------------------------------------------------
namespace {
struct Key {
    uint64_t addr;
    const IfaceInfo *iface;
    bool operator==(const Key &o) const { return addr == o.addr && iface == o.iface; }
};
struct KeyHash {
    size_t operator()(const Key &k) const {
        return std::hash<uint64_t>()(k.addr * 0x9E3779B97F4A7C15ull ^ uint64_t(uintptr_t(k.iface)));
    }
};
struct Owner {
    std::vector<Key> host_keys;  // keys in g_host_to_guest
    std::vector<Key> guest_keys; // keys in g_guest_to_host
    // What each key mapped to when this owner registered it: a key can since belong to a newer
    // proxy (an address reused), and dropping this owner must leave that one alone.
    std::vector<x86b_gptr> host_vals;
    std::vector<uint64_t> guest_vals;
};
std::shared_mutex g_registry;
std::unordered_map<Key, x86b_gptr, KeyHash> g_host_to_guest;
std::unordered_map<Key, uint64_t, KeyHash> g_guest_to_host;
std::unordered_map<ProxyRecord *, Owner> g_guest_proxies;
std::unordered_map<HostProxy *, Owner> g_host_proxies;
size_t g_retired = 0;
std::mutex g_build_mutex;
} // namespace

// X86B_TRACE_RET=<substring>[,<substring>...]: log this, the first argument dwords and the
// result registers (EAX, EDX) of every guest -> host call whose method name contains one of
// them. A diagnostic for the values mod code lays out and draws with.
struct RetTraced {
    uint32_t (*fn)(x86b_thread *, void *);
    void *ctx;
    const char *name;
};
static bool ret_traced(const char *method) {
    static const std::vector<std::string> filters = [] {
        std::vector<std::string> out;
        const char *v = getenv("X86B_TRACE_RET");
        for (std::string_view rest = v ? v : ""; !rest.empty();) {
            const size_t comma = rest.find(',');
            if (comma) out.emplace_back(rest.substr(0, comma));
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
        return out;
    }();
    for (const auto &f : filters)
        if (method && strstr(method, f.c_str())) return true;
    return false;
}
static uint32_t ret_trace_stub(x86b_thread *t, void *p) {
    auto *r = static_cast<RetTraced *>(p);
    const uint32_t self = x86b_get_reg(t, X86B_ECX);
    uint32_t a[5];
    for (uint32_t i = 0; i < 5; ++i) a[i] = x86b_arg(t, i);
    const uint32_t popped = r->fn(t, r->ctx);
    const uint32_t eax = x86b_get_reg(t, X86B_EAX), edx = x86b_get_reg(t, X86B_EDX);
    // Out arguments: the dword each pointer-like argument points at after the call.
    char outs[160];
    int n = 0;
    outs[0] = 0;
    for (uint32_t i = 0; i < 5 && n < int(sizeof(outs)) - 24; ++i) {
        uint32_t v = 0;
        if (a[i] >= 0x10000 && guest_read(a[i], &v, 4))
            n += snprintf(outs + n, sizeof(outs) - size_t(n), " [%u]=%d", i, int32_t(v));
    }
    log("ret %s this %08x args %08x %08x %08x %08x %08x -> eax %08x (%d) edx %08x%s", r->name, self, a[0], a[1],
        a[2], a[3], a[4], eax, int32_t(eax), edx, outs);
    return popped;
}

static void build_vtables(const IfaceInfo *iface) {
    if (iface->state->built.load(std::memory_order_acquire)) return;
    std::lock_guard lock(g_build_mutex);
    if (iface->state->built.load(std::memory_order_relaxed)) return;
    for (uint32_t v = 0; v < iface->nvtables && v < 16; ++v) {
        auto &vt = iface->vtables[v];
        // One dword before the table stands for the complete object locator (none).
        x86b_gptr table = arena_alloc(4 * (vt.count + 1), 8);
        auto *words = static_cast<uint32_t *>(x86b_host(table));
        words[0] = 0;
        for (uint32_t i = 0; i < vt.count; ++i) {
            auto &slot = vt.slots[i];
            if (ret_traced(slot.name))
                words[i + 1] = x86b_make_synced_stub(ret_trace_stub,
                                                   new RetTraced{slot.fn, const_cast<void *>(slot.ctx), slot.name},
                                                   slot.name);
            else
                words[i + 1] = x86b_make_synced_stub(slot.fn, const_cast<void *>(slot.ctx), slot.name);
            if (!words[i + 1]) {
                log("cannot create host stub for %s", slot.name);
                abort();
            }
        }
        iface->state->vtables[v] = table + 4;
    }
    iface->state->built.store(1, std::memory_order_release);
}

// Records are never freed (retired ones stay as tombstones), and every proxy header in the
// arena points at one, so a header read from the arena can be checked without a lock.
static std::mutex g_records_mutex;
static std::unordered_set<const ProxyRecord *> g_all_records;

bool in_proxy_arena(x86b_gptr g) { return in_arena(g); }

ProxyRecord *record_of(x86b_gptr complete) {
    if (complete < 8 || !in_arena(complete - 8)) return nullptr;
    ProxyRecord *rec;
    memcpy(&rec, x86b_host(complete - 8), sizeof(rec));
    // The header is ours only if the word before a vfptr really is a proxy header; anything
    // else in the arena (vtables, strings) must not be dereferenced blindly.
    if (!rec) return nullptr;
    {
        // Per-thread cache of known records (records are never freed).
        thread_local const ProxyRecord *known[1024];
        auto &slot = known[(uintptr_t(rec) >> 4) & 1023];
        if (slot != rec) {
            std::lock_guard lock(g_records_mutex);
            if (!g_all_records.count(rec)) return nullptr;
            slot = rec;
        }
    }
    if (rec->magic != RecordMagic || rec->guest != complete) return nullptr;
    return rec;
}

static void add_pair_locked(Owner &owner, uint64_t host, x86b_gptr guest, const IfaceInfo *iface, bool force) {
    Key hk{host, iface}, gk{guest, iface};
    if (force || !g_host_to_guest.count(hk)) {
        g_host_to_guest[hk] = guest;
        owner.host_keys.push_back(hk);
        owner.host_vals.push_back(guest);
    }
    if (force || !g_guest_to_host.count(gk)) {
        g_guest_to_host[gk] = host;
        owner.guest_keys.push_back(gk);
        owner.guest_vals.push_back(host);
    }
}

// Every interface address of a host proxy -> the guest object behind it, whatever the
// interface: an engine pointer that crosses untyped (opaque) goes back as the guest object.
static std::unordered_map<uint64_t, x86b_gptr> g_proxy_addresses;
// Each guest key of a host proxy -> the guest vfptr it was made for and the interface it was
// made as. The client and the server share one guest heap, and the mod frees objects without
// telling the engine, so an address can come back as an object of another class.
struct ProxyMade {
    uint32_t vfptr;
    const IfaceInfo *made_as;
    HostProxy *base;
    bool typed; // the object had RTTI when the proxy was made (not garbage or half built)
};
static std::unordered_map<Key, ProxyMade, KeyHash> g_proxy_made;

// Each host key of a guest proxy -> the proxy's record, so retiring a native object does
// not scan every proxy.
static std::unordered_map<Key, ProxyRecord *, KeyHash> g_host_key_owner;

static void drop_owner_locked(Owner &owner) {
    for (size_t i = 0; i < owner.host_keys.size(); ++i) {
        const Key &k = owner.host_keys[i];
        auto it = g_host_to_guest.find(k);
        if (it == g_host_to_guest.end() || it->second != owner.host_vals[i]) continue; // a newer owner's
        g_host_to_guest.erase(it);
        auto ait = g_proxy_addresses.find(k.addr);
        if (ait != g_proxy_addresses.end() && ait->second == owner.host_vals[i]) g_proxy_addresses.erase(ait);
        g_host_key_owner.erase(k);
    }
    for (size_t i = 0; i < owner.guest_keys.size(); ++i) {
        const Key &k = owner.guest_keys[i];
        auto it = g_guest_to_host.find(k);
        if (it == g_guest_to_host.end() || it->second != owner.guest_vals[i]) continue; // a newer owner's
        g_guest_to_host.erase(it);
        g_proxy_made.erase(k);
    }
}

x86b_gptr find_guest(void *host, const IfaceInfo *iface) {
    std::shared_lock lock(g_registry);
    auto it = g_host_to_guest.find({uint64_t(uintptr_t(host)), iface});
    return it == g_host_to_guest.end() ? 0 : it->second;
}

void *find_host(x86b_gptr guest, const IfaceInfo *iface) {
    std::shared_lock lock(g_registry);
    auto it = g_guest_to_host.find({guest, iface});
    return it == g_guest_to_host.end() ? nullptr : reinterpret_cast<void *>(uintptr_t(it->second));
}

static x86b_gptr guest_of_impl(void *host, const IfaceInfo *iface, const char *version);

x86b_gptr guest_of(void *host, const IfaceInfo *iface, const char *version) {
    const x86b_gptr g = guest_of_impl(host, iface, version);
    if (g && iface->state && !x86b_guest(host)) // a guest proxy of a native object
        if (auto sync = iface->state->sync_data.load(std::memory_order_relaxed)) sync(host, g);
    return g;
}

void resync(const void *host, const IfaceInfo &info) {
    auto sync = info.state ? info.state->sync_data.load(std::memory_order_relaxed) : nullptr;
    if (!sync) return;
    if (x86b_gptr g = find_guest(const_cast<void *>(host), &info)) sync(host, g);
}

static x86b_gptr guest_of_impl(void *host, const IfaceInfo *iface, const char *version) {
    if (!host) return 0;
    if (x86b_gptr g = find_guest(host, iface)) return g;
    // A guest object's own address that crossed as an untyped pointer (void * proxy data):
    // native objects with vtables never live in the window, so it goes back unchanged.
    if (x86b_gptr g = x86b_guest(host)) return g;
    if (!iface->vtables || !iface->nvtables) {
        log("no guest adapter for native %s %p (version %s)", iface->name, host, version ? version : "-");
        return 0;
    }
    build_vtables(iface);
    std::unique_lock lock(g_registry);
    auto it = g_host_to_guest.find({uint64_t(uintptr_t(host)), iface});
    if (it != g_host_to_guest.end()) return it->second;
    x86b_gptr block;
    {
        std::lock_guard alock(g_arena_mutex);
        block = arena_alloc_locked(8 + (iface->guest_size ? iface->guest_size : 4), 8);
    }
    x86b_gptr g = block + 8;
    auto *rec = new ProxyRecord{RecordMagic, host, iface, version, g, false};
    {
        std::lock_guard rlock(g_records_mutex);
        g_all_records.insert(rec);
    }
    memcpy(x86b_host(block), &rec, sizeof(rec));
    for (uint32_t v = 0; v < iface->nvtables && v < 16; ++v)
        *static_cast<uint32_t *>(x86b_host(g + iface->vtables[v].offset)) = iface->state->vtables[v];
    auto &owner = g_guest_proxies[rec];
    add_pair_locked(owner, uint64_t(uintptr_t(host)), g, iface, true);
    for (uint32_t b = 0; b < iface->nbases; ++b) {
        auto &base = iface->bases[b];
        add_pair_locked(owner, uint64_t(uintptr_t(base.host_cast(host))), g + base.guest_offset, base.iface, false);
    }
    for (auto &k : owner.host_keys) g_host_key_owner[k] = rec;
    return g;
}

// Every generated interface, for choosing the most derived host proxy of a guest object.
static const IfaceInfo *const *g_all_ifaces;
static size_t g_all_iface_count;
static int describe_fault_value(uint64_t value, char *out, size_t length);
void register_ifaces(const IfaceInfo *const *list, size_t count) {
    g_all_ifaces = list;
    g_all_iface_count = count;
    x86b_set_fault_describer(describe_fault_value);
}

// ---- fault reports ------------------------------------------------------------------------
// Signal handler context: nothing here blocks or allocates.

// ".?AVPanel@vgui@@" -> "vgui::Panel".
static void rtti_pretty(const char *mangled, char *out, size_t length) {
    const char *p = mangled;
    if (!strncmp(p, ".?AV", 4) || !strncmp(p, ".?AU", 4)) p += 4;
    const char *parts[8];
    size_t lens[8], n = 0;
    while (*p && *p != '@' && n < 8) {
        const char *q = strchr(p, '@');
        if (!q) q = p + strlen(p);
        parts[n] = p;
        lens[n++] = size_t(q - p);
        p = *q ? q + 1 : q;
    }
    size_t used = 0;
    out[0] = 0;
    for (size_t i = n; i-- > 0 && used + lens[i] + 3 < length;) {
        memcpy(out + used, parts[i], lens[i]);
        used += lens[i];
        if (i) {
            memcpy(out + used, "::", 2);
            used += 2;
        }
        out[used] = 0;
    }
    if (!used) snprintf(out, length, "%s", mangled);
}

// The class of a guest object from its MSVC RTTI (complete object locator -> type descriptor).
static bool guest_class_of(x86b_gptr object, char *out, size_t length) {
    uint32_t vtable = 0, locator = 0, type = 0;
    char where[8];
    if (!guest_read(object, &vtable, 4) || !vtable || !x86b_symbolize(vtable, where, sizeof(where))) return false;
    if (!guest_read(vtable - 4, &locator, 4) || !locator || !guest_read(locator + 12, &type, 4) || !type) return false;
    char name[128] = {};
    for (size_t n = sizeof(name) - 1; n >= 16; n /= 2)
        if (guest_read(type + 8, name, n)) break;
    if (strncmp(name, ".?A", 3) != 0) return false;
    rtti_pretty(name, out, length);
    return true;
}

bool describe_guest_object(x86b_gptr object, char *out, size_t length) {
    if (!object) return false;
    char cls[128];
    if (guest_class_of(object, cls, sizeof(cls))) {
        snprintf(out, length, "an object of class %s", cls);
        return true;
    }
    char sym[160];
    if (x86b_symbolize(object, sym, sizeof(sym))) {
        snprintf(out, length, "%s", sym);
        return true;
    }
    if (in_arena(object)) {
        snprintf(out, length, "bridge arena memory (guest proxies of native objects, interned data)");
        return true;
    }
    uint32_t first = 0;
    if (!guest_read(object, &first, 4)) return false;
    snprintf(out, length, "no object with RTTI (first dword 0x%08x)", first);
    return true;
}

static int describe_fault_value(uint64_t value, char *out, size_t length) {
    if (value < 0x10000) return 0;
    if (pguard::describe(value, out, length)) return 1;
    {
        std::shared_lock lock(g_registry, std::try_to_lock);
        if (lock) {
            auto it = g_proxy_addresses.find(value);
            if (it != g_proxy_addresses.end()) {
                const x86b_gptr g = it->second;
                const char *name = "?";
                for (size_t i = 0; i < g_all_iface_count; ++i) {
                    auto hit = g_guest_to_host.find({g, g_all_ifaces[i]});
                    if (hit != g_guest_to_host.end() && hit->second == value) name = g_all_ifaces[i]->name;
                }
                char what[200] = "nothing readable";
                describe_guest_object(g, what, sizeof(what));
                snprintf(out, length, "a live host proxy of %s for guest 0x%08x (%s)", name, g, what);
                return 1;
            }
        }
    }
    if (const x86b_gptr g = x86b_guest(reinterpret_cast<const void *>(uintptr_t(value)))) {
        char what[200];
        if (describe_guest_object(g, what, sizeof(what)))
            snprintf(out, length, "guest address 0x%08x: %s", g, what);
        else
            snprintf(out, length, "guest address 0x%08x (unmapped)", g);
        return 1;
    }
    return 0;
}

// MSVC RTTI type name of a qualified C++ class name: "vgui::Panel" -> ".?AVPanel@vgui@@".
static std::string rtti_name(const char *qualified, char tag) {
    std::vector<std::string> parts;
    std::string q(qualified);
    for (size_t pos = 0;;) {
        size_t next = q.find("::", pos);
        parts.push_back(q.substr(pos, next == std::string::npos ? std::string::npos : next - pos));
        if (next == std::string::npos) break;
        pos = next + 2;
    }
    std::string out = std::string(".?A") + tag;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) out += *it + "@";
    return out + "@";
}

static bool guest_is(const std::vector<std::string> &bases, const IfaceInfo *info) {
    const std::string v = rtti_name(info->name, 'V'), u = rtti_name(info->name, 'U');
    for (const auto &n : bases)
        if (n == v || n == u) return true;
    return false;
}

// A guest object first seen through a base interface (IHandleEntity from the spatial
// partition) gets the proxy of the most derived bridged interface its RTTI names, so engine
// code may downcast it (IHandleEntity -> IServerUnknown) as it does with native objects.
static const IfaceInfo *most_derived(x86b_gptr guest, const IfaceInfo *iface, uint32_t *offset) {
    const IfaceInfo *best = nullptr;
    *offset = 0;
    // The complete object's RTTI sits behind any of its vfptrs; this one is iface's.
    const std::vector<std::string> &bases = guest_rtti_bases(guest);
    if (bases.empty()) return nullptr;
    for (size_t i = 0; i < g_all_iface_count; ++i) {
        const IfaceInfo *info = g_all_ifaces[i];
        if (info == iface || !info->make_host || (best && info->nbases <= best->nbases)) continue;
        for (uint32_t b = 0; b < info->nbases; ++b) {
            if (info->bases[b].iface != iface) continue;
            const uint32_t off = info->bases[b].guest_offset;
            if (guest_is(bases, info)) {
                best = info;
                *offset = off;
            }
            break;
        }
    }
    return best;
}

extern thread_local const char *t_crossing;

static const IfaceInfo *iface_named(const char *name) {
    for (size_t i = 0; i < g_all_iface_count; ++i)
        if (strcmp(g_all_ifaces[i]->name, name) == 0) return g_all_ifaces[i];
    return nullptr;
}

static const IfaceInfo *handle_entity_iface() {
    static const IfaceInfo *const info = iface_named("IHandleEntity");
    return info;
}

// The entity interface for a guest IHandleEntity whose RTTI names none (no RTTI, or a class the
// bridge has no derived adapter for): IServerEntity when its vftable is in server.dll,
// IClientEntity when it is in client.dll. Anything else gets no proxy (logged once per vftable).
// Further modules whose IHandleEntity objects are entities (tests: their guest DLL stands in
// for server.dll). Set before the first crossing.
static struct {
    char prefix[64]; // "<module>+"
    const char *iface;
} g_entity_modules[4];

void add_entity_module(const char *module, bool server) {
    for (auto &m : g_entity_modules) {
        if (m.prefix[0]) continue;
        snprintf(m.prefix, sizeof(m.prefix), "%s+", module);
        m.iface = server ? "IServerEntity" : "IClientEntity";
        return;
    }
    log("add_entity_module: no room for %s", module);
}

static const IfaceInfo *handle_entity_by_module(x86b_gptr guest, uint32_t vptr, uint32_t *offset) {
    static const IfaceInfo *const server = iface_named("IServerEntity");
    static const IfaceInfo *const client = iface_named("IClientEntity");
    char where[128] = "";
    const bool named = x86b_symbolize(vptr, where, sizeof(where));
    const IfaceInfo *pick = nullptr;
    if (named && !strncasecmp(where, "server.dll+", 11)) pick = server;
    else if (named && !strncasecmp(where, "client.dll+", 11)) pick = client;
    for (const auto &m : g_entity_modules)
        if (!pick && named && m.prefix[0] && !strncasecmp(where, m.prefix, strlen(m.prefix)))
            pick = iface_named(m.iface);
    const auto &bases = guest_rtti_bases(guest);
    if (pick && bases.empty()) {
        for (uint32_t b = 0; b < pick->nbases; ++b) {
            if (pick->bases[b].iface != handle_entity_iface()) continue;
            *offset = pick->bases[b].guest_offset;
            static std::atomic<int> told{0};
            if (told.fetch_add(1) < 8)
                log("guest IHandleEntity 0x%08x (vftable %s, no RTTI) taken as %s", guest, where, pick->name);
            return pick;
        }
    }
    static std::mutex lock;
    static std::unordered_set<uint32_t> told;
    std::lock_guard guard(lock);
    if (told.insert(vptr).second)
        log("no host proxy for guest IHandleEntity 0x%08x: vftable %s, RTTI %s names no bridged entity "
            "interface (engine code would call past IHandleEntity's 4 slots); in or after %s",
            guest, named ? where : "outside any module", bases.empty() ? "none" : bases[0].c_str(),
            t_crossing ? t_crossing : "-");
    return nullptr;
}

// Native slots holding host proxies (the engine's edicts) are told when one of their
// proxies leaves the registry, before it can be freed.
static std::atomic<void (*)()> g_slot_retire_hook{nullptr};
void set_slot_retire_hook(void (*hook)()) { g_slot_retire_hook.store(hook, std::memory_order_release); }

static void slot_proxy_gone(x86b_gptr guest, const char *what) {
    if (auto hook = g_slot_retire_hook.load(std::memory_order_acquire)) hook();
    static std::atomic<int> reported{0};
    if (reported.fetch_add(1) < 16)
        log("slot proxy for guest 0x%08x %s: native slots convert again", guest, what);
}

std::atomic<uint32_t> g_host_epoch{1};

static std::atomic<void (*)(const HostProxy *)> g_retire_listeners[8];
void add_host_retire_listener(void (*fn)(const HostProxy *)) {
    for (auto &slot : g_retire_listeners) {
        void (*none)(const HostProxy *) = nullptr;
        if (slot.load() == fn || slot.compare_exchange_strong(none, fn)) return;
    }
    log("add_host_retire_listener: no room");
}

bool host_proxy_is(const HostProxy *p, const void *address) {
    if (!p || !p->host_ || !address) return false;
    if (address == p->host_) return true;
    for (uint32_t b = 0; b < p->iface_->nbases; ++b)
        if (p->iface_->bases[b].host_cast(p->host_) == address) return true;
    return false;
}

static void note_retired(HostProxy *p, const char *what) {
    g_host_epoch.fetch_add(1, std::memory_order_acq_rel);
    for (auto &slot : g_retire_listeners)
        if (auto fn = slot.load(std::memory_order_acquire)) fn(p);
    if (p && p->in_slot_.load(std::memory_order_acquire)) slot_proxy_gone(p->guest_, what);
}

// Host proxies of guest objects the mod freed without telling the engine (their address
// now holds an object of another class). Out of the registry at once; deleted after a grace
// period, so an engine call already under way on another thread, or one made through a
// pointer the engine read just before, still finds a live object. The guest destructor never
// runs for them: the object it would destroy is gone.
extern thread_local const char *t_crossing;

struct Buried {
    HostProxy *proxy;
    std::chrono::steady_clock::time_point when;
};
static std::deque<Buried> g_graveyard; // under g_registry, oldest first
static constexpr auto kGraveyardGrace = std::chrono::seconds(10);
// X86B_GRAVEYARD_MS=<ms> shortens (or lengthens) the grace period: 0 frees a buried proxy at the
// next sweep, so a native pointer that outlived its proxy faults at once instead of 10 s later.
static std::chrono::steady_clock::duration graveyard_grace() {
    static const auto grace = [] {
        const char *v = getenv("X86B_GRAVEYARD_MS");
        return v ? std::chrono::steady_clock::duration(std::chrono::milliseconds(atoi(v)))
                 : std::chrono::steady_clock::duration(kGraveyardGrace);
    }();
    return grace;
}

static void sweep_graveyard() {
    std::vector<HostProxy *> victims;
    {
        std::unique_lock lock(g_registry);
        const auto limit = std::chrono::steady_clock::now() - graveyard_grace();
        while (!g_graveyard.empty() && g_graveyard.front().when < limit) {
            victims.push_back(g_graveyard.front().proxy);
            g_graveyard.pop_front();
        }
    }
    for (HostProxy *victim : victims) {
        victim->retired_ = true;
        if (!pguard::keep_buried(victim)) victim->iface_->destroy_host(victim);
    }
}

// Takes a host proxy out of the registry into the graveyard. Under g_registry (unique).
static bool bury_locked(HostProxy *base, const char *why) {
    auto pit = g_host_proxies.find(base);
    if (pit == g_host_proxies.end()) return false;
    drop_owner_locked(pit->second);
    g_host_proxies.erase(pit);
    ++g_retired;
    g_graveyard.push_back({base, std::chrono::steady_clock::now()});
    pguard::buried(base, why);
    return true;
}

// A registered host proxy for guest, unless the object at that address is no longer of a
// class implementing the interface the proxy was made as (then its entries are dropped and
// the proxy goes to the graveyard).
static void *find_live_host(x86b_gptr guest, const IfaceInfo *iface) {
    ProxyMade made{};
    void *h;
    {
        std::shared_lock lock(g_registry);
        auto it = g_guest_to_host.find({guest, iface});
        if (it == g_guest_to_host.end()) return nullptr;
        h = reinterpret_cast<void *>(uintptr_t(it->second));
        auto mit = g_proxy_made.find({guest, iface});
        if (mit == g_proxy_made.end()) return h;
        made = mit->second;
    }
    // A plain load: a proxy was made for an object at this address, so it is mapped (the safe
    // read is a system call, too slow for every crossing).
    const uint32_t vfptr = *static_cast<const uint32_t *>(x86b_host(guest));
    if (vfptr == made.vfptr || !vfptr) return h;
    const auto &bases = guest_rtti_bases(guest);
    // A proxy made for an address without RTTI (an uninitialized pointer that crossed) is not
    // kept for the object of a known class that appears there later: it was made as whatever
    // interface that crossing named, possibly far less derived than the object.
    const bool same = bases.empty() || (made.typed && guest_is(bases, made.made_as));
    std::unique_lock lock(g_registry);
    if (same) {
        // The same object between constructors or destructors: keep its proxy.
        auto mit = g_proxy_made.find({guest, iface});
        if (mit != g_proxy_made.end()) mit->second.vfptr = vfptr;
        return h;
    }
    char why[160];
    snprintf(why, sizeof(why), "buried: its guest object became %s (in or after %s)",
             bases.empty() ? "?" : bases[0].c_str(), t_crossing ? t_crossing : "-");
    const bool buried = bury_locked(made.base, why);
    lock.unlock();
    if (buried) note_retired(made.base, "buried (its object changed class)");
    static std::atomic<int> reported{0};
    if (reported.fetch_add(1) < 16)
        log("guest 0x%08x is now %s, no longer a %s: new host proxy (in or after %s)", guest,
            bases.empty() ? "?" : bases[0].c_str(), made.made_as->name, t_crossing);
    sweep_graveyard();
    return nullptr;
}

bool bury_host(x86b_gptr guest, const IfaceInfo *iface, const char *why) {
    HostProxy *base = nullptr;
    {
        std::unique_lock lock(g_registry);
        auto mit = g_proxy_made.find({guest, iface});
        if (mit == g_proxy_made.end()) return false;
        base = mit->second.base; // bury_locked erases the entry
        if (!bury_locked(base, why)) return false;
    }
    note_retired(base, why);
    sweep_graveyard();
    return true;
}

void *host_of(x86b_gptr guest, const IfaceInfo *iface) {
    if (!guest) return nullptr;
    if (void *h = find_live_host(guest, iface)) return h;
    // An object that cannot even be read (a garbage pointer in an uninitialized out record)
    // gets no proxy.
    uint32_t vptr = 0;
    if (!guest_read(guest, &vptr, 4) || !vptr) {
        if (g_abi_guard) guard::nonobject(guest, iface, false);
        return nullptr;
    }
    const bool handle_entity = g_all_ifaces && handle_entity_iface() == iface;
    if (g_all_ifaces) {
        uint32_t offset = 0;
        const IfaceInfo *derived = most_derived(guest, iface, &offset);
        // An IHandleEntity whose RTTI names no bridged derived interface: engine code downcasts
        // every IHandleEntity to IServerUnknown or IClientUnknown and calls past the 4
        // IHandleEntity slots, so a proxy of IHandleEntity alone would send those calls through
        // the end of its vtable. The module its vftable is in says which kind of entity it is.
        if (!derived && handle_entity) derived = handle_entity_by_module(guest, vptr, &offset);
        if (derived) {
            void *hd = host_of(guest - offset, derived);
            if (void *h = find_live_host(guest, iface)) return h;
            // The derived proxy exists but has no entry for this base (another proxy held the key
            // when it was made): give it one rather than make a proxy of the base alone, which
            // engine code would downcast (IHandleEntity -> IServerUnknown).
            if (hd) {
                for (uint32_t b = 0; b < derived->nbases; ++b) {
                    const auto &bi = derived->bases[b];
                    if (bi.iface != iface || bi.guest_offset != offset) continue;
                    std::unique_lock lock(g_registry);
                    auto mit = g_proxy_made.find({guest - offset, derived});
                    if (mit == g_proxy_made.end()) break;
                    auto pit = g_host_proxies.find(mit->second.base);
                    if (pit == g_host_proxies.end()) break;
                    const ProxyMade made = mit->second;
                    void *hb = bi.host_cast(hd);
                    add_pair_locked(pit->second, uint64_t(uintptr_t(hb)), guest, iface, true);
                    g_proxy_addresses[uint64_t(uintptr_t(hb))] = guest;
                    g_proxy_made[{guest, iface}] = made;
                    return hb;
                }
            }
        }
    }
    if (handle_entity) return nullptr; // handle_entity_by_module logged why
    if (!iface->make_host) {
        // A guest proxy passed back as a base type it was not registered under.
        log("no host adapter for guest %s 0x%08x", iface->name, guest);
        return nullptr;
    }
    const bool typed = !guest_rtti_bases(guest).empty();
    if (g_abi_guard && !typed) guard::nonobject(guest, iface, true);
    // Proxies of a dead object at this address that still hold the new proxy's base entries
    // are dropped first (the lookup checks them), so the new proxy gets every entry.
    for (uint32_t b = 0; b < iface->nbases; ++b)
        find_live_host(guest + iface->bases[b].guest_offset, iface->bases[b].iface);
    std::unique_lock lock(g_registry);
    auto it = g_guest_to_host.find({guest, iface});
    if (it != g_guest_to_host.end()) return reinterpret_cast<void *>(uintptr_t(it->second));
    HostProxy *base = nullptr;
    void *h = iface->make_host(guest, &base);
    base->host_ = h;
    static const bool debug = getenv("X86B_DEBUG_PROXIES") != nullptr;
    if (debug) {
        auto bases = guest_rtti_bases(guest);
        log("host proxy %s %p for guest 0x%08x (RTTI: %s, %zu bases) in or after %s", iface->name, h, guest,
            bases.empty() ? "none" : bases[0].c_str(), bases.size(), t_crossing);
    }
    auto &owner = g_host_proxies[base];
    add_pair_locked(owner, uint64_t(uintptr_t(h)), guest, iface, true);
    g_proxy_addresses[uint64_t(uintptr_t(h))] = guest;
    for (uint32_t b = 0; b < iface->nbases; ++b) {
        auto &bi = iface->bases[b];
        add_pair_locked(owner, uint64_t(uintptr_t(bi.host_cast(h))), guest + bi.guest_offset, bi.iface, false);
        g_proxy_addresses.emplace(uint64_t(uintptr_t(bi.host_cast(h))), guest + bi.guest_offset);
    }
    for (auto &k : owner.guest_keys) {
        uint32_t vfptr = 0;
        guest_read(x86b_gptr(k.addr), &vfptr, 4);
        g_proxy_made[k] = {vfptr, iface, base, typed};
    }
    return h;
}

void retire_native(void *host, const IfaceInfo *iface) {
    if (!host) return;
    std::unique_lock lock(g_registry);
    auto kit = g_host_key_owner.find({uint64_t(uintptr_t(host)), iface});
    if (kit == g_host_key_owner.end()) return;
    auto pit = g_guest_proxies.find(kit->second);
    if (pit == g_guest_proxies.end()) return;
    drop_owner_locked(pit->second);
    ProxyRecord *rec = pit->first;
    rec->dead = true;
    rec->native = nullptr;
    g_guest_proxies.erase(pit);
    // The record stays allocated so a stale guest call reports instead of crashing.
    static std::vector<ProxyRecord *> graveyard;
    graveyard.push_back(rec);
    ++g_retired;
}

void retire_guest(x86b_gptr guest, const IfaceInfo *iface) {
    if (!guest) return;
    HostProxy *victim = nullptr;
    {
        std::unique_lock lock(g_registry);
        auto it = g_guest_to_host.find({guest, iface});
        if (it == g_guest_to_host.end()) return;
        for (auto pit = g_host_proxies.begin(); pit != g_host_proxies.end(); ++pit) {
            bool match = false;
            for (auto &k : pit->second.guest_keys)
                if (k.addr == guest && k.iface == iface) { match = true; break; }
            if (!match) continue;
            drop_owner_locked(pit->second);
            victim = pit->first;
            g_host_proxies.erase(pit);
            ++g_retired;
            break;
        }
    }
    if (victim) {
        note_retired(victim, "retired");
        victim->retired_ = true;
        pguard::destroying(victim, "retired (the mod released its object)");
        victim->iface_->destroy_host(victim);
    }
}

void forget_answers(x86b_gptr guest, const IfaceInfo *iface) {
    std::shared_lock lock(g_registry);
    auto it = g_proxy_made.find({guest, iface});
    if (it != g_proxy_made.end() && it->second.base) ++it->second.base->answers_;
}

void *host_of_for_slot(x86b_gptr guest, const IfaceInfo *iface) {
    void *h = host_of(guest, iface);
    if (!h) return nullptr;
    bool gone = false;
    {
        // Under the shared lock nothing retires, so a proxy marked here is seen by its retirement.
        std::shared_lock lock(g_registry);
        auto it = g_guest_to_host.find({guest, iface});
        if (it == g_guest_to_host.end() || it->second != uint64_t(uintptr_t(h))) {
            gone = true; // retired between host_of and here
        } else {
            auto mit = g_proxy_made.find({guest, iface});
            if (mit != g_proxy_made.end() && mit->second.base)
                mit->second.base->in_slot_.store(true, std::memory_order_release);
        }
    }
    if (gone) slot_proxy_gone(guest, "retired while resolving");
    return h;
}

void HostProxy::host_proxy_destroyed(void *, int dtor_this_offset, int dtor_slot) {
    if (retired_) return;
    {
        std::unique_lock lock(g_registry);
        // The engine deleting a buried proxy: its guest object is already gone.
        for (auto bit = g_graveyard.begin(); bit != g_graveyard.end(); ++bit) {
            if (bit->proxy != this) continue;
            g_graveyard.erase(bit);
            retired_ = true;
            lock.unlock();
            pguard::destroying(this, "deleted by the engine");
            return;
        }
        auto it = g_host_proxies.find(this);
        if (it != g_host_proxies.end()) {
            drop_owner_locked(it->second);
            g_host_proxies.erase(it);
            ++g_retired;
        }
    }
    note_retired(this, "deleted by the engine");
    pguard::destroying(this, "deleted by the engine");
    if (dtor_slot >= 0) {
        Call c(this, uint32_t(dtor_this_offset), uint32_t(dtor_slot), "~");
        c.u32(1); // MSVC deleting destructor: flags = delete
        c.run(X86B_RET_U32);
    }
}

RegistryStats registry_stats() {
    std::shared_lock lock(g_registry);
    return {g_guest_proxies.size(), g_host_proxies.size(), g_host_to_guest.size() + g_guest_to_host.size(), g_retired};
}

// ---- g2h stub support -----------------------------------------------------------------------
// X86B_TRACE=<substring>[,<substring>...] logs every crossing whose method name contains one
// of them ("::" for all).
// A leading '+' also logs the host call stack of each matching crossing.
static bool traced(const char *method, bool *host_stack = nullptr) {
    static const std::vector<std::string> filters = [] {
        std::vector<std::string> out;
        const char *v = getenv("X86B_TRACE");
        for (std::string_view rest = v ? v : ""; !rest.empty();) {
            const size_t comma = rest.find(',');
            if (comma) out.emplace_back(rest.substr(0, comma));
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
        return out;
    }();
    if (filters.empty()) return false;
    for (const auto &f : filters) {
        const bool stack = f[0] == '+';
        if (!strstr(method, f.c_str() + stack)) continue;
        if (host_stack) *host_stack = stack;
        return true;
    }
    return false;
}
static void log_host_stack() {
    void *frames[48];
    const int count = backtrace(frames, 48);
    char **names = backtrace_symbols(frames, count);
    for (int i = 2; names && i < count; ++i) log("  host %s", names[i]);
    free(names);
}
static void trace(const char *dir, const char *method, x86b_gptr caller, x86b_thread *t = nullptr,
                  x86b_gptr object = 0) {
    char where[128];
    if (object) snprintf(where, sizeof(where), "guest object 0x%08x", object);
    else describe_guest(caller, where, sizeof(where));
    if (t) {
        // Arguments, with the text of those that point at printable strings.
        char args[512];
        int n = 0;
        for (uint32_t i = 0; i < 4 && n < int(sizeof(args)) - 40; ++i) {
            const uint32_t a = x86b_arg(t, i);
            n += snprintf(args + n, sizeof(args) - size_t(n), " %08x", a);
            char text[24] = {};
            if (a >= 0x10000 && guest_read(a, text, sizeof(text) - 1)) {
                size_t len = 0;
                while (len < sizeof(text) - 1 && text[len] >= 32 && text[len] < 127) ++len;
                if (len >= 1 && (len == sizeof(text) - 1 || text[len] == 0)) {
                    text[len] = 0;
                    n += snprintf(args + n, sizeof(args) - size_t(n), "(\"%s\")", text);
                } else {
                    float f[3];
                    memcpy(f, text, sizeof(f));
                    n += snprintf(args + n, sizeof(args) - size_t(n), "(%g %g %g)", f[0], f[1], f[2]);
                }
            }
        }
        log("trace %s %s from %s args%s", dir, method, where, args);
    } else {
        log("trace %s %s from %s", dir, method, where);
    }
}

// X86B_CALL_STATS=<seconds>: count crossings per method (by its name's address) and log the
// busiest ones, per second, every <seconds>.
namespace {
constexpr size_t StatSlots = 8192;
struct StatSlot {
    std::atomic<const char *> method{nullptr};
    std::atomic<uint64_t> count{0};
    const char *dir;
};
StatSlot g_stats[StatSlots];
int stats_period() {
    static const int period = [] { const char *v = getenv("X86B_CALL_STATS"); return v ? atoi(v) : 0; }();
    return period;
}
void stats_dump(double seconds) {
    struct Row { const char *method, *dir; uint64_t count; };
    std::vector<Row> rows;
    for (auto &slot : g_stats) {
        const char *m = slot.method.load(std::memory_order_relaxed);
        uint64_t c = slot.count.exchange(0, std::memory_order_relaxed);
        if (m && c) rows.push_back({m, slot.dir, c});
    }
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.count > b.count; });
    uint64_t total = 0;
    for (auto &r : rows) total += r.count;
    log("call stats: %.0f crossings/s over %.1f s", total / seconds, seconds);
    static const size_t limit = [] { const char *v = getenv("X86B_CALL_STATS_ROWS"); return v ? size_t(atoi(v)) : 40; }();
    for (size_t i = 0; i < rows.size() && i < limit; ++i)
        log("call stats: %10.0f/s %s %s", rows[i].count / seconds, rows[i].dir, rows[i].method);
}
void stats_count(const char *method, const char *dir) {
    size_t h = (uintptr_t(method) >> 3) * 0x9E3779B97F4A7C15ull >> 51;
    for (size_t probe = 0; probe < 64; ++probe) {
        StatSlot &slot = g_stats[(h + probe) & (StatSlots - 1)];
        const char *cur = slot.method.load(std::memory_order_relaxed);
        if (!cur) {
            if (slot.method.compare_exchange_strong(cur, method)) slot.dir = dir;
            cur = slot.method.load(std::memory_order_relaxed);
        }
        if (cur == method) {
            slot.count.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    static std::atomic<int64_t> last{0};
    const int64_t now = int64_t(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    int64_t prev = last.load(std::memory_order_relaxed);
    if (!prev) { last.compare_exchange_strong(prev, now); return; }
    if (now - prev > int64_t(stats_period()) * 1000000000 && last.compare_exchange_strong(prev, now))
        stats_dump(double(now - prev) / 1e9);
}
} // namespace

// The latest crossing on this thread, for messages from converters that do not know it.
thread_local const char *t_crossing = "";
// Every crossing in both directions, counted for frame statistics only: a shared counter
// costs every thread.
std::atomic<unsigned long long> g_crossings{0};
static const double g_frameStatsInterval = getenv("X86B_FRAME_STATS") ? atof(getenv("X86B_FRAME_STATS")) : 0.0;
static inline void count_crossing() {
    if (g_frameStatsInterval > 0) g_crossings.fetch_add(1, std::memory_order_relaxed);
}

// With X86B_FRAME_STATS=<seconds>: frame times between the client's FRAME_START stages and the
// crossings per frame, every <seconds>.
void frame_started() {
    if (g_frameStatsInterval <= 0) return;
    using Clock = std::chrono::steady_clock;
    static Clock::time_point start, last;
    static std::vector<double> frames;
    static unsigned long long crossingsStart;
    const Clock::time_point now = Clock::now();
    if (last == Clock::time_point()) {
        start = last = now;
        crossingsStart = g_crossings.load(std::memory_order_relaxed);
        return;
    }
    frames.push_back(std::chrono::duration<double, std::milli>(now - last).count());
    last = now;
    const double elapsed = std::chrono::duration<double, std::milli>(now - start).count();
    if (elapsed < g_frameStatsInterval * 1000) return;
    std::sort(frames.begin(), frames.end());
    const size_t n = frames.size();
    const unsigned long long crossings = g_crossings.load(std::memory_order_relaxed);
    fprintf(stderr,
            "x86bridge frames: %zu in %.1f s = %.1f fps, ms p50 %.2f p95 %.2f p99 %.2f max %.1f; crossings/frame %.0f\n",
            n, elapsed / 1000, n * 1000 / elapsed, frames[size_t(.5 * (n - 1))], frames[size_t(.95 * (n - 1))],
            frames[size_t(.99 * (n - 1))], frames.back(), double(crossings - crossingsStart) / n);
    crossingsStart = crossings;
    frames.clear();
    start = now;
}

void *self_slow(x86b_thread *t, x86b_gptr g, uint32_t vfptr_offset, const char *method) {
    t_crossing = method;
    count_crossing();
    if (g_abi_guard) guard::count(method, false);
    if (bool stack = false; traced(method, &stack)) {
        trace("g2h", method, guest_return_address(t), t);
        if (stack) log_host_stack();
    }
    if (stats_period()) stats_count(method, "g2h");
    ProxyRecord *rec = record_of(g - vfptr_offset);
    if (!rec || rec->dead || !rec->native) {
        char where[128];
        describe_guest(guest_return_address(t), where, sizeof(where));
        log("%s: called on %s proxy 0x%08x from %s", method, rec ? "a retired" : "an unknown", g, where);
        return nullptr;
    }
    rec->iface->state->g2h_calls.fetch_add(1, std::memory_order_relaxed);
    if (auto sync = rec->iface->state->sync_data.load(std::memory_order_relaxed)) sync(rec->native, g - vfptr_offset);
    return rec->native;
}

static void zero_return(x86b_thread *t, RetKind ret, uint32_t sret) {
    switch (ret) {
    case RET_NONE: break;
    case RET_U32: x86b_set_reg(t, X86B_EAX, 0); break;
    case RET_U64: x86b_set_reg(t, X86B_EAX, 0); x86b_set_reg(t, X86B_EDX, 0); break;
    case RET_FLOAT:
    case RET_DOUBLE: x86b_set_st0(t, 0.0); break;
    case RET_SRET: x86b_set_reg(t, X86B_EAX, sret); break;
    }
}

uint32_t bad_this(x86b_thread *t, const char *, uint32_t pop, RetKind ret) {
    zero_return(t, ret, ret == RET_SRET ? x86b_arg(t, 0) : 0);
    return pop;
}

void exception_in_host(x86b_thread *t, const char *method) {
    char where[128];
    describe_guest(guest_return_address(t), where, sizeof(where));
    log("%s: native C++ exception stopped at the bridge (called from %s)", method, where);
}

// "Iface::method" for coverage, one string per unsupported slot (never freed).
static const char *unsupported_name(const char *iface, const char *method) {
    static std::mutex m;
    static std::unordered_map<std::string, const char *> names;
    std::string key = std::string(iface) + "::" + method;
    std::lock_guard lock(m);
    auto &slot = names[key];
    if (!slot) slot = strdup(key.c_str());
    return slot;
}

uint32_t g2h_unsupported(x86b_thread *t, void *ctx) {
    auto *info = static_cast<const UnsupportedInfo *>(ctx);
    if (g_abi_guard) guard::count(unsupported_name(info->iface, info->method), false);
    uint32_t n = info->count ? info->count->fetch_add(1) : 0;
    if (n < 4 || (n & (n - 1)) == 0) {
        char where[128];
        describe_guest(guest_return_address(t), where, sizeof(where));
        x86b_gptr self = info->variadic ? x86b_arg(t, 0) : x86b_get_reg(t, X86B_ECX);
        const char *version = nullptr;
        for (uint32_t off = 0; off <= 64 && !version; off += 4)
            if (auto *rec = record_of(self - off)) version = rec->version;
        log("unsupported %s::%s (version %s, slot %u): %s; called from %s [%u calls]", info->iface, info->method,
            version ? version : "?", info->slot, info->reason, where, n + 1);
    }
    uint32_t sret = info->ret == RET_SRET ? x86b_arg(t, info->variadic ? 1 : 0) : 0;
    zero_return(t, info->ret, sret);
    return info->variadic ? 0 : info->pop;
}

void h2g_unsupported(const char *iface, const char *method, const char *reason, const void *caller) {
    if (g_abi_guard) guard::count(unsupported_name(iface, method), true);
    static std::mutex m;
    static std::unordered_map<std::string, uint32_t> counts;
    uint32_t n;
    {
        std::lock_guard lock(m);
        n = counts[std::string(iface) + "::" + method]++;
    }
    if (n < 4 || (n & (n - 1)) == 0) {
        char where[128];
        describe_host(caller, where, sizeof(where));
        log("unsupported host call %s::%s: %s; called from %s [%u calls]", iface, method, reason, where, n + 1);
    }
}

// ---- per-thread guest scratch ---------------------------------------------------------------
namespace {
struct ScratchArena {
    x86b_gptr base = 0;
    size_t size = 0, top = 0;
    std::vector<std::pair<x86b_gptr, size_t>> big; // oversized allocations, freed at release
    std::vector<size_t> big_marks;
    ~ScratchArena() {
        if (base) x86b_unmap(base, size);
        for (auto &b : big) x86b_unmap(b.first, b.second);
    }
};
thread_local ScratchArena t_scratch;
constexpr size_t ScratchSize = 1 << 20;
} // namespace

Scratch::Scratch() : mark_(t_scratch.top) {
    t_scratch.big_marks.push_back(t_scratch.big.size());
    if (g_abi_guard) guard::scratch_push();
}
Scratch::~Scratch() {
    if (g_abi_guard) guard::scratch_pop();
    t_scratch.top = mark_;
    size_t keep = t_scratch.big_marks.back();
    t_scratch.big_marks.pop_back();
    while (t_scratch.big.size() > keep) {
        x86b_unmap(t_scratch.big.back().first, t_scratch.big.back().second);
        t_scratch.big.pop_back();
    }
}

x86b_gptr Scratch::alloc(size_t n, size_t align) {
    // ABI guard: the copy ends against an inaccessible page.
    if (g_abi_guard)
        if (x86b_gptr g = guard::scratch_alloc(n, align)) return g;
    auto &s = t_scratch;
    if (!s.base) {
        s.base = x86b_map(0, ScratchSize, X86B_PROT_R | X86B_PROT_W);
        s.size = ScratchSize;
        if (!s.base) {
            log("cannot map guest scratch");
            abort();
        }
    }
    size_t top = (s.top + align - 1) & ~(align - 1);
    if (top + n > s.size || n > s.size / 4) {
        size_t size = (n + 0xffff) & ~size_t(0xffff);
        x86b_gptr g = x86b_map(0, size, X86B_PROT_R | X86B_PROT_W);
        if (!g) {
            log("cannot map %zu bytes of guest scratch", n);
            abort();
        }
        s.big.push_back({g, size});
        return g;
    }
    s.top = top + n;
    // Zero filled: a converter that leaves a guest field alone (a field the host record does
    // not have) gives the guest zero there, not what an earlier call left.
    if (n <= 4096) memset(x86b_host(s.base + x86b_gptr(top)), 0, n);
    return s.base + x86b_gptr(top);
}

// ---- strings ----------------------------------------------------------------------------------
static std::mutex g_intern_mutex;
static std::unordered_map<std::string, x86b_gptr> g_interned;
static std::unordered_map<std::u16string, x86b_gptr> g_interned_w;

x86b_gptr intern(const char *s) {
    if (!s) return 0;
    if (x86b_gptr g = x86b_guest(s)) return g;
    std::lock_guard lock(g_intern_mutex);
    auto it = g_interned.find(s);
    if (it != g_interned.end()) return it->second;
    size_t n = strlen(s) + 1;
    x86b_gptr g = arena_alloc(n, 4);
    memcpy(x86b_host(g), s, n);
    g_interned.emplace(s, g);
    if (g_interned.size() % 10000 == 0) log("interned %zu host strings for the guest", g_interned.size());
    return g;
}

static std::u16string to_utf16(const wchar_t *s) {
    std::u16string out;
    for (; *s; ++s) {
        uint32_t c = uint32_t(*s);
        if (c >= 0x10000) {
            c -= 0x10000;
            out.push_back(char16_t(0xD800 + (c >> 10)));
            out.push_back(char16_t(0xDC00 + (c & 0x3FF)));
        } else {
            out.push_back(char16_t(c));
        }
    }
    return out;
}

// Decode up to `units` UTF-16 units (stop at NUL) into out (capacity cap wchar_t incl. NUL).
static size_t from_utf16(const uint16_t *s, size_t units, wchar_t *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < units && s[i] && o + 1 < cap; ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < units && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        }
        out[o++] = wchar_t(c);
    }
    if (cap) out[o] = 0;
    return o;
}

size_t wlen16(const uint16_t *s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

x86b_gptr intern_w(const wchar_t *s) {
    if (!s) return 0;
    auto u = to_utf16(s);
    std::lock_guard lock(g_intern_mutex);
    auto it = g_interned_w.find(u);
    if (it != g_interned_w.end()) return it->second;
    size_t bytes = (u.size() + 1) * 2;
    x86b_gptr g = arena_alloc(bytes, 4);
    memcpy(x86b_host(g), u.c_str(), bytes);
    g_interned_w.emplace(u, g);
    return g;
}

WStr::WStr(uint32_t guest) {
    if (!guest) return;
    auto *s = static_cast<const uint16_t *>(x86b_host(guest));
    size_t n = wlen16(s);
    ptr_ = n < 128 ? small_ : static_cast<wchar_t *>(malloc((n + 1) * sizeof(wchar_t)));
    from_utf16(s, n, ptr_, n + 1);
}
WStr::~WStr() {
    if (ptr_ && ptr_ != small_) free(ptr_);
}

WBuf::WBuf(uint32_t guest, size_t units) : guest_(guest), units_(units) {
    if (!guest) return;
    ptr_ = static_cast<wchar_t *>(calloc(units + 1, sizeof(wchar_t)));
    from_utf16(static_cast<const uint16_t *>(x86b_host(guest)), units, ptr_, units + 1);
}
WBuf::~WBuf() {
    if (!ptr_) return;
    auto u = to_utf16(ptr_);
    size_t n = u.size() < units_ ? u.size() : (units_ ? units_ - 1 : 0);
    if (units_) {
        memcpy(x86b_host(guest_), u.data(), n * 2);
        static_cast<uint16_t *>(x86b_host(guest_))[n] = 0;
    }
    free(ptr_);
}

const wchar_t *wstr_from_guest_ring(uint32_t guest) {
    if (!guest) return nullptr;
    thread_local std::wstring ring[16];
    thread_local unsigned next = 0;
    auto &slot = ring[next++ & 15];
    auto *s = static_cast<const uint16_t *>(x86b_host(guest));
    size_t n = wlen16(s);
    slot.assign(n + 1, L'\0');
    from_utf16(s, n, slot.data(), n + 1);
    return slot.c_str();
}

x86b_gptr ret_slot(const void *value, size_t size) {
    if (g_abi_guard)
        if (x86b_gptr g = guard::ret_slot(size)) {
            memcpy(x86b_host(g), value, size);
            return g;
        }
    thread_local x86b_gptr ring = 0;
    thread_local size_t top = 0;
    constexpr size_t RingSize = 64 * 1024;
    if (size > RingSize) {
        // One large snapshot per thread. Polling APIs can return an array larger
        // than the ring and keep the snapshot until the next poll.
        struct LargeReturn {
            x86b_gptr guest = 0;
            size_t capacity = 0;
            ~LargeReturn() { if (guest) x86b_unmap(guest, capacity); }
        };
        thread_local LargeReturn large;
        if (size > large.capacity) {
            x86b_gptr guest = x86b_map(0, size, X86B_PROT_R | X86B_PROT_W);
            if (!guest) return 0;
            if (large.guest) x86b_unmap(large.guest, large.capacity);
            large.guest = guest;
            large.capacity = size;
        }
        memcpy(x86b_host(large.guest), value, size);
        return large.guest;
    }
    if (!ring) ring = arena_alloc(RingSize, 16);
    const size_t slotSize = std::max<size_t>(16, (size + 15) & ~size_t(15));
    if (top + slotSize > RingSize) top = 0;
    x86b_gptr g = ring + x86b_gptr(top);
    top += slotSize;
    memcpy(x86b_host(g), value, size);
    return g;
}

void **ret_ptr_array(size_t n) {
    thread_local std::vector<void *> ring[4];
    thread_local unsigned next = 0;
    auto &slot = ring[next++ & 3];
    slot.assign(n + 1, nullptr);
    return slot.data();
}

// ---- opaque pointers and handles ------------------------------------------------------------
namespace {
std::mutex g_opaque_mutex;
x86b_gptr g_opaque_base = 0;
constexpr size_t OpaqueRegion = 16 << 20;
std::unordered_map<const void *, x86b_gptr> g_opaque_tokens;
std::vector<const void *> g_opaque_values;
struct HandleDomain {
    std::unordered_map<uint64_t, uint32_t> tokens;
    std::vector<uint64_t> values;
};
std::unordered_map<std::string, HandleDomain> g_handles;
} // namespace

// ---- type hooks ---------------------------------------------------------------------------
TypeHooks *type_hooks(const char *name) {
    static std::mutex m;
    static std::unordered_map<std::string, TypeHooks *> all;
    std::lock_guard lock(m);
    auto &slot = all[name];
    if (!slot) {
        slot = new TypeHooks;
        slot->name = strdup(name);
    }
    return slot;
}

x86b_gptr mirror_to_guest(const void *host, TypeHooks *hooks) {
    if (!host) return 0;
    if (hooks)
        if (auto fn = hooks->to_guest.load(std::memory_order_acquire)) return fn(host);
    x86b_gptr g = x86b_guest(host);
    if (!g) {
        static std::atomic<int> reported{0};
        if (reported.fetch_add(1) < 32)
            log("%s %p is not in the guest window; the engine must keep it in guest layout",
                hooks ? hooks->name : "mirror", host);
    }
    return g;
}

void *mirror_to_host(x86b_gptr g, TypeHooks *hooks) {
    if (!g) return nullptr;
    if (hooks)
        if (auto fn = hooks->to_host.load(std::memory_order_acquire)) return fn(g);
    return x86b_host(g);
}

void *mirror_self(x86b_thread *t, uint32_t vfptr_offset, TypeHooks *hooks, const char *method, bool variadic) {
    if (g_abi_guard) guard::count(method, false);
    x86b_gptr g = (variadic ? x86b_arg(t, 0) : x86b_get_reg(t, X86B_ECX)) - vfptr_offset;
    auto fn = hooks ? hooks->to_host.load(std::memory_order_acquire) : nullptr;
    void *native = fn ? fn(g) : nullptr;
    if (!native) {
        char where[128];
        describe_guest(guest_return_address(t), where, sizeof(where));
        log("%s: no native object for guest %s 0x%08x (called from %s)", method, hooks ? hooks->name : "?", g, where);
    }
    return native;
}

x86b_gptr guest_vtable(const IfaceInfo *iface, unsigned index) {
    if (!iface || index >= iface->nvtables || index >= 16) return 0;
    build_vtables(iface);
    return iface->state->vtables[index];
}

x86b_gptr opaque_to_guest(const void *host, TypeHooks *hooks) {
    if (!host) return 0;
    if (hooks)
        if (auto fn = hooks->to_guest.load(std::memory_order_acquire)) return fn(host);
    if (x86b_gptr g = x86b_guest(host)) return g;
    {
        // A host proxy of a guest object (the engine's own traces keep IHandleEntity proxies in
        // trace_t::m_pEnt, then pass them on as CBaseEntity *).
        std::shared_lock lock(g_registry);
        auto it = g_proxy_addresses.find(uint64_t(uintptr_t(host)));
        if (it != g_proxy_addresses.end()) return it->second;
    }
    if (g_abi_guard)
        if (x86b_gptr token = guard::token_of(host, hooks)) return token;
    std::lock_guard lock(g_opaque_mutex);
    auto it = g_opaque_tokens.find(host);
    if (it != g_opaque_tokens.end()) return it->second;
    if (!g_opaque_base) {
        g_opaque_base = x86b_map(0, OpaqueRegion, 0);
        if (!g_opaque_base) {
            log("cannot reserve the opaque token region");
            abort();
        }
    }
    size_t index = g_opaque_values.size();
    if ((index + 1) * 16 >= OpaqueRegion) {
        log("opaque token region full");
        abort();
    }
    x86b_gptr token = g_opaque_base + x86b_gptr(16 * (index + 1));
    g_opaque_values.push_back(host);
    g_opaque_tokens.emplace(host, token);
    static const bool debug = getenv("X86B_DEBUG_OPAQUE") != nullptr;
    if (debug) log("opaque token 0x%08x for %s %p in or after %s", token, hooks ? hooks->name : "void *", host, t_crossing);
    return token;
}

void *opaque_to_host(x86b_gptr guest, TypeHooks *hooks) {
    if (!guest) return nullptr;
    if (hooks)
        if (auto fn = hooks->to_host.load(std::memory_order_acquire)) return fn(guest);
    if (g_abi_guard)
        if (void *host = nullptr; guard::token_back(guest, &host)) return host;
    if (g_opaque_base && guest >= g_opaque_base && guest - g_opaque_base < OpaqueRegion) {
        std::lock_guard lock(g_opaque_mutex);
        size_t index = (guest - g_opaque_base) / 16;
        if (index >= 1 && index <= g_opaque_values.size()) return const_cast<void *>(g_opaque_values[index - 1]);
        log("unknown opaque token 0x%08x (%s) in or after %s", guest, hooks ? hooks->name : "void *", t_crossing);
        return nullptr;
    }
    // ABI guard: the host sees an inaccessible alias of the address; a dereference is reported.
    if (g_abi_guard) return guard::alias_of(guest, hooks);
    return x86b_host(guest);
}


uint32_t handle_to_guest(uint64_t host, const char *domain) {
    if (host == 0) return 0;
    if (host == ~0ull || host == 0xFFFFFFFFull) return 0xFFFFFFFFu;
    if (host < 0x80000000ull) return uint32_t(host);
    std::lock_guard lock(g_opaque_mutex);
    auto &d = g_handles[domain];
    auto it = d.tokens.find(host);
    if (it != d.tokens.end()) return it->second;
    uint32_t token = 0x80000000u | uint32_t(d.values.size());
    d.values.push_back(host);
    d.tokens.emplace(host, token);
    return token;
}

uint64_t handle_to_host(uint32_t guest, const char *domain) {
    if (guest == 0xFFFFFFFFu) return ~0ull;
    if (guest < 0x80000000u) return guest;
    std::lock_guard lock(g_opaque_mutex);
    auto &d = g_handles[domain];
    uint32_t index = guest & 0x7FFFFFFFu;
    if (index < d.values.size()) return d.values[index];
    return guest;
}

uint32_t narrow(uint64_t v, bool is_signed, const char *what) {
    bool fits = is_signed ? (int64_t(v) >= INT32_MIN && int64_t(v) <= INT32_MAX) : (v <= 0xFFFFFFFFull || v == ~0ull);
    if (!fits) {
        static std::atomic<int> reported{0};
        if (reported.fetch_add(1) < 16) log("%s: value 0x%llx does not fit the guest's 32-bit type", what, (unsigned long long)v);
    }
    return uint32_t(v);
}

// ---- factories ------------------------------------------------------------------------------
x86b_gptr wrap_native_by_name(const char *name, void *native) {
    if (!native) return 0;
    const VersionEntry *entry = version_entry(name);
    if (entry && entry->record) return entry->record(native);
    const IfaceInfo *iface = entry ? entry->iface : nullptr;
    if (!iface) {
        log("factory: no adapter for interface %s; returning NULL to the mod", name ? name : "(null)");
        return 0;
    }
    return guest_of(native, iface, name);
}

void *wrap_guest_by_name(const char *name, x86b_gptr guest) {
    if (!guest) return nullptr;
    const IfaceInfo *iface = iface_for_version(name);
    if (!iface) {
        log("factory: no adapter for mod interface %s; returning NULL to the engine", name ? name : "(null)");
        return nullptr;
    }
    return host_of(guest, iface);
}

namespace {
std::mutex g_factory_mutex;
std::unordered_map<CreateFn, x86b_gptr> g_host_factories;   // host fn -> guest stub
std::unordered_map<x86b_gptr, CreateFn> g_factory_stubs;    // guest stub -> host fn
constexpr int FactorySlots = 64;
x86b_gptr g_guest_factories[FactorySlots];
int g_guest_factory_count = 0;

uint32_t factory_stub(x86b_thread *t, void *ctx) {
    auto fn = reinterpret_cast<CreateFn>(ctx);
    const char *name = static_cast<const char *>(x86b_host(x86b_arg(t, 0)));
    x86b_gptr rc_g = x86b_arg(t, 1);
    int rc = 0;
    void *native = nullptr;
    try {
        native = fn(name, &rc);
    } catch (...) {
        log("factory %s: native C++ exception", name ? name : "(null)");
    }
    x86b_gptr g = native ? wrap_native_by_name(name, native) : 0;
    if (rc_g) *static_cast<int32_t *>(x86b_host(rc_g)) = g ? 0 : 1;
    x86b_set_reg(t, X86B_EAX, g);
    return 0; // cdecl
}

void *call_guest_factory(int index, const char *name, int *rc) {
    x86b_gptr fn = g_guest_factories[index];
    Scratch scratch;
    x86b_gptr gname = 0;
    if (name) {
        size_t n = strlen(name) + 1;
        gname = Scratch::alloc(n, 1);
        memcpy(x86b_host(gname), name, n);
    }
    x86b_gptr grc = Scratch::alloc(4, 4);
    *static_cast<int32_t *>(x86b_host(grc)) = 0;
    uint32_t args[2] = {gname, grc};
    x86b_call_desc d{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 2};
    x86b_gptr g = x86b_call(fn, &d).u32;
    void *host = g ? wrap_guest_by_name(name, g) : nullptr;
    if (rc) *rc = host ? 0 : 1;
    return host;
}

template <int N> void *factory_trampoline(const char *name, int *rc) { return call_guest_factory(N, name, rc); }
template <int... I> struct TrampolineTable {
    static constexpr CreateFn fns[] = {&factory_trampoline<I>...};
};
template <int N, int... I> struct MakeTable : MakeTable<N - 1, N - 1, I...> {};
template <int... I> struct MakeTable<0, I...> {
    using type = TrampolineTable<I...>;
};
using Trampolines = MakeTable<FactorySlots>::type;
} // namespace

x86b_gptr factory_to_guest(CreateFn host_fn) {
    if (!host_fn) return 0;
    std::lock_guard lock(g_factory_mutex);
    for (int i = 0; i < g_guest_factory_count; ++i)
        if (Trampolines::fns[i] == host_fn) return g_guest_factories[i];
    auto it = g_host_factories.find(host_fn);
    if (it != g_host_factories.end()) return it->second;
    x86b_gptr stub = x86b_make_synced_stub(factory_stub, reinterpret_cast<void *>(host_fn), "CreateInterfaceFn");
    g_host_factories.emplace(host_fn, stub);
    g_factory_stubs.emplace(stub, host_fn);
    return stub;
}

CreateFn factory_to_host(x86b_gptr guest_fn) {
    if (!guest_fn) return nullptr;
    std::lock_guard lock(g_factory_mutex);
    auto it = g_factory_stubs.find(guest_fn);
    if (it != g_factory_stubs.end()) return it->second;
    for (int i = 0; i < g_guest_factory_count; ++i)
        if (g_guest_factories[i] == guest_fn) return Trampolines::fns[i];
    if (g_guest_factory_count == FactorySlots) {
        log("too many guest factories");
        return nullptr;
    }
    g_guest_factories[g_guest_factory_count] = guest_fn;
    return Trampolines::fns[g_guest_factory_count++];
}

// ---- function pointers ----------------------------------------------------------------------
namespace {
std::mutex g_fn_mutex;
std::unordered_map<void *, x86b_gptr> g_fn_stubs;     // host fn -> guest stub
std::unordered_map<x86b_gptr, void *> g_fn_stub_host; // guest stub -> host fn
} // namespace

void *fnptr_to_host(x86b_gptr g, std::atomic<x86b_gptr> *slots, void *const *table, const char *what) {
    if (!g) return nullptr;
    {
        std::lock_guard lock(g_fn_mutex);
        auto it = g_fn_stub_host.find(g);
        if (it != g_fn_stub_host.end()) return it->second;
    }
    if (!table) {
        log("%s: guest function 0x%08x cannot be called from the host (unsupported signature)", what, g);
        return nullptr;
    }
    for (int i = 0; i < 32; ++i)
        if (slots[i].load(std::memory_order_acquire) == g) return table[i];
    for (int i = 0; i < 32; ++i) {
        x86b_gptr expected = 0;
        if (slots[i].compare_exchange_strong(expected, g)) return table[i];
        if (expected == g) return table[i];
    }
    log("%s: all 32 trampolines in use", what);
    return nullptr;
}

x86b_gptr fnptr_to_guest(void *f, std::atomic<x86b_gptr> *slots, void *const *table, x86b_host_fn stub,
                         const char *what) {
    if (!f) return 0;
    if (table)
        for (int i = 0; i < 32; ++i)
            if (table[i] == f) return slots[i].load(std::memory_order_acquire);
    if (!stub) {
        log("%s: host function %p cannot be called from the guest (unsupported signature)", what, f);
        return 0;
    }
    std::lock_guard lock(g_fn_mutex);
    auto it = g_fn_stubs.find(f);
    if (it != g_fn_stubs.end()) return it->second;
    x86b_gptr g = x86b_make_synced_stub(stub, f, what);
    g_fn_stubs.emplace(f, g);
    g_fn_stub_host.emplace(g, f);
    return g;
}

// ---- host -> guest calls --------------------------------------------------------------------
Call::Call(x86b_gptr fn, bool stdcall, const char *what)
    : this_(0), target_(fn), method_(what), conv_(stdcall ? X86B_STDCALL : X86B_CDECL) {
    count_crossing();
    if (g_abi_guard) guard::count(what, true);
    if (stats_period()) stats_count(what, "h2g");
    if (!fn) log("%s: null guest function", what);
}

Call::Call(x86b_gptr this_ptr, uint32_t slot, const char *method)
    : this_(this_ptr), target_(0), method_(method), conv_(X86B_THISCALL) {
    count_crossing();
    if (g_abi_guard) guard::count(method, true);
    if (stats_period()) stats_count(method, "h2g");
    x86b_gptr vptr = this_ptr ? *static_cast<uint32_t *>(x86b_host(this_ptr)) : 0;
    if (vptr) target_ = *static_cast<uint32_t *>(x86b_host(vptr + 4 * slot));
    if (!target_) log("%s: guest object 0x%08x has no vftable entry %u", method, this_ptr, slot);
}

x86b_gptr Call::mirror(const void *host, TypeHooks *hooks) {
    x86b_gptr g = mirror_to_guest(host, hooks);
    if (g && hooks)
        if (auto fn = hooks->back.load(std::memory_order_acquire)) after(fn, const_cast<void *>(host), g);
    return g;
}

void Call::after(void (*fn)(void *, x86b_gptr), void *host, x86b_gptr guest) {
    if (nposts_ < 16) posts_[nposts_++] = {host, guest, 0, 2, fn};
    else log("%s: too many out arguments", method_);
}

Call::Call(const HostProxy *p, uint32_t this_offset, uint32_t slot, const char *method, bool variadic)
    : this_(p->guest_ + this_offset), target_(0), method_(method), conv_(variadic ? X86B_CDECL : X86B_THISCALL) {
    t_crossing = method;
    count_crossing();
    if (g_abi_guard) guard::count(method, true);
    if (bool stack = false; traced(method, &stack)) {
        trace("h2g", method, 0, nullptr, this_);
        if (stack) log_host_stack();
    }
    if (stats_period()) stats_count(method, "h2g");
    p->iface_->state->h2g_calls.fetch_add(1, std::memory_order_relaxed);
    x86b_gptr vptr = *static_cast<uint32_t *>(x86b_host(this_));
    if (vptr) target_ = *static_cast<uint32_t *>(x86b_host(vptr + 4 * slot));
    if (!target_) log("%s: guest object 0x%08x has no vftable entry %u", method, this_, slot);
    if (variadic) push(this_);
}

void Call::push(uint32_t v) {
    if (nargs_ == sizeof(args_) / sizeof(args_[0])) {
        log("%s: too many argument dwords", method_);
        abort();
    }
    args_[nargs_++] = v;
}

void Call::bytes(const void *p, size_t n) {
    const auto *b = static_cast<const unsigned char *>(p);
    for (size_t i = 0; i < n; i += 4) {
        uint32_t w = 0;
        memcpy(&w, b + i, n - i < 4 ? n - i : 4);
        push(w);
    }
}

x86b_gptr Call::in(const void *p, size_t n) {
    if (!p) return 0;
    if (x86b_gptr g = x86b_guest(p)) return g;
    guard::t_alloc_kind = "in";
    x86b_gptr g = Scratch::alloc(n ? n : 1, 8);
    memcpy(x86b_host(g), p, n);
    return g;
}

x86b_gptr Call::inout(void *p, size_t n) {
    if (!p) return 0;
    if (x86b_gptr g = x86b_guest(p)) return g;
    guard::t_alloc_kind = "inout";
    x86b_gptr g = Scratch::alloc(n ? n : 1, 8);
    memcpy(x86b_host(g), p, n);
    if (nposts_ < 16) posts_[nposts_++] = {p, g, uint32_t(n), 0, nullptr};
    else log("%s: too many out arguments", method_);
    return g;
}

x86b_gptr Call::str(const char *s) {
    if (!s) return 0;
    if (x86b_gptr g = x86b_guest(s)) return g;
    size_t n = strlen(s) + 1;
    guard::t_alloc_kind = "string";
    x86b_gptr g = Scratch::alloc(n, 1);
    memcpy(x86b_host(g), s, n);
    return g;
}

x86b_gptr Call::wstr(const wchar_t *s) {
    if (!s) return 0;
    auto u = to_utf16(s);
    guard::t_alloc_kind = "wide string";
    x86b_gptr g = Scratch::alloc((u.size() + 1) * 2, 2);
    memcpy(x86b_host(g), u.c_str(), (u.size() + 1) * 2);
    return g;
}

x86b_gptr Call::wbuf(wchar_t *p, size_t units, bool in) {
    if (!p) return 0;
    guard::t_alloc_kind = "wide buffer";
    x86b_gptr g = Scratch::alloc((units + 1) * 2, 2);
    auto *dst = static_cast<uint16_t *>(x86b_host(g));
    dst[0] = 0;
    if (in) {
        auto u = to_utf16(p);
        size_t n = u.size() < units ? u.size() : (units ? units - 1 : 0);
        memcpy(dst, u.data(), n * 2);
        dst[n] = 0;
    }
    if (nposts_ < 16) posts_[nposts_++] = {p, g, uint32_t(units), 1, nullptr};
    return g;
}

x86b_gptr Call::sret(size_t n) {
    guard::t_alloc_kind = "struct return";
    x86b_gptr g = Scratch::alloc(n ? n : 4, 8);
    push(g);
    return g;
}

x86b_value Call::run(x86b_ret ret) {
    x86b_value v{};
    if (!target_) return v;
    x86b_call_desc d{conv_, ret, conv_ == X86B_THISCALL ? this_ : 0, 0, 0, args_, nargs_};
    v = x86b_call(target_, &d);
    for (uint32_t i = 0; i < nposts_; ++i) {
        auto &p = posts_[i];
        if (p.kind == 2) p.fn(p.host, p.guest);
        else if (p.kind == 0) memcpy(p.host, x86b_host(p.guest), p.n);
        else from_utf16(static_cast<const uint16_t *>(x86b_host(p.guest)), p.n, static_cast<wchar_t *>(p.host), p.n ? p.n : 1);
    }
    return v;
}

const char *vformat_tmp(const char *fmt, __builtin_va_list ap) {
    thread_local std::string buf;
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    buf.assign(n > 0 ? size_t(n) + 1 : 1, '\0');
    vsnprintf(buf.data(), buf.size(), fmt, ap);
    return buf.c_str();
}

// ---- guest printf ---------------------------------------------------------------------------
// Formats an MSVC i386 variable argument list. Each conversion is re-issued through the host
// snprintf with a host length modifier matching the guest argument's width.
int format_guest(char *out, size_t size, const char *fmt, x86b_thread *t, uint32_t first) {
    std::string result;
    uint32_t next = first;
    auto take32 = [&] { return x86b_arg(t, next++); };
    auto take64 = [&] {
        uint64_t lo = x86b_arg(t, next++);
        uint64_t hi = x86b_arg(t, next++);
        return lo | (hi << 32);
    };
    if (!fmt) fmt = "(null)";
    for (const char *p = fmt; *p;) {
        if (*p != '%') {
            result.push_back(*p++);
            continue;
        }
        if (p[1] == '%') {
            result.push_back('%');
            p += 2;
            continue;
        }
        std::string spec = "%";
        ++p;
        while (*p && strchr("-+ #0", *p)) spec.push_back(*p++);
        if (*p == '*') {
            spec += std::to_string(int32_t(take32()));
            ++p;
        } else {
            while (*p >= '0' && *p <= '9') spec.push_back(*p++);
        }
        if (*p == '.') {
            spec.push_back(*p++);
            if (*p == '*') {
                spec += std::to_string(int32_t(take32()));
                ++p;
            } else {
                while (*p >= '0' && *p <= '9') spec.push_back(*p++);
            }
        }
        int width = 32; // argument width in bits
        bool wide = false;
        if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { width = 64; p += 3; }
        else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') { p += 3; }
        else if (p[0] == 'l' && p[1] == 'l') { width = 64; p += 2; }
        else if (*p == 'l' || *p == 'w') { wide = true; ++p; }
        else if (p[0] == 'h' && p[1] == 'h') { p += 2; }
        else if (*p == 'h' || *p == 'z' || *p == 't' || *p == 'j' || *p == 'I') {
            if (*p == 'j') width = 64;
            ++p;
        } else if (*p == 'L') { ++p; }
        char conv = *p ? *p++ : 0;
        char piece[512];
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c': {
            if (conv == 'c') {
                spec.push_back('c');
                snprintf(piece, sizeof(piece), spec.c_str(), int(take32()));
            } else if (width == 64) {
                spec += "ll";
                spec.push_back(conv);
                snprintf(piece, sizeof(piece), spec.c_str(), (long long)take64());
            } else {
                spec.push_back(conv);
                uint32_t v = take32();
                if (conv == 'd' || conv == 'i') snprintf(piece, sizeof(piece), spec.c_str(), int32_t(v));
                else snprintf(piece, sizeof(piece), spec.c_str(), v);
            }
            result += piece;
            break;
        }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
            spec.push_back(conv);
            uint64_t bits = take64();
            double d;
            memcpy(&d, &bits, 8);
            snprintf(piece, sizeof(piece), spec.c_str(), d);
            result += piece;
            break;
        }
        case 'p': {
            snprintf(piece, sizeof(piece), "%08X", take32());
            result += piece;
            break;
        }
        case 's': case 'S': {
            x86b_gptr g = take32();
            std::string text;
            if (!g) text = "(null)";
            else if (wide || conv == 'S') {
                WStr w(g);
                char buf[4];
                for (const wchar_t *c = w.get(); *c; ++c) {
                    uint32_t cp = uint32_t(*c);
                    if (cp < 0x80) text.push_back(char(cp));
                    else if (cp < 0x800) { buf[0] = char(0xC0 | (cp >> 6)); buf[1] = char(0x80 | (cp & 63)); text.append(buf, 2); }
                    else if (cp < 0x10000) { buf[0] = char(0xE0 | (cp >> 12)); buf[1] = char(0x80 | ((cp >> 6) & 63)); buf[2] = char(0x80 | (cp & 63)); text.append(buf, 3); }
                    else { buf[0] = char(0xF0 | (cp >> 18)); buf[1] = char(0x80 | ((cp >> 12) & 63)); buf[2] = char(0x80 | ((cp >> 6) & 63)); buf[3] = char(0x80 | (cp & 63)); text.append(buf, 4); }
                }
            } else {
                text = static_cast<const char *>(x86b_host(g));
            }
            spec.push_back('s');
            int n = snprintf(nullptr, 0, spec.c_str(), text.c_str());
            std::string tmp(size_t(n > 0 ? n : 0) + 1, '\0');
            snprintf(tmp.data(), tmp.size(), spec.c_str(), text.c_str());
            tmp.pop_back();
            result += tmp;
            break;
        }
        case 'n':
            take32();
            break;
        default:
            result += spec;
            if (conv) result.push_back(conv);
            break;
        }
    }
    if (size) {
        size_t n = result.size() < size - 1 ? result.size() : size - 1;
        memcpy(out, result.data(), n);
        out[n] = 0;
    }
    return int(result.size());
}

} // namespace xb

extern "C" void *xb_factory_adapter(const char *module, const char *name, x86b_gptr guest, void *) {
    void *host = xb::wrap_guest_by_name(name, guest);
    if (!host) xb::log("%s: no native adapter for %s", module ? module : "?", name ? name : "(null)");
    return host;
}

