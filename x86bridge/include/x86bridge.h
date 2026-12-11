// x86bridge core API: run i386 guest code (Windows mod DLLs) inside the native arm64
// process via FEXCore. Contract shared by core/, pe/ and bridge/. See ../DESIGN.md.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t x86b_gptr; // guest (32-bit) address; host address = x86b_host(g)

// ---- lifetime -----------------------------------------------------------------------
// Reserve the 4 GiB guest window and start FEXCore in 32-bit mode. Returns 0 on success.
int  x86b_init(void);
void x86b_shutdown(void);
// Optional, before x86b_init: use a 4 GiB window the host process already reserved
// (4 GiB aligned, PROT_NONE apart from ranges later passed to x86b_claim) instead of
// reserving one. The bridge then never unmaps it. The native engine's tier0 owns it.
int  x86b_use_window(void *base);

// ---- guest window ---------------------------------------------------------------------
uint8_t  *x86b_base(void);                                  // host address of guest 0
static inline void *x86b_host(x86b_gptr g) { return g ? (void *)(x86b_base() + g) : 0; }
x86b_gptr x86b_guest(const void *host);                     // 0 if host ptr is outside window

enum { X86B_PROT_R = 1, X86B_PROT_W = 2, X86B_PROT_X = 4 };
// Allocate pages inside the window (VirtualAlloc-like). addr 0 = anywhere.
// Size/addr in bytes, guest 4 KiB granularity accepted; host rounds to 16 KiB.
x86b_gptr x86b_map(x86b_gptr addr, size_t size, int prot);
int       x86b_protect(x86b_gptr addr, size_t size, int prot);
int       x86b_unmap(x86b_gptr addr, size_t size);
// Record a range the host already mapped inside the window (with the given
// protection) as in use, without touching its memory. x86b_map never returns it.
int       x86b_claim(x86b_gptr addr, size_t size, int prot);
// Tell the JIT that guest code in this range changed (after writing code bytes).
void      x86b_invalidate_code(x86b_gptr addr, size_t size);

// ---- per-thread guest state -------------------------------------------------------------
typedef struct x86b_thread x86b_thread;
// Guest state for the calling host thread, created on first use (guest stack in window).
x86b_thread *x86b_current_thread(void);
// Hooks pe/ installs: called when a host thread first gets guest state / exits, so it can
// build the TEB, set FS base, and send DLL_THREAD_ATTACH/DETACH.
typedef void (*x86b_thread_hook)(x86b_thread *t, int attach);
void      x86b_set_thread_hook(x86b_thread_hook hook);
void      x86b_set_fs_base(x86b_thread *t, x86b_gptr fs_base);
x86b_gptr x86b_get_fs_base(x86b_thread *t);
void     *x86b_thread_user(x86b_thread *t);              // pe/'s per-thread slot
void      x86b_set_thread_user(x86b_thread *t, void *p);

// ---- guest registers (valid inside a host handler / after a call) -----------------------
typedef enum { X86B_EAX, X86B_ECX, X86B_EDX, X86B_EBX, X86B_ESP, X86B_EBP, X86B_ESI, X86B_EDI } x86b_reg;
uint32_t x86b_get_reg(x86b_thread *t, x86b_reg r);
void     x86b_set_reg(x86b_thread *t, x86b_reg r, uint32_t v);
// x87 top of stack, for float/double returns (pushes onto the guest FPU stack).
void     x86b_set_st0(x86b_thread *t, double v);
double   x86b_get_st0(x86b_thread *t);     // and pops it

// ---- host -> guest calls ----------------------------------------------------------------
typedef enum { X86B_CDECL, X86B_STDCALL, X86B_THISCALL, X86B_FASTCALL } x86b_conv;
typedef enum { X86B_RET_NONE, X86B_RET_U32, X86B_RET_U64, X86B_RET_FLOAT, X86B_RET_DOUBLE } x86b_ret;
typedef struct {
	x86b_conv conv;
	x86b_ret  ret;
	uint32_t  this_ptr;     // THISCALL: ECX
	uint32_t  fast_ecx, fast_edx; // FASTCALL
	const uint32_t *args;   // stack args, already in guest layout (dwords, left to right)
	uint32_t  nargs;        // number of dwords
} x86b_call_desc;
typedef union { uint32_t u32; uint64_t u64; float f; double d; } x86b_value;
// Run guest function `fn` on the calling thread; nests correctly inside host handlers.
// Guest faults that the guest itself does not handle abort the process with a report.
x86b_value x86b_call(x86b_gptr fn, const x86b_call_desc *d);

// Called on the calling thread when control passes between host and guest code: to_guest = 1
// before guest code starts or resumes, 0 when it stops. call = 1 when an x86b_call begins or
// its guest function returns, 0 when a synced host stub (x86b_make_synced_stub) is entered or
// returns.
// depth is the number of x86b_calls active on the thread (1 for the outermost); function is
// the called guest function for call transitions, 0 for stubs. The bridge
// brings records it keeps in both layouts up to date here; the hook must be cheap.
typedef void (*x86b_transition_fn)(int to_guest, int call, unsigned depth, x86b_gptr function);
void x86b_set_transition_hook(x86b_transition_fn fn);

// ---- guest -> host stubs ----------------------------------------------------------------
// handler runs on the calling host thread with the guest suspended at the stub. Read args
// with x86b_arg(t, i) (i-th dword above the return address). Set the return value with
// x86b_set_reg/x86b_set_st0. Return the number of argument BYTES the callee pops
// (stdcall/thiscall: 4*nargs; cdecl: 0).
typedef uint32_t (*x86b_host_fn)(x86b_thread *t, void *ctx);
x86b_gptr x86b_make_host_stub(x86b_host_fn fn, void *ctx, const char *debug_name);
// A stub whose entry and return are transitions (x86b_set_transition_hook): the bridge's
// interface adapters. Plain stubs (the Win32 shim) run without them.
x86b_gptr x86b_make_synced_stub(x86b_host_fn fn, void *ctx, const char *debug_name);
uint32_t  x86b_arg(x86b_thread *t, uint32_t index);

// ---- diagnostics -------------------------------------------------------------------------
typedef void (*x86b_log_fn)(const char *msg);
void x86b_set_log(x86b_log_fn fn);
// Optional symbolizer pe/ provides so crash reports show "server.dll+0x1234".
typedef int (*x86b_symbolize_fn)(x86b_gptr addr, char *out, size_t outlen);
void x86b_set_symbolizer(x86b_symbolize_fn fn);
// Name a guest address ("server.dll+0x1234") through the installed symbolizer.
// Returns nonzero on success.
int  x86b_symbolize(x86b_gptr addr, char *out, size_t outlen);

// Fault reports also go to a file, for games started without a terminal (from Steam).
// x86b_set_crash_log names the file (NULL: none); x86b_set_crash_log_for picks
// ~/Library/Logs/x86bridge/<game>-<date>-<time>-<pid>.log (X86B_CRASH_LOG_DIR: another
// folder) and deletes all but the newest reports there. The file is created when the first
// report starts: x86b_crash_report() opens it, and from then on every x86bridge log line
// is also written there. Starting a report and writing to it are async-signal-safe.
void x86b_set_crash_log(const char *path);
int  x86b_set_crash_log_for(const char *game);
void x86b_crash_report(void);
int  x86b_crash_log_fd(void);                            // -1 until a report starts
void x86b_crash_log_text(const char *text, size_t size);
void x86b_crash_log_line(const char *line);              // as "x86bridge: <line>\n"

// Optional PE integration. Stack limits are guest addresses, with high exclusive.
// PE can omit these entry points when using a core without exception dispatch.
int x86b_stack_bounds(x86b_thread *t, x86b_gptr *low, x86b_gptr *high);
typedef struct {
    uint32_t reg[8]; // indexed by x86b_reg
    uint32_t eip, eflags;
} x86b_cpu_context;
// Fault callback runs at a safe dispatcher boundary where x86b_call can nest.
// Return nonzero to resume with the edited context. Parameters use NT exception
// record values (e.g. 0/1/8 for read/write/execute access violations).
typedef int (*x86b_fault_hook)(x86b_thread *t, uint32_t code, const uint32_t *parameters,
                               uint32_t count, x86b_cpu_context *context);
void x86b_set_fault_hook(x86b_fault_hook hook);
// ABI guard (bridge runtime, X86B_ABI_GUARD). The guest filter sees each guest fault before
// the fault hook (same contract). The host filter sees faults in ordinary host code (not
// translated code) before the handler that preceded x86bridge; nonzero means it edited the
// ucontext so the access can be retried. The alias is a 4 GiB host reservation whose
// addresses x86b_guest also maps to guest offsets (base + g <-> g).
void x86b_set_guest_fault_filter(x86b_fault_hook filter);
typedef int (*x86b_host_fault_filter)(int signal, void *siginfo, void *ucontext);
void x86b_set_host_fault_filter(x86b_host_fault_filter filter);
// Host fault reports name what each register value is through this (the bridge runtime: host
// proxies live, buried or freed, guest objects and their class). Returns nonzero when it wrote
// a description. Runs in the signal handler: it must not block.
typedef int (*x86b_fault_describer)(uint64_t value, char *out, size_t outlen);
void x86b_set_fault_describer(x86b_fault_describer fn);
void x86b_set_guest_alias(const void *base);
// Snapshot at the current guest instruction. Inside a host stub ESP points at
// the caller's return address. Resume overrides the stub's normal return.
void x86b_get_context(x86b_thread *t, x86b_cpu_context *context);
void x86b_resume(x86b_thread *t, const x86b_cpu_context *context);

#ifdef __cplusplus
}
#endif
