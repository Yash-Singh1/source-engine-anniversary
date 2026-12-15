// Host memory the mod reaches by address but the engine allocates outside the window (the
// save memory stack, engine records a factory hands out): its pages are mapped a second time
// into the window, shared, so both sides see the same bytes, each at its own address. An alias
// of memory of unknown extent covers the whole VM region around the address (at most
// AliasSpan on either side); an alias of a record covers its pages. Aliases last as long as
// the process.
#include "sdk_headers.h"
#include "sdk_conv.h"
#include "eiface.h"
#include "cdll_int.h"
#include "guestwindow.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>

#include <algorithm>
#include <mutex>
#include <vector>

namespace {

constexpr uintptr_t AliasSpan = 64u << 20;

struct Alias {
    uintptr_t host, end; // host range
    uintptr_t window;    // its window copy
};

std::mutex g_lock;
std::vector<Alias> g_aliases;

const Alias *findHost(uintptr_t p, size_t size) {
    for (const Alias &a : g_aliases)
        if (p >= a.host && p + (size ? size : 1) <= a.end) return &a;
    return nullptr;
}

const Alias *findWindow(uintptr_t p) {
    for (const Alias &a : g_aliases)
        if (p >= a.window && p < a.window + (a.end - a.host)) return &a;
    return nullptr;
}

const Alias *make(uintptr_t p, size_t record) {
    const uintptr_t page = vm_page_size;
    mach_vm_address_t start = p;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64,
                       reinterpret_cast<vm_region_info_t>(&info), &count, &object) != KERN_SUCCESS ||
        start > p) {
        xb::log("window alias: %p is not mapped", reinterpret_cast<void *>(p));
        return nullptr;
    }
    const uintptr_t pageOf = p & ~(page - 1);
    const uintptr_t lo = record ? pageOf : (std::max)(uintptr_t(start), pageOf > AliasSpan ? pageOf - AliasSpan : 0);
    const uintptr_t hi = record ? (p + record + page - 1) & ~(page - 1)
                                : (std::min)(uintptr_t(start + size), pageOf + AliasSpan);
    const size_t bytes = hi - lo;
    auto *block = static_cast<char *>(GuestWindow_Alloc(bytes + page));
    if (!block) {
        xb::log("window alias: no window space for %zu bytes", bytes);
        return nullptr;
    }
    mach_vm_address_t target = (reinterpret_cast<uintptr_t>(block) + page - 1) & ~(page - 1);
    vm_prot_t cur, max;
    const kern_return_t kr = mach_vm_remap(mach_task_self(), &target, bytes, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                           mach_task_self(), lo, FALSE, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        xb::log("window alias: remap of %zu bytes at %p failed (%d)", bytes, reinterpret_cast<void *>(lo), kr);
        return nullptr;
    }
    g_aliases.push_back({lo, hi, uintptr_t(target)});
    xb::log("window alias: host %p-%p at guest 0x%08x", reinterpret_cast<void *>(lo), reinterpret_cast<void *>(hi),
            x86b_guest(reinterpret_cast<void *>(target)));
    return &g_aliases.back();
}

} // namespace

namespace xbsdk {

x86b_gptr alias_to_guest(const void *host, size_t record) {
    if (!host) return 0;
    if (x86b_gptr g = x86b_guest(host)) return g;
    const uintptr_t p = reinterpret_cast<uintptr_t>(host);
    std::lock_guard guard(g_lock);
    const Alias *a = findHost(p, record);
    if (!a) a = make(p, record);
    return a ? x86b_guest(reinterpret_cast<void *>(a->window + (p - a->host))) : 0;
}

void *alias_to_host(x86b_gptr guest) {
    if (!guest) return nullptr;
    const uintptr_t p = reinterpret_cast<uintptr_t>(x86b_host(guest));
    std::lock_guard guard(g_lock);
    if (const Alias *a = findWindow(p)) return reinterpret_cast<void *>(a->host + (p - a->window));
    return reinterpret_cast<void *>(p);
}

// void *SaveAllocMemory(size_t num, size_t size)
void save_alloc_memory(x86b_thread *t, IVEngineServer *engine) {
    x86b_set_reg(t, X86B_EAX, alias_to_guest(engine->SaveAllocMemory(x86b_arg(t, 0), x86b_arg(t, 1))));
}
void save_alloc_memory(x86b_thread *t, IVEngineClient013 *engine) {
    x86b_set_reg(t, X86B_EAX, alias_to_guest(engine->SaveAllocMemory(x86b_arg(t, 0), x86b_arg(t, 1))));
}
// void SaveFreeMemory(void *)
void save_free_memory(x86b_thread *t, IVEngineServer *engine) { engine->SaveFreeMemory(alias_to_host(x86b_arg(t, 0))); }
void save_free_memory(x86b_thread *t, IVEngineClient013 *engine) {
    engine->SaveFreeMemory(alias_to_host(x86b_arg(t, 0)));
}

} // namespace xbsdk
