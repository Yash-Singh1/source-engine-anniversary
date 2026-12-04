#include "x86bridge.h"

#include <array>
#include <atomic>
#include <barrier>
#include <bit>
#include <cerrno>
#include <cfenv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <spawn.h>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char **environ;

namespace {

constexpr int ReadWrite = X86B_PROT_R | X86B_PROT_W;
constexpr int ReadExec = X86B_PROT_R | X86B_PROT_X;
constexpr size_t GuestPage = 4096;

enum Entry {
    Cdecl, Stdcall, Thiscall, Fastcall, U64, Float, Double, SSE2,
    StdcallStub, Nested, Thread, Fault, FaultResume, StubResume,
    StubResumeTarget, CallbackFloat, FsReload, CallbackRounding, RoundNearest, Pressure, EntryCount
};

std::array<x86b_gptr, EntryCount> entry;
x86b_gptr fault_eip;
x86b_gptr nested_stub;
std::atomic<unsigned> attaches{}, detaches{};
thread_local uint32_t thread_id;
std::barrier thread_barrier(4);

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        std::exit(1); \
    } \
} while (false)

void load_guest(const char *path) {
    CHECK(x86b_init() == 0);
    std::ifstream file(path, std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(file), {}};
    CHECK(bytes.size() > entry.size() * sizeof(x86b_gptr));
    const auto address = x86b_map(0, bytes.size(), ReadWrite);
    CHECK(address != 0);
    std::memcpy(x86b_host(address), bytes.data(), bytes.size());
    CHECK(x86b_protect(address, bytes.size(), ReadExec) == 0);
    for (size_t i = 0; i < entry.size(); ++i) {
        uint32_t offset;
        std::memcpy(&offset, bytes.data() + i * sizeof(offset), sizeof(offset));
        CHECK(offset < bytes.size());
        entry[i] = address + offset;
    }
    fault_eip = entry[FaultResume] - 2;
}

x86b_value call(x86b_gptr target, x86b_ret type, const uint32_t *args = nullptr, uint32_t count = 0) {
    const x86b_call_desc desc{X86B_CDECL, type, 0, 0, 0, args, count};
    return x86b_call(target, &desc);
}

uint32_t sum_stub(x86b_thread *thread, void *) {
    const auto a = x86b_arg(thread, 0);
    const auto b = x86b_arg(thread, 1);
    x86b_set_reg(thread, X86B_EAX, a + b);
    return 8;
}

uint32_t recurse(x86b_thread *thread, void *) {
    const auto n = x86b_arg(thread, 0);
    const auto esp = x86b_get_reg(thread, X86B_ESP);
    const auto ecx = x86b_get_reg(thread, X86B_ECX);
    const uint32_t args[]{nested_stub, n};
    const auto value = call(entry[Nested], X86B_RET_U32, args, 2);
    CHECK(x86b_get_reg(thread, X86B_ESP) == esp);
    CHECK(x86b_get_reg(thread, X86B_ECX) == ecx);
    CHECK(x86b_arg(thread, 0) == n);
    x86b_set_reg(thread, X86B_EAX, value.u32);
    return 0;
}

uint32_t float_stub(x86b_thread *thread, void *) {
    CHECK(x86b_get_st0(thread) == 1.0);
    x86b_set_st0(thread, 2.25);
    x86b_set_st0(thread, 3.5);
    return 0;
}

uint32_t rounding_stub(x86b_thread *, void *) {
    CHECK(std::fegetround() == FE_UPWARD);
    call(entry[RoundNearest], X86B_RET_NONE);
    CHECK(std::fegetround() == FE_UPWARD);
    return 0;
}

uint32_t continue_stub(x86b_thread *thread, void *) {
    x86b_cpu_context context{};
    x86b_get_context(thread, &context);
    context.eip = entry[StubResumeTarget];
    context.reg[X86B_EAX] = 77;
    context.reg[X86B_ESP] += 4;
    x86b_resume(thread, &context);
    return 0;
}

int handle_null(x86b_thread *, uint32_t code, const uint32_t *parameters, uint32_t count, x86b_cpu_context *context) {
    CHECK(code == 0xc0000005 && count == 2 && parameters[0] == 0 && parameters[1] == 0);
    CHECK(context->eip == fault_eip && context->reg[X86B_ECX] == 0x12345678);
    CHECK(context->eflags & 0x40); // ZF from xor eax,eax must survive the fault.
    uint32_t args[]{8, 2};
    CHECK(call(entry[Cdecl], X86B_RET_U32, args, 2).u32 == 82);
    context->eip = entry[FaultResume];
    context->reg[X86B_EAX] = 99;
    return 1;
}

void thread_hook(x86b_thread *thread, int attach) {
    CHECK(x86b_current_thread() == thread);
    if (attach) {
        auto teb = x86b_map(0, GuestPage, ReadWrite);
        CHECK(teb != 0);
        static_cast<uint32_t *>(x86b_host(teb))[5] = thread_id;
        x86b_set_fs_base(thread, teb);
        x86b_set_thread_user(thread, x86b_host(teb));
        CHECK(call(entry[FsReload], X86B_RET_U32).u32 == thread_id);
        ++attaches;
    } else {
        const auto *teb = static_cast<const uint32_t *>(x86b_thread_user(thread));
        CHECK(call(entry[FsReload], X86B_RET_U32).u32 == teb[5]);
        CHECK(x86b_unmap(x86b_guest(teb), GuestPage) == 0);
        ++detaches;
    }
}

uint32_t hold_threads(x86b_thread *, void *) {
    thread_barrier.arrive_and_wait();
    return 0;
}

void test_threads() {
    x86b_set_thread_hook(thread_hook);
    const auto gate = x86b_make_host_stub(hold_threads, nullptr, "thread_barrier");
    CHECK(gate != 0);
    std::array<std::thread, 4> threads;
    std::array<x86b_gptr, 4> stacks{}, tebs{};
    for (size_t i = 0; i < threads.size(); ++i) {
        threads[i] = std::thread([&, i] {
            thread_id = static_cast<uint32_t>(i + 1);
            auto *thread = x86b_current_thread();
            CHECK(thread != nullptr);
            x86b_gptr low, high;
            CHECK(x86b_stack_bounds(thread, &low, &high) == 0 && high - low == 1024 * 1024);
            stacks[i] = low;
            tebs[i] = x86b_get_fs_base(thread);
            constexpr unsigned Iterations = 128;
            for (unsigned j = 0; j < Iterations; ++j) {
                auto value = call(entry[Thread], X86B_RET_U64, &gate, 1).u64;
                CHECK(static_cast<uint32_t>(value) == thread_id);
                CHECK((value >> 32) >= low && (value >> 32) < high);
            }
        });
    }
    for (auto &thread : threads) {
        thread.join();
    }
    for (size_t i = 0; i < threads.size(); ++i) {
        for (size_t j = i + 1; j < threads.size(); ++j) {
            CHECK(stacks[i] != stacks[j] && tebs[i] != tebs[j]);
        }
    }
    CHECK(attaches == 4 && detaches == 4);
    x86b_set_thread_hook(nullptr);
    std::puts("four concurrent host threads, independent stacks and FS, and re-entrant attach/detach passed");
}

void test_memory() {
    CHECK(reinterpret_cast<uintptr_t>(x86b_base()) % (1ull << 32) == 0);
    CHECK(x86b_host(0) == nullptr && x86b_guest(x86b_base()) == 0);
    CHECK(x86b_map(0x1000, GuestPage, ReadWrite) == 0);
    const auto high_page = x86b_map(0xfffff000, GuestPage, ReadWrite);
    CHECK(high_page == 0xfffff000 && x86b_guest(x86b_host(high_page)) == high_page);
    CHECK(x86b_unmap(high_page, GuestPage) == 0);
    const auto isolated = x86b_map(0x02001000, GuestPage, ReadWrite);
    const auto adjacent = x86b_map(0x02002000, GuestPage, X86B_PROT_R);
    CHECK(isolated == 0x02001000 && adjacent == isolated + GuestPage);
    CHECK(x86b_map(isolated, GuestPage, ReadWrite) == 0);
    CHECK(x86b_guest(x86b_host(adjacent)) == adjacent);
    *static_cast<uint32_t *>(x86b_host(isolated)) = 11;
    *static_cast<uint32_t *>(x86b_host(adjacent)) = 22; // Host page uses the union.
    CHECK(x86b_unmap(isolated, GuestPage) == 0);
    CHECK(x86b_map(isolated, GuestPage, ReadWrite) == isolated);
    CHECK(*static_cast<uint32_t *>(x86b_host(isolated)) == 0);
    CHECK(*static_cast<uint32_t *>(x86b_host(adjacent)) == 22);
    CHECK(x86b_unmap(isolated, 2 * GuestPage) == 0);

    const auto code = x86b_map(0, GuestPage, ReadWrite | X86B_PROT_X);
    CHECK(code != 0);
    const uint8_t mov_ret[]{0xb8, 1, 0, 0, 0, 0xc3};
    auto *bytes = static_cast<uint8_t *>(x86b_host(code));
    std::memcpy(bytes, mov_ret, sizeof(mov_ret));
    CHECK(call(code, X86B_RET_U32).u32 == 1);
    bytes[1] = 2;
    CHECK(call(code, X86B_RET_U32).u32 == 2);
    bytes[1] = 3;
    x86b_invalidate_code(code, sizeof(mov_ret));
    CHECK(call(code, X86B_RET_U32).u32 == 3);
    CHECK(x86b_unmap(code, GuestPage) == 0);
    CHECK(x86b_map(code, GuestPage, ReadWrite) == code);
    CHECK(bytes[0] == 0);
    CHECK(x86b_unmap(code, GuestPage) == 0);
    // Compile against an RX host page, then make it writable through a
    // different guest page. The old translation must start checking bytes.
    constexpr x86b_gptr split_code = 0x02000000;
    constexpr x86b_gptr split_data = split_code + GuestPage;
    CHECK(x86b_map(split_code, GuestPage, ReadWrite) == split_code);
    auto *split_bytes = static_cast<uint8_t *>(x86b_host(split_code));
    std::memcpy(split_bytes, mov_ret, sizeof(mov_ret));
    CHECK(x86b_protect(split_code, GuestPage, ReadExec) == 0);
    CHECK(call(split_code, X86B_RET_U32).u32 == 1);

    CHECK(x86b_map(split_data, GuestPage, ReadWrite) == split_data);
    CHECK(call(split_code, X86B_RET_U32).u32 == 1);
    split_bytes[1] = 2;
    CHECK(call(split_code, X86B_RET_U32).u32 == 2);
    CHECK(x86b_unmap(split_data, GuestPage) == 0);
    CHECK(call(split_code, X86B_RET_U32).u32 == 2);

    CHECK(x86b_map(split_data, GuestPage, X86B_PROT_R) == split_data);
    CHECK(x86b_protect(split_data, GuestPage, ReadWrite) == 0);
    CHECK(call(split_code, X86B_RET_U32).u32 == 2);
    split_bytes[1] = 3;
    CHECK(call(split_code, X86B_RET_U32).u32 == 3);
    CHECK(x86b_unmap(split_code, 2 * GuestPage) == 0);
    std::puts("4 GiB window, 4 KiB allocation, host-page protection union, and SMC invalidation passed");
}

void test_core() {
    const uint32_t args[]{4, 3};
    CHECK(call(entry[Cdecl], X86B_RET_U32, args, 2).u32 == 43);
    x86b_call_desc desc{X86B_STDCALL, X86B_RET_U32, 0, 0, 0, args, 2};
    CHECK(x86b_call(entry[Stdcall], &desc).u32 == 7);
    const auto object = x86b_map(0, GuestPage, ReadWrite);
    CHECK(object != 0);
    *static_cast<uint32_t *>(x86b_host(object)) = 30;
    desc = {X86B_THISCALL, X86B_RET_U32, object, 0, 0, args, 1};
    CHECK(x86b_call(entry[Thiscall], &desc).u32 == 34);
    desc = {X86B_FASTCALL, X86B_RET_U32, 0, 3, 7, args, 1};
    CHECK(x86b_call(entry[Fastcall], &desc).u32 == 21);
    CHECK(call(entry[Cdecl], X86B_RET_NONE, args, 2).u64 == 0);
    CHECK(x86b_get_reg(x86b_current_thread(), X86B_EAX) == 43);
    CHECK(call(entry[U64], X86B_RET_U64, args, 2).u64 == 0x300000004);
    std::puts("cdecl, stdcall, thiscall, fastcall, and integer returns passed");

    const uint32_t float_args[]{std::bit_cast<uint32_t>(1.25f), std::bit_cast<uint32_t>(2.5f)};
    CHECK(call(entry[Float], X86B_RET_FLOAT, float_args, 2).f == 3.125f);
    const auto double_args = std::bit_cast<std::array<uint32_t, 4>>(std::array<double, 2>{2.25, 3.5});
    CHECK(call(entry[Double], X86B_RET_DOUBLE, double_args.data(), 4).d == 5.75);
    CHECK(call(entry[SSE2], X86B_RET_DOUBLE, double_args.data(), 4).d == 7.875);
    const auto fp_stub = x86b_make_host_stub(float_stub, nullptr, "x87_return");
    CHECK(fp_stub != 0);
    CHECK(call(entry[CallbackFloat], X86B_RET_DOUBLE, &fp_stub, 1).d == 5.75);
    const auto rounding_gate = x86b_make_host_stub(rounding_stub, nullptr, "rounding");
    CHECK(rounding_gate != 0);
    const auto operand = std::bit_cast<std::array<uint32_t, 2>>(2.75);
    const uint32_t rounding_args[]{rounding_gate, operand[0], operand[1]};
    const int saved_rounding = std::fegetround();
    CHECK(std::fesetround(FE_UPWARD) == 0);
    CHECK(call(entry[CallbackRounding], X86B_RET_U32, rounding_args, 3).u32 == 2);
    CHECK(std::fegetround() == FE_UPWARD && std::fesetround(saved_rounding) == 0);
    std::puts("SSE2 and x87 math, callback push/pop, and nested FP control state passed");

    const auto gate = x86b_make_host_stub(sum_stub, nullptr, "sum");
    CHECK(gate != 0);
    CHECK(call(entry[StdcallStub], X86B_RET_U32, &gate, 1).u32 == 42);
    nested_stub = x86b_make_host_stub(recurse, nullptr, "recurse");
    CHECK(nested_stub != 0);
    const uint32_t nested_args[]{nested_stub, 8};
    CHECK(call(entry[Nested], X86B_RET_U32, nested_args, 2).u32 == 36);
    std::puts("stdcall host stub cleanup and eight nested guest re-entries passed");

    const auto continuation = x86b_make_host_stub(continue_stub, nullptr, "continue");
    CHECK(continuation != 0);
    CHECK(call(entry[StubResume], X86B_RET_U32, &continuation, 1).u32 == 77);
    x86b_set_fault_hook(handle_null);
    CHECK(call(entry[Fault], X86B_RET_U32).u32 == 99);
    x86b_set_fault_hook(nullptr);
    std::puts("guest fault hook, nested exception callback, and edited contexts passed");

    // pressure_func reads 24 words at a fixed address twice and returns their sum.
    constexpr x86b_gptr Data = 0x50000000;
    CHECK(x86b_map(Data, GuestPage, ReadWrite) == Data);
    auto *words = static_cast<uint32_t *>(x86b_host(Data));
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 24; ++i) {
        words[i * 4] = i * i + 1;
        sum += 2 * (i * i + 1);
    }
    // Run it from a host page of its own: code sharing a page with writable data is
    // validated per instruction, which ends the JIT block after each one.
    constexpr x86b_gptr Code = 0x51000000;
    constexpr size_t HostPage = 0x4000;
    CHECK(x86b_map(Code, HostPage, ReadWrite) == Code);
    CHECK(entry[RoundNearest] > entry[Pressure] && entry[RoundNearest] - entry[Pressure] < HostPage);
    std::memcpy(x86b_host(Code), x86b_host(entry[Pressure]), entry[RoundNearest] - entry[Pressure]);
    CHECK(x86b_protect(Code, HostPage, ReadExec) == 0);
    CHECK(call(Code, X86B_RET_U32).u32 == sum);
    CHECK(x86b_unmap(Code, HostPage) == 0);
    CHECK(x86b_unmap(Data, GuestPage) == 0);
    std::puts("register-pressure block with absolute and stack operands passed");
    test_memory();
    test_threads();
}

int symbolize(x86b_gptr eip, char *out, size_t length) {
    if (eip != fault_eip) {
        return 0;
    }
    std::snprintf(out, length, "test.dll+0x1234");
    return 1;
}

void test_fatal_fault(const char *executable, const char *blob) {
    // The report also goes to the crash log file, where the child is told to put it.
    char crash_dir[] = "/tmp/x86b-crash-XXXXXX";
    CHECK(mkdtemp(crash_dir) != nullptr);
    CHECK(setenv("X86B_CRASH_LOG_DIR", crash_dir, 1) == 0);
    int fd[2];
    CHECK(pipe(fd) == 0);
    posix_spawn_file_actions_t actions;
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_addclose(&actions, fd[0]) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, fd[1], STDERR_FILENO) == 0);
    CHECK(posix_spawn_file_actions_addclose(&actions, fd[1]) == 0);
    char child_mode[] = "fault-child";
    char *args[]{const_cast<char *>(executable), const_cast<char *>(blob), child_mode, nullptr};
    pid_t child;
    CHECK(posix_spawn(&child, executable, &actions, nullptr, args, environ) == 0);
    posix_spawn_file_actions_destroy(&actions);
    close(fd[1]);
    std::string report;
    char buffer[512];
    for (;;) {
        const auto size = read(fd[0], buffer, sizeof(buffer));
        if (size < 0 && errno == EINTR) {
            continue;
        }
        CHECK(size >= 0);
        if (size == 0) {
            break;
        }
        report.append(buffer, size);
    }
    close(fd[0]);
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    std::fputs(report.c_str(), stderr);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    CHECK(report.find("guest address=0x00000000") != std::string::npos);
    CHECK(report.find("test.dll+0x1234") != std::string::npos);
    CHECK(report.find("ECX=12345678") != std::string::npos);
    const std::string note = "x86bridge: this report is also in ";
    const auto at = report.find(note);
    CHECK(at != std::string::npos);
    const auto path = report.substr(at + note.size(), report.find('\n', at) - at - note.size());
    CHECK(path.rfind(std::string(crash_dir) + "/fault-child-", 0) == 0);
    std::ifstream file(path);
    const std::string logged{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    CHECK(logged.rfind("x86bridge fault report\nprocess: ", 0) == 0);
    CHECK(logged.find("guest address=0x00000000") != std::string::npos);
    CHECK(logged.find("test.dll+0x1234") != std::string::npos);
    CHECK(logged.find("ECX=12345678") != std::string::npos);
    CHECK(std::remove(path.c_str()) == 0 && rmdir(crash_dir) == 0);
    unsetenv("X86B_CRASH_LOG_DIR");
}

void benchmark() {
    constexpr unsigned Iterations = 1'000'000;
    const auto gate = x86b_make_host_stub(sum_stub, nullptr, "bench_sum");
    CHECK(gate != 0);
    CHECK(call(entry[StdcallStub], X86B_RET_U32, &gate, 1).u32 == 42);
    const auto start = std::chrono::steady_clock::now();
    uint64_t sum = 0;
    for (unsigned i = 0; i < Iterations; ++i) {
        sum += call(entry[StdcallStub], X86B_RET_U32, &gate, 1).u32;
    }
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    CHECK(sum == 42ull * Iterations);
    std::printf("%u host->guest->host stub->guest->host round trips in %.6f s (%.0f/s, %.1f ns/trip)\n",
                Iterations, seconds, Iterations / seconds, seconds * 1e9 / Iterations);
}

} // namespace

int main(int argc, char **argv) {
    CHECK(argc == 3);
    const std::string mode = argv[2];
    if (mode == "fault") {
        test_fatal_fault(argv[0], argv[1]);
        return 0;
    }
    load_guest(argv[1]);
    if (mode == "core") {
        test_core();
        x86b_shutdown();
        load_guest(argv[1]);
        const uint32_t args[]{8, 2};
        CHECK(call(entry[Cdecl], X86B_RET_U32, args, 2).u32 == 82);
        std::puts("shutdown and reinitialization passed");
    } else if (mode == "bench") {
        benchmark();
    } else {
        CHECK(mode == "fault-child");
        const rlimit limit{0, 0};
        CHECK(setrlimit(RLIMIT_CORE, &limit) == 0);
        x86b_set_symbolizer(symbolize);
        CHECK(x86b_set_crash_log_for(mode.c_str()) == 0);
        call(entry[Fault], X86B_RET_U32);
        CHECK(false);
    }
    x86b_shutdown();
}
