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
// Guest memory, threads and exceptions then come from the system (x86b_set_system): Wine,
// started by libx86bwine (wine/x86bwine.h).
int  x86b_init(void);
void x86b_shutdown(void);
// A 4 GiB-aligned 4 GiB window, PROT_NONE, with 4 GiB of PROT_NONE guard below and above:
// JIT code forms guest addresses without wrapping them to 32 bits, so an access the guest
// meant at 0xfffffffe lands in a guard. NULL if the address space is short.
uint8_t *x86b_reserve_window(void);
// Optional, before x86b_init: use a window from x86b_reserve_window instead of reserving
// one. The bridge then never unmaps it.
int  x86b_use_window(void *base);

// ---- guest window ---------------------------------------------------------------------
uint8_t  *x86b_base(void);                                  // host address of guest 0
static inline void *x86b_host(x86b_gptr g) { return g ? (void *)(x86b_base() + g) : 0; }
x86b_gptr x86b_guest(const void *host);                     // 0 if host ptr is outside window

enum { X86B_PROT_R = 1, X86B_PROT_W = 2, X86B_PROT_X = 4 };
// Allocate pages inside the window through the system (VirtualAlloc-like). addr 0 = anywhere.
x86b_gptr x86b_map(x86b_gptr addr, size_t size, int prot);
int       x86b_protect(x86b_gptr addr, size_t size, int prot);
int       x86b_unmap(x86b_gptr addr, size_t size);
// Tell the JIT that guest code in this range changed (after writing code bytes).
void      x86b_invalidate_code(x86b_gptr addr, size_t size);

// ---- per-thread guest state -------------------------------------------------------------
typedef struct x86b_thread x86b_thread;
// Guest state for the calling host thread, created on first use by the system's thread
// callback, which leaves the thread stopped on its guest stack (TEB at the FS base).
x86b_thread *x86b_current_thread(void);
void      x86b_set_fs_base(x86b_thread *t, x86b_gptr fs_base);
x86b_gptr x86b_get_fs_base(x86b_thread *t);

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
// A guest exception that no guest handler takes reaches a boundary frame x86b_call adds to
// the thread's SEH chain and aborts the process with a report: exceptions never cross.
x86b_value x86b_call(x86b_gptr fn, const x86b_call_desc *d);
// x86b_call from host code that holds nothing the thread's end would leave held, such as a
// thread's start routine: x86b_interrupt may end the thread in the guest code it runs.
x86b_value x86b_call_interruptible(x86b_gptr fn, const x86b_call_desc *d);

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
// (stdcall/thiscall: 4*nargs; cdecl: 0), or X86B_STUB_RESUME when the handler has set
// the whole guest state itself (x86b_load_state) and the guest resumes there.
typedef uint32_t (*x86b_host_fn)(x86b_thread *t, void *ctx);
#define X86B_STUB_RESUME 0xffffffffu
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

// The thread's committed guest stack from its TEB, with high exclusive.
int x86b_stack_bounds(x86b_thread *t, x86b_gptr *low, x86b_gptr *high);
typedef struct {
    uint32_t reg[8]; // indexed by x86b_reg
    uint32_t eip, eflags;
} x86b_cpu_context;
// ABI guard (bridge runtime, X86B_ABI_GUARD). The guest filter sees each guest fault before
// the system does. It runs at a safe dispatcher boundary where x86b_call can nest; nonzero
// means resume with the edited context. Parameters use NT exception record values (e.g.
// 0/1/8 for read/write/execute access violations). The host filter sees faults in ordinary
// host code (not translated code) before the handler that preceded x86bridge; nonzero means
// it edited the ucontext so the access can be retried. The alias is a 4 GiB host reservation
// whose addresses x86b_guest also maps to guest offsets (base + g <-> g).
typedef int (*x86b_fault_hook)(x86b_thread *t, uint32_t code, const uint32_t *parameters,
                               uint32_t count, x86b_cpu_context *context);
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

// ---- the system: Wine's WoW64 layer (wine/cpu.c) ------------------------------------------
// The whole i386 state of a thread, for the WoW64 CPU area. x87 registers are kept in the
// JIT's own format and only round-trip.
typedef struct {
    uint32_t reg[8]; // indexed by x86b_reg
    uint32_t eip, eflags;
    uint16_t es, cs, ss, ds, fs, gs;
    uint16_t fcw, fsw;
    uint8_t  ftw, pad[3]; // abridged tag word
    uint32_t mxcsr;
    uint8_t  st[8][16];
    uint8_t  xmm[8][16];
    uint8_t  ymmh[8][16];
} x86b_state;
void x86b_save_state(x86b_thread *t, x86b_state *state);
void x86b_load_state(x86b_thread *t, const x86b_state *state);

typedef struct {
    // The region of same protection around a guest address: X86B_PROT_* in *prot.
    // Returns nonzero if the address is mapped.
    int       (*query)(x86b_gptr addr, x86b_gptr *base, uint64_t *size, int *prot);
    x86b_gptr (*map)(x86b_gptr addr, size_t size, int prot);
    int       (*protect)(x86b_gptr addr, size_t size, int prot);
    int       (*unmap)(x86b_gptr addr, size_t size);
    // A fault in guest code that the ABI guard did not take, as an NT exception. Returns
    // nonzero when the guest continues: the access can be retried, or the system has set
    // the thread up to dispatch the exception in guest code (x86b_load_state).
    int       (*fault)(x86b_thread *t, uint32_t code, const uint32_t *parameters, uint32_t count);
    // A host thread gets guest state (attach = 1) or exits (0). On attach the system makes
    // the thread a guest thread and leaves it stopped on its guest stack (x86b_simulate).
    void      (*thread)(x86b_thread *t, int attach);
    // The thread stopped for x86b_interrupt, with no x86b_call but x86b_call_interruptible
    // active on it: the system ends the thread. Its guest state may be lost; the function
    // does not return.
    void      (*interrupt)(x86b_thread *t);
} x86b_system;
// Once, after x86b_init; the system must outlive the core.
int  x86b_set_system(const x86b_system *system);
// Run the guest from the thread's current state until a stub handler calls x86b_stop.
void x86b_simulate(x86b_thread *t);
void x86b_stop(x86b_thread *t);
// From a signal handler on the calling thread, with its context (async-signal-safe): the
// thread's guest code stops at once, or when the host stub it is in returns, and the
// system's interrupt ends the thread. Where an x86b_call other than x86b_call_interruptible
// is active on the thread, the guest code it runs goes on, and the thread stops when the
// host code that made the call returns to guest code.
void x86b_interrupt(void *ucontext);

#ifdef __cplusplus
}
#endif
