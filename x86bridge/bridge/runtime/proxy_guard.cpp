// Proxy guard: host proxies the bridge buries or retires keep their memory and get a trap
// vtable, so a native pointer that outlived its proxy (an engine cache, a stale list entry)
// reports which proxy it was instead of jumping through freed memory. See
// ../../docs/boundary.md (Proxy lifetime).
//
// Buried proxies (their guest address now holds an object of another class) stay allocated
// for the graveyard's grace period; during it a trap logs the first call and forwards it to
// the proxy's own method, as before. Proxies the engine deleted, retired ones, and buried ones
// past their grace period are freed: their memory stays quarantined (not returned to malloc)
// and every call through them is fatal, with a report. The oldest quarantined proxies are
// freed for real past X86B_PROXY_QUARANTINE proxies (default 16384, about 10 MiB); a ring of those keeps
// fault reports able to name them.
//
// X86B_PROXY_GUARD=0 turns the guard off (buried proxies are then deleted after the grace
// period and retired ones at once, as before).
#include "xb.h"

#include <chrono>
#include <deque>
#include <malloc/malloc.h>
#include <map>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <typeinfo>
#include <unordered_map>
#include <vector>

// 512 thunks of two instructions: w16 = slot, then the common path, which saves the argument
// registers, asks xb_trap_dispatch where to go (the proxy's own method for a buried proxy, or
// xb_trap_fault), restores them and branches there with the caller's return address intact.
// xb_trap_fault faults at 0xdead0000 + 8 * slot with every argument register as the caller
// left it, so the fault report shows `this` (x0) and what it was.
__asm__(R"(
    .text
    .p2align 4
    .private_extern _xb_trap_thunks
_xb_trap_thunks:
    .set xb_trap_slot, 0
    .rept 512
    mov w16, #xb_trap_slot
    b _xb_trap_common
    .set xb_trap_slot, xb_trap_slot + 1
    .endr

    .p2align 4
    .private_extern _xb_trap_common
_xb_trap_common:
    .cfi_startproc
    stp x29, x30, [sp, #-16]!
    .cfi_def_cfa_offset 16
    .cfi_offset w30, -8
    .cfi_offset w29, -16
    mov x29, sp
    .cfi_def_cfa w29, 16
    sub sp, sp, #208
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x16, [sp, #64]
    stp q0, q1, [sp, #80]
    stp q2, q3, [sp, #112]
    stp q4, q5, [sp, #144]
    stp q6, q7, [sp, #176]
    mov w1, w16
    mov x2, x30
    bl _xb_trap_dispatch
    mov x16, x0
    ldp q6, q7, [sp, #176]
    ldp q4, q5, [sp, #144]
    ldp q2, q3, [sp, #112]
    ldp q0, q1, [sp, #80]
    ldp x8, x17, [sp, #64]
    ldp x6, x7, [sp, #48]
    ldp x4, x5, [sp, #32]
    ldp x2, x3, [sp, #16]
    ldp x0, x1, [sp, #0]
    mov sp, x29
    ldp x29, x30, [sp], #16
    br x16
    .cfi_endproc

    .p2align 4
    .private_extern _xb_trap_fault
_xb_trap_fault:
    movz x16, #0xdead, lsl #16
    add x16, x16, x17, lsl #3
    ldr x16, [x16]
    brk #0xb7
)");

extern "C" char xb_trap_thunks[];
extern "C" char xb_trap_fault[];
extern "C" void *xb_trap_dispatch(void *self, uint32_t slot, void *caller);

namespace xb {
namespace pguard {
namespace {

constexpr uint32_t TrapSlots = 512;

// What dynamic_cast and typeid find behind a trapped proxy: a class with no bases.
struct TrappedProxy {
    virtual ~TrappedProxy();
};
TrappedProxy::~TrappedProxy() {}

alignas(16) const void *g_trap_vtable[2 + TrapSlots];
const void *const *trap_vptr() { return &g_trap_vtable[2]; }

enum class State : uint8_t { Buried, Destroying, Freed };

struct Loc {
    void **at;               // where the vptr is (the proxy as one of its interfaces)
    const void *orig;        // the vptr there before the trap (buried proxies: forwarded to)
    const IfaceInfo *iface;  // that interface
};

struct Trap {
    void *object;            // the proxy's complete object (HostProxy::host_)
    HostProxy *base;
    const IfaceInfo *iface;
    x86b_gptr guest;
    State state;
    bool constructed;        // still a live C++ object (buried): destroyed when evicted
    bool told = false;
    size_t size = 0;
    uint64_t when_ns;        // CLOCK_UPTIME_RAW
    char when_text[16];      // local time of day
    char why[192];
    std::vector<Loc> locs;
};

struct RecentFree {
    uintptr_t start;
    size_t size;
    const IfaceInfo *iface;
    x86b_gptr guest;
    uint64_t when_ns;
    char why[96];
};
constexpr size_t RecentFrees = 1024;
RecentFree g_recent[RecentFrees];
std::atomic<size_t> g_recent_next{0};

std::mutex g_lock;
std::unordered_map<const void *, Trap *> g_by_object; // complete object -> trap
std::unordered_map<const void *, Trap *> g_by_loc;    // vptr location -> trap
std::map<uintptr_t, Trap *> g_by_start;               // complete object -> trap (range lookups)
std::deque<Trap *> g_quarantine;                      // freed, oldest first
Stats g_stats;

uint64_t now_ns() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

size_t quarantine_limit() {
    static const size_t limit = [] {
        const char *v = getenv("X86B_PROXY_QUARANTINE");
        return v ? size_t(strtoull(v, nullptr, 10)) : size_t(16384);
    }();
    return limit;
}

void init_vtable() {
    static std::once_flag once;
    std::call_once(once, [] {
        g_trap_vtable[0] = nullptr; // offset to top
        g_trap_vtable[1] = &typeid(TrappedProxy);
        for (uint32_t i = 0; i < TrapSlots; ++i) g_trap_vtable[2 + i] = xb_trap_thunks + 8 * i;
    });
}

std::vector<Loc> locations(HostProxy *p) {
    std::vector<Loc> locs;
    if (!p->host_) return locs;
    auto add = [&](void *at, const IfaceInfo *iface) {
        for (auto &l : locs)
            if (l.at == at) return; // a primary base shares the derived interface's vptr
        locs.push_back({static_cast<void **>(at), nullptr, iface});
    };
    add(p->host_, p->iface_);
    for (uint32_t b = 0; b < p->iface_->nbases; ++b)
        add(p->iface_->bases[b].host_cast(p->host_), p->iface_->bases[b].iface);
    return locs;
}

Trap *make_trap(HostProxy *p, const char *why, State state) {
    auto *t = new Trap{};
    t->object = p->host_;
    t->base = p;
    t->iface = p->iface_;
    t->guest = p->guest_;
    t->state = state;
    t->constructed = state == State::Buried;
    t->when_ns = now_ns();
    const auto wall = std::chrono::system_clock::now();
    const time_t secs = std::chrono::system_clock::to_time_t(wall);
    struct tm local {};
    localtime_r(&secs, &local);
    const int ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(wall.time_since_epoch()).count() % 1000);
    snprintf(t->when_text, sizeof(t->when_text), "%02d:%02d:%02d.%03d", local.tm_hour, local.tm_min, local.tm_sec, ms);
    snprintf(t->why, sizeof(t->why), "%s", why);
    t->locs = locations(p);
    return t;
}

void arm_locked(Trap *t, bool save_orig) {
    for (auto &l : t->locs) {
        if (save_orig) l.orig = *l.at;
        *l.at = const_cast<void *>(static_cast<const void *>(trap_vptr()));
        g_by_loc[l.at] = t;
    }
    g_by_start[uintptr_t(t->object)] = t;
}

void forget_locked(Trap *t) {
    for (auto &l : t->locs) {
        auto it = g_by_loc.find(l.at);
        if (it != g_by_loc.end() && it->second == t) g_by_loc.erase(it);
    }
    auto oit = g_by_object.find(t->object);
    if (oit != g_by_object.end() && oit->second == t) g_by_object.erase(oit);
    auto sit = g_by_start.find(uintptr_t(t->object));
    if (sit != g_by_start.end() && sit->second == t) g_by_start.erase(sit);
}

// Quarantines a freed trap; returns the ones evicted to make room (freed by the caller,
// outside the lock).
void quarantine_locked(Trap *t, std::vector<Trap *> &evicted) {
    t->state = State::Freed;
    t->size = malloc_size(t->object);
    g_quarantine.push_back(t);
    ++g_stats.quarantined;
    g_stats.quarantined_bytes += t->size;
    while (g_quarantine.size() > quarantine_limit()) {
        Trap *old = g_quarantine.front();
        g_quarantine.pop_front();
        forget_locked(old);
        g_stats.quarantined_bytes -= old->size;
        ++g_stats.evicted;
        RecentFree &r = g_recent[g_recent_next.fetch_add(1) % RecentFrees];
        r = {uintptr_t(old->object), old->size, old->iface, old->guest, old->when_ns, {}};
        snprintf(r.why, sizeof(r.why), "%s", old->why);
        evicted.push_back(old);
    }
    if (g_stats.quarantined % 8192 == 0)
        log("proxy guard: %zu host proxies quarantined so far (%zu now, %zu KiB), %zu evicted, %zu trapped buried",
            g_stats.quarantined, g_quarantine.size(), g_stats.quarantined_bytes / 1024, g_stats.evicted,
            g_stats.buried);
}

void free_evicted(std::vector<Trap *> &evicted) {
    for (Trap *t : evicted) {
        if (t->constructed) {
            // A buried proxy never destroyed: restore its vtables and delete it normally.
            for (auto &l : t->locs) *l.at = const_cast<void *>(l.orig);
            t->base->retired_ = true;
            t->iface->destroy_host(t->base); // release() finds no trap: a real free
        } else {
            ::operator delete(t->object);
        }
        delete t;
    }
}

void say(const char *line) {
    log("%s", line);
    x86b_crash_log_line(line);
}

double ago(uint64_t when_ns) { return double(now_ns() - when_ns) / 1e9; }

} // namespace

bool enabled() {
    static const bool on = [] {
        const char *v = getenv("X86B_PROXY_GUARD");
        return !(v && (!strcmp(v, "0") || !strcasecmp(v, "off")));
    }();
    return on;
}

void buried(HostProxy *p, const char *why) {
    if (!enabled() || !p || !p->host_) return;
    init_vtable();
    std::lock_guard lock(g_lock);
    if (g_by_object.count(p->host_)) return;
    Trap *t = make_trap(p, why, State::Buried);
    g_by_object[t->object] = t;
    arm_locked(t, true);
    ++g_stats.buried;
}

void destroying(HostProxy *p, const char *why) {
    if (!enabled() || !p || !p->host_) return;
    init_vtable();
    std::lock_guard lock(g_lock);
    auto it = g_by_object.find(p->host_);
    if (it != g_by_object.end()) {
        // Buried earlier, now deleted by the engine within its grace period.
        Trap *t = it->second;
        if (t->state != State::Buried) return;
        const size_t n = strlen(t->why);
        snprintf(t->why + n, sizeof(t->why) - n, "; then %s", why);
        t->state = State::Destroying;
        t->constructed = false;
        return;
    }
    g_by_object[p->host_] = make_trap(p, why, State::Destroying);
}

bool keep_buried(HostProxy *p) {
    if (!enabled() || !p || !p->host_) return false;
    std::vector<Trap *> evicted;
    {
        std::lock_guard lock(g_lock);
        auto it = g_by_object.find(p->host_);
        if (it == g_by_object.end() || it->second->state != State::Buried) return false;
        Trap *t = it->second;
        const size_t n = strlen(t->why);
        snprintf(t->why + n, sizeof(t->why) - n, "; freed after the grace period");
        quarantine_locked(t, evicted);
    }
    free_evicted(evicted);
    return true;
}

void release(void *object) {
    if (!object) return;
    if (!enabled()) {
        ::operator delete(object);
        return;
    }
    std::vector<Trap *> evicted;
    {
        std::lock_guard lock(g_lock);
        auto it = g_by_object.find(object);
        if (it != g_by_object.end() && it->second->state == State::Freed) {
            // Already quarantined (a delete that did not go through its trap vtable): freeing it
            // now would free it twice when it leaves the quarantine.
            static int told = 0;
            if (told++ < 8)
                log("proxy guard: host proxy %p of %s for guest 0x%08x deleted again; kept in quarantine", object,
                    it->second->iface->name, it->second->guest);
            return;
        }
        if (it != g_by_object.end()) {
            // Destroying, or buried and now deleted: trapped from here on.
            Trap *t = it->second;
            t->constructed = false; // its destructor has run
            for (auto &l : t->locs) l.orig = nullptr; // nothing to forward to
            arm_locked(t, false);
            quarantine_locked(t, evicted);
            object = nullptr;
        }
    }
    if (object) ::operator delete(object);
    free_evicted(evicted);
}

Stats stats() {
    std::lock_guard lock(g_lock);
    Stats s = g_stats;
    s.quarantined_now = g_quarantine.size();
    return s;
}

// Fault reports (x86b_set_fault_describer): never blocks.
bool describe(uint64_t value, char *out, size_t length) {
    std::unique_lock lock(g_lock, std::try_to_lock);
    if (!lock) return false;
    const Trap *t = nullptr;
    const char *where = "";
    if (auto it = g_by_loc.find(reinterpret_cast<const void *>(uintptr_t(value))); it != g_by_loc.end()) {
        t = it->second;
    } else if (!g_by_start.empty()) {
        auto it = g_by_start.upper_bound(uintptr_t(value));
        if (it != g_by_start.begin()) {
            --it;
            const Trap *c = it->second;
            const size_t size = c->size ? c->size : 16;
            if (value - it->first < size) {
                t = c;
                where = "inside ";
            }
        }
    }
    if (t) {
        const char *kind = t->state == State::Buried ? "a buried (still allocated) host proxy"
                                                      : "a freed host proxy (quarantined)";
        const char *as = t->iface->name;
        for (auto &l : t->locs)
            if (uintptr_t(l.at) == value) as = l.iface->name;
        snprintf(out, length, "%s%s of %s (as %s) for guest 0x%08x: %s %.3f s ago at %s", where, kind,
                 t->iface->name, as, t->guest, t->why, ago(t->when_ns), t->when_text);
        return true;
    }
    lock.unlock();
    for (const auto &r : g_recent) {
        if (!r.start || value - r.start >= (r.size ? r.size : 16)) continue;
        snprintf(out, length, "%sa recently freed host proxy (out of quarantine) of %s for guest 0x%08x: %s %.3f s ago",
                 value == r.start ? "" : "inside ", r.iface ? r.iface->name : "?", r.guest, r.why, ago(r.when_ns));
        return true;
    }
    return false;
}

} // namespace pguard

void HostProxy::operator delete(void *p) noexcept { pguard::release(p); }

} // namespace xb

using namespace xb::pguard;

extern "C" void *xb_trap_dispatch(void *self, uint32_t slot, void *caller) {
    char lines[3][640];
    {
        std::unique_lock lock(g_lock);
        auto it = g_by_loc.find(self);
        if (it == g_by_loc.end()) {
            lock.unlock();
            x86b_crash_report();
            snprintf(lines[0], sizeof(lines[0]),
                     "proxy guard: call through a trap vtable at %p (slot %u) that names no proxy; host caller %p", self,
                     slot, caller);
            say(lines[0]);
            return xb_trap_fault;
        }
        Trap *t = it->second;
        const Loc *loc = nullptr;
        for (auto &l : t->locs)
            if (l.at == self) loc = &l;
        char host_caller[160];
        xb::describe_host(caller, host_caller, sizeof(host_caller));
        if (t->state != State::Freed && loc && loc->orig) {
            // Buried and still allocated: the call goes on as before; the first one is logged.
            const void *target = static_cast<const void *const *>(loc->orig)[slot];
            const bool tell = !t->told;
            t->told = true;
            static int told_total = 0;
            if (tell && told_total++ < 32) {
                snprintf(lines[0], sizeof(lines[0]),
                         "proxy guard: call on a buried host proxy %p of %s (as %s, vtable slot %u) for guest 0x%08x, "
                         "%s %.3f s ago; forwarded. Host caller %s",
                         t->object, t->iface->name, loc->iface->name, slot, t->guest, t->why, ago(t->when_ns),
                         host_caller);
                lock.unlock();
                xb::log("%s", lines[0]);
            }
            return const_cast<void *>(target);
        }
        ++g_stats.fired;
        snprintf(lines[0], sizeof(lines[0]),
                 "proxy guard: call through a freed host proxy: vtable slot %u of %s at %p (proxy %p of %s for guest "
                 "0x%08x)",
                 slot, loc ? loc->iface->name : "?", self, t->object, t->iface->name, t->guest);
        snprintf(lines[1], sizeof(lines[1]), "proxy guard: the proxy was %s, %.3f s ago at %s; host caller %s", t->why,
                 ago(t->when_ns), t->when_text, host_caller);
        char now[200] = "nothing readable";
        xb::describe_guest_object(t->guest, now, sizeof(now));
        snprintf(lines[2], sizeof(lines[2]), "proxy guard: guest 0x%08x now holds %s", t->guest, now);
    }
    x86b_crash_report();
    for (auto &l : lines) say(l);
    return xb_trap_fault;
}
