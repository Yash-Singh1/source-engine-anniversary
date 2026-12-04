#pragma once

#include "x86bridge.h"

#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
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

private:
    static void handle(int signal, siginfo_t *info, void *context);

    std::array<struct sigaction, std::size(FaultSignals)> previous{};
    size_t installed{};
};

FEXCore::HostFeatures host_features();

// Frame-pointer chain and likely return addresses on a guest thread's stack (fault reports).
void log_guest_stack(x86b_thread *thread);

// A sample of the interrupted thread, taken in a signal handler.
struct ProfileSample {
    uint32_t milliseconds;
    uint8_t kind; // 0 translated guest code, 1 JIT dispatcher, 2 host code
    uint8_t main;
    uint32_t thread;
    uint64_t address;
};
void profile_sample(void *ucontext, ProfileSample &sample);

} // namespace x86b

struct x86b_thread {
    FEXCore::Core::InternalThreadState *state{};
    FEXCore::Context::Context *fex{};
    x86b_gptr stack_mapping{};
    void *user{};
    x86b_thread_hook hook{};
    unsigned call_depth{};
    uint64_t host_calls{};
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
    auto &cpu() const { return frame().State; }
};
