// Wine in the guest window, through the PE layer: Win32 services, structured exception
// handling, delay imports and forwarders, threads the guest creates, and virtual memory.
#include "quiet_crashes.h"
#include "x86bridge_pe.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>

namespace {
std::string boxes;

// MessageBox: answers No to a Yes/No box, OK to the others.
int messageBox(const char *text, const char *caption, unsigned style) {
    boxes += std::string(caption) + "|" + text + "|" + std::to_string(style) + ";";
    return (style & 0xf) == 4 ? 7 : 1;
}

void require(bool ok, const char *what) {
    if (ok) return;
    fprintf(stderr, "%s (%s)\n", what, x86bp_error());
    std::exit(1);
}

x86b_value call(x86b_gptr address, std::initializer_list<uint32_t> args, x86b_ret ret = X86B_RET_U32,
                x86b_conv conv = X86B_CDECL) {
    require(address != 0, "cannot find export");
    const x86b_call_desc desc{conv, ret, 0, 0, 0, args.begin(), uint32_t(args.size())};
    return x86b_call(address, &desc);
}

uint32_t at(x86b_gptr address) {
    uint32_t value;
    memcpy(&value, x86b_host(address), 4);
    return value;
}

x86b_gptr guestString(const std::string &text) {
    const auto string = x86bp_heap_alloc(text.size() + 1, 0);
    require(string != 0, "guest heap allocation");
    memcpy(x86b_host(string), text.c_str(), text.size() + 1);
    return string;
}

void testSystem(const std::string &directory) {
    const auto dll = x86bp_load((directory + "/system.dll").c_str());
    require(dll != 0, "load system.dll");

    const auto tick = x86bp_proc(dll, "tick", 0);
    const auto first = call(tick, {}).u32;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto second = call(tick, {}).u32;
    // The tick count moves in steps of about 16 ms, as on Windows, so a reading can be a step behind.
    require(second - first >= 75 && second - first < 5000, "GetTickCount advances with the host clock");

    const std::string path = directory + "/fixture_dep.dll";
    const auto name = guestString("Z:" + path);
    const auto buffer = x86bp_heap_alloc(64, 1);
    require(call(x86bp_proc(dll, "read_file", 0), {name, buffer, 64}).u32 == 64, "CreateFileA and ReadFile");
    require(memcmp(x86b_host(buffer), "MZ", 2) == 0, "file contents");
    const auto missing = guestString("Z:" + directory + "/missing.bin");
    require(int32_t(call(x86bp_proc(dll, "read_file", 0), {missing, buffer, 64}).u32) == -2,
            "a missing file fails with ERROR_FILE_NOT_FOUND");
    x86bp_heap_free(name);
    x86bp_heap_free(missing);
    x86bp_heap_free(buffer);

    require(call(x86bp_proc(dll, "threads", 0), {10}).u32 == 2 * (10 + 11 + 12 + 13),
            "CreateThread, WaitForMultipleObjects and thread exit codes");
    const int32_t terminated = int32_t(call(x86bp_proc(dll, "terminate_threads", 0), {}).u32);
    require(terminated == 1, ("TerminateThread stops a thread running its own code, one blocked in a wait and "
                              "sleeping ones: step " + std::to_string(terminated)).c_str());
    require(int32_t(call(x86bp_proc(dll, "udp_loopback", 0), {}).u32) == 1, "WSAStartup and a UDP socket");
    require(int32_t(call(x86bp_proc(dll, "tcp_loopback", 0), {}).u32) == 1, "getaddrinfo and a TCP connection");

    const auto text = x86bp_heap_alloc(260, 1);
    const auto length = call(x86bp_proc(dll, "module_name", 0), {text, 260}).u32;
    const std::string image(static_cast<const char *>(x86b_host(text)), length);
    require(image.size() > 9 && image.compare(0, 2, "Z:") == 0 && image.compare(image.size() - 8, 8, "\\hl2.exe") == 0,
            ("GetModuleFileName(NULL) is the process image the host chose, not " + image).c_str());
    require(int32_t(call(x86bp_proc(dll, "window_station", 0), {text, 260}).u32) == 1 &&
            strcmp(static_cast<const char *>(x86b_host(text)), "__wineservice_winstation") == 0,
            "the service window station: a desktop window and no engine window");
    x86bp_heap_free(text);
    require(call(x86bp_proc(dll, "message_box", 0), {}).u32 == 7 * 100 + 1, "MessageBox returns the host's answer");
    require(int32_t(call(x86bp_proc(dll, "worker_channel", 0), {}).u32) == 42 + 200 + 1,
            "tier0 CWorkerThread calls and replies");
    require(int32_t(call(x86bp_proc(dll, "thread_mutex", 0), {}).u32) == 1,
            "tier0 CThreadMutex is the object's critical section");
    const int32_t stopped = int32_t(call(x86bp_proc(dll, "thread_stop", 0), {}).u32);
    require(stopped == 1, ("tier0 CThread::Stop ends the calling thread; Terminate has ended the thread when it "
                           "returns: step " + std::to_string(stopped)).c_str());
    const int32_t pooled = int32_t(call(x86bp_proc(dll, "thread_pool", 0), {}).u32);
    require(pooled == 1, ("vstdlib's thread pool runs jobs and functors when they are added: step " +
                          std::to_string(pooled)).c_str());
    require(boxes == "Mod|Engine error|276;Error|Gr\u00fc\u00dfe|0;", ("MessageBox reaches the host: " + boxes).c_str());
    require(int32_t(call(x86bp_proc(dll, "font_height", 0), {}).u32) >= 18, "a TrueType font through FreeType");
    require(call(x86bp_proc(dll, "wave_devices", 0), {}).u32 > 0, "wave output devices through MMDevAPI");
    require(x86bp_free(dll), "unload system.dll");
    // user32's start-up runs win32u's (GDI and fonts) through the WoW64 thunks.
    require(x86bp_load("user32.dll") != 0, "load user32.dll");
    puts("GetTickCount, files, guest threads, TerminateThread, Winsock, user32, MessageBox, CWorkerThread, CThreadMutex, GDI fonts and winmm passed");
}

void testFixture(const std::string &directory) {
    const auto image = x86bp_load((directory + "/fixture.dll").c_str());
    require(image != 0, "load fixture");
    require(!x86bp_module("fixture_dep.dll"), "delay dependency loaded prematurely");
    require(call(x86bp_proc(image, "delay_probe", 0), {21}).u32 == 63, "delay import result");
    const auto dependency = x86bp_module("fixture_dep.dll");
    require(dependency != 0, "delay dependency was not loaded");
    const auto address = x86bp_proc(dependency, "add42", 0);
    require(address && address == x86bp_proc(dependency, nullptr, 7), "ordinal export");
    require(address == x86bp_proc(image, "forward_name", 0), "export forwarder by name");
    require(address == x86bp_proc(image, "forward_ordinal", 0), "export forwarder by ordinal");
    require(call(x86bp_proc(image, "delay_probe", 0), {0}).u32 == 42, "cached delay import result");
    require(call(x86bp_proc(image, "raise_probe", 0), {}).u32 == 0x23232323, "RaiseException continuation");
    require(call(x86bp_proc(image, "fault_probe", 0), {}).u32 == 0x23232323, "fault continuation");
    require(call(x86bp_proc(image, "unwind_probe", 0), {}).u32 == 6, "RtlUnwind handler and continuation");
    require(call(x86bp_proc(image, "wrap_probe", 0), {}).u32 == 0x23232323, "fault at a wrapped address");
    char where[64];
    require(x86bp_describe(address, where, sizeof(where)) && strncmp(where, "fixture_dep.dll+0x", 18) == 0,
            "guest address symbolization");

    const auto kernel = x86bp_module("kernel32.dll");
    const auto win = [&](const char *name, std::initializer_list<uint32_t> args) {
        return call(x86bp_proc(kernel, name, 0), args, X86B_RET_U32, X86B_STDCALL).u32;
    };
    const auto guestOutput = x86bp_heap_alloc(64, 1);
    auto *output = static_cast<uint32_t *>(x86b_host(guestOutput));
    const auto start = x86bp_proc(image, "thread_probe", 0);
    const auto worker = win("CreateThread", {0, 0, start, 17, 4, guestOutput});
    require(worker && output[0], "CreateThread did not create worker and thread ID");
    require(win("WaitForSingleObjectEx", {worker, 0, 0}) == 258, "suspended worker ran early");
    require(win("ResumeThread", {worker}) == 1, "ResumeThread did not resume worker");
    require(win("WaitForSingleObjectEx", {worker, 10000, 0}) == 0, "worker did not signal");
    require(win("GetExitCodeThread", {worker, guestOutput}) == 1 && output[0] == 18, "guest thread return value");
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
    require(win("VirtualQuery", {part, guestOutput, 28}) == 28 && output[1] == region && output[4] == 0x1000 &&
            output[5] == 2, "VirtualQuery committed page");
    require(win("VirtualFree", {part, 4096, 0x4000}) == 1, "VirtualFree decommit");
    require(win("VirtualAlloc", {part, 4096, 0x1000, 4}) == part && *data == 0,
            "VirtualAlloc recommit must zero decommitted data");
    require(win("VirtualFree", {region, 0, 0x8000}) == 1, "VirtualFree release");
    x86bp_heap_free(guestOutput);

    require(x86bp_free(image), "fixture unload failed");
    require(!x86bp_module("fixture.dll"), "fixture unloaded");
    puts("Delay imports, export forwarders, RaiseException, fault handling, RtlUnwind, Win32 threads and "
         "virtual memory passed");
}

// The modules the engine provides: generated DLLs over host functions.
uint32_t answer(x86b_thread *thread, void *) {
    x86b_set_reg(thread, X86B_EAX, x86b_arg(thread, 0) + 1);
    return 0;
}

void testBuiltin() {
    const char *name = "answer";
    const x86b_gptr function = x86b_make_host_stub(answer, nullptr, name);
    const auto module = x86bp_builtin("x86btest.dll", &name, &function, 1);
    require(module && x86bp_module("x86btest.dll") == module, "generated DLL");
    require(call(x86bp_proc(module, "answer", 0), {41}).u32 == 42, "generated DLL export");

    const auto tier0 = x86bp_module("tier0.dll");
    require(tier0 != 0, "tier0.dll");
    const auto memAlloc = at(x86bp_proc(tier0, "g_pMemAlloc", 0));
    require(memAlloc != 0, "g_pMemAlloc");
    // IMemAlloc::Alloc(size) is the second vftable slot (the debug overload comes first).
    const auto alloc = at(at(memAlloc) + 4);
    const x86b_call_desc desc{X86B_THISCALL, X86B_RET_U32, memAlloc, 0, 0, nullptr, 0};
    const uint32_t size = 100;
    x86b_call_desc sized = desc;
    sized.args = &size;
    sized.nargs = 1;
    const auto block = x86b_call(alloc, &sized).u32;
    require(block && x86bp_heap_size(block) >= 100, "tier0 allocation from the process heap");
    require(call(x86bp_proc(x86bp_module("vstdlib.dll"), "RandomInt", 0), {5, 5}).u32 == 5, "vstdlib RandomInt");
    // A game without its own steam_api.dll: Windows without Steam.
    const auto steamApi = x86bp_module("steam_api.dll");
    require(call(x86bp_proc(steamApi, "SteamAPI_Init", 0), {}).u32 == 0 &&
            call(x86bp_proc(steamApi, "SteamClient", 0), {}).u32 == 0, "steam_api without Steam");
    x86bp_heap_free(block);
    puts("Generated DLLs: tier0, vstdlib, steam_api and host exports passed");
}

// The game's own steam_api.dll reaches Steam (here tests/steam/steamclient.cpp) through
// lsteamclient: steam_api.dll -> steamclient.dll (i386 PE) -> lsteamclient.so -> steamclient.dylib.
void testSteam() {
    const auto steamApi = x86bp_module("steam_api.dll");
    const auto chain = steamApi ? x86bp_proc(steamApi, "steam_chain", 0) : 0;
    require(chain != 0, "the game's own steam_api.dll, not the generated one");
    require(call(x86bp_proc(steamApi, "steam_started", 0), {}).u32 == 1,
            "the loader runs the game's SteamAPI_Init once, before any game DLL, as engine.dll does");
    struct Results {
        int32_t step, pipe, user, loggedOn;
        uint64_t steamId;
        uint32_t appId;
        uint64_t query;
        int32_t callback, callbackSize;
        uint32_t callbackAppId;
        uint64_t orderId;
        int32_t authorized, freed, launch, vtableInClient;
        char clientDll[260];
    };
    static_assert(sizeof(Results) == 344, "steam_api.c's struct results");
    const auto out = x86bp_heap_alloc(sizeof(Results), 1);
    const bool ran = call(chain, {out}).u32 == 1;
    Results r;
    memcpy(&r, x86b_host(out), sizeof(r));
    x86bp_heap_free(out);
    require(ran, ("steam_api.dll finds and starts steamclient.dll: failed at step " + std::to_string(r.step) +
                  " (SteamClientDll " + r.clientDll + ")").c_str());
    require(!strcmp(r.clientDll, "C:\\Program Files (x86)\\Steam\\steamclient.dll"), r.clientDll);
    require(r.vtableInClient == 1, "ISteamClient017's vtable in steamclient.dll's .data, where lsteamclient places it");
    require(r.pipe == 7 && r.user == 3, "ISteamClient017 CreateSteamPipe and ConnectToGlobalUser");
    require(r.loggedOn == 1 && r.steamId == 0x0110000100abcdefull, "ISteamUser017 BLoggedOn and GetSteamID (hidden return pointer)");
    require(r.appId == 243730, "ISteamUtils007 GetAppID");
    require(r.query == 0x1122334455667788ull, "STEAMUGC_INTERFACE_VERSION002 CreateQueryAllUGCRequest (arguments, edx:eax)");
    require(r.callback == 152 && r.callbackSize == 24 && r.callbackAppId == 243730 && r.orderId == 0x0123456789abcdefull &&
            r.authorized == 1, ("MicroTxnAuthorizationResponse_t in the Windows layout: id " + std::to_string(r.callback) +
                                ", " + std::to_string(r.callbackSize) + " bytes").c_str());
    require(r.freed == 1, "Steam_FreeLastCallback");
    require(r.launch <= 32, "steam:// URLs start nothing");
    puts("Steam through lsteamclient: interfaces, calls, a callback in the Windows layout, no Steam launch passed");
}

// ExitProcess's order: the guest's own threads end, then every DLL's process detach.
void testExit(const std::string &directory) {
    const auto dll = x86bp_load((directory + "/system.dll").c_str());
    require(dll != 0, "load system.dll");
    require(call(x86bp_proc(dll, "start_workers", 0), {}).u32 == 1, "guest worker threads");
    auto *spins = static_cast<volatile int32_t *>(x86b_host(x86bp_proc(dll, "spins", 0)));
    auto *spinsAtDetach = static_cast<volatile int32_t *>(x86b_host(x86bp_proc(dll, "spins_at_detach", 0)));
    x86bp_shutdown();
    require(*spinsAtDetach >= 10, "process detach ran");
    const int32_t after = *spins;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    require(after == *spinsAtDetach && *spins == after,
            ("the guest's threads ended before process detach: " + std::to_string(*spinsAtDetach) + " spins at detach, "
             + std::to_string(after) + " after, " + std::to_string(*spins) + " 100 ms later").c_str());
    puts("guest threads ended, then process detach");
}

// The cost of a guest system call (QueryPerformanceCounter, looped in the guest).
void benchmark(const std::string &directory) {
    const auto dll = x86bp_load((directory + "/system.dll").c_str());
    const auto loop = x86bp_proc(dll, "counter_loop", 0);
    constexpr unsigned Iterations = 1'000'000;
    require(call(loop, {1000}, X86B_RET_U64).u64 != 0, "QueryPerformanceCounter");
    const auto start = std::chrono::steady_clock::now();
    call(loop, {Iterations}, X86B_RET_U64);
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    printf("%u guest QueryPerformanceCounter system calls in %.6f s (%.1f ns/call)\n", Iterations, seconds,
           seconds * 1e9 / Iterations);
}
} // namespace

int main(int argc, char **argv) {
    require(argc == 4, "expected the main image, the guest DLL directory and a mode");
    const std::string stubs = std::string(argv[2]) + "/stubs";
    x86bridge::quietCrashes();
    require(x86b_init() == 0, "cannot initialize core");
    x86bp_config config{};
    config.main_image = argv[1];
    const std::string processImage = std::string(argv[2]) + "/hl2.exe";
    config.process_image = processImage.c_str();
    config.bin_directory = argv[2];
    config.stub_directory = stubs.c_str();
    config.message_box = messageBox;
    require(x86bp_init(&config) == 0, "cannot start Wine");
    const std::string directory = argv[2], mode = argv[3];
    if (mode == "bench") {
        benchmark(directory);
        return 0;
    }
    if (mode == "exit") {
        testExit(directory);
        return 0;
    }
    if (mode == "steam") {
        testSteam();
        return 0;
    }
    testSystem(directory);
    testFixture(directory);
    testBuiltin();
    return 0;
}
