#define SDL_MAIN_HANDLED
#include "../runner/quiet_crashes.h"
#include <SDL.h>
#include <OpenGL/gl.h>

#include "x86bridge_pe.h"
#include "x86bridge_platform.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

bool pushNativeDrop();

namespace {
x86b_value call(x86b_gptr module, const char *name, const uint32_t *args = nullptr, uint32_t count = 0) {
    const auto fn = x86bp_proc(module, name, 0);
    if (!fn) {
        std::fprintf(stderr, "Missing test export %s\n", name);
        std::exit(1);
    }
    const x86b_call_desc desc{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, count};
    return x86b_call(fn, &desc);
}

int run(x86b_gptr module, const char *name) {
    const auto line = call(module, name).u32;
    if (!line) {
        std::printf("%s passed\n", name);
        return 0;
    }
    std::fprintf(stderr, "%s failed at platform_guest.c:%u (SDL error: %s)\n", name, line, SDL_GetError());
    return 1;
}

int auditImports(const char *file) {
    std::ifstream list(file);
    bool gl = false;
    unsigned sdlCount = 0, glCount = 0, glAvailable = 0;
    int missing = 0;
    for (std::string line; std::getline(list, line);) {
        if (line.starts_with("# SDL_GL_GetProcAddress")) gl = true;
        if (line.empty() || line.front() == '#') continue;
        const auto field = line.find('\t');
        if (field == std::string::npos) continue;
        const auto name = line.substr(0, field);
        if (gl) {
            const auto memory = x86b_map(0, name.size() + 1, X86B_PROT_R | X86B_PROT_W);
            if (!memory) return 1;
            std::memcpy(x86b_host(memory), name.c_str(), name.size() + 1);
            const x86b_call_desc lookup{X86B_CDECL, X86B_RET_U32, 0, 0, 0, &memory, 1};
            const auto fn = x86b_platform_resolve("sdl2.dll", "SDL_GL_GetProcAddress", 0, nullptr);
            ++glCount;
            if (x86b_call(fn, &lookup).u32) ++glAvailable;
            else if (line.find("\ttrue\t") != std::string::npos)
                std::fprintf(stderr, "Driver lacks required GL symbol %s\n", name.c_str());
            x86b_unmap(memory, name.size() + 1);
        } else {
            ++sdlCount;
            if (!x86b_platform_resolve("sdl2.dll", name.c_str(), 0, nullptr)) {
                std::fprintf(stderr, "Missing engine SDL import %s\n", name.c_str());
                ++missing;
            }
        }
    }
    if (sdlCount) std::printf("Engine imports: %u/%u SDL, %u/%u GL symbols on offscreen CGL\n",
        sdlCount - missing, sdlCount, glAvailable, glCount);
    return missing != 0;
}

void benchmark(x86b_gptr module) {
    using Clock = std::chrono::steady_clock;
    constexpr uint32_t iterations = 1000000;
    (void)call(module, "platform_bench", &iterations, 1);
    const auto start = Clock::now();
    const auto error = call(module, "platform_bench", &iterations, 1).u32;
    const auto bridged = std::chrono::duration<double>(Clock::now() - start).count();

    GLenum nativeError = 0;
    const auto nativeStart = Clock::now();
    for (uint32_t i = 0; i < iterations; ++i) nativeError |= glGetError();
    const auto native = std::chrono::duration<double>(Clock::now() - nativeStart).count();
    std::printf("glGetError: %.2f million guest calls/s, %.0f ns guest vs %.0f ns native per call (errors %u/%u)\n",
        iterations / bridged / 1e6, bridged / iterations * 1e9, native / iterations * 1e9, error, nativeError);
}
} // namespace

int main(int argc, char **argv) {
    x86bridge::quietCrashes();
    if (argc != 3 || x86b_init() || x86b_platform_init()) return 1;
    x86bp_config config{};
    config.bin_directory = argv[1];
    config.resolve = x86b_platform_resolve;
    config.has_module = x86b_platform_has_module;
    if (x86bp_init(&config)) return 1;
    const auto module = x86bp_load("platform_guest.dll");
    if (!module) {
        std::fprintf(stderr, "%s\n", x86bp_error());
        return 1;
    }

    int failed = run(module, "platform_graphics");
    if (!failed) {
        failed |= auditImports(argv[2]);
        benchmark(module);
    }
    failed |= run(module, "platform_map_range");
    failed |= run(module, "platform_audio");
    failed |= run(module, "platform_events_setup");
    int workerStatus = 0;
    std::thread worker([&] {
        workerStatus = run(module, "platform_events_push");
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "platform log fixture");
    });
    worker.join();
    failed |= workerStatus;
    if (!pushNativeDrop()) {
        std::fprintf(stderr, "Could not inject an SDL3 drop event\n");
        failed = 1;
    }
    failed |= run(module, "platform_events_verify");
    call(module, "platform_quit");
    x86b_platform_quiesce();
    x86bp_shutdown();
    x86b_platform_shutdown();
    x86b_shutdown();
    return failed;
}
