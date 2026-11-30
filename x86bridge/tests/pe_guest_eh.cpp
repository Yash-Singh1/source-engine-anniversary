#include <windows.h>

#if defined(THROW_DLL)
struct Cleanup {
    volatile int *value;
    ~Cleanup() { *value = *value * 10 + 1; }
};

extern "C" __declspec(dllexport) void throw_integer(volatile int *value) {
    Cleanup cleanup{value};
    throw 42;
}
#else
extern "C" __declspec(dllimport) void throw_integer(volatile int *);
struct Cleanup {
    volatile int *value;
    ~Cleanup() { *value = *value * 10 + 2; }
};

__declspec(noinline) static void cross_frame(volatile int *value) {
    Cleanup cleanup{value};
    throw_integer(value);
}

extern "C" __declspec(dllexport) int exception_probe() {
    volatile int cleanup = 0;
    try {
        cross_frame(&cleanup);
    } catch (double) {
        return -1;
    } catch (int value) {
        return value * 100 + cleanup;
    }
    return 0;
}
extern "C" __declspec(dllexport) int rethrow_probe() {
    volatile int cleanup = 0;
    try {
        try {
            cross_frame(&cleanup);
        } catch (...) {
            cleanup = cleanup * 10 + 3;
            throw;
        }
    } catch (const int &value) {
        return value * 1000 + cleanup;
    }
    return 0;
}

static LONG CALLBACK vectored(EXCEPTION_POINTERS *exception) {
    if (exception->ExceptionRecord->ExceptionCode != 0xe0421234) return EXCEPTION_CONTINUE_SEARCH;
    exception->ContextRecord->Eax = 77;
    return EXCEPTION_CONTINUE_EXECUTION;
}

extern "C" __declspec(dllexport) int vectored_probe() {
    const auto handle = AddVectoredExceptionHandler(1, vectored);
    if (!handle) return 1;
    RaiseException(0xe0421234, 0, 0, nullptr);
    return RemoveVectoredExceptionHandler(handle) == 1 ? 77 : 2;
}
#endif
