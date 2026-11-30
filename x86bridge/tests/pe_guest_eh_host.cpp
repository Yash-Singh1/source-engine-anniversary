#include "../runner/quiet_crashes.h"
#include "x86bridge_pe.h"

#include <cstdio>

int main(int argc, char **argv) {
    x86bridge::quietCrashes();
    if (argc != 2 || x86b_init()) return 1;
    const x86bp_config config{.bin_directory = argv[1]};
    if (x86bp_init(&config)) return 1;
    const auto module = x86bp_load("catch.dll");
    if (!module) {
        fprintf(stderr, "%s\n", x86bp_error());
        return 1;
    }
    const x86b_call_desc description{X86B_CDECL, X86B_RET_U32, 0, 0, 0, nullptr, 0};
    struct Check { const char *name; uint32_t expected; };
    const Check checks[]{
        {"exception_probe", 4212},
        {"rethrow_probe", 42123},
        {"vectored_probe", 77},
    };
    bool passed = true;
    for (const auto &[name, expected] : checks) {
        const auto entry = x86bp_proc(module, name, 0);
        if (!entry) return 1;
        const auto result = x86b_call(entry, &description).u32;
        printf("%s returned %u, expected %u\n", name, result, expected);
        passed &= result == expected;
    }
    x86bp_shutdown();
    x86b_shutdown();
    return !passed;
}
