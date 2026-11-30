// Sampling profiler behind x86b_profile_start. A sampler thread signals the threads
// that are running, so blocked threads cost nothing and are not counted.
#include "internal.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unordered_map>

namespace x86b {
// Defined with the bridge: names a guest address through the embedder's symbolizer.
bool symbolize(x86b_gptr address, char *out, size_t length);

namespace {
constexpr size_t Capacity = size_t{1} << 22;
ProfileSample *samples;
std::atomic<size_t> taken;
std::atomic<bool> sampling;
std::mutex writing;
size_t written;
std::string path;
std::chrono::steady_clock::time_point start;

void handle(int, siginfo_t *, void *context) {
    const size_t index = taken.fetch_add(1, std::memory_order_relaxed);
    if (index >= Capacity) {
        return;
    }
    auto &sample = samples[index];
    sample.milliseconds = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count());
    sample.main = pthread_main_np() != 0;
    uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    sample.thread = static_cast<uint32_t>(id);
    profile_sample(context, sample);
}

// Append the samples taken since the last call. Addresses are named here, soon
// after sampling, while their modules are still loaded.
void flush() {
    std::lock_guard lock(writing);
    const size_t end = std::min(taken.load(), Capacity);
    if (written >= end) {
        return;
    }
    // A handler that has claimed a slot below `end` fills it at once.
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    FILE *file = fopen(path.c_str(), "a");
    if (!file) {
        return;
    }
    std::unordered_map<uint64_t, std::string> names;
    for (; written < end; ++written) {
        const auto &sample = samples[written];
        std::string symbol = "?";
        if (sample.kind != 1) {
            const auto key = sample.address | (uint64_t{sample.kind} << 62);
            if (const auto found = names.find(key); found != names.end()) {
                symbol = found->second;
            } else {
                char text[256] = "?";
                if (sample.kind == 0) {
                    // The symbolizer declines while another thread holds the loader lock.
                    unsigned attempts = 0;
                    while (!symbolize(static_cast<x86b_gptr>(sample.address), text, sizeof(text)) && ++attempts < 100) {
                        sched_yield();
                    }
                } else {
                    Dl_info info{};
                    if (dladdr(reinterpret_cast<void *>(sample.address), &info) && info.dli_fname) {
                        const std::string image = info.dli_fname;
                        snprintf(text, sizeof(text), "%s!%s", image.substr(image.rfind('/') + 1).c_str(),
                                 info.dli_sname ? info.dli_sname : "?");
                    }
                }
                symbol = names.emplace(key, text).first->second;
            }
        }
        constexpr const char *kinds[]{"guest", "jit", "host"};
        char thread[16] = "main";
        if (!sample.main) {
            snprintf(thread, sizeof(thread), "t%u", sample.thread);
        }
        fprintf(file, "%u %s %s %llx %s\n", sample.milliseconds, thread, kinds[sample.kind],
                static_cast<unsigned long long>(sample.address), symbol.c_str());
    }
    fclose(file);
}

void signalRunningThreads() {
    const auto self = pthread_mach_thread_np(pthread_self());
    for (unsigned tick = 1; sampling.load(); ++tick) {
        if (tick % 1024 == 0) {
            flush();
        }
        thread_act_array_t threads = nullptr;
        mach_msg_type_number_t count = 0;
        if (task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS) {
            for (mach_msg_type_number_t i = 0; i < count; ++i) {
                thread_basic_info_data_t info{};
                mach_msg_type_number_t words = THREAD_BASIC_INFO_COUNT;
                if (threads[i] != self && thread_info(threads[i], THREAD_BASIC_INFO,
                        reinterpret_cast<thread_info_t>(&info), &words) == KERN_SUCCESS &&
                    info.run_state == TH_STATE_RUNNING) {
                    if (const auto target = pthread_from_mach_thread_np(threads[i])) {
                        pthread_kill(target, SIGPROF); // System work queue threads refuse.
                    }
                }
                mach_port_deallocate(mach_task_self(), threads[i]);
            }
            vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(*threads));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
} // namespace
} // namespace x86b

using namespace x86b;

int x86b_profile_start(const char *file) {
    if (samples || !file) {
        return -1;
    }
    auto *memory = mmap(nullptr, Capacity * sizeof(ProfileSample), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (memory == MAP_FAILED) {
        return -1;
    }
    samples = static_cast<ProfileSample *>(memory);
    path = file;
    start = std::chrono::steady_clock::now();
    struct sigaction action{};
    action.sa_sigaction = handle;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGPROF, &action, nullptr)) {
        return -1;
    }
    sampling = true;
    std::thread(signalRunningThreads).detach();
    return 0;
}

void x86b_profile_write(void) {
    if (!samples) {
        return;
    }
    sampling = false;
    flush();
}
