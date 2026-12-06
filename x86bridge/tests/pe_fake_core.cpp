#include "x86bridge.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <sys/mman.h>

struct x86b_thread {
    x86b_gptr fs;
    void *user;
    x86b_gptr stack;
};
namespace {
constexpr size_t Page = 0x4000, GuestPage = 4096;
constexpr size_t Window = 1ULL << 32;
unsigned char *base;
x86b_thread thread{};
x86b_thread_hook hook;
x86b_symbolize_fn symbolizer;
std::vector<uint8_t> pages(Window / GuestPage);
constexpr int Mapped = 8;
uint64_t freeBase = 0x20000000;
unsigned stubs;
}

int x86b_init() {
    base = static_cast<unsigned char *>(mmap(nullptr, Window, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0));
    return base == MAP_FAILED ? -1 : 0;
}
void x86b_shutdown() {
    if (hook && thread.stack) hook(&thread, 0);
    munmap(base, Window);
}
uint8_t *x86b_base() { return base; }
x86b_gptr x86b_guest(const void *address) {
    const auto offset = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(base);
    return offset < Window ? offset : 0;
}
namespace {
int protectHost(size_t first, size_t last) {
    for (size_t index = first & ~size_t(3); index < last; index += 4) {
        int flags = pages[index] | pages[index + 1] | pages[index + 2] | pages[index + 3];
        const int protection = (flags & (X86B_PROT_R | X86B_PROT_X) ? PROT_READ : 0) |
                               (flags & X86B_PROT_W ? PROT_WRITE : 0);
        if (mprotect(base + index * GuestPage, Page, protection)) return -1;
    }
    return 0;
}
bool valid(x86b_gptr address, size_t size) {
    return address >= 65536 && size && size <= Window - address;
}
}
int x86b_protect(x86b_gptr address, size_t size, int flags) {
    if (!valid(address, size)) return -1;
    const size_t first = address / GuestPage;
    const size_t last = (address + size + GuestPage - 1) / GuestPage;
    if (std::find(pages.begin() + first, pages.begin() + last, 0) != pages.begin() + last) return -1;
    std::fill(pages.begin() + first, pages.begin() + last, Mapped | flags);
    return protectHost(first, last);
}
x86b_gptr x86b_map(x86b_gptr address, size_t size, int protection) {
    if (!address) {
        const auto bytes = (size + GuestPage - 1) & ~(GuestPage - 1);
        if (bytes > Window - freeBase) return 0;
        address = freeBase;
        freeBase += bytes;
    }
    if (!valid(address, size)) return 0;
    const size_t first = address / GuestPage;
    const size_t last = (address + size + GuestPage - 1) / GuestPage;
    if (std::any_of(pages.begin() + first, pages.begin() + last, [](auto flags) { return flags; }))
        return 0;
    const size_t low = first & ~size_t(3), high = (last + 3) & ~size_t(3);
    if (mprotect(base + low * GuestPage, (high - low) * GuestPage, PROT_READ | PROT_WRITE)) return 0;
    memset(base + first * GuestPage, 0, (last - first) * GuestPage);
    std::fill(pages.begin() + first, pages.begin() + last, Mapped | protection);
    if (protectHost(first, last)) return 0;
    return address;
}
int x86b_unmap(x86b_gptr address, size_t size) {
    if (!valid(address, size)) return -1;
    const size_t first = address / GuestPage;
    const size_t last = (address + size + GuestPage - 1) / GuestPage;
    if (std::find(pages.begin() + first, pages.begin() + last, 0) != pages.begin() + last) return -1;
    std::fill(pages.begin() + first, pages.begin() + last, 0);
    return protectHost(first, last);
}
void x86b_invalidate_code(x86b_gptr, size_t) {}
x86b_thread *x86b_current_thread() {
    if (!thread.stack) {
        thread.stack = x86b_map(0, 1 << 20, X86B_PROT_R | X86B_PROT_W);
        if (hook) hook(&thread, 1);
    }
    return &thread;
}
int x86b_stack_bounds(x86b_thread *t, x86b_gptr *low, x86b_gptr *high) {
    *low = t->stack;
    *high = t->stack + (1 << 20);
    return 0;
}
void x86b_set_thread_hook(x86b_thread_hook value) { hook = value; }
void x86b_set_fs_base(x86b_thread *t, x86b_gptr value) { t->fs = value; }
x86b_gptr x86b_get_fs_base(x86b_thread *t) { return t->fs; }
void *x86b_thread_user(x86b_thread *t) { return t->user; }
void x86b_set_thread_user(x86b_thread *t, void *value) { t->user = value; }
void x86b_set_symbolizer(x86b_symbolize_fn value) { symbolizer = value; }
x86b_gptr x86b_make_host_stub(x86b_host_fn, void *, const char *) {
    return 0xf0000000 + ++stubs;
}
x86b_value x86b_call(x86b_gptr, const x86b_call_desc *) {
    fputs("layout test attempted guest execution\n", stderr);
    std::abort();
}
uint32_t x86b_get_reg(x86b_thread *, x86b_reg) { std::abort(); }
void x86b_set_reg(x86b_thread *, x86b_reg, uint32_t) { std::abort(); }
uint32_t x86b_arg(x86b_thread *, uint32_t) { std::abort(); }
void x86b_set_st0(x86b_thread *, double) { std::abort(); }
void x86b_set_log(x86b_log_fn) {}
void x86b_set_fault_hook(x86b_fault_hook) {}
void x86b_get_context(x86b_thread *, x86b_cpu_context *) { std::abort(); }
void x86b_resume(x86b_thread *, const x86b_cpu_context *) { std::abort(); }
void x86b_crash_report(void) {}
void x86b_crash_log_line(const char *) {}
