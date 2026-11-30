#include "../runner/quiet_crashes.h"
#include "internal.h"
#include "x86bridge_platform.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>


namespace {
void logLine(const char *line) { fprintf(stderr, "%s\n", line); }
std::string windowsPath(std::string path) {
    std::replace(path.begin(), path.end(), '/', '\\');
    return "Z:" + path;
}
bool useScratchDirectory() {
    const auto kernel = x86bp_load("kernel32.dll");
    const auto change = x86bp_proc(kernel, "SetCurrentDirectoryA", 0);
    const auto path = pe::copyA(windowsPath(std::filesystem::current_path().string()));
    if (!change || !path) return false;
    const x86b_call_desc description{X86B_STDCALL, X86B_RET_U32, 0, 0, 0, &path, 1};
    const bool result = x86b_call(change, &description).u32;
    pe::release(path);
    return result;
}
bool attach(const char *name) {
    const auto handle = x86bp_load(name);
    if (!handle) {
        fprintf(stderr, "%s failed to attach: %s\n", name, x86bp_error());
        return false;
    }
    printf("%s attached at %08x\n", name, handle);
    return true;
}
bool coverage(const char *list) {
    std::ifstream input(list);
    if (!input) return false;
    std::string dll, line;
    x86b_gptr module = 0;
    unsigned implemented = 0, failure = 0, missing = 0, overall = 0;
    const auto finish = [&] {
        if (!dll.empty()) printf("%-14s %3u implemented %3u failure %3u missing\n",
                                 dll.c_str(), implemented, failure, missing);
        overall += missing;
        implemented = failure = missing = 0;
    };
    while (std::getline(input, line)) {
        if (line.empty() || line.starts_with("# ")) continue;
        if (line.front() == '[' && line.back() == ']') {
            finish();
            dll = line.substr(1, line.size() - 2);
            module = x86bp_load(dll.c_str());
            continue;
        }
        const unsigned ordinal = line.front() == '#' ? std::stoul(line.substr(1)) : 0;
        const bool resolved = module && x86bp_proc(module, ordinal ? nullptr : line.c_str(), ordinal);
        if (!resolved) {
            fprintf(stderr, "Missing: %s!%s\n", dll.c_str(), line.c_str());
            ++missing;
            continue;
        }
        const auto [table, length] = pe::win32Table(dll);
        if (!table) { ++implemented; continue; }
        const auto found = std::find_if(table, table + length, [&](const auto &entry) {
            return ordinal ? entry.ordinal == ordinal : entry.name && entry.name == line;
        });
        if (found == table + length || found->handler) ++implemented;
        else ++failure;
    }
    finish();
    return overall == 0;
}

}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    x86bridge::quietCrashes();
    if (argc < 7 || x86b_init() || x86b_platform_init()) return 1;
    x86b_set_log(logLine);
    const std::string command = "\"" + windowsPath(argv[4]) + "\" -headless-guest-test";
    const x86bp_config config{
        .bin_directory = argv[1],
        .executable = argv[4],
        .command_line = command.c_str(),
        .resolve = x86b_platform_resolve,
        .log = logLine,
        .has_module = x86b_platform_has_module,
        .guest_bin_directory = argv[2],
    };
    if (x86bp_init(&config) || !useScratchDirectory()) return 1;
    bool ok = true;
    const std::string_view mode(argv[6]);
    if (mode == "--coverage") {
        if (argc != 8) return 1;
        ok = coverage(argv[7]);
    } else if (mode == "--combined") {
        std::vector<std::string> modules;
        for (const auto &entry : std::filesystem::directory_iterator(argv[2]))
            if (entry.path().extension() == ".dll") modules.push_back(entry.path().filename().string());
        std::sort(modules.begin(), modules.end());
        for (const auto &name : modules) ok &= attach(name.c_str());
        // Trailing "address value" pairs check guest words after attachment.
        for (int i = 7; i + 1 < argc; i += 2) {
            const auto address = static_cast<x86b_gptr>(std::stoul(argv[i], nullptr, 16));
            const auto expected = static_cast<uint32_t>(std::stoul(argv[i + 1], nullptr, 0));
            const auto value = pe::containing(address) ? pe::at<uint32_t>(address, 0) : ~0u;
            printf("word %08x = %u, expected %u\n", address, value, expected);
            ok &= value == expected;
        }
        std::_Exit(ok ? 0 : 1);
    } else if (mode == "--module") {
        if (argc != 8) return 1;
        // A successful DllMain can leave an engine-owned worker running. Each
        // attachment probe has its own process and deliberately skips detach.
        std::_Exit(attach(argv[7]) ? 0 : 1);
    } else {
        for (const auto *name : {"tier0.dll", "vstdlib.dll"})
            ok &= attach(name);
        for (const auto *name : {"tier0.dll", "vstdlib.dll"}) {
            const auto handle = x86bp_module(name);
            const auto path = std::filesystem::path(argv[2]) / name;
            ok &= handle && x86bp_load(path.c_str()) == handle;
        }
        const auto fixture = ok ? x86bp_load(argv[3]) : 0;
        const auto entry = fixture ? x86bp_proc(fixture, "engine_probe", 0) : 0;
        const auto address = entry ? x86b_map(0, 4096, X86B_PROT_R | X86B_PROT_W) : 0;
        if (!address) {
            fprintf(stderr, "Cannot start guest engine probes: %s\n", x86bp_error());
            ok = false;
        } else {
            const auto pack = windowsPath(argv[5]);
            if (pack.size() + 1 > 4096) return 1;
            memcpy(x86b_host(address), pack.c_str(), pack.size() + 1);
            const char *profiles[]{"worker pool and messaging", "VPK mount and checksum",
                                   "UDP loopback", "Win32 waits, registry and files",
                                   "contended critical sections and TLS"};
            for (const uint32_t i : {0, 2, 3, 4, 1}) {
                if ((mode == "--vpk" && i != 1) || (mode == "--services" && i == 1)) continue;
                if (i == 1 && !attach(argc == 8 ? argv[7] : "filesystem_stdio.dll")) {
                    ok = false;
                    continue;
                }
                const uint32_t args[]{address, i};
                const x86b_call_desc desc{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 2};
                printf("Probing %s\n", profiles[i]);
                const auto result = x86b_call(entry, &desc).u32;
                printf("%s returned %u\n", profiles[i], result);
                ok &= result == 0;
            }
            x86b_unmap(address, 4096);
        }
    }
    x86b_platform_quiesce();
    x86bp_shutdown();
    x86b_platform_shutdown();
    x86b_shutdown();
    return !ok;
}
