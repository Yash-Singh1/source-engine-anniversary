#include "tier0/platform.h"
#include "tier0/icommandline.h"
#include "vstdlib/jobthread.h"
#include "filesystem.h"

#include <winsock2.h>
#include <windows.h>
#include <cstring>
#include <cwchar>

namespace {
struct JobOutput {
    volatile LONG done;
    DWORD owner;
    DWORD workers[4];
};

void job(JobOutput *result, unsigned index) {
    result->workers[index] = GetCurrentThreadId();
    InterlockedIncrement(&result->done);
}

int threadPool() {
    auto *pool = CreateThreadPool();
    if (!pool) return 1;
    ThreadPoolStartParams_t params(false, 2);
    params.bExecOnThreadPoolThreadsOnly = true;
    if (!pool->Start(params) || pool->NumThreads() != 2) return 2;
    JobOutput output{};
    output.owner = GetCurrentThreadId();
    CJob *jobs[4];
    for (unsigned i = 0; i < 4; ++i) jobs[i] = pool->QueueCall(job, &output, i);
    const auto wait = pool->YieldWait(jobs, 4, true, 5000);
    if (wait != 0 || output.done != 4) return 3;
    for (unsigned i = 0; i < 4; ++i) {
        if (!output.workers[i] || output.workers[i] == output.owner) return 4;
        jobs[i]->Release();
    }
    // These two methods send control messages to the worker threads.
    pool->SuspendExecution();
    pool->ResumeExecution();
    if (!pool->Stop(5000)) return 5;
    DestroyThreadPool(pool);
    return 0;
}

int vpk(const char *path) {
    const auto module = GetModuleHandleA("filesystem_stdio.dll");
    if (!module) return 5;
    const auto factory = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(module, "CreateInterface"));
    if (!factory) return 6;
    auto *fs = static_cast<IFileSystem *>(factory(FILESYSTEM_INTERFACE_VERSION, nullptr));
    if (!fs || !fs->Connect(factory) || fs->Init() != INIT_OK) return 1;
    fs->AddSearchPath(path, "GAME", PATH_ADD_TO_HEAD);
    const auto file = fs->Open("scripts/talker/mapbase.txt", "rb", "GAME");
    if (!file) return 2;
    char bytes[886];
    const auto read = fs->Read(bytes, sizeof(bytes), file);
    fs->Close(file);
    fs->RemoveSearchPaths("GAME");
    fs->Shutdown();
    fs->Disconnect();
    if (read != sizeof(bytes)) return 3;
    unsigned crc = 0xffffffff;
    for (const unsigned char byte : bytes) {
        crc ^= byte;
        for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320U & -(crc & 1));
    }
    return ~crc == 0x42165d77 ? 0 : 4;
}

DWORD WINAPI abandonMutex(void *mutex) {
    if (WaitForSingleObject(mutex, 1000) != WAIT_OBJECT_0) return 1;
    ExitThread(9);
    return 0;
}

int win32Services() {
    const auto autoReset = CreateEventA(nullptr, false, true, nullptr);
    const auto manualReset = CreateEventA(nullptr, true, false, nullptr);
    const HANDLE pair[]{autoReset, manualReset};
    if (!autoReset || !manualReset || WaitForMultipleObjects(2, pair, true, 0) != WAIT_TIMEOUT ||
        WaitForSingleObject(autoReset, 0) != WAIT_OBJECT_0 ||
        SignalObjectAndWait(manualReset, autoReset, 0, false) != WAIT_TIMEOUT ||
        WaitForSingleObject(manualReset, 0) != WAIT_OBJECT_0) return 1;
    const auto mutex = CreateMutexA(nullptr, true, nullptr);
    if (!mutex || WaitForSingleObject(mutex, 0) != WAIT_OBJECT_0 ||
        !ReleaseMutex(mutex) || !ReleaseMutex(mutex) || ReleaseMutex(mutex)) return 2;
    DWORD threadStatus = 0;
    const auto thread = CreateThread(nullptr, 0, abandonMutex, mutex, 0, nullptr);
    if (!thread || WaitForSingleObject(thread, 1000) != WAIT_OBJECT_0 ||
        !GetExitCodeThread(thread, &threadStatus) || threadStatus != 9 ||
        WaitForSingleObject(mutex, 0) != WAIT_ABANDONED_0 || !ReleaseMutex(mutex)) return 15;
    CloseHandle(thread);
    CloseHandle(mutex);
    CloseHandle(autoReset);
    CloseHandle(manualReset);

    OSVERSIONINFOEXA version{sizeof(version)};
    if (!GetVersionExA(reinterpret_cast<OSVERSIONINFOA *>(&version)) ||
        version.dwMajorVersion != 6 || version.dwMinorVersion != 1 || version.wServicePackMajor != 1) return 3;

    HKEY key;
    if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\x86bridgeProbe", 0, nullptr, 0, KEY_ALL_ACCESS,
                        nullptr, &key, nullptr)) return 4;
    const DWORD value = 42;
    if (RegSetValueExA(key, "Value", 0, REG_DWORD, reinterpret_cast<const BYTE *>(&value), sizeof(value)))
        return 5;
    DWORD output = 0, type = 0, size = sizeof(output);
    if (RegQueryValueExA(key, "VALUE", nullptr, &type, reinterpret_cast<BYTE *>(&output), &size) ||
        output != value || type != REG_DWORD || size != sizeof(output) || RegCloseKey(key)) return 6;

    char path[MAX_PATH];
    const auto length = GetTempPathA(sizeof(path), path);
    if (!length || length + sizeof("Win32Scratch.Dat") > sizeof(path)) return 7;
    memcpy(path + length, "Win32Scratch.Dat", sizeof("Win32Scratch.Dat"));
    const auto file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, CREATE_NEW, FILE_FLAG_OVERLAPPED, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 8;
    const auto complete = CreateEventA(nullptr, true, false, nullptr);
    OVERLAPPED operation{};
    operation.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(complete) | 1);
    operation.Offset = 16;
    DWORD bytes = 0;
    const char payload[] = "x86bridge";
    if (!WriteFile(file, payload, sizeof(payload), nullptr, &operation) ||
        WaitForSingleObject(complete, 1000) != WAIT_OBJECT_0 ||
        !GetOverlappedResult(file, &operation, &bytes, false) || bytes != sizeof(payload)) return 9;
    const auto mapping = CreateFileMappingA(file, nullptr, PAGE_READWRITE, 0, 0, "Win32ScratchMapping");
    if (!mapping) return 10;
    const auto view = static_cast<const char *>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    if (!view || memcmp(view + operation.Offset, payload, sizeof(payload))) return 11;
    CloseHandle(mapping);
    const auto reopened = OpenFileMappingW(FILE_MAP_READ, false, L"Win32ScratchMapping");
    if (!reopened || !UnmapViewOfFile(view) || !CloseHandle(reopened)) return 12;
    char read[sizeof(payload)]{};
    if (!ReadFile(file, read, sizeof(read), &bytes, &operation) || bytes != sizeof(read) ||
        memcmp(read, payload, sizeof(read))) return 13;
    CloseHandle(file);
    CloseHandle(complete);
    memcpy(path + length, "win32scratch.dat", sizeof("win32scratch.dat"));
    const auto attributes = GetFileAttributesA(path);
    if (attributes == INVALID_FILE_ATTRIBUTES || !DeleteFileA(path)) return 14;
    return 0;
}

// The shim runs critical sections, TLS, the last error and the thread ID as guest
// code, so contend them from several threads.
struct Contention {
    CRITICAL_SECTION section;
    DWORD low, high;
    volatile LONG counter, ready;
    void *condition;
    void(WINAPI *wake)(void *);
};

DWORD WINAPI contend(void *argument) {
    auto &shared = *static_cast<Contention *>(argument);
    const auto id = GetCurrentThreadId();
    if (!TlsSetValue(shared.low, reinterpret_cast<void *>(id)) ||
        !TlsSetValue(shared.high, reinterpret_cast<void *>(id ^ 0x5a5a5a5a))) return 1;
    for (unsigned i = 0; i < 20000; ++i) {
        if (i % 7 == 0) {
            while (!TryEnterCriticalSection(&shared.section)) Sleep(0);
        } else {
            EnterCriticalSection(&shared.section);
        }
        EnterCriticalSection(&shared.section);
        if (shared.section.OwningThread != reinterpret_cast<HANDLE>(id) || shared.section.RecursionCount != 2)
            return 2;
        shared.counter = shared.counter + 1;
        LeaveCriticalSection(&shared.section);
        LeaveCriticalSection(&shared.section);
        SetLastError(id + i);
        if (TlsGetValue(shared.high) != reinterpret_cast<void *>(id ^ 0x5a5a5a5a) || GetLastError() != 0) return 3;
        SetLastError(id + i);
        if (GetLastError() != id + i || TlsGetValue(shared.low) != reinterpret_cast<void *>(id)) return 4;
    }
    EnterCriticalSection(&shared.section);
    ++shared.ready;
    shared.wake(shared.condition);
    LeaveCriticalSection(&shared.section);
    return 0;
}

DWORD WINAPI tryHeld(void *section) {
    return TryEnterCriticalSection(static_cast<CRITICAL_SECTION *>(section)) ? 1 : 0;
}

int synchronization() {
    const auto kernel = GetModuleHandleA("kernel32.dll");
    const auto sleep = reinterpret_cast<BOOL(WINAPI *)(void **, CRITICAL_SECTION *, DWORD)>(
        GetProcAddress(kernel, "SleepConditionVariableCS"));
    const auto wake = reinterpret_cast<void(WINAPI *)(void *)>(GetProcAddress(kernel, "WakeConditionVariable"));
    if (!sleep || !wake) return 1;
    Contention shared{};
    void *condition = nullptr; // CONDITION_VARIABLE_INIT
    shared.condition = &condition;
    shared.wake = wake;
    InitializeCriticalSection(&shared.section);
    // One slot in the TEB array and one in the expansion array.
    shared.low = TlsAlloc();
    for (unsigned i = 0; i < 70 && (shared.high = TlsAlloc()) < 64; ++i) {}
    if (shared.low >= 64 || shared.high < 64 || shared.high == TLS_OUT_OF_INDEXES) return 2;

    EnterCriticalSection(&shared.section);
    const auto probe = CreateThread(nullptr, 0, tryHeld, &shared.section, 0, nullptr);
    DWORD acquired = 1;
    if (!probe || WaitForSingleObject(probe, 5000) != WAIT_OBJECT_0 || !GetExitCodeThread(probe, &acquired) ||
        acquired) return 3;
    CloseHandle(probe);
    HANDLE threads[4];
    for (auto &thread : threads) {
        thread = CreateThread(nullptr, 0, contend, &shared, 0, nullptr);
        if (!thread) return 4;
    }
    LeaveCriticalSection(&shared.section);
    EnterCriticalSection(&shared.section);
    while (shared.ready != 4) {
        if (!sleep(&condition, &shared.section, 20000)) return 5;
    }
    if (shared.section.OwningThread != reinterpret_cast<HANDLE>(GetCurrentThreadId()) ||
        shared.section.RecursionCount != 1) return 6;
    LeaveCriticalSection(&shared.section);
    if (WaitForMultipleObjects(4, threads, TRUE, 20000) != WAIT_OBJECT_0) return 7;
    for (auto thread : threads) {
        DWORD status = 1;
        if (!GetExitCodeThread(thread, &status) || status) return 10 + status;
        CloseHandle(thread);
    }
    if (shared.counter != 80000 || shared.section.OwningThread || shared.section.LockCount != -1) return 8;
    DeleteCriticalSection(&shared.section);
    return 0;
}

int loopback() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    const SOCKET peer = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const SOCKET source = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (peer == INVALID_SOCKET || source == INVALID_SOCKET) return 2;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(peer, reinterpret_cast<sockaddr *>(&address), sizeof(address))) return 3;
    int length = sizeof(address);
    if (getsockname(peer, reinterpret_cast<sockaddr *>(&address), &length) || !address.sin_port) return 4;
    char host[256];
    if (gethostname(host, sizeof(host)) || !host[0]) return 5;
    const char expected[] = "guest-udp";
    if (sendto(source, expected, sizeof(expected), 0, reinterpret_cast<sockaddr *>(&address), length)
        != sizeof(expected)) return 6;
    fd_set reads{};
    FD_SET(peer, &reads);
    timeval timeout{2, 0};
    if (select(0, &reads, nullptr, nullptr, &timeout) != 1 || !FD_ISSET(peer, &reads)) return 7;
    u_long pending = 0;
    if (ioctlsocket(peer, FIONREAD, &pending) || pending != sizeof(expected)) return 8;
    char message[sizeof(expected)];
    if (recvfrom(peer, message, sizeof(message), 0, reinterpret_cast<sockaddr *>(&address), &length)
        != sizeof(expected) || memcmp(message, expected, sizeof(message))) return 9;
    if (closesocket(source) || closesocket(peer) || WSACleanup()) return 10;
    return 0;
}
}

extern "C" __declspec(dllexport) int engine_probe(const char *pack, unsigned operation) {
    CommandLine()->CreateCmdLine(GetCommandLineA());
    if (!CommandLine()->FindParm("-headless-guest-test") ||
        !wcsstr(GetCommandLineW(), L"-headless-guest-test")) return 1;
    if (operation == 0) return threadPool();
    if (operation == 1) return vpk(pack);
    if (operation == 2) return loopback();
    if (operation == 4) return synchronization();
    return win32Services();
}
