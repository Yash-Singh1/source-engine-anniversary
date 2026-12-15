#pragma once

#include "x86bridge.h"

#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
#include <atomic>
#include <csignal>
#include <optional>
#include <string>

namespace x86b {

constexpr size_t HostPage = 16 * 1024;
constexpr size_t GuestPage = 4 * 1024;
constexpr size_t WindowSize = size_t{1} << 32;
constexpr int FaultSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE};

struct HostStub {
    x86b_host_fn fn;
    void *user;
    std::string name;
    bool synced;
};

struct StubCacheEntry {
    x86b_gptr gate{};
    const HostStub *stub{};
};

struct Fault {
    const char *reason{};
    uintptr_t address{};
    int signal{};
    uint32_t access{};
};

class DarwinSignals : public FEXCore::SignalDelegator {
public:
    bool install();
    ~DarwinSignals() override;

    static bool attach(x86b_thread &thread);
    static void detach(x86b_thread &thread);
    void run(x86b_thread &thread, FEXCore::Context::Context &fex);
    // x86b_interrupt in a signal handler on the thread.
    static void interrupt(void *context);

private:
    static void handle(int signal, siginfo_t *info, void *context);
    static void stop_guest(x86b_thread &thread, ucontext_t *context);

    std::array<struct sigaction, std::size(FaultSignals)> previous{};
    size_t installed{};
};

FEXCore::HostFeatures host_features();

// A guest address whose execution leaves the JIT at once (a host stub gate).
uint64_t exit_address();
// The calling thread's guest state, if it has one, without creating it (async-signal-safe).
x86b_thread *current_thread();

// Frame-pointer chain and likely return addresses on a guest thread's stack (fault reports).
void log_guest_stack(x86b_thread *thread);

} // namespace x86b

struct x86b_thread {
    FEXCore::Core::InternalThreadState *state{};
    FEXCore::Context::Context *fex{};
    // Active guest runs (x86b_call or x86b_simulate) on this thread.
    unsigned runs{};
    unsigned call_depth{};
    bool stop{};
    // The outermost x86b_calls that are x86b_call_interruptible.
    unsigned interruptible_calls{};
    // x86b_interrupt arrived; the system's interrupt runs at the next point where the thread
    // can end (interruptible).
    std::atomic<bool> interrupt{};
    std::array<x86b::StubCacheEntry, 512> stub_cache{};
    void *callret_mapping{};
    void *signal_stack{};
    stack_t previous_signal_stack{};
    uint64_t guest_fpcr{};
    uint64_t guest_fpsr{};
    x86b::Fault fault{};
    std::optional<x86b_cpu_context> *resume_target{};
    // Index zero is the null descriptor. FEX indexes descriptors by the full 13-bit selector.
    using Segment = FEXCore::Core::CPUState::gdt_segment;
    std::array<Segment, 8192> gdt{};
    std::array<Segment, 8192> ldt{};

    auto &frame() const { return *state->CurrentFrame; }
    // No host code that holds something is below the guest code that runs.
    bool interruptible() const { return call_depth == interruptible_calls; }
    auto &cpu() const { return frame().State; }
};
