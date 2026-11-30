#include "x86bridge_pe.h"

#include <cstdio>
#include <string_view>

static void print_binding(const char *dll, const char *name, unsigned ordinal,
                          x86bp_binding binding, x86b_gptr, void *count) {
    ++static_cast<unsigned *>(count)[binding];
    if (binding == X86BP_RESOLVED)
        return;
    const char *label = binding == X86BP_MISSING ? "missing" : "stubbed";
    if (name)
        std::printf("  %s!%s %s\n", dll, name, label);
    else
        std::printf("  %s!#%u %s\n", dll, ordinal, label);
}

int main(int argc, char **argv) {
    if (argc != 4)
        return 2;
    const auto mode = std::string_view(argv[3]);
    if (mode != "--inspect" && mode != "--attach")
        return 2;
    if (x86b_init() != 0)
        return 2;
    const bool inspect = mode == "--inspect";
    const auto log = [](const char *line) { std::fprintf(stderr, "%s\n", line); };
    const x86bp_config config{argv[1], nullptr, nullptr, nullptr, nullptr, log, inspect};
    if (x86bp_init(&config) != 0)
        return std::fprintf(stderr, "PE init: %s\n", x86bp_error()), 2;
    const auto module = x86bp_load(argv[2]);
    if (module) {
        unsigned counts[3]{};
        x86bp_imports(module, print_binding, counts);
        std::printf("%s: %u resolved, %u stubbed, %u missing\n", argv[2],
                    counts[X86BP_RESOLVED], counts[X86BP_STUBBED], counts[X86BP_MISSING]);
    } else {
        std::fprintf(stderr, "PE load: %s\n", x86bp_error());
    }
    x86bp_shutdown();
    x86b_shutdown();
    return module ? 0 : 1;
}
