#include "../runner/quiet_crashes.h"
#include "x86bridge_pe.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <vector>

namespace {
void require(bool condition, const char *what) {
    if (condition) return;
    fprintf(stderr, "%s (%s)\n", what, x86bp_error());
    std::exit(1);
}

template<class T> T span(x86b_gptr base, unsigned offset) {
    T result;
    memcpy(&result, static_cast<char *>(x86b_host(base)) + offset, sizeof(result));
    return result;
}

struct Counts {
    std::array<unsigned, 3> totals{};
    bool list = false;
};
void count(const char *dll, const char *name, unsigned ordinal, x86bp_binding status,
           x86b_gptr address, void *user) {
    auto &counts = *static_cast<Counts *>(user);
    ++counts.totals[status];
    require(bool(address) == (status != X86BP_MISSING), "IAT and resolution status differ");
    if (!counts.list) return;
    const char *words[]{"missing", "stubbed", "resolved"};
    if (name) printf("  %s!%s %s\n", dll, name, words[status]);
    else printf("  %s!#%u %s\n", dll, ordinal, words[status]);
}

size_t checkTls(x86b_gptr handle, bool attach) {
    const auto pe = span<uint32_t>(handle, 0x3c);
    const auto imageBase = span<uint32_t>(handle, pe + 52);
    const auto directory = span<uint32_t>(handle, pe + 24 + 96 + 9 * 8);
    if (!directory) return SIZE_MAX;
    const auto start = span<x86b_gptr>(handle, directory);
    const auto end = span<x86b_gptr>(handle, directory + 4);
    const auto index = span<x86b_gptr>(handle, directory + 8);
    const auto callbacks = span<x86b_gptr>(handle, directory + 12);
    const auto zero = span<uint32_t>(handle, directory + 16);
    require(start >= handle && index >= handle && callbacks >= handle && end >= start,
            "TLS VAs did not relocate");
    const auto slot = span<uint32_t>(index, 0);
    require(slot < 1024, "TLS index was not assigned");
    const auto teb = x86b_get_fs_base(x86b_current_thread());
    const auto vector = span<x86b_gptr>(teb, 0x2c);
    const auto block = span<x86b_gptr>(vector, slot * 4);
    require(block && block != start, "TLS template was not copied");
    if (!attach && end != start)
        require(!memcmp(x86b_host(block), x86b_host(start), end - start), "TLS initializer differs");
    for (size_t i = 0; !attach && i < zero; ++i)
        require(span<uint8_t>(block, end - start + i) == 0, "TLS fill must be zero");
    printf("  image=%08x preferred=%08x tls-slot=%u callbacks=%08x\n", handle, imageBase, slot, callbacks);
    return slot;
}

void logLine(const char *line) { fprintf(stderr, "%s\n", line); }
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        fprintf(stderr, "usage: %s MOD_BIN [--attach] [--imports] [DLL ...]\n", argv[0]);
        return 2;
    }
    bool attach = false, listing = false;
    std::vector<const char *> dlls;
    for (int i = 2; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--attach") attach = true;
        else if (std::string_view(argv[i]) == "--imports") listing = true;
        else dlls.push_back(argv[i]);
    }
    if (dlls.empty()) dlls = {"client.dll", "server.dll", "game_shader_dx9.dll", "gamepadui.dll"};
    x86b_set_log(logLine);
    x86bridge::quietCrashes();
    require(x86b_init() == 0, "cannot initialize core");
    const x86bp_config config{.bin_directory = argv[1], .log = logLine, .inspect_only = !attach};
    require(x86bp_init(&config) == 0, "cannot initialize PE runtime");
    const auto teb = x86b_get_fs_base(x86b_current_thread());
    require(teb && span<x86b_gptr>(teb, 0x18) == teb && span<uint32_t>(teb, 0) == UINT32_MAX,
            "TEB self pointer or SEH chain");
    require(span<x86b_gptr>(teb, 8) && span<x86b_gptr>(teb, 4) > span<x86b_gptr>(teb, 8),
            "TEB stack bounds");
    const auto peb = span<x86b_gptr>(teb, 0x30);
    require(peb && span<x86b_gptr>(peb, 8) == x86bp_module(nullptr), "PEB executable handle");
    std::vector<x86b_gptr> handles;
    std::vector<size_t> tlsSlots;
    for (auto dll : dlls) {
        printf("%s %s\n", attach ? "attaching" : "mapping", dll);
        const auto handle = x86bp_load(dll);
        require(handle != 0, "module load failed");
        if (handles.empty()) require(handle == 0x10000000, "preferred base was available");
        else require(handle != 0x10000000, "preferred base was already in use");
        handles.push_back(handle);
        require(x86bp_module(dll) == handle, "GetModuleHandle did not match");
        const auto slot = checkTls(handle, attach);
        if (slot != SIZE_MAX) {
            for (auto other : tlsSlots) require(slot != other, "two DLLs got the same static TLS slot");
            tlsSlots.push_back(slot);
        }
        Counts counts{{}, listing};
        x86bp_imports(handle, count, &counts);
        printf("%s: resolved=%u stubbed=%u missing=%u\n", dll, counts.totals[X86BP_RESOLVED],
               counts.totals[X86BP_STUBBED], counts.totals[X86BP_MISSING]);
        require(!counts.totals[X86BP_MISSING], "missing static imports");
        const auto factory = x86bp_proc(handle, "CreateInterface", 0);
        require(factory > handle, "no CreateInterface export");
        require(x86bp_proc(handle, nullptr, 1), "no ordinal 1 export");
        if (attach) {
            const auto name = x86b_map(0, 4096, X86B_PROT_R | X86B_PROT_W);
            require(name != 0, "could not map factory probe");
            strcpy(static_cast<char *>(x86b_host(name)), "X86BridgeNonexistentInterface001");
            const uint32_t args[]{name, name + 256};
            const x86b_call_desc call{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 2};
            require(x86b_call(factory, &call).u32 == 0 && span<uint32_t>(name, 256) == 1,
                    "CreateInterface failed to reject an unknown interface");
            const char *expected = nullptr;
            const std::string_view key(dll);
            if (key == "client.dll") expected = "VClient017";
            if (key == "server.dll") expected = "ServerGameDLL009";
            if (key.starts_with("game_shader_")) expected = "ShaderDLL004";
            if (key == "gamepadui.dll") expected = "GamepadUI001";
            if (key == "shadereditor_2013.dll") expected = "ShaderEditor005";
            if (expected) {
                strcpy(static_cast<char *>(x86b_host(name)), expected);
                const auto result = x86b_call(factory, &call).u32;
                require(result >= 0x10000 && span<uint32_t>(name, 256) == 0,
                        "CreateInterface did not return the registered interface");
                printf("  CreateInterface(%s) = %08x\n", expected, result);
            }
            x86b_unmap(name, 4096);
            printf("  DLL_PROCESS_ATTACH and CreateInterface probe passed\n");
        }
    }
    if (attach) {
        std::thread worker([&] {
            const auto workerTeb = x86b_get_fs_base(x86b_current_thread());
            require(workerTeb && workerTeb != teb, "worker TEB must be distinct");
            const auto workerTls = span<x86b_gptr>(workerTeb, 0x2c);
            const auto mainTls = span<x86b_gptr>(teb, 0x2c);
            for (const auto slot : tlsSlots) {
                const auto block = span<x86b_gptr>(workerTls, slot * 4);
                require(block && block != span<x86b_gptr>(mainTls, slot * 4), "worker TLS block must be distinct");
            }
        });
        worker.join();
        puts("DLL_THREAD_ATTACH and DLL_THREAD_DETACH probe passed");
    }
    const auto duplicate = x86bp_load(dlls.front());
    require(duplicate == handles.front() && x86bp_free(duplicate), "duplicate module reference");
    require(x86bp_module(dlls.front()) == duplicate, "module freed with a live reference");
    for (auto it = handles.rbegin(); it != handles.rend(); ++it)
        require(x86bp_free(*it), "unload failed");
    for (auto dll : dlls) require(!x86bp_module(dll), "module still registered after unload");
    x86bp_shutdown();
    x86b_shutdown();
    return 0;
}
