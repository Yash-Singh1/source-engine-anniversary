#include "../runner/quiet_crashes.h"
#include "x86bridge_pe.h"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace {
void require(bool ok, const char *what) {
    if (ok) return;
    fprintf(stderr, "%s (%s)\n", what, x86bp_error());
    std::exit(1);
}
uint32_t call(x86b_gptr address, uint32_t value = 0, bool hasArgument = false) {
    require(address != 0, "cannot find fixture export");
    const x86b_call_desc desc{X86B_CDECL, X86B_RET_U32, 0, 0, 0, &value, unsigned(hasArgument)};
    return x86b_call(address, &desc).u32;
}
}
int main(int argc, char **argv) {
    require(argc == 2, "expected fixture directory");
    x86bridge::quietCrashes();
    require(x86b_init() == 0, "cannot initialize core");
    const x86bp_config config{.bin_directory = argv[1]};
    require(x86bp_init(&config) == 0, "cannot initialize loader");
    const auto image = x86bp_load("fixture.dll");
    require(image != 0, "cannot load fixture");
    require(!x86bp_module("fixture_dep.dll"), "delay dependency loaded prematurely");
    require(call(x86bp_proc(image, "delay_probe", 0), 21, true) == 63, "delay import result");
    const auto dependency = x86bp_module("fixture_dep.dll");
    require(dependency != 0, "delay dependency was not loaded");
    const auto address = x86bp_proc(dependency, "add42", 0);
    require(address && address == x86bp_proc(dependency, nullptr, 7), "ordinal export");
    require(address == x86bp_proc(image, "forward_name", 0), "export forwarder by name");
    require(address == x86bp_proc(image, "forward_ordinal", 0), "export forwarder by ordinal");
    require(call(x86bp_proc(image, "delay_probe", 0), 0, true) == 42, "cached delay import result");
    require(call(x86bp_proc(image, "raise_probe", 0)) == 0x23232323, "RaiseException continuation");
    require(call(x86bp_proc(image, "fault_probe", 0)) == 0x23232323, "fault continuation");
    require(call(x86bp_proc(image, "unwind_probe", 0)) == 6, "RtlUnwind handler and continuation");
    const auto kernel = x86bp_module("kernel32.dll");
    const auto win = [&](const char *name, std::initializer_list<uint32_t> args) {
        const auto address = x86bp_proc(kernel, name, 0);
        require(address != 0, name);
        const x86b_call_desc desc{X86B_STDCALL, X86B_RET_U32, 0, 0, 0,
                                   args.begin(), static_cast<uint32_t>(args.size())};
        return x86b_call(address, &desc).u32;
    };
    const auto guestOutput = x86b_map(0, 4096, X86B_PROT_R | X86B_PROT_W);
    auto *output = static_cast<uint32_t *>(x86b_host(guestOutput));
    require(output != nullptr, "guest result buffer allocation");
    const auto start = x86bp_proc(image, "thread_probe", 0);
    const auto worker = win("CreateThread", {0, 0, start, 17, 4, guestOutput});
    require(worker && output[0], "CreateThread did not create worker and thread ID");
    require(win("WaitForSingleObjectEx", {worker, 0, 0}) == 258, "suspended worker ran early");
    require(win("ResumeThread", {worker}) == 1, "ResumeThread did not resume worker");
    require(win("WaitForSingleObjectEx", {worker, 10000, 0}) == 0, "worker did not signal");
    require(win("GetExitCodeThread", {worker, guestOutput}) == 1 && output[0] == 18,
            "guest thread return value");
    require(win("CloseHandle", {worker}) == 1, "close thread handle");

    const auto region = win("VirtualAlloc", {0, 0x5000, 0x2000, 4});
    require(region && region % 65536 == 0, "VirtualAlloc reservation alignment");
    const auto part = region + 4096;
    require(win("VirtualAlloc", {part, 4096, 0x1000, 4}) == part, "VirtualAlloc commit");
    auto *data = static_cast<uint32_t *>(x86b_host(part));
    require(*data == 0, "committed page must be zeroed");
    *data = 0x1234;
    require(win("VirtualProtect", {part, 4096, 2, guestOutput}) == 1 && output[0] == 4,
            "VirtualProtect guest page and previous protection");
    require(win("VirtualQuery", {part, guestOutput, 28}) == 28 && output[1] == region &&
            output[4] == 0x1000 && output[5] == 2, "VirtualQuery committed page");
    require(win("VirtualFree", {part, 4096, 0x4000}) == 1, "VirtualFree decommit");
    require(win("VirtualAlloc", {part, 4096, 0x1000, 4}) == part && *data == 0,
            "VirtualAlloc recommit must zero decommitted data");
    require(win("VirtualFree", {region, 0, 0x8000}) == 1, "VirtualFree release");
    x86b_unmap(guestOutput, 4096);

    require(x86bp_free(image), "fixture unload failed");
    require(!x86bp_module("fixture_dep.dll"), "forwarder and delay dependency release");
    x86bp_shutdown();
    x86b_shutdown();
    puts("Delay imports, export forwarders, RaiseException, fault handling, RtlUnwind, Win32 threads and virtual memory passed");
    return 0;
}
