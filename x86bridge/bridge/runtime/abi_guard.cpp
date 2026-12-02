// ABI guard (X86B_ABI_GUARD=<directory or 1>): finds layout and extent mistakes at the bridge
// in a running game, and keeps the game running so one run finds them all. See
// ../../docs/abi-guard.md.
//
//  * Opaque pointers. A guest address the host receives as an opaque value becomes its alias
//    in a 4 GiB PROT_NONE host reservation (alias base + guest address). Every host
//    dereference faults; the host fault filter reports it with the crossing that produced the
//    pointer and rewrites the registers holding aliases to the real window addresses, so the
//    access (and the game) goes on. The alias maps back to the guest address on the return
//    crossing (x86b_guest knows the alias). A host pointer outside the window the guest
//    receives as an opaque value becomes a token in a PROT_NONE guest region, spaced so the
//    offsets of a record stay inside its slot; a guest dereference is reported and redirected
//    to a zero sink (the host object is not addressable from the guest in any case).
//  * Copies. Scratch copies of host data for the guest (h2g pointer arguments, field-copied
//    records, strings, struct returns) and by-reference returns to the guest (ret_slot) end
//    against a PROT_NONE page: a guest access past the end faults, is reported with the
//    method and copy size, and the page opens until the copy is released.
//  * Field-copied records. Scratch is zero filled; after the call, nonzero bytes in guest
//    fields the converter does not copy back are reported by name.
//  * Coverage. Every crossing's method is counted per direction and written to
//    <dir>/coverage-<pid>.tsv every 30 s and at exit; hits go to <dir>/hits-<pid>.tsv as they
//    happen (deduplicated, with counts in the summary).
#include "abi_guard.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <dlfcn.h>
#include <execinfo.h>
#include <map>
#include <mutex>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace xb {

extern thread_local const char *t_crossing;

static bool guard_from_env() {
    const char *v = getenv("X86B_ABI_GUARD");
    return v && *v && strcmp(v, "0") != 0;
}
bool g_abi_guard = guard_from_env();

namespace guard {

thread_local const char *t_alloc_kind = nullptr;

namespace {

constexpr size_t Page = 16 * 1024;           // host page: the unit of protection
constexpr uint64_t WindowBytes = 1ull << 32;  // guest window
constexpr size_t TokenSpacing = 256;          // offsets below this name their token exactly
constexpr size_t TokenRegion = 64u << 20;     // 262143 tokens
constexpr uint32_t PoolSlots = 192;           // scratch copies alive at once per thread
constexpr uint32_t RingSlots = 64;            // by-reference returns per thread

std::once_flag g_once;
std::atomic<bool> g_ready{false};
uintptr_t g_alias = 0;                       // host alias base (4 GiB aligned)
x86b_gptr g_tok = 0, g_sink = 0;             // guest token region and its zero sink
std::string g_dir;

// ---- output ---------------------------------------------------------------------------------
std::mutex g_out_m;
FILE *g_hits = nullptr;

std::string out_path(const char *stem) {
    char name[64];
    snprintf(name, sizeof(name), "%s-%d.tsv", stem, int(getpid()));
    return g_dir + "/" + name;
}

// Deduplicated reports: the first of each key is logged in full; later ones only counted.
struct HitCount {
    std::string kind, summary;
    uint64_t count = 0;
};
std::unordered_map<std::string, HitCount> g_hit_counts; // under g_out_m

bool report_first(const std::string &key, const char *kind, const std::string &summary) {
    std::lock_guard lock(g_out_m);
    auto &h = g_hit_counts[key];
    if (h.count++) return false;
    h.kind = kind;
    h.summary = summary;
    return true;
}

void write_hit(const char *kind, const std::string &summary, const std::string &detail) {
    log("abi-guard: %s: %s", kind, summary.c_str());
    for (size_t start = 0; start < detail.size();) {
        size_t end = detail.find('\n', start);
        if (end == std::string::npos) end = detail.size();
        if (end > start) log("abi-guard:   %s", detail.substr(start, end - start).c_str());
        start = end + 1;
    }
    std::lock_guard lock(g_out_m);
    if (!g_hits) {
        g_hits = fopen(out_path("hits").c_str(), "a");
        if (!g_hits) return;
        fprintf(g_hits, "kind\tsummary\tdetail\n");
    }
    std::string flat = detail;
    std::replace(flat.begin(), flat.end(), '\n', '|');
    std::replace(flat.begin(), flat.end(), '\t', ' ');
    fprintf(g_hits, "%s\t%s\t%s\n", kind, summary.c_str(), flat.c_str());
    fflush(g_hits);
}

std::string host_frame(uintptr_t pc) {
    Dl_info info{};
    char line[256];
    if (pc && dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_fname) {
        const char *base = strrchr(info.dli_fname, '/');
        if (info.dli_sname)
            snprintf(line, sizeof(line), "%s (%s+0x%llx)", info.dli_sname, base ? base + 1 : info.dli_fname,
                     (unsigned long long)(pc - uintptr_t(info.dli_fbase)));
        else
            snprintf(line, sizeof(line), "%s+0x%llx", base ? base + 1 : info.dli_fname,
                     (unsigned long long)(pc - uintptr_t(info.dli_fbase)));
    } else {
        snprintf(line, sizeof(line), "0x%llx", (unsigned long long)pc);
    }
    return line;
}

std::string host_stack_here(int skip) {
    void *frames[24];
    const int n = backtrace(frames, 24);
    std::string out;
    for (int i = skip; i < n && i < skip + 14; ++i) out += "host " + host_frame(uintptr_t(frames[i])) + "\n";
    return out;
}

std::string guest_frame(x86b_gptr a) {
    char where[160];
    describe_guest(a, where, sizeof(where));
    return where;
}

// Reads memory that may be unmapped or protected without faulting.
bool mach_read(const void *address, void *out, size_t size) {
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(uintptr_t(address)), size,
                                  mach_vm_address_t(uintptr_t(out)), &got) == KERN_SUCCESS && got == size;
}

bool guest_word(x86b_gptr g, uint32_t *out) {
    if (g < 0x10000 || g > 0xfffffffcu) return false;
    // Stacks and module images are mapped; check the page anyway through the kernel.
    return mach_read(x86b_host(g), out, 4);
}

// Guest stack: EIP, the EBP chain, then return addresses found on the stack.
std::string guest_stack(uint32_t eip, uint32_t esp, uint32_t ebp) {
    std::string out = "guest " + guest_frame(eip) + "\n";
    int frames = 0;
    for (uint32_t fp = ebp; frames < 10 && fp >= esp && fp - esp < (1u << 20); ++frames) {
        uint32_t next = 0, ret = 0;
        if (!guest_word(fp, &next) || !guest_word(fp + 4, &ret) || !ret) break;
        out += "guest " + guest_frame(ret) + "\n";
        if (next <= fp) break;
        fp = next;
    }
    if (frames < 3) {
        // Frame pointers omitted: name the stack words that are code addresses in a module.
        int found = 0;
        for (uint32_t i = 0; i < 256 && found < 8; ++i) {
            uint32_t w = 0;
            if (!guest_word(esp + 4 * i, &w) || w < 0x10000) continue;
            const std::string f = guest_frame(w);
            if (f.rfind("guest:", 0) == 0 || f.find(".dll") == std::string::npos) continue;
            out += "guest? " + f + " (stack +" + std::to_string(4 * i) + ")\n";
            ++found;
        }
    }
    return out;
}

// ---- coverage ------------------------------------------------------------------------------
constexpr size_t CountSlots = 16384;
struct CountSlot {
    std::atomic<const char *> method{nullptr};
    std::atomic<uint64_t> count{0};
};
CountSlot g_counts[2][CountSlots];
std::atomic<uint64_t> g_overflow{0};
// What the guard did, for the coverage file: copies placed against a guard page, by-reference
// returns, aliases and tokens handed out, record copies checked.
std::atomic<uint64_t> g_n_copies{0}, g_n_returns{0}, g_n_aliases{0}, g_n_tokens{0}, g_n_records{0};

void write_coverage() {
    std::unordered_map<std::string, uint64_t> rows[2];
    for (int d = 0; d < 2; ++d)
        for (auto &slot : g_counts[d]) {
            const char *m = slot.method.load(std::memory_order_acquire);
            if (m) rows[d][m] += slot.count.load(std::memory_order_relaxed);
        }
    const std::string path = out_path("coverage");
    const std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f) return;
    fprintf(f, "direction\tmethod\tcalls\n");
    for (int d = 0; d < 2; ++d) {
        std::vector<std::pair<std::string, uint64_t>> sorted(rows[d].begin(), rows[d].end());
        std::sort(sorted.begin(), sorted.end());
        for (auto &r : sorted) fprintf(f, "%s\t%s\t%llu\n", d ? "h2g" : "g2h", r.first.c_str(), (unsigned long long)r.second);
    }
    if (g_overflow.load()) fprintf(f, "#\tuncounted (table full)\t%llu\n", (unsigned long long)g_overflow.load());
    fprintf(f, "#\tguarded copies\t%llu\n#\tguarded by-reference returns\t%llu\n#\taliases (guest opaque to host)\t%llu\n"
               "#\ttokens (host opaque to guest)\t%llu\n#\tfield-copied records checked\t%llu\n",
            (unsigned long long)g_n_copies.load(), (unsigned long long)g_n_returns.load(),
            (unsigned long long)g_n_aliases.load(), (unsigned long long)g_n_tokens.load(),
            (unsigned long long)g_n_records.load());
    fclose(f);
    rename(tmp.c_str(), path.c_str());

    std::lock_guard lock(g_out_m);
    const std::string spath = out_path("hit-counts");
    if (FILE *s = fopen(spath.c_str(), "w")) {
        fprintf(s, "kind\tcount\tsummary\n");
        for (auto &h : g_hit_counts) fprintf(s, "%s\t%llu\t%s\n", h.second.kind.c_str(), (unsigned long long)h.second.count, h.second.summary.c_str());
        fclose(s);
    }
}

void maybe_write_coverage() {
    static std::atomic<int64_t> last{0};
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t prev = last.load(std::memory_order_relaxed);
    if (now - prev >= 30 && last.compare_exchange_strong(prev, now)) write_coverage();
}

// ---- guarded copies -----------------------------------------------------------------------
struct Slot {
    x86b_gptr start = 0; // the copy; it ends at the page boundary
    uint32_t n = 0;
    const char *method = nullptr;
    const char *kind = nullptr;
    const char *type = nullptr;
    bool opened = false; // the guard page was opened by a reported overrun
    bool used = false;
};
struct Pool {
    x86b_gptr region = 0; // slots of two pages: data, guard
    uint32_t nslots = 0;
    uint32_t top = 0;     // scratch: stack top; ring: next
    Slot *slots = nullptr;
    std::vector<uint32_t> marks;
};

// Registry of every thread's pools, for the fault filter (which runs on the faulting thread,
// but keep it simple and global: a slot is found by address).
std::mutex g_pools_m;
std::vector<Pool *> g_pools;

bool make_pool(Pool &p, uint32_t nslots) {
    // Protection works on whole host pages: x86b_map aligns to guest (4 KiB) pages only.
    const size_t bytes = size_t(nslots) * 2 * Page;
    const x86b_gptr mapped = x86b_map(0, bytes + Page, X86B_PROT_R | X86B_PROT_W);
    if (!mapped) return false;
    const x86b_gptr region = (mapped + x86b_gptr(Page - 1)) & ~x86b_gptr(Page - 1);
    for (uint32_t i = 0; i < nslots; ++i) x86b_protect(region + x86b_gptr((2 * i + 1) * Page), Page, 0);
    p.region = region;
    p.nslots = nslots;
    p.slots = new Slot[nslots];
    std::lock_guard lock(g_pools_m);
    g_pools.push_back(&p);
    return true;
}

thread_local Pool t_pool, t_ring;
thread_local bool t_pool_failed = false, t_ring_failed = false;

void close_slot(Pool &p, uint32_t i) {
    Slot &s = p.slots[i];
    if (s.opened) {
        x86b_protect(p.region + x86b_gptr((2 * i + 1) * Page), Page, 0);
        s.opened = false;
    }
    s.used = false;
}

x86b_gptr place(Pool &p, uint32_t i, size_t n, size_t align, const char *kind) {
    Slot &s = p.slots[i];
    const x86b_gptr end = p.region + x86b_gptr((2 * i + 1) * Page);
    // The copy ends exactly at the guard page: aligned only as far as its size allows (a
    // 4-byte copy asked to be 8-aligned would leave the second element of an array readable).
    while (align > 1 && n % align) align >>= 1;
    x86b_gptr start = x86b_gptr(end - n) & ~x86b_gptr(align - 1);
    memset(x86b_host(start), 0, end - start);
    s.start = start;
    s.n = uint32_t(n);
    s.method = t_crossing;
    s.kind = kind;
    s.type = nullptr;
    s.used = true;
    return start;
}

// The slot whose guard page holds g; also reports whether g is inside a data page.
Slot *slot_of_guard(x86b_gptr g, Pool **pool, uint32_t *index) {
    std::lock_guard lock(g_pools_m);
    for (Pool *p : g_pools) {
        if (g < p->region || g - p->region >= p->nslots * 2 * Page) continue;
        const uint32_t i = uint32_t((g - p->region) / (2 * Page));
        if (((g - p->region) / Page) % 2 == 0) return nullptr; // data page: not an overrun
        *pool = p;
        *index = i;
        return &p->slots[i];
    }
    return nullptr;
}

Slot *slot_of_data(x86b_gptr g) {
    Pool *pools[2] = {&t_pool, &t_ring};
    for (Pool *p : pools) {
        if (!p->region || g < p->region || g - p->region >= p->nslots * 2 * Page) continue;
        const uint32_t i = uint32_t((g - p->region) / (2 * Page));
        Slot &s = p->slots[i];
        if (s.used && g >= s.start && g < p->region + (2 * i + 1) * Page) return &s;
    }
    return nullptr;
}

// ---- opaque pointers -------------------------------------------------------------------------
struct Origin {
    const char *type;
    const char *crossing;
};
std::mutex g_alias_m;
std::map<x86b_gptr, Origin> g_alias_origin; // guest address -> latest crossing that aliased it

struct Token {
    const void *host;
    const char *type;
    const char *crossing;
};
std::mutex g_tok_m;
std::vector<Token> g_tokens;
std::unordered_map<const void *, x86b_gptr> g_token_of;

// ---- arm64 access decoding -------------------------------------------------------------------
// Bytes accessed by the load/store at pc (0 when unknown).
unsigned access_size(uint32_t insn) {
    const uint32_t op0 = (insn >> 25) & 0xf; // bits 28..25
    if ((op0 & 0x5) != 0x4) return 0;          // not a load/store
    const unsigned size = insn >> 30;
    const bool simd = (insn >> 26) & 1;
    if (((insn >> 27) & 7) == 7) {             // single register forms
        if (!simd) return 1u << size;
        const unsigned opc = (insn >> 22) & 3;
        return 1u << (size + ((opc & 2) ? 4 : 0));
    }
    if (((insn >> 27) & 7) == 5) {             // pairs
        const unsigned opc = insn >> 30;
        if (!simd) return opc == 2 ? 16 : 8;
        return opc == 0 ? 8 : opc == 1 ? 16 : 32;
    }
    if (((insn >> 24) & 0x3f) == 0x08) return 1u << size; // exclusives and acquire/release
    return 0;
}

// ---- fault filters ---------------------------------------------------------------------------
int host_filter(int, void *siginfo, void *ucontext) {
    if (!g_alias) return 0;
    const uintptr_t address = uintptr_t(static_cast<siginfo_t *>(siginfo)->si_addr);
    if (address - g_alias >= WindowBytes) return 0;
    auto *uc = static_cast<ucontext_t *>(ucontext);
    auto &ss = uc->uc_mcontext->__ss;
    const uintptr_t base = uintptr_t(x86b_base());
    int fixed = 0;
    for (int r = 0; r < 29; ++r)
        if (ss.__x[r] - g_alias < WindowBytes) {
            ss.__x[r] = ss.__x[r] - g_alias + base;
            ++fixed;
        }
    if (ss.__fp - g_alias < WindowBytes) {
        ss.__fp = ss.__fp - g_alias + base;
        ++fixed;
    }
    if (!fixed) return 0; // an address computed some other way: not ours to retry

    const x86b_gptr g = x86b_gptr(address - g_alias);
    const uintptr_t pc = ss.__pc;
    uint32_t insn = 0;
    memcpy(&insn, reinterpret_cast<const void *>(pc), 4);
    const bool write = (uc->uc_mcontext->__es.__esr >> 6) & 1;
    Origin origin{"?", "?"};
    x86b_gptr object = 0;
    {
        std::lock_guard lock(g_alias_m);
        auto it = g_alias_origin.upper_bound(g);
        if (it != g_alias_origin.begin()) {
            --it;
            if (g - it->first < 0x10000) {
                origin = it->second;
                object = it->first;
            }
        }
    }
    const std::string where = host_frame(pc);
    char summary[512];
    snprintf(summary, sizeof(summary), "host %s of %u bytes at +0x%x of guest %s 0x%08x (opaque from %s) in %s",
             write ? "write" : "read", access_size(insn), g - object, origin.type, object, origin.crossing,
             where.c_str());
    char key[512];
    snprintf(key, sizeof(key), "alias|%s|%s|%x|%llx", origin.type, origin.crossing, g - object, (unsigned long long)pc);
    if (report_first(key, "host-deref-of-guest-opaque", summary)) {
        std::string detail = "latest crossing on this thread: ";
        detail += t_crossing ? t_crossing : "";
        detail += "\nhost " + host_frame(pc) + "\nhost " + host_frame(ss.__lr) + "\n";
        // Frame pointer chain of the faulting code.
        uintptr_t fp = ss.__fp;
        for (int i = 0; i < 14 && fp && (fp & 7) == 0; ++i) {
            uintptr_t next = 0, ret = 0;
            if (!mach_read(reinterpret_cast<void *>(fp), &next, 8) ||
                !mach_read(reinterpret_cast<void *>(fp + 8), &ret, 8) || !ret)
                break;
            detail += "host " + host_frame(ret) + "\n";
            if (next <= fp) break;
            fp = next;
        }
        write_hit("host-deref-of-guest-opaque", summary, detail);
    }
    return 1;
}

int guest_filter(x86b_thread *t, uint32_t code, const uint32_t *parameters, uint32_t count, x86b_cpu_context *ctx) {
    if (code != 0xc0000005 || count < 2) return 0;
    const x86b_gptr g = parameters[1];
    const char *access = parameters[0] == 1 ? "write" : parameters[0] == 8 ? "execute" : "read";

    // A dereference of a host object's token.
    if (g_tok && g >= g_tok && g - g_tok < TokenRegion) {
        const size_t index = (g - g_tok) / TokenSpacing;
        Token tok{nullptr, "?", "?"};
        {
            std::lock_guard lock(g_tok_m);
            if (index >= 1 && index <= g_tokens.size()) tok = g_tokens[index - 1];
        }
        int fixed = 0;
        for (int r = 0; r < 8; ++r) {
            if (r == X86B_ESP) continue;
            if (ctx->reg[r] >= g_tok && ctx->reg[r] - g_tok < TokenRegion) {
                ctx->reg[r] = ctx->reg[r] - g_tok + g_sink;
                ++fixed;
            }
        }
        if (!fixed) return 0;
        const uint32_t offset = uint32_t((g - g_tok) % TokenSpacing);
        char summary[512];
        snprintf(summary, sizeof(summary), "guest %s at +0x%x of host %s %p (opaque from %s) at %s", access, offset,
                 tok.type, tok.host, tok.crossing, guest_frame(ctx->eip).c_str());
        char key[512];
        snprintf(key, sizeof(key), "token|%s|%s|%x|%x", tok.type, tok.crossing, offset, ctx->eip);
        if (report_first(key, "guest-deref-of-host-opaque", summary))
            write_hit("guest-deref-of-host-opaque", summary,
                      guest_stack(ctx->eip, ctx->reg[X86B_ESP], ctx->reg[X86B_EBP]) + host_stack_here(3));
        (void)t;
        return 1;
    }

    // An access past the end of a guarded copy.
    Pool *pool = nullptr;
    uint32_t index = 0;
    if (Slot *s = slot_of_guard(g, &pool, &index)) {
        const x86b_gptr end = pool->region + x86b_gptr((2 * index + 1) * Page);
        x86b_protect(end, Page, X86B_PROT_R | X86B_PROT_W);
        s->opened = true;
        char summary[640];
        snprintf(summary, sizeof(summary),
                 "guest %s at byte %u of a %u-byte %s%s%s copy (%s) for %s at %s", access, g - s->start, s->n,
                 s->kind ? s->kind : "scratch", s->type ? " " : "", s->type ? s->type : "",
                 pool->nslots == RingSlots ? "by-reference return" : "argument",
                 s->method ? s->method : "?", guest_frame(ctx->eip).c_str());
        char key[512];
        snprintf(key, sizeof(key), "extent|%s|%s|%s|%x", s->method ? s->method : "?", s->kind ? s->kind : "",
                 s->type ? s->type : "", ctx->eip);
        if (report_first(key, "copy-overrun", summary))
            write_hit("copy-overrun", summary,
                      guest_stack(ctx->eip, ctx->reg[X86B_ESP], ctx->reg[X86B_EBP]) + host_stack_here(3));
        return 1;
    }
    return 0;
}

void init() {
    if (!x86b_base()) return;
    const char *v = getenv("X86B_ABI_GUARD");
    g_dir = v && strchr(v, '/') ? v : ".";
    {
        std::string partial;
        for (size_t i = 0; i <= g_dir.size(); ++i) {
            if (i == g_dir.size() || g_dir[i] == '/') {
                if (!partial.empty()) mkdir(partial.c_str(), 0755);
            }
            if (i < g_dir.size()) partial.push_back(g_dir[i]);
        }
    }
    // Host alias: 4 GiB aligned like the window, so tier0's GuestWindow_ToGuest (a truncating
    // subtraction) also maps an alias to its guest address.
    void *raw = mmap(nullptr, 2 * WindowBytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) {
        log("abi-guard: cannot reserve the host alias");
        return;
    }
    const uintptr_t aligned = (uintptr_t(raw) + WindowBytes - 1) & ~(WindowBytes - 1);
    if (aligned > uintptr_t(raw)) munmap(raw, aligned - uintptr_t(raw));
    const uintptr_t tail = uintptr_t(raw) + 2 * WindowBytes - (aligned + WindowBytes);
    if (tail) munmap(reinterpret_cast<void *>(aligned + WindowBytes), tail);
    g_tok = x86b_map(0, TokenRegion, 0);
    g_sink = x86b_map(0, TokenRegion, X86B_PROT_R | X86B_PROT_W);
    if (!g_tok || !g_sink) {
        log("abi-guard: cannot reserve the guest token region");
        return;
    }
    g_alias = aligned;
    x86b_set_guest_alias(reinterpret_cast<void *>(aligned));
    x86b_set_host_fault_filter(host_filter);
    x86b_set_guest_fault_filter(guest_filter);
    atexit(write_coverage);
    log("abi-guard: on; host alias %p, guest tokens 0x%08x, reports in %s (coverage-%d.tsv, hits-%d.tsv)",
        reinterpret_cast<void *>(aligned), g_tok, g_dir.c_str(), int(getpid()), int(getpid()));
    g_ready.store(true, std::memory_order_release);
}

} // namespace

bool ready() {
    if (!g_abi_guard) return false;
    if (g_ready.load(std::memory_order_acquire)) return true;
    if (!x86b_base()) return false;
    std::call_once(g_once, init);
    return g_ready.load(std::memory_order_acquire);
}

void count(const char *method, bool h2g) {
    if (!ready() || !method) return;
    auto &table = g_counts[h2g ? 1 : 0];
    size_t h = (uintptr_t(method) >> 2) * 0x9E3779B97F4A7C15ull >> 50;
    for (size_t probe = 0; probe < 128; ++probe) {
        CountSlot &slot = table[(h + probe) & (CountSlots - 1)];
        const char *cur = slot.method.load(std::memory_order_acquire);
        if (!cur) {
            slot.method.compare_exchange_strong(cur, method);
            cur = slot.method.load(std::memory_order_acquire);
        }
        if (cur == method) {
            const uint64_t n = slot.count.fetch_add(1, std::memory_order_relaxed);
            if ((n & 0x3ff) == 0) maybe_write_coverage();
            return;
        }
    }
    g_overflow.fetch_add(1, std::memory_order_relaxed);
}

void scratch_push() {
    if (!g_ready.load(std::memory_order_relaxed)) return;
    t_pool.marks.push_back(t_pool.top);
}

void scratch_pop() {
    if (!g_ready.load(std::memory_order_relaxed) || t_pool.marks.empty()) return;
    const uint32_t mark = t_pool.marks.back();
    t_pool.marks.pop_back();
    while (t_pool.top > mark) close_slot(t_pool, --t_pool.top);
}

x86b_gptr scratch_alloc(size_t n, size_t align) {
    const char *kind = t_alloc_kind;
    t_alloc_kind = nullptr;
    if (!g_ready.load(std::memory_order_relaxed) || t_pool.marks.empty()) return 0;
    if (!t_pool.region) {
        if (t_pool_failed || !make_pool(t_pool, PoolSlots)) {
            t_pool_failed = true;
            return 0;
        }
    }
    if (n == 0) n = 1;
    if (n > Page - 64 || t_pool.top >= t_pool.nslots) return 0;
    if (align < 1 || align > 64) align = 8;
    g_n_copies.fetch_add(1, std::memory_order_relaxed);
    return place(t_pool, t_pool.top++, n, align, kind);
}

x86b_gptr ret_slot(size_t n) {
    if (!g_ready.load(std::memory_order_relaxed)) return 0;
    if (!t_ring.region) {
        if (t_ring_failed || !make_pool(t_ring, RingSlots)) {
            t_ring_failed = true;
            return 0;
        }
    }
    if (n == 0) n = 1;
    if (n > Page - 64) return 0;
    const uint32_t i = t_ring.top++ % t_ring.nslots;
    close_slot(t_ring, i);
    g_n_returns.fetch_add(1, std::memory_order_relaxed);
    return place(t_ring, i, n, 16, "by-reference return");
}

// Opaque crossings the engine reads in the i386 layout on purpose: datatable base pointers
// and temp entity senders (the send and receive tables carry guest offsets), the fields
// native save-restore ops get (window copies of native records, saverestore.cpp), CPlayerState (PlayerState.h checks
// GuestWindow_Contains, which an alias fails), string table user data (a byte blob of the
// given length). X86B_ABI_GUARD_NOALIAS=<type or crossing>[,...] adds more after triage
// ("void" for void *; "::Method" matches any interface's, "Iface::" any of its methods);
// X86B_ABI_GUARD_ALIAS_ALL=1 drops these defaults.
bool no_alias(TypeHooks *hooks) {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> out;
        if (!getenv("X86B_ABI_GUARD_ALIAS_ALL"))
            out = {"CPlayerState", "::GetDataTableBasePtr", "IVEngineServer::PlaybackTempEntity",
                   "INetworkStringTable::AddString", "INetworkStringTable::SetStringUserData",
                   "ISaveRestoreOps::"};
        const char *v = getenv("X86B_ABI_GUARD_NOALIAS");
        for (std::string rest = v ? v : ""; !rest.empty();) {
            const size_t comma = rest.find(',');
            out.push_back(rest.substr(0, comma));
            rest = comma == std::string::npos ? "" : rest.substr(comma + 1);
        }
        return out;
    }();
    const std::string type = hooks ? hooks->name : "void";
    const std::string crossing = t_crossing ? t_crossing : "";
    for (const auto &n : names) {
        if (n == type || n == crossing) return true;
        if (n.size() > 2 && n.compare(n.size() - 2, 2, "::") == 0 && crossing.rfind(n, 0) == 0) return true;
        if (n.rfind("::", 0) == 0 && crossing.size() >= n.size() &&
            crossing.compare(crossing.size() - n.size(), n.size(), n) == 0)
            return true;
    }
    return false;
}

void *alias_of(x86b_gptr g, TypeHooks *hooks) {
    if (!g) return nullptr;
    if (!ready() || no_alias(hooks)) return x86b_host(g);
    {
        std::lock_guard lock(g_alias_m);
        g_alias_origin[g] = {hooks ? hooks->name : "void *", t_crossing ? t_crossing : "?"};
    }
    g_n_aliases.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<void *>(g_alias + g);
}

x86b_gptr token_of(const void *host, TypeHooks *hooks) {
    if (!ready()) return 0;
    std::lock_guard lock(g_tok_m);
    auto it = g_token_of.find(host);
    if (it != g_token_of.end()) return it->second;
    const size_t index = g_tokens.size() + 1;
    if (index * TokenSpacing >= TokenRegion) {
        static bool said = false;
        if (!said) log("abi-guard: guest token region full; later host pointers get plain tokens");
        said = true;
        return 0;
    }
    const x86b_gptr token = g_tok + x86b_gptr(index * TokenSpacing);
    g_tokens.push_back({host, hooks ? hooks->name : "void *", t_crossing ? t_crossing : "?"});
    g_token_of.emplace(host, token);
    g_n_tokens.fetch_add(1, std::memory_order_relaxed);
    return token;
}

bool token_back(x86b_gptr g, void **host) {
    if (!g_tok) return false;
    x86b_gptr base = 0;
    if (g >= g_tok && g - g_tok < TokenRegion) base = g_tok;
    else if (g >= g_sink && g - g_sink < TokenRegion) base = g_sink; // a redirected register
    else return false;
    const size_t index = (g - base) / TokenSpacing;
    std::lock_guard lock(g_tok_m);
    *host = index >= 1 && index <= g_tokens.size() ? const_cast<void *>(g_tokens[index - 1].host) : nullptr;
    if (!*host) log("abi-guard: unknown guest token 0x%08x in or after %s", g, t_crossing);
    return true;
}

void nonobject(x86b_gptr g, const IfaceInfo *iface, bool readable) {
    if (!ready()) return;
    char summary[512];
    snprintf(summary, sizeof(summary), "%s 0x%08x from %s is %s", iface ? iface->name : "?", g,
             t_crossing ? t_crossing : "?", readable ? "no object with RTTI" : "not readable guest memory");
    char key[512];
    snprintf(key, sizeof(key), "nonobject|%s|%s|%d", iface ? iface->name : "?", t_crossing ? t_crossing : "?", readable);
    if (report_first(key, "interface-from-non-object", summary))
        write_hit("interface-from-non-object", summary, host_stack_here(3));
}

} // namespace guard

// ---- field-copied records ---------------------------------------------------------------------
namespace {
struct Pending {
    x86b_gptr g;
    const RecordGuard *record;
    const char *method;
};
thread_local Pending t_pending[64];
thread_local unsigned t_npending = 0;

bool covered(const RecordGuard *r, uint32_t off) {
    for (uint32_t i = 0; i < r->ncopied; ++i)
        if (off >= r->copied[i][0] && off < uint32_t(r->copied[i][0]) + r->copied[i][1]) return true;
    return false;
}
} // namespace

void guard_record_fill(x86b_gptr g, const RecordGuard *r) {
    if (!g || !guard::ready()) return;
    guard::Slot *s = guard::slot_of_data(g);
    if (!s) return; // not this thread's guarded scratch (the guest's own record, or the arena)
    if (s->start == g) s->type = r->name;
    t_pending[t_npending++ % 64] = {g, r, t_crossing};
    guard::g_n_records.fetch_add(1, std::memory_order_relaxed);
    // Guest fields the converter never fills: the guest reads zero there.
    std::string unfilled;
    for (uint32_t i = 0; i < r->nfields; ++i) {
        const GuardField &f = r->fields[i];
        bool any = false;
        for (uint32_t b = f.offset; b < uint32_t(f.offset) + f.size && !any; ++b) any = !covered(r, b);
        if (any) unfilled += std::string(unfilled.empty() ? "" : ", ") + f.name;
    }
    if (unfilled.empty()) return;
    char key[512];
    snprintf(key, sizeof(key), "unfilled|%s|%s", r->name, t_crossing ? t_crossing : "?");
    std::string summary = std::string(r->name) + " for " + (t_crossing ? t_crossing : "?") +
                          ": guest fields with no host counterpart are zero: " + unfilled;
    if (guard::report_first(key, "record-guest-only-fields", summary))
        guard::write_hit("record-guest-only-fields", summary, "");
}

void guard_record_back(x86b_gptr g, const RecordGuard *r) {
    if (!g || !guard::g_ready.load(std::memory_order_relaxed)) return;
    for (unsigned k = 0; k < 64 && k < t_npending; ++k) {
        Pending &p = t_pending[(t_npending - 1 - k) % 64];
        if (p.g != g || p.record != r) continue;
        const auto *bytes = static_cast<const uint8_t *>(x86b_host(g));
        std::string dropped;
        for (uint32_t i = 0; i < r->nfields; ++i) {
            const GuardField &f = r->fields[i];
            for (uint32_t b = f.offset; b < uint32_t(f.offset) + f.size; ++b) {
                if (covered(r, b) || !bytes[b]) continue;
                char one[160];
                snprintf(one, sizeof(one), "%s%s (+%u)", dropped.empty() ? "" : ", ", f.name, f.offset);
                dropped += one;
                break;
            }
        }
        const char *method = p.method;
        p.g = 0;
        if (dropped.empty()) return;
        char key[512];
        snprintf(key, sizeof(key), "dropped|%s|%s|%s", r->name, method ? method : "?", dropped.c_str());
        std::string summary = std::string(r->name) + " for " + (method ? method : "?") +
                              ": the guest wrote fields the converter does not copy back: " + dropped;
        if (guard::report_first(key, "record-dropped-guest-writes", summary))
            guard::write_hit("record-dropped-guest-writes", summary, guard::host_stack_here(2));
        return;
    }
}

} // namespace xb
