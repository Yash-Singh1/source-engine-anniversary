// SPDX-License-Identifier: MIT
// Uses the Darwin register recovery and dispatcher conventions from voile-lkd's
// MIT-licensed fexdarwin signal delegator.
#include <dlfcn.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include "internal.h"

#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/LongJump.h>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

namespace x86b {
namespace {

DarwinSignals *signal_owner{};
std::atomic<x86b_host_fault_filter> host_fault_filter{};
std::atomic<x86b_fault_describer> fault_describer{};
thread_local x86b_thread *running{};
constexpr size_t SignalStackSize = 256 * 1024;

uint64_t sysctl_integer(const char *name, uint64_t fallback = 0) {
    uint64_t value = 0;
    size_t size = sizeof(value);
    return sysctlbyname(name, &value, &size, nullptr, 0) == 0 ? value : fallback;
}

uint64_t read_fpcr() {
    uint64_t value;
    asm volatile("mrs %0, fpcr" : "=r"(value));
    return value;
}

void write_fpcr(uint64_t value) {
    asm volatile("msr fpcr, %0" :: "r"(value));
}

} // namespace

FEXCore::HostFeatures host_features() {
    FEXCore::HostFeatures features{};
    features.SupportsCacheMaintenanceOps = true;
    features.SupportsAES = sysctl_integer("hw.optional.arm.FEAT_AES");
    features.SupportsPMULL_128Bit = sysctl_integer("hw.optional.arm.FEAT_PMULL");
    features.SupportsSHA = sysctl_integer("hw.optional.arm.FEAT_SHA1") && sysctl_integer("hw.optional.arm.FEAT_SHA256");
    features.SupportsCRC = sysctl_integer("hw.optional.arm.FEAT_CRC32");
    features.SupportsAtomics = sysctl_integer("hw.optional.arm.FEAT_LSE");
    features.SupportsRCPC = sysctl_integer("hw.optional.arm.FEAT_LRCPC");
    features.SupportsTSOImm9 = sysctl_integer("hw.optional.arm.FEAT_LRCPC2");
    features.SupportsCSSC = sysctl_integer("hw.optional.arm.FEAT_CSSC");
    features.SupportsFCMA = sysctl_integer("hw.optional.arm.FEAT_FCMA");
    features.SupportsFlagM = sysctl_integer("hw.optional.arm.FEAT_FlagM");
    features.SupportsFlagM2 = sysctl_integer("hw.optional.arm.FEAT_FlagM2");
    features.SupportsFRINTTS = sysctl_integer("hw.optional.arm.FEAT_FRINTTS");
    features.SupportsRPRES = sysctl_integer("hw.optional.arm.FEAT_RPRES");
    features.SupportsAFP = sysctl_integer("hw.optional.arm.FEAT_AFP");
    features.SupportsECV = sysctl_integer("hw.optional.arm.FEAT_ECV");
    features.SupportsWFXT = sysctl_integer("hw.optional.arm.FEAT_WFxT");
    features.SupportsI8MM = sysctl_integer("hw.optional.arm.FEAT_I8MM");
    features.SupportsDotProd = sysctl_integer("hw.optional.arm.FEAT_DotProd");
    features.SupportsMOPS = sysctl_integer("hw.optional.arm.FEAT_MOPS");
    features.Supports3DNow = true;
    features.ProcessFeatures.SupportsAVX = true; // NEON pairs on Apple Silicon.
    features.SupportsAES256 = features.SupportsAES;
    features.SupportsPreserveAllABI = FEX_HAS_PRESERVE_ALL_ATTR;

    uint64_t dczid;
    asm volatile("mrs %0, dczid_el0" : "=r"(dczid));
    features.SupportsCLZERO = (dczid & 0x1f) == 4;
    features.DCacheLineLog2 = std::bit_width((sysctl_integer("hw.cachelinesize", 64) / 4) - 1);

    constexpr uint64_t traps = 0x9f00;
    const uint64_t fpcr = read_fpcr();
    write_fpcr(fpcr | traps);
    features.SupportsFloatExceptions = (read_fpcr() & traps) == traps;
    write_fpcr(fpcr);

    features.ProcessFeatures.HostType = FEXCore::HostFeatures::HostTypeEnum::Unknown;
    features.ProcessFeatures.Is64BitMode = false;
    features.ProcessPID = getpid();
    features.CPUMIDRs.assign(sysctl_integer("hw.logicalcpu", 1), 0x61000000);
    return features;
}

bool DarwinSignals::install() {
    struct sigaction action{};
    action.sa_sigaction = handle;
    // Asynchronous signals wait for the guest context the handler returns to: an interrupt
    // (x86b_interrupt) stops guest code there.
    sigfillset(&action.sa_mask);
    for (const int signal : FaultSignals) {
        sigdelset(&action.sa_mask, signal);
    }
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    signal_owner = this;
    for (const int signal : FaultSignals) {
        if (sigaction(signal, &action, &previous[installed]) != 0) {
            return false;
        }
        ++installed;
    }
    return true;
}

DarwinSignals::~DarwinSignals() {
    while (installed != 0) {
        --installed;
        struct sigaction current{};
        if (sigaction(FaultSignals[installed], nullptr, &current) == 0 &&
            (current.sa_flags & SA_SIGINFO) && current.sa_sigaction == handle) {
            sigaction(FaultSignals[installed], &previous[installed], nullptr);
        }
    }
    signal_owner = nullptr;
}

bool DarwinSignals::attach(x86b_thread &thread) {
    auto *stack = mmap(nullptr, SignalStackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stack == MAP_FAILED) {
        return false;
    }
    stack_t replacement{};
    replacement.ss_sp = stack;
    replacement.ss_size = SignalStackSize;
    if (sigaltstack(&replacement, &thread.previous_signal_stack) != 0) {
        munmap(stack, SignalStackSize);
        return false;
    }
    thread.signal_stack = stack;
    return true;
}

void DarwinSignals::detach(x86b_thread &thread) {
    if (!thread.signal_stack) {
        return;
    }
    auto previous = thread.previous_signal_stack;
    if (previous.ss_flags & SS_DISABLE) {
        previous.ss_size = MINSIGSTKSZ; // Darwin checks the size even for SS_DISABLE.
    }
    if (sigaltstack(&previous, nullptr) == 0) {
        munmap(thread.signal_stack, SignalStackSize);
    }
}

void DarwinSignals::run(x86b_thread &thread, FEXCore::Context::Context &fex) {
    // Only FPCR (rounding, flush-to-zero) differs between guest and host code. FPSR holds
    // cumulative exception flags nobody reads, and reading it waits for every FP operation
    // in flight: swapping it on each guest entry cost most of this function's time.
    const uint64_t fpcr = read_fpcr();
    if (thread.guest_fpcr != fpcr) write_fpcr(thread.guest_fpcr);
    running = &thread;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (!thread.interrupt.load(std::memory_order_relaxed) || !thread.interruptible()) {
        fex.ExecuteThread(thread.state);
    }
    // Zero until the dispatcher's next entry saves it: an interrupt before then must not
    // return to this entry's frame.
    thread.frame().ReturningStackLocation = 0;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    running = nullptr;
    thread.guest_fpcr = read_fpcr();
    if (thread.guest_fpcr != fpcr) write_fpcr(fpcr);
}

// Called with the thread in ExecuteThread and interruptible. Guest code stops where host
// code holds nothing: FEX defers signals in the regions where its host code takes locks
// (DeferredSignalRefCount), and their end stores to the interrupt fault page. Elsewhere the
// thread leaves the JIT at once, as FEX stops a thread (SignalEvent::Stop): its host code
// outside those regions can be abandoned.
void DarwinSignals::stop_guest(x86b_thread &thread, ucontext_t *context) {
    auto &ss = context->uc_mcontext->__ss;
    auto &frame = thread.frame();
    const uint64_t returning = frame.ReturningStackLocation;
    if (ss.__sp - reinterpret_cast<uintptr_t>(thread.signal_stack) < SignalStackSize) {
        return; // in another signal handler: the guest stops when it returns to guest code
    }
    if (!returning) {
        thread.cpu().rip = exit_address(); // the dispatcher starts the guest there
        return;
    }
    if (ss.__sp > returning) {
        return; // leaving ExecuteThread
    }
    if (frame.State.DeferredSignalRefCount.Load()) {
        mprotect(thread.state->InterruptFaultPage, sizeof(thread.state->InterruptFaultPage), PROT_NONE);
        return;
    }
    const auto &config = signal_owner->GetConfig();
    const bool in_jit = thread.fex->IsAddressInCodeBuffer(thread.state, ss.__pc);
    ss.__sp = returning;
    ss.__pc = in_jit ? config.ThreadStopHandlerAddressSpillSRA : config.ThreadStopHandlerAddress;
}

void DarwinSignals::interrupt(void *context) {
    auto *thread = current_thread();
    if (!thread) {
        return;
    }
    thread->interrupt.store(true, std::memory_order_relaxed);
    if (running == thread && thread->interruptible()) {
        stop_guest(*thread, static_cast<ucontext_t *>(context));
    }
}

void DarwinSignals::handle(int signal, siginfo_t *info, void *context) {
    auto *self = signal_owner;
    if (auto *owner = current_thread(); owner && (signal == SIGBUS || signal == SIGSEGV) &&
        reinterpret_cast<uintptr_t>(info->si_addr) - reinterpret_cast<uintptr_t>(owner->state->InterruptFaultPage) <
            sizeof(owner->state->InterruptFaultPage)) {
        // The end of a region FEX deferred an interrupt in. Nested regions skip the store.
        auto *uc = static_cast<ucontext_t *>(context);
        if (owner->frame().State.DeferredSignalRefCount.Load()) {
            uc->uc_mcontext->__ss.__pc += 4;
            return;
        }
        mprotect(owner->state->InterruptFaultPage, sizeof(owner->state->InterruptFaultPage), PROT_READ | PROT_WRITE);
        if (running == owner && owner->interruptible()) {
            stop_guest(*owner, uc);
        }
        return;
    }
    auto *thread = running;
    if (thread) {
        const auto &config = self->GetConfig();
        auto *uc = static_cast<ucontext_t *>(context);
        auto &ss = uc->uc_mcontext->__ss;
        auto &ns = uc->uc_mcontext->__ns;
        const auto pc = ss.__pc;
        const auto address = reinterpret_cast<uintptr_t>(info->si_addr);
        const bool memory_signal = signal == SIGBUS || signal == SIGSEGV;
        auto *gprs = reinterpret_cast<uint64_t *>(ss.__x);
        static_assert(offsetof(__darwin_arm_thread_state64, __pc) == 32 * sizeof(uint64_t));

        auto *state = thread->state;
        if (memory_signal && state->JITGuardPage && address - state->JITGuardPage < HostPage) {
            FEXCore::UncheckedLongJump::ManuallyLoadJumpBuf(
                state->RestartJump, state->JITGuardOverflowArgument, gprs,
                reinterpret_cast<__uint128_t *>(ns.__v), reinterpret_cast<uint64_t *>(&ss.__pc));
            return;
        }

        const auto callret = reinterpret_cast<uintptr_t>(thread->callret_mapping);
        const size_t callret_size = FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE;
        const bool in_jit = thread->fex->IsAddressInCodeBuffer(state, pc);
        const bool in_dispatcher = pc >= config.DispatcherBegin && pc < config.DispatcherEnd;
        if (memory_signal && (in_jit || in_dispatcher) && address - callret < callret_size + 2 * HostPage) {
            ss.__x[25] = callret + HostPage + callret_size / 4; // FEX's Darwin call/return register.
            return;
        }

        const auto esr = uc->uc_mcontext->__es.__esr;
        if (signal == SIGBUS && in_jit && (esr >> 26) == 0x24 && (esr & 0x3f) == 0x21) {
            // An emulated unaligned atomic can itself fault on a guest address.
            // Permit that SIGBUS to reach the handler before returning to the JIT.
            sigset_t bus, mask;
            sigemptyset(&bus);
            sigaddset(&bus, SIGBUS);
            pthread_sigmask(SIG_UNBLOCK, &bus, &mask);
            const auto skip = FEXCore::ArchHelpers::Arm64::HandleUnalignedAccess(
                state, FEXCore::ArchHelpers::Arm64::UnalignedHandlerType::HalfBarrier, pc, gprs);
            pthread_sigmask(SIG_SETMASK, &mask, nullptr);
            if (skip) {
                ss.__pc += *skip;
                return;
            }
        }

        if (in_jit || in_dispatcher) {
            auto &cpu = thread->cpu();
            auto &frame = thread->frame();
            if (in_jit) {
                cpu.rip = thread->fex->RestoreRIPFromHostPC(state, pc);
                for (size_t i = 0; i < config.SRAGPRCount; ++i) {
                    const auto reg = config.SRAGPRMapping[i];
                    if (!(frame.InSyscallInfo & (uint64_t{1} << reg))) {
                        cpu.gregs[i] = gprs[reg];
                    }
                }
                for (size_t i = 0; i < config.SRAFPRCount; ++i) {
                    std::memcpy(cpu.xmm.sse.data[i], &ns.__v[config.SRAFPRMapping[i]], sizeof(__uint128_t));
                }
                const auto flags = thread->fex->ReconstructCompactedEFLAGS(state, true, gprs, ss.__cpsr);
                thread->fex->SetFlagsFromCompactedEFLAGS(state, flags);
                cpu.callret_sp = ss.__x[25];
            }

            // Return to native code before calling the symbolizer, logger or abort.
            thread->fault = {"synchronous fault", address, signal, (esr & (1u << 6)) ? 1u : 0u};
            ss.__sp = frame.ReturningStackLocation;
            ss.__pc = config.ThreadStopHandlerAddress;
            return;
        }
    }

    // The ABI guard's host filter (x86b_set_host_fault_filter) retries accesses through its
    // own inaccessible regions; every other fault in ordinary host code belongs to the
    // handler that preceded x86bridge.
    if (const auto filter = host_fault_filter.load(); filter && filter(signal, info, context)) {
        return;
    }
    for (size_t i = 0; i < std::size(FaultSignals); ++i) {
        if (FaultSignals[i] != signal) {
            continue;
        }
        const auto &old = self->previous[i];
        if (old.sa_handler == SIG_DFL || old.sa_handler == SIG_IGN) {
            // The process ends here: say where (crash reports stop after a while on macOS), on
            // stderr and in the crash log (x86b_set_crash_log).
            x86b_crash_report();
            const auto report = [](const char *text, size_t size) {
                write(2, text, size);
                x86b_crash_log_text(text, size);
            };
            auto *uc = static_cast<ucontext_t *>(context);
            char line[512];
            const int n = snprintf(line, sizeof(line), "x86bridge: host fault: signal %d at pc %p, address %p\n",
                                   signal, reinterpret_cast<void *>(uc->uc_mcontext->__ss.__pc), info->si_addr);
            if (n > 0) report(line, size_t(n < int(sizeof(line)) ? n : int(sizeof(line)) - 1));
            const auto describer = fault_describer.load();
            char what[320];
            const auto describe = [&](const char *name, uint64_t value) {
                if (!describer || !describer(value, what, sizeof(what))) return;
                const int m = snprintf(line, sizeof(line), "      %s is %s\n", name, what);
                if (m > 0) report(line, size_t(m < int(sizeof(line)) ? m : int(sizeof(line)) - 1));
            };
            describe("the fault address", uint64_t(uintptr_t(info->si_addr)));
            // Registers, and what the word each points at names (a C++ object's vtable):
            // enough to tell which object a bad virtual call was made on.
            const auto &ss = uc->uc_mcontext->__ss;
            for (int r = 0; r < 29; ++r) {
                const uint64_t value = ss.__x[r];
                uint64_t word = 0;
                mach_vm_size_t got = 0;
                const bool readable = value > 0x100000000ull &&
                    mach_vm_read_overwrite(mach_task_self(), value, 8, reinterpret_cast<mach_vm_address_t>(&word),
                                           &got) == KERN_SUCCESS && got == 8;
                Dl_info dl{};
                const bool named = readable && word && dladdr(reinterpret_cast<void *>(word), &dl) && dl.dli_sname;
                const int m = snprintf(line, sizeof(line), "  x%-2d %016llx  [%016llx]%s%s+0x%llx\n", r,
                                       static_cast<unsigned long long>(value), static_cast<unsigned long long>(word),
                                       named ? " -> " : "", named ? dl.dli_sname : "",
                                       named ? static_cast<unsigned long long>(word - uint64_t(uintptr_t(dl.dli_saddr))) : 0ull);
                if (m > 0) report(line, size_t(m < int(sizeof(line)) ? m : int(sizeof(line)) - 1));
                char name[8];
                snprintf(name, sizeof(name), "x%d", r);
                describe(name, value);
            }
            describe("lr", ss.__lr);
            void *frames[64];
            const int depth = backtrace(frames, 64);
            backtrace_symbols_fd(frames, depth, 2);
            if (const int fd = x86b_crash_log_fd(); fd >= 0) backtrace_symbols_fd(frames, depth, fd);
            // A fault in host code a guest called: which guest code made the call.
            if (auto *guest = thread) {
                static constexpr char header[] = "x86bridge: guest stack of the calling thread:\n";
                report(header, sizeof(header) - 1);
                log_guest_stack(guest);
            }
            sigaction(signal, &old, nullptr);
            if (old.sa_handler == SIG_IGN) {
                _exit(128 + signal); // A synchronous fault cannot be ignored and retried.
            }
            raise(signal);
        } else if (old.sa_flags & SA_SIGINFO) {
            old.sa_sigaction(signal, info, context);
        } else {
            old.sa_handler(signal);
        }
        return;
    }
}

} // namespace x86b

extern "C" void x86b_interrupt(void *context) { x86b::DarwinSignals::interrupt(context); }
extern "C" void x86b_set_host_fault_filter(x86b_host_fault_filter filter) { x86b::host_fault_filter.store(filter); }
extern "C" void x86b_set_fault_describer(x86b_fault_describer fn) { x86b::fault_describer.store(fn); }
