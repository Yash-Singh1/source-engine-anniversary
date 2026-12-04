#include <execinfo.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include "internal.h"
#include "memory.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Utils/GuestBase.h>
#include <FEXCore/Utils/LogManager.h>

#define SOFTFLOAT_FAST_INT64 1
extern "C" {
#include <SoftFloat-3e/platform.h>
#include <SoftFloat-3e/softfloat.h>
}

#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <pthread.h>
#include <utility>
#include <shared_mutex>
#include <string>
#include <sys/mman.h>
#include <unordered_map>
#include <vector>

namespace {

using namespace x86b;
using FEXCore::Core::InternalThreadState;
using namespace FEXCore::X86State;

constexpr size_t StackSize = 1024 * 1024;
constexpr size_t StackMappingSize = HostPage + StackSize;
constexpr size_t CallRetSize = InternalThreadState::CALLRET_STACK_SIZE;
constexpr uint8_t Halt = 0xf4;
constexpr uint16_t CodeSelector = 0x23;
constexpr uint16_t DataSelector = 0x2b;
constexpr uint16_t FsSelector = 0x3b;

std::atomic<x86b_thread_hook> thread_hook{};
std::atomic<x86b_log_fn> log_hook{};
std::atomic<x86b_symbolize_fn> symbolizer{};
std::atomic<x86b_fault_hook> fault_hook{};
std::atomic<x86b_fault_hook> guest_fault_filter{};
std::atomic<uintptr_t> guest_alias{};

bool env_enabled(const char *name) {
    const auto *value = std::getenv(name);
    return value && std::strcmp(value, "1") == 0;
}

void log(const char *message) {
    if (auto hook = log_hook.load()) {
        hook(message);
    } else {
        std::fprintf(stderr, "%s\n", message);
    }
    x86b_crash_log_line(message);
}

} // namespace

// Frame-pointer chain and likely return addresses on a guest thread's stack. Every read goes
// through mach_vm_read_overwrite: this runs in fault reports, where EBP may hold anything.
void x86b::log_guest_stack(x86b_thread *thread) {
    const auto hook = symbolizer.load();
    x86b_gptr low = 0, high = 0;
    if (!hook || x86b_stack_bounds(thread, &low, &high) != 0) return;
    const auto read = [](uint64_t at, void *out, size_t size) {
        mach_vm_size_t got = 0;
        return at < WindowSize && mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(FEXCore::GuestBase + at), size,
                                                         mach_vm_address_t(uintptr_t(out)), &got) == KERN_SUCCESS &&
               got == size;
    };
    // Frame-pointer chain first.
    uint64_t frame = x86b_get_reg(thread, X86B_EBP);
    for (int depth = 0; depth < 32 && frame >= low && frame + 8 <= high; ++depth) {
        uint32_t words[2];
        if (!read(frame, words, sizeof(words))) break;
        char where[192];
        if (!hook(words[1], where, sizeof(where))) std::snprintf(where, sizeof(where), "0x%08x", words[1]);
        where[sizeof(where) - 1] = 0;
        char line[256];
        std::snprintf(line, sizeof(line), "  frame %08x: %s", unsigned(frame), where);
        log(line);
        if (words[0] <= frame) break;
        frame = words[0];
    }
    // Likely return addresses: values in a module whose preceding bytes are a call
    // instruction (frame pointers are often omitted).
    int found = 0;
    for (uint64_t at = x86b_get_reg(thread, X86B_ESP) & ~3u; at + 4 <= high && found < 24; at += 4) {
        uint32_t value;
        if (!read(at, &value, 4)) break;
        char where[192];
        uint8_t code[8];
        if (value < 0x10000 || !hook(value, where, sizeof(where)) || !std::strchr(where, '+') ||
            !read(value - 7, code, 7))
            continue;
        const uint8_t *end = code + 7; // end[-n] is the byte n before the return address
        const bool call = end[-5] == 0xe8 || (end[-6] == 0xff && (end[-5] & 0x38) == 0x10) ||
                          (end[-2] == 0xff && (end[-1] & 0x38) == 0x10) ||
                          (end[-3] == 0xff && (end[-2] & 0x38) == 0x10) ||
                          (end[-7] == 0xff && (end[-6] & 0x38) == 0x10);
        if (!call) continue;
        where[sizeof(where) - 1] = 0;
        char line[256];
        std::snprintf(line, sizeof(line), "  stack %08x: %s", unsigned(at), where);
        log(line);
        ++found;
    }
}

namespace {

[[noreturn]] void fatal(x86b_thread *thread, const char *reason, int signal = 0,
                        std::optional<uintptr_t> host_address = {}) {
    x86b_crash_report();
    if (!thread) {
        log(reason);
        std::abort();
    }

    auto &cpu = thread->cpu();
    const auto eip = static_cast<x86b_gptr>(cpu.rip);
    char symbol[192]{};
    if (auto hook = symbolizer.load(); !hook || !hook(eip, symbol, sizeof(symbol))) {
        symbol[0] = 0;
    }
    symbol[sizeof(symbol) - 1] = 0;
    char address[80]{};
    if (host_address) {
        const uintptr_t guest_address = *host_address - FEXCore::GuestBase;
        if (guest_address < WindowSize) {
            std::snprintf(address, sizeof(address), " guest address=0x%08x", static_cast<unsigned>(guest_address));
        } else {
            std::snprintf(address, sizeof(address), " host address=0x%llx", static_cast<unsigned long long>(*host_address));
        }
    }
    x86b_cpu_context context;
    x86b_get_context(thread, &context);
    char report[768];
    std::snprintf(report, sizeof(report),
        "x86bridge guest fault: %s (signal=%d)%s\n"
        "  EIP=%08x EFLAGS=%08x %s\n"
        "  EAX=%08x ECX=%08x EDX=%08x EBX=%08x\n"
        "  ESP=%08x EBP=%08x ESI=%08x EDI=%08x FSBASE=%08x",
        reason, signal, address, eip, context.eflags, symbol,
        x86b_get_reg(thread, X86B_EAX), x86b_get_reg(thread, X86B_ECX),
        x86b_get_reg(thread, X86B_EDX), x86b_get_reg(thread, X86B_EBX),
        x86b_get_reg(thread, X86B_ESP), x86b_get_reg(thread, X86B_EBP),
        x86b_get_reg(thread, X86B_ESI), x86b_get_reg(thread, X86B_EDI), x86b_get_fs_base(thread));
    log(report);
    // The objects ECX and ESI point at, often `this` and a loop pointer.
    for (const auto reg : {X86B_ECX, X86B_ESI}) {
        const x86b_gptr at = x86b_get_reg(thread, reg) & ~3u;
        uint32_t words[16];
        mach_vm_size_t got = 0;
        if (!at || mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(FEXCore::GuestBase + at), sizeof(words),
                                          mach_vm_address_t(uintptr_t(words)), &got) != KERN_SUCCESS)
            continue;
        char line[256];
        int n = std::snprintf(line, sizeof(line), "  [%s %08x]", reg == X86B_ECX ? "ECX" : "ESI", at);
        for (uint32_t w : words) n += std::snprintf(line + n, sizeof(line) - size_t(n), " %08x", w);
        log(line);
    }
    log_guest_stack(thread);
    {
        void *frames[48];
        log("  host stack:");
        const int depth = backtrace(frames, 48);
        backtrace_symbols_fd(frames, depth, 2);
        if (const int fd = x86b_crash_log_fd(); fd >= 0) backtrace_symbols_fd(frames, depth, fd);
    }
    std::abort();
}

struct Runtime final : FEXCore::HLE::SyscallHandler {
    GuestMemory memory;
    DarwinSignals signals;
    fextl::unique_ptr<FEXCore::Context::Context> fex;
    pthread_key_t thread_key{};
    std::vector<x86b_thread *> threads;

    std::shared_mutex stubs_mutex;
    std::unordered_map<x86b_gptr, HostStub> stubs;
    uint64_t next_stub{};
    uint64_t stub_end{};
    x86b_gptr return_gate{};

    void HandleSyscall(FEXCore::Core::CpuStateFrame *frame) override {
        fatal(static_cast<x86b_thread *>(frame->Thread->FrontendPtr), "unexpected guest syscall");
    }

    FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(InternalThreadState *, uint64_t address) override {
        return memory.executable(address);
    }

    bool NeedsCodeValidation(uint64_t page, uint64_t) override {
        return memory.executable(page).Writable;
    }

    std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(InternalThreadState *, uint64_t) override {
        return {};
    }

    void InvalidateGuestCodeRange(InternalThreadState *, uint64_t address, uint64_t length) override {
        std::unique_lock lock(fex->GetCodeInvalidationMutex());
        invalidate_locked({address, address + length});
    }

    void invalidate_locked(GuestRange range) {
        fex->InvalidateCodeBuffersCodeRange(range.start, range.end - range.start);
        for (auto *thread : threads) {
            fex->InvalidateThreadCachedCodeRange(thread->state, range.start, range.end - range.start);
        }
    }

    x86b_gptr map(x86b_gptr address, size_t size, int prot, size_t alignment = GuestPage,
                  uint64_t ceiling = WindowSize) {
        std::unique_lock lock(fex->GetCodeInvalidationMutex());
        GuestRange invalidate;
        const auto range = memory.map(address, size, prot, invalidate, alignment, ceiling);
        if (range && ((prot & X86B_PROT_X) || invalidate.start != range.start || invalidate.end != range.end)) {
            invalidate_locked(invalidate);
        }
        return range.start;
    }

    const HostStub *find_stub(x86b_thread &thread, x86b_gptr gate) {
        auto &cached = thread.stub_cache[gate % thread.stub_cache.size()];
        if (cached.gate == gate) return cached.stub;

        std::shared_lock lock(stubs_mutex);
        const auto found = stubs.find(gate);
        if (found == stubs.end()) return nullptr;
        // Stubs are never erased and rehashing leaves their addresses valid.
        cached = {gate, &found->second};
        return cached.stub;
    }

    x86b_gptr allocate_gate() {
        if (next_stub == stub_end) {
            const auto page = map(0, HostPage, X86B_PROT_R | X86B_PROT_W, HostPage);
            if (!page) {
                return 0;
            }
            std::memset(x86b_host(page), Halt, HostPage);
            if (x86b_protect(page, HostPage, X86B_PROT_R | X86B_PROT_X) != 0) {
                x86b_unmap(page, HostPage);
                return 0;
            }
            next_stub = page;
            stub_end = next_stub + HostPage;
        }
        return next_stub++;
    }
};

Runtime *runtime{};

void delete_thread(void *value) {
    auto *thread = static_cast<x86b_thread *>(value);
    // pthread clears the key before the destructor. Restore it so detach can call guest code.
    if (pthread_setspecific(runtime->thread_key, thread) != 0) {
        fatal(thread, "could not restore guest state during thread detach");
    }
    if (thread->hook) {
        thread->hook(thread, 0);
    }
    pthread_setspecific(runtime->thread_key, nullptr);
    DarwinSignals::detach(*thread);
    {
        std::unique_lock lock(runtime->fex->GetCodeInvalidationMutex());
        std::erase(runtime->threads, thread);
    }
    runtime->fex->DestroyThread(thread->state);
    munmap(thread->callret_mapping, CallRetSize + 2 * HostPage);
    x86b_unmap(thread->stack_mapping, StackMappingSize);
    delete thread;
}

void setup_segments(x86b_thread &thread) {
    auto &cpu = thread.cpu();
    cpu.segment_arrays[0] = thread.gdt.data();
    cpu.segment_arrays[1] = thread.ldt.data();
    auto set_segment = [&](uint16_t selector, uint8_t type) {
        auto &segment = thread.gdt[selector >> 3];
        segment.Type = type;
        segment.S = 1;
        segment.DPL = 3;
        segment.P = 1;
        segment.D = 1;
        segment.G = 1;
        FEXCore::Core::CPUState::SetGDTLimit(&segment, 0xfffff);
    };
    set_segment(CodeSelector, 0xb);
    set_segment(DataSelector, 0x3);
    set_segment(FsSelector, 0x3);
    cpu.cs_idx = CodeSelector;
    cpu.ss_idx = cpu.ds_idx = cpu.es_idx = DataSelector;
    cpu.fs_idx = FsSelector;
}

uint64_t stack_top(const x86b_thread &thread) {
    return uint64_t{thread.stack_mapping} + StackMappingSize;
}

bool stack_contains(const x86b_thread &thread, uint64_t address, uint64_t size) {
    return address >= uint64_t{thread.stack_mapping} + HostPage && address <= stack_top(thread) &&
           size <= stack_top(thread) - address;
}

uint32_t read_stack(x86b_thread *thread, uint64_t address) {
    if (!stack_contains(*thread, address, sizeof(uint32_t))) {
        fatal(thread, "guest stack access outside its assigned stack");
    }
    uint32_t value;
    std::memcpy(&value, x86b_host(static_cast<x86b_gptr>(address)), sizeof(value));
    return value;
}

void apply_context(x86b_thread *thread, const x86b_cpu_context &context) {
    for (size_t i = 0; i < std::size(context.reg); ++i) {
        thread->cpu().gregs[i] = context.reg[i];
    }
    thread->cpu().rip = context.eip;
    thread->fex->SetFlagsFromCompactedEFLAGS(thread->state, context.eflags);
}

bool dispatch_fault(x86b_thread *thread) {
    const auto hook = fault_hook.load();
    const auto filter = guest_fault_filter.load();
    if (!hook && !filter) {
        return false;
    }
    const auto &native = thread->fault;
    const auto &guest = thread->frame().SynchronousFaultData;
    uint32_t code;
    uint32_t parameters[2]{};
    uint32_t count = 0;
    if (guest.FaultToTopAndGeneratedException) {
        switch (guest.TrapNo) {
        case X86_TRAPNO_DE: code = 0xc0000094; break; // STATUS_INTEGER_DIVIDE_BY_ZERO
        case X86_TRAPNO_DB: code = 0x80000004; break; // STATUS_SINGLE_STEP
        case X86_TRAPNO_BP: code = 0x80000003; break; // STATUS_BREAKPOINT
        case X86_TRAPNO_OF: code = 0xc0000095; break; // STATUS_INTEGER_OVERFLOW
        case X86_TRAPNO_UD: code = 0xc000001d; break; // STATUS_ILLEGAL_INSTRUCTION
        case X86_TRAPNO_GP: code = 0xc0000096; break; // STATUS_PRIVILEGED_INSTRUCTION
        case X86_TRAPNO_PF:
            code = 0xc0000005; // STATUS_ACCESS_VIOLATION
            parameters[0] = guest.err_code & X86_PF_INSTR ? 8 : !!(guest.err_code & X86_PF_WRITE);
            parameters[1] = guest.FaultAddress;
            count = 2;
            break;
        default: return false;
        }
    } else if (native.signal == SIGBUS || native.signal == SIGSEGV) {
        const auto offset = native.address - FEXCore::GuestBase;
        if (offset >= WindowSize) {
            return false;
        }
        code = 0xc0000005;
        parameters[0] = native.access;
        parameters[1] = offset;
        count = 2;
    } else {
        return false;
    }

    x86b_cpu_context context;
    x86b_get_context(thread, &context);
    const auto fault = thread->fault;
    const auto synchronous_fault = thread->frame().SynchronousFaultData;
    bool handled = filter && filter(thread, code, parameters, count, &context) != 0;
    if (!handled && hook) handled = hook(thread, code, parameters, count, &context) != 0;
    thread->fault = fault;
    thread->frame().SynchronousFaultData = synchronous_fault;
    if (handled) {
        apply_context(thread, context);
    }
    return handled;
}

softfloat_state float_conversion() {
    softfloat_state conversion{};
    conversion.roundingMode = softfloat_round_near_even;
    conversion.detectTininess = softfloat_tininess_afterRounding;
    return conversion;
}

// With reduced x87 precision the JIT keeps a double in each x87 register.
bool x87_doubles;

extFloat80_t pop_st0(x86b_thread *thread) {
    auto &cpu = thread->cpu();
    auto &top = cpu.flags[X87FLAG_TOP_LOC];
    extFloat80_t value{};
    value.signif = cpu.mm[top][0];
    value.signExp = cpu.mm[top][1];
    if (x87_doubles) {
        auto conversion = float_conversion();
        value = f64_to_extF80(&conversion, {cpu.mm[top][0]});
    }
    cpu.AbridgedFTW &= ~(1u << top);
    top = (top + 1) & 7;
    return value;
}

} // namespace

namespace {
uint8_t *adopted_window;
} // namespace

int x86b_use_window(void *base) {
    if (runtime || !base || (reinterpret_cast<uintptr_t>(base) & (WindowSize - 1))) {
        return -1;
    }
    adopted_window = static_cast<uint8_t *>(base);
    return 0;
}

int x86b_init() {
    if (runtime) {
        return 0;
    }
    auto bridge = std::make_unique<Runtime>();
    if (adopted_window) {
        bridge->memory.adopt(adopted_window);
    }
    if (!bridge->memory.reserve()) {
        return -1;
    }
    FEXCore::GuestBase = reinterpret_cast<uintptr_t>(bridge->memory.base());

    LogMan::Msg::InstallHandler([](LogMan::DebugLevels level, const char *message) {
        if (level <= LogMan::ERROR) {
            log(message);
        }
    });
    LogMan::Throw::InstallHandler([](const char *message) { fatal(nullptr, message); });

    FEXCore::Config::Initialize();
    FEXCore::Config::Load();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "0");
    const auto smc = env_enabled("X86B_FULL_SMC") ? FEXCore::Config::CONFIG_SMC_FULL
                                                 : FEXCore::Config::CONFIG_SMC_MTRACK;
    FEXCore::Config::Set(FEXCore::Config::CONFIG_SMCCHECKS, std::to_string(smc));
    if (env_enabled("X86B_STRICT_TSO")) {
        FEXCore::Config::Set(FEXCore::Config::CONFIG_VECTORTSOENABLED, "1");
        FEXCore::Config::Set(FEXCore::Config::CONFIG_MEMCPYSETTSOENABLED, "1");
    }
    // Windows runs x87 at 53-bit precision, which native doubles provide. Emulating
    // 80-bit registers in software is much slower.
    x87_doubles = !env_enabled("X86B_X87_FULL");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_X87REDUCEDPRECISION, x87_doubles ? "1" : "0");
    bridge->fex = FEXCore::Context::Context::CreateNewContext(host_features());
    bridge->fex->SetSignalDelegator(&bridge->signals);
    bridge->fex->SetSyscallHandler(bridge.get());
    bridge->fex->EnableExitOnHLT();
    if (!bridge->fex->InitCore() || !bridge->signals.install() ||
        pthread_key_create(&bridge->thread_key, delete_thread) != 0) {
        bridge.reset();
        FEXCore::Config::Shutdown();
        FEXCore::GuestBase = 0;
        LogMan::Throw::UnInstallHandler();
        LogMan::Msg::UnInstallHandler();
        return -1;
    }

    runtime = bridge.release();
    runtime->return_gate = runtime->allocate_gate();
    if (!runtime->return_gate) {
        x86b_shutdown();
        return -1;
    }
    return 0;
}

void x86b_shutdown() {
    if (!runtime) {
        return;
    }
    auto *current = static_cast<x86b_thread *>(pthread_getspecific(runtime->thread_key));
    if (runtime->threads.size() > size_t{current != nullptr} || (current && current->call_depth)) {
        fatal(nullptr, "x86bridge shutdown requires all guest calls and other guest threads to exit");
    }
    if (current) {
        delete_thread(current);
    }
    pthread_key_delete(runtime->thread_key);
    delete runtime;
    runtime = nullptr;
    FEXCore::Config::Shutdown();
    FEXCore::GuestBase = 0;
    LogMan::Throw::UnInstallHandler();
    LogMan::Msg::UnInstallHandler();
}

uint8_t *x86b_base() {
    return runtime ? runtime->memory.base() : nullptr;
}

x86b_gptr x86b_guest(const void *host) {
    const auto base = reinterpret_cast<uintptr_t>(x86b_base());
    const auto offset = reinterpret_cast<uintptr_t>(host) - base;
    if (base && offset < WindowSize) return static_cast<x86b_gptr>(offset);
    // The ABI guard's host alias of the window (x86b_set_guest_alias).
    const auto alias = guest_alias.load(std::memory_order_relaxed);
    const auto alias_offset = reinterpret_cast<uintptr_t>(host) - alias;
    return alias && alias_offset < WindowSize && alias_offset ? static_cast<x86b_gptr>(alias_offset) : 0;
}

void x86b_set_guest_alias(const void *base) { guest_alias.store(reinterpret_cast<uintptr_t>(base)); }

x86b_gptr x86b_map(x86b_gptr address, size_t size, int prot) {
    return runtime ? runtime->map(address, size, prot) : 0;
}

int x86b_claim(x86b_gptr address, size_t size, int prot) {
    const auto range = GuestMemory::range(address, size);
    return runtime && range && runtime->memory.claim(range, prot) ? 0 : -1;
}

int x86b_protect(x86b_gptr address, size_t size, int prot) {
    const auto range = GuestMemory::range(address, size);
    if (!runtime || !range) {
        return -1;
    }
    std::unique_lock lock(runtime->fex->GetCodeInvalidationMutex());
    const auto invalidate = runtime->memory.protect(range, prot);
    if (!invalidate) {
        return -1;
    }
    runtime->invalidate_locked(invalidate);
    return 0;
}

int x86b_unmap(x86b_gptr address, size_t size) {
    const auto range = GuestMemory::range(address, size);
    if (!runtime || !range) {
        return -1;
    }
    std::unique_lock lock(runtime->fex->GetCodeInvalidationMutex());
    const auto invalidate = runtime->memory.unmap(range);
    if (!invalidate) {
        return -1;
    }
    runtime->invalidate_locked(invalidate);
    return 0;
}

void x86b_invalidate_code(x86b_gptr address, size_t size) {
    if (runtime && size && size <= WindowSize - address) {
        runtime->InvalidateGuestCodeRange(nullptr, address, size);
    }
}

x86b_thread *x86b_current_thread() {
    if (!runtime) {
        return nullptr;
    }
    if (auto *current = pthread_getspecific(runtime->thread_key)) {
        return static_cast<x86b_thread *>(current);
    }

    auto thread = std::make_unique<x86b_thread>();
    thread->fex = runtime->fex.get();
    // The exclusive stack bound must itself fit in a guest pointer for the TEB.
    thread->stack_mapping = runtime->map(0, StackMappingSize, 0, HostPage, WindowSize - HostPage);
    if (!thread->stack_mapping) {
        return nullptr;
    }
    const x86b_gptr stack = thread->stack_mapping + HostPage;
    thread->callret_mapping = mmap(nullptr, CallRetSize + 2 * HostPage, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (thread->callret_mapping == MAP_FAILED) {
        x86b_unmap(thread->stack_mapping, StackMappingSize);
        return nullptr;
    }
    auto *callret = static_cast<uint8_t *>(thread->callret_mapping) + HostPage;
    if (mprotect(callret, CallRetSize, PROT_READ | PROT_WRITE) == 0 &&
        x86b_protect(stack, StackSize, X86B_PROT_R | X86B_PROT_W) == 0) {
        thread->state = thread->fex->CreateThread();
    }
    if (!thread->state || !DarwinSignals::attach(*thread) ||
        pthread_setspecific(runtime->thread_key, thread.get()) != 0) {
        DarwinSignals::detach(*thread);
        if (thread->state) {
            thread->fex->DestroyThread(thread->state);
        }
        munmap(thread->callret_mapping, CallRetSize + 2 * HostPage);
        x86b_unmap(thread->stack_mapping, StackMappingSize);
        return nullptr;
    }

    thread->state->FrontendPtr = thread.get();
    thread->state->CallRetStackBase = callret;
    thread->cpu().callret_sp = reinterpret_cast<uint64_t>(callret) + CallRetSize / 4;
    thread->cpu().gregs[REG_RSP] = stack_top(*thread);
    thread->cpu().mxcsr = 0x1f80;
    thread->fex->SetFlagsFromCompactedEFLAGS(thread->state, 0x202);
    setup_segments(*thread);
    {
        std::unique_lock lock(runtime->fex->GetCodeInvalidationMutex());
        runtime->threads.push_back(thread.get());
    }

    auto *result = thread.release();
    result->hook = thread_hook.load();
    if (result->hook) {
        result->hook(result, 1);
    }
    return result;
}

void x86b_set_thread_hook(x86b_thread_hook hook) { thread_hook.store(hook); }

void x86b_set_fs_base(x86b_thread *thread, x86b_gptr fs_base) {
    thread->cpu().fs_idx = FsSelector;
    thread->cpu().fs_cached = fs_base;
    FEXCore::Core::CPUState::SetGDTBase(&thread->gdt[FsSelector >> 3], fs_base);
}

x86b_gptr x86b_get_fs_base(x86b_thread *thread) { return thread->cpu().fs_cached; }
void *x86b_thread_user(x86b_thread *thread) { return thread->user; }
void x86b_set_thread_user(x86b_thread *thread, void *user) { thread->user = user; }

static_assert(X86B_EAX == unsigned(REG_RAX) && X86B_ECX == unsigned(REG_RCX) &&
              X86B_EDX == unsigned(REG_RDX) && X86B_EBX == unsigned(REG_RBX) &&
              X86B_ESP == unsigned(REG_RSP) && X86B_EBP == unsigned(REG_RBP) &&
              X86B_ESI == unsigned(REG_RSI) && X86B_EDI == unsigned(REG_RDI));

uint32_t x86b_get_reg(x86b_thread *thread, x86b_reg reg) { return thread->cpu().gregs[reg]; }
void x86b_set_reg(x86b_thread *thread, x86b_reg reg, uint32_t value) { thread->cpu().gregs[reg] = value; }

void x86b_set_st0(x86b_thread *thread, double number) {
    auto conversion = float_conversion();
    const auto value = f64_to_extF80(&conversion, {std::bit_cast<uint64_t>(number)});
    auto &cpu = thread->cpu();
    auto &top = cpu.flags[X87FLAG_TOP_LOC];
    top = (top + 7) & 7;
    cpu.mm[top][0] = x87_doubles ? std::bit_cast<uint64_t>(number) : value.signif;
    cpu.mm[top][1] = x87_doubles ? 0 : value.signExp;
    cpu.AbridgedFTW |= 1u << top;
}

double x86b_get_st0(x86b_thread *thread) {
    auto conversion = float_conversion();
    return std::bit_cast<double>(extF80_to_f64(&conversion, pop_st0(thread)).v);
}

x86b_gptr x86b_make_host_stub(x86b_host_fn fn, void *ctx, const char *debug_name) {
    if (!runtime || !fn) {
        return 0;
    }
    std::unique_lock lock(runtime->stubs_mutex);
    const auto gate = runtime->allocate_gate();
    if (gate) {
        runtime->stubs.emplace(gate, HostStub{fn, ctx, debug_name ? debug_name : ""});
    }
    return gate;
}

uint64_t x86b_host_calls(const x86b_thread *thread) { return thread->host_calls; }

uint32_t x86b_arg(x86b_thread *thread, uint32_t index) {
    return read_stack(thread, uint64_t{x86b_get_reg(thread, X86B_ESP)} + (uint64_t{index} + 1) * 4);
}

x86b_value x86b_call(x86b_gptr function, const x86b_call_desc *desc) {
    auto *thread = x86b_current_thread();
    if (!thread || !desc || (desc->nargs && !desc->args) || unsigned(desc->conv) > X86B_FASTCALL ||
        unsigned(desc->ret) > X86B_RET_DOUBLE) {
        fatal(thread, "invalid x86bridge guest call");
    }

    auto &cpu = thread->cpu();
    // FEX dispatch has already returned before a native handler can re-enter.
    // Retain the suspended architectural state and use space below its ESP.
    FEXCore::Core::CPUState saved;
    const bool nested = thread->call_depth++ != 0;
    const auto saved_fs_descriptor = thread->gdt[FsSelector >> 3];
    const auto saved_fpcr = thread->guest_fpcr;
    const auto saved_fpsr = thread->guest_fpsr;
    if (nested) {
        std::memcpy(&saved, &cpu, sizeof(cpu));
    }
    const uint64_t previous_sp = cpu.gregs[REG_RSP];
    const uint64_t previous_callret = cpu.callret_sp;
    const uint64_t arg_bytes = uint64_t{desc->nargs} * sizeof(uint32_t);
    const uint64_t esp = ((previous_sp - arg_bytes) & ~uint64_t{15}) - 4;
    if (!stack_contains(*thread, esp, arg_bytes + 4) || esp + arg_bytes + 4 > previous_sp) {
        fatal(thread, "guest call overflows its assigned stack");
    }
    auto *stack = static_cast<uint32_t *>(x86b_host(static_cast<x86b_gptr>(esp)));
    stack[0] = runtime->return_gate;
    if (arg_bytes) {
        std::memmove(stack + 1, desc->args, arg_bytes);
    }

    cpu.rip = function;
    cpu.gregs[REG_RSP] = esp;
    if (desc->conv == X86B_THISCALL) {
        cpu.gregs[REG_RCX] = desc->this_ptr;
    } else if (desc->conv == X86B_FASTCALL) {
        cpu.gregs[REG_RCX] = desc->fast_ecx;
        cpu.gregs[REG_RDX] = desc->fast_edx;
    }
    // Pair the injected return address with an empty FEX call/return entry.
    cpu.callret_sp -= 16;
    const auto callret_base = reinterpret_cast<uint64_t>(thread->state->CallRetStackBase);
    if (cpu.callret_sp - callret_base >= CallRetSize) {
        cpu.callret_sp = callret_base + CallRetSize / 4 - 16;
    }
    std::memset(reinterpret_cast<void *>(cpu.callret_sp), 0, 16);

    for (;;) {
        thread->fault = {};
        thread->frame().SynchronousFaultData = {};
        runtime->signals.run(*thread, *runtime->fex);
        const auto fault = thread->frame().SynchronousFaultData;
        const bool is_gate = !thread->fault.reason && fault.FaultToTopAndGeneratedException &&
                             fault.TrapNo == X86_TRAPNO_GP && fault.err_code == 0;
        const HostStub *stub = nullptr;
        if (is_gate) {
            if (cpu.rip == runtime->return_gate) {
                break;
            }
            stub = runtime->find_stub(*thread, static_cast<x86b_gptr>(cpu.rip));
        }
        if (!stub) {
            if (dispatch_fault(thread)) {
                continue;
            }
            if (thread->fault.reason) {
                fatal(thread, thread->fault.reason, thread->fault.signal, thread->fault.address);
            }
            const std::optional<uintptr_t> address = fault.TrapNo == X86_TRAPNO_PF
                ? std::optional<uintptr_t>{FEXCore::GuestBase + fault.FaultAddress} : std::nullopt;
            fatal(thread, "unhandled guest exception", fault.Signal != 0 ? fault.Signal : SIGILL, address);
        }
        const uint64_t stub_sp = cpu.gregs[REG_RSP];
        const auto target = read_stack(thread, stub_sp);
        std::optional<x86b_cpu_context> resume;
        auto *previous_resume = std::exchange(thread->resume_target, &resume);
        ++thread->host_calls;
        const uint32_t pop = stub->fn(thread, stub->user);
        thread->resume_target = previous_resume;
        if (resume) {
            cpu.callret_sp += 16;
            apply_context(thread, *resume);
            continue;
        }
        if (!stack_contains(*thread, stub_sp, uint64_t{pop} + 4)) {
            char reason[256];
            std::snprintf(reason, sizeof(reason), "host stub '%s' argument pop crosses guest stack limit", stub->name.c_str());
            fatal(thread, reason);
        }
        cpu.rip = target;
        cpu.gregs[REG_RSP] = stub_sp + 4 + pop;
        // Finish the return in the dispatcher, with the corresponding shadow entry discarded.
        cpu.callret_sp += 16;
    }

    const uint64_t expected_sp = esp + 4 + (desc->conv == X86B_CDECL ? 0 : arg_bytes);
    if (cpu.gregs[REG_RSP] != expected_sp) {
        char reason[160];
        std::snprintf(reason, sizeof(reason),
                      "guest function 0x%08x returned with unexpected ESP (%+lld bytes; %u argument bytes, %s)",
                      function, (long long)(int64_t(cpu.gregs[REG_RSP]) - int64_t(expected_sp)), unsigned(arg_bytes),
                      desc->conv == X86B_CDECL ? "cdecl" : desc->conv == X86B_THISCALL ? "thiscall" : "stdcall");
        fatal(thread, reason);
    }

    x86b_value result{};
    switch (desc->ret) {
    case X86B_RET_NONE: break;
    case X86B_RET_U32: result.u32 = x86b_get_reg(thread, X86B_EAX); break;
    case X86B_RET_U64:
        result.u64 = (uint64_t{x86b_get_reg(thread, X86B_EDX)} << 32) | x86b_get_reg(thread, X86B_EAX);
        break;
    case X86B_RET_FLOAT: {
        auto conversion = float_conversion();
        result.f = std::bit_cast<float>(extF80_to_f32(&conversion, pop_st0(thread)).v);
        break;
    }
    case X86B_RET_DOUBLE: result.d = x86b_get_st0(thread); break;
    }
    if (nested) {
        std::memcpy(&cpu, &saved, sizeof(cpu));
        thread->gdt[FsSelector >> 3] = saved_fs_descriptor;
        thread->guest_fpcr = saved_fpcr;
        thread->guest_fpsr = saved_fpsr;
    } else {
        cpu.gregs[REG_RSP] = previous_sp;
        cpu.callret_sp = previous_callret;
    }
    --thread->call_depth;
    return result;
}

namespace x86b {
bool symbolize(x86b_gptr address, char *out, size_t length) {
    const auto hook = symbolizer.load();
    return hook && hook(address, out, length);
}
} // namespace x86b

void x86b_set_log(x86b_log_fn hook) { log_hook.store(hook); }
void x86b_set_symbolizer(x86b_symbolize_fn hook) { symbolizer.store(hook); }
int x86b_symbolize(x86b_gptr address, char *out, size_t length) {
    return x86b::symbolize(address, out, length) ? 1 : 0;
}

int x86b_stack_bounds(x86b_thread *thread, x86b_gptr *low, x86b_gptr *high) {
    if (!thread || !low || !high) {
        return -1;
    }
    *low = thread->stack_mapping + HostPage;
    *high = stack_top(*thread);
    return 0;
}

void x86b_set_fault_hook(x86b_fault_hook hook) { fault_hook.store(hook); }
void x86b_set_guest_fault_filter(x86b_fault_hook filter) { guest_fault_filter.store(filter); }

void x86b_get_context(x86b_thread *thread, x86b_cpu_context *context) {
    for (size_t i = 0; i < std::size(context->reg); ++i) {
        context->reg[i] = thread->cpu().gregs[i];
    }
    context->eip = thread->cpu().rip;
    context->eflags = thread->fex->ReconstructCompactedEFLAGS(thread->state, false, nullptr, 0) & 0x003f7fd7u;
}

void x86b_resume(x86b_thread *thread, const x86b_cpu_context *context) {
    if (!thread->resume_target) {
        fatal(thread, "x86b_resume requires an active host stub");
    }
    *thread->resume_target = *context;
}
