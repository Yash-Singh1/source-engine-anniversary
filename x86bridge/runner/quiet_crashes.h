// A crashing process can raise a macOS "quit unexpectedly" dialog, which takes
// focus. Unattended runs end with a stack trace and an exit status instead.
#pragma once
#include <execinfo.h>
#include <initializer_list>
#include <mach/mach.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

namespace x86bridge {

inline void quietCrashHandler(int signal) {
    constexpr char text[] = "fatal host signal, stack follows\n";
    (void)write(STDERR_FILENO, text, sizeof(text) - 1);
    void *frames[64];
    backtrace_symbols_fd(frames, backtrace(frames, 64), STDERR_FILENO);
    _exit(128 + signal);
}

// Call before x86b_init: the core keeps these handlers for faults in host code.
inline void quietCrashes() {
    // Without a crash exception port the kernel's own terminations make no report.
    task_set_exception_ports(mach_task_self(), EXC_MASK_CRASH | EXC_MASK_CORPSE_NOTIFY, MACH_PORT_NULL,
                             EXCEPTION_DEFAULT, THREAD_STATE_NONE);
    struct sigaction action {};
    action.sa_handler = quietCrashHandler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_ONSTACK;
    for (const int signal : {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGSYS})
        sigaction(signal, &action, nullptr);
}

} // namespace x86bridge
