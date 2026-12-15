/*
 * The WoW64 CPU backend over the x86bridge core: what a WoW64 CPU DLL (BTCpu*) provides,
 * for Wine's WoW64 thunks running as Unix code in the host process. Context handling and
 * the system call and Unix call gates follow FEX's WOW64 frontend
 * (Source/Windows/WOW64/Module.cpp, MIT).
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winnt.h"
#include "winternl.h"
#include "winuser.h"
#include "wine/unixlib.h"
#include "wine/embed.h"

#include "x86bridge.h"
#include "x86bwine.h"

/* dlls/wow64/syscall.c */
extern NTSTATUS WINAPI Wow64SystemServiceEx( UINT num, UINT *args );
extern void WINAPI Wow64LdrpInitialize( CONTEXT *context );
extern void WINAPI Wow64PassExceptionToGuest( EXCEPTION_POINTERS *ptrs );
extern SYSTEM_DLL_INIT_BLOCK LdrSystemDllInitBlock;
/* glue.c */
extern void x86bwine_process_init(void);

static x86b_gptr syscall_gate, unix_call_gate, ready_gate, shutdown_thread;

/* threads NtCreateThreadEx started, which run in the guest until they end (thread_start) */
static __thread BOOL guest_thread;
struct guest_thread
{
    struct guest_thread *next;
    x86b_thread *thread;
    DWORD id;
};
static struct guest_thread *guest_threads;
static pthread_mutex_t guest_threads_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t guest_threads_cond = PTHREAD_COND_INITIALIZER;
/* the guest's DLLs got their process detach (ExitProcess, or x86bwine_shutdown) */
static BOOL process_detached;
/* host threads that joined Wine on their first guest call */
static __thread BOOL attached_thread;

static inline void *host( x86b_gptr guest )
{
    return (void *)(wine_wow64_base + guest);
}

static inline x86b_gptr guest( const void *host )
{
    return (x86b_gptr)((ULONG_PTR)host - wine_wow64_base);
}

static I386_CONTEXT *cpu_area(void)
{
    void *context;
    RtlWow64GetCurrentCpuArea( NULL, &context, NULL );
    return context;
}

/* cf. FEX StoreWowContextFromState */
static void state_to_context( const x86b_state *state, I386_CONTEXT *context )
{
    XSAVE_FORMAT *xsave = (XSAVE_FORMAT *)context->ExtendedRegisters;
    unsigned int i;
    WORD tags = 0;

    context->Eax = state->reg[X86B_EAX];
    context->Ecx = state->reg[X86B_ECX];
    context->Edx = state->reg[X86B_EDX];
    context->Ebx = state->reg[X86B_EBX];
    context->Esp = state->reg[X86B_ESP];
    context->Ebp = state->reg[X86B_EBP];
    context->Esi = state->reg[X86B_ESI];
    context->Edi = state->reg[X86B_EDI];
    context->Eip = state->eip;
    context->EFlags = state->eflags;
    context->SegEs = state->es;
    context->SegCs = state->cs;
    context->SegSs = state->ss;
    context->SegDs = state->ds;
    context->SegFs = state->fs;
    context->SegGs = state->gs;

    memcpy( xsave->FloatRegisters, state->st, sizeof(state->st) );
    memcpy( xsave->XmmRegisters, state->xmm, sizeof(state->xmm) );
    xsave->ControlWord = state->fcw;
    xsave->StatusWord = state->fsw;
    xsave->TagWord = state->ftw;
    xsave->MxCsr = state->mxcsr;

    for (i = 0; i < 8; i++) if (!(state->ftw & (1 << i))) tags |= 3 << (2 * i);
    context->FloatSave.ControlWord = state->fcw;
    context->FloatSave.StatusWord = state->fsw;
    context->FloatSave.TagWord = tags;
    context->FloatSave.Cr0NpxState = state->fsw | 0xffff0000;
}

/* cf. FEX LoadStateFromWowContext */
static void context_to_state( const I386_CONTEXT *context, x86b_state *state )
{
    const XSAVE_FORMAT *xsave = (const XSAVE_FORMAT *)context->ExtendedRegisters;

    state->reg[X86B_EAX] = context->Eax;
    state->reg[X86B_ECX] = context->Ecx;
    state->reg[X86B_EDX] = context->Edx;
    state->reg[X86B_EBX] = context->Ebx;
    state->reg[X86B_ESP] = context->Esp;
    state->reg[X86B_EBP] = context->Ebp;
    state->reg[X86B_ESI] = context->Esi;
    state->reg[X86B_EDI] = context->Edi;
    state->eip = context->Eip;
    state->eflags = context->EFlags;
    state->es = context->SegEs;
    state->cs = context->SegCs;
    state->ss = context->SegSs;
    state->ds = context->SegDs;
    state->fs = context->SegFs;
    state->gs = context->SegGs;

    memcpy( state->st, xsave->FloatRegisters, sizeof(state->st) );
    memcpy( state->xmm, xsave->XmmRegisters, sizeof(state->xmm) );
    memset( state->ymmh, 0, sizeof(state->ymmh) );  /* no AVX for WoW64, as in FEX */
    state->fcw = xsave->ControlWord;
    state->fsw = xsave->StatusWord;
    state->ftw = xsave->TagWord;
    state->mxcsr = xsave->MxCsr;
}

/* The CPU area holds the thread's context while WoW64 code runs: store the guest state
 * there, as it is after the gate returns to its caller, and load it back afterwards. */
static void flush_context( x86b_thread *thread, ULONG eip, ULONG esp )
{
    x86b_state state;

    x86b_save_state( thread, &state );
    state.eip = eip;
    state.reg[X86B_ESP] = esp;
    state_to_context( &state, cpu_area() );
}

static void load_context( x86b_thread *thread )
{
    x86b_state state;

    context_to_state( cpu_area(), &state );
    x86b_load_state( thread, &state );
}

/* i386 ntdll's system call stubs call this, with [esp] their return address and their
 * caller's arguments above the caller's return address. */
static uint32_t syscall_gate_fn( x86b_thread *thread, void *user )
{
    ULONG esp = x86b_get_reg( thread, X86B_ESP );
    UINT num = x86b_get_reg( thread, X86B_EAX );
    NTSTATUS status;

    flush_context( thread, *(ULONG *)host( esp ), esp + 4 );
    status = Wow64SystemServiceEx( num, host( esp + 8 ));
    load_context( thread );
    x86b_set_reg( thread, X86B_EAX, status );
    return X86B_STUB_RESUME;
}

/* __wine_unix_call_dispatcher( unixlib_handle_t handle, unsigned int code, void *args ), stdcall */
static uint32_t unix_call_gate_fn( x86b_thread *thread, void *user )
{
    ULONG esp = x86b_get_reg( thread, X86B_ESP );
    const struct { ULONG ret; UINT64 handle; UINT code; ULONG args; } __attribute__((packed)) *frame = host( esp );
    NTSTATUS status;

    flush_context( thread, frame->ret, esp + sizeof(*frame) );
    status = ((unixlib_entry_t *)(ULONG_PTR)frame->handle)[frame->code]( ULongToPtr( frame->args ));
    load_context( thread );
    x86b_set_reg( thread, X86B_EAX, status );
    return X86B_STUB_RESUME;
}

/* The entry point a thread the host made a Wine thread starts at, after the loader's
 * thread initialization: the thread stays here, on its guest stack, for x86b_call. */
static uint32_t ready_gate_fn( x86b_thread *thread, void *user )
{
    x86b_stop( thread );
    return X86B_STUB_RESUME;
}


/***********************************************************************
 * The WoW64 CPU interface, found by dlls/wow64 with dlsym
 */

DECLSPEC_EXPORT void * WINAPI BTCpuGetBopCode(void)
{
    return host( syscall_gate );
}

DECLSPEC_EXPORT void * WINAPI __wine_get_unix_opcode(void)
{
    return host( unix_call_gate );
}

DECLSPEC_EXPORT void WINAPI BTCpuProcessInit(void)
{
}

DECLSPEC_EXPORT void WINAPI BTCpuThreadInit(void)
{
}

DECLSPEC_EXPORT NTSTATUS WINAPI BTCpuGetContext( HANDLE thread, HANDLE process, void *unknown, I386_CONTEXT *context )
{
    return RtlWow64GetThreadContext( thread, context );
}

DECLSPEC_EXPORT NTSTATUS WINAPI BTCpuSetContext( HANDLE thread, HANDLE process, void *unknown, I386_CONTEXT *context )
{
    return RtlWow64SetThreadContext( thread, context );
}

DECLSPEC_EXPORT void WINAPI BTCpuSimulate(void)
{
    x86b_thread *thread = x86b_current_thread();

    load_context( thread );
    x86b_simulate( thread );
}

DECLSPEC_EXPORT void WINAPI BTCpuStopSimulation(void)
{
    x86b_stop( x86b_current_thread() );
}

/* bits of SYSTEM_CPU_INFORMATION.ProcessorFeatureBits on x86 */
#define CPU_FEATURE_VME   0x00000005
#define CPU_FEATURE_TSC   0x00000002
#define CPU_FEATURE_CMOV  0x00000008
#define CPU_FEATURE_PGE   0x00000014
#define CPU_FEATURE_PSE   0x00000024
#define CPU_FEATURE_MTRR  0x00000040
#define CPU_FEATURE_CX8   0x00000080
#define CPU_FEATURE_MMX   0x00000100
#define CPU_FEATURE_X86   0x00000200
#define CPU_FEATURE_PAT   0x00000400
#define CPU_FEATURE_FXSR  0x00000800
#define CPU_FEATURE_SEP   0x00001000
#define CPU_FEATURE_SSE   0x00002000
#define CPU_FEATURE_3DNOW 0x00004000
#define CPU_FEATURE_SSSE3 0x00008000
#define CPU_FEATURE_SSE2  0x00010000
#define CPU_FEATURE_SSE3  0x00080000
#define CPU_FEATURE_CX128 0x00100000
#define CPU_FEATURE_PAE   0x00200000
#define CPU_FEATURE_DAZ   0x00400000
#define CPU_FEATURE_SSE41 0x01000000
#define CPU_FEATURE_SSE42 0x02000000
#define CPU_FEATURE_NX    0x20000000

/* cf. FEX Source/Windows/Common/CPUFeatures.cpp, with FEX's baseline */
static const ULONG feature_bits = CPU_FEATURE_VME | CPU_FEATURE_TSC | CPU_FEATURE_CMOV | CPU_FEATURE_PGE |
    CPU_FEATURE_PSE | CPU_FEATURE_MTRR | CPU_FEATURE_CX8 | CPU_FEATURE_MMX | CPU_FEATURE_X86 | CPU_FEATURE_PAT |
    CPU_FEATURE_FXSR | CPU_FEATURE_SEP | CPU_FEATURE_SSE | CPU_FEATURE_3DNOW | CPU_FEATURE_SSE2 | CPU_FEATURE_SSE3 |
    CPU_FEATURE_CX128 | CPU_FEATURE_NX | CPU_FEATURE_SSSE3 | CPU_FEATURE_SSE41 | CPU_FEATURE_SSE42 | CPU_FEATURE_PAE |
    CPU_FEATURE_DAZ;

DECLSPEC_EXPORT BOOLEAN WINAPI BTCpuIsProcessorFeaturePresent( UINT feature )
{
    switch (feature)
    {
    case PF_COMPARE_EXCHANGE_DOUBLE: return !!(feature_bits & CPU_FEATURE_CX8);
    case PF_MMX_INSTRUCTIONS_AVAILABLE: return !!(feature_bits & CPU_FEATURE_MMX);
    case PF_XMMI_INSTRUCTIONS_AVAILABLE: return !!(feature_bits & CPU_FEATURE_SSE);
    case PF_3DNOW_INSTRUCTIONS_AVAILABLE: return !!(feature_bits & CPU_FEATURE_3DNOW);
    case PF_RDTSC_INSTRUCTION_AVAILABLE: return !!(feature_bits & CPU_FEATURE_TSC);
    case PF_PAE_ENABLED: return !!(feature_bits & CPU_FEATURE_PAE);
    case PF_XMMI64_INSTRUCTIONS_AVAILABLE: return !!(feature_bits & CPU_FEATURE_SSE2);
    case PF_SSE3_INSTRUCTIONS_AVAILABLE: return !!(feature_bits & CPU_FEATURE_SSE3);
    case PF_SSSE3_INSTRUCTIONS_AVAILABLE: return !!(feature_bits & CPU_FEATURE_SSSE3);
    case PF_COMPARE_EXCHANGE128: return !!(feature_bits & CPU_FEATURE_CX128);
    case PF_SSE_DAZ_MODE_AVAILABLE: return !!(feature_bits & CPU_FEATURE_DAZ);
    case PF_NX_ENABLED: return !!(feature_bits & CPU_FEATURE_NX);
    case PF_FASTFAIL_AVAILABLE: return TRUE;
    case PF_SSE4_1_INSTRUCTIONS_AVAILABLE: return !!(feature_bits & CPU_FEATURE_SSE41);
    case PF_SSE4_2_INSTRUCTIONS_AVAILABLE: return !!(feature_bits & CPU_FEATURE_SSE42);
    default: return FALSE;
    }
}

DECLSPEC_EXPORT void WINAPI BTCpuUpdateProcessorInformation( SYSTEM_CPU_INFORMATION *info )
{
    info->ProcessorArchitecture = PROCESSOR_ARCHITECTURE_INTEL;
    info->ProcessorLevel = 6;
    info->ProcessorRevision = 0x0f00;
    info->ProcessorFeatureBits = feature_bits;
}

/* Code the guest changes or frees leaves the JIT's caches. */

DECLSPEC_EXPORT void WINAPI BTCpuFlushInstructionCache2( const void *addr, SIZE_T size )
{
    x86b_invalidate_code( guest( addr ), size );
}

DECLSPEC_EXPORT void WINAPI BTCpuNotifyMemoryFree( void *addr, SIZE_T size, ULONG type, BOOL is_post, NTSTATUS status )
{
    if (is_post && !status) x86b_invalidate_code( guest( addr ), size );
}

DECLSPEC_EXPORT void WINAPI BTCpuNotifyMemoryProtect( void *addr, SIZE_T size, ULONG prot, BOOL is_post, NTSTATUS status )
{
    if (is_post && !status) x86b_invalidate_code( guest( addr ), size );
}

DECLSPEC_EXPORT void WINAPI BTCpuNotifyUnmapViewOfSection( void *addr, BOOL is_post, NTSTATUS status )
{
    static __thread SIZE_T view_size;
    MEMORY_BASIC_INFORMATION info;
    char *end;

    if (!is_post)
    {
        view_size = 0;
        if (NtQueryVirtualMemory( NtCurrentProcess(), addr, MemoryBasicInformation, &info, sizeof(info), NULL ))
            return;
        for (end = info.AllocationBase;
             !NtQueryVirtualMemory( NtCurrentProcess(), end, MemoryBasicInformation, &info, sizeof(info), NULL ) &&
             info.AllocationBase == addr;
             end += info.RegionSize) ;
        view_size = end - (char *)addr;
    }
    else if (!status && view_size) x86b_invalidate_code( guest( addr ), view_size );
}


/***********************************************************************
 * The system the core runs on: Wine's virtual memory, threads and exceptions
 */

static int system_query( x86b_gptr addr, x86b_gptr *base, uint64_t *size, int *prot )
{
    MEMORY_BASIC_INFORMATION info;

    if (NtQueryVirtualMemory( NtCurrentProcess(), host( addr ), MemoryBasicInformation, &info, sizeof(info), NULL ) ||
        info.State != MEM_COMMIT)
        return 0;
    *base = guest( info.BaseAddress );
    *size = info.RegionSize;
    *prot = 0;
    if (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return 1;
    if (info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                        PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
        *prot |= X86B_PROT_R;
    if (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
        *prot |= X86B_PROT_W;
    if (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
        *prot |= X86B_PROT_X;
    return 1;
}

static ULONG page_protection( int prot )
{
    static const ULONG protections[8] =
    {
        PAGE_NOACCESS, PAGE_READONLY, PAGE_READWRITE, PAGE_READWRITE,
        PAGE_EXECUTE, PAGE_EXECUTE_READ, PAGE_EXECUTE_READWRITE, PAGE_EXECUTE_READWRITE
    };
    return protections[prot & 7];
}

static x86b_gptr system_map( x86b_gptr addr, size_t size, int prot )
{
    void *base = addr ? host( addr ) : NULL;
    SIZE_T alloc_size = size;

    /* below 2 GiB, as for any 32-bit allocation */
    if (NtAllocateVirtualMemory( NtCurrentProcess(), &base, 0x7fffffff, &alloc_size,
                                 MEM_RESERVE | MEM_COMMIT, page_protection( prot )))
        return 0;
    return guest( base );
}

static int system_protect( x86b_gptr addr, size_t size, int prot )
{
    void *base = host( addr );
    SIZE_T protect_size = size;
    ULONG old;

    return NtProtectVirtualMemory( NtCurrentProcess(), &base, &protect_size, page_protection( prot ), &old ) ? -1 : 0;
}

static int system_unmap( x86b_gptr addr, size_t size )
{
    void *base = host( addr );
    SIZE_T free_size = 0;

    if (!NtFreeVirtualMemory( NtCurrentProcess(), &base, &free_size, MEM_RELEASE )) return 0;
    base = host( addr );
    free_size = size;
    return NtFreeVirtualMemory( NtCurrentProcess(), &base, &free_size, MEM_DECOMMIT ) ? -1 : 0;
}

/* A fault in guest code: Wine may resolve it (stack guard pages, write watches), or the
 * guest's exception dispatch runs, as WoW64 would start it after a hardware exception. */
static int system_fault( x86b_thread *thread, uint32_t code, const uint32_t *parameters, uint32_t count )
{
    EXCEPTION_RECORD rec = { code };
    CONTEXT context = { 0 };
    EXCEPTION_POINTERS ptrs = { &rec, &context };
    x86b_state state;
    uint32_t i;

    x86b_save_state( thread, &state );
    rec.ExceptionAddress = ULongToPtr( state.eip );
    rec.NumberParameters = min( count, EXCEPTION_MAXIMUM_PARAMETERS );
    for (i = 0; i < rec.NumberParameters; i++) rec.ExceptionInformation[i] = parameters[i];
    if (code == STATUS_ACCESS_VIOLATION && count >= 2)
    {
        EXCEPTION_RECORD host_rec = rec;
        host_rec.ExceptionInformation[1] = (ULONG_PTR)host( parameters[1] );
        if (!__wine_embed_handle_fault( &host_rec, host( state.reg[X86B_ESP] ))) return 1;
        if (host_rec.ExceptionCode != STATUS_ACCESS_VIOLATION) rec.ExceptionCode = host_rec.ExceptionCode;
    }
    state_to_context( &state, cpu_area() );
    Wow64PassExceptionToGuest( &ptrs );
    load_context( thread );
    return 1;
}

static void system_thread( x86b_thread *thread, int attach )
{
    NTSTATUS status;

    if (!attach)
    {
        x86b_call_desc call = { X86B_STDCALL, X86B_RET_NONE };
        struct guest_thread **entry, *gone;

        pthread_mutex_lock( &guest_threads_mutex );
        for (entry = &guest_threads; *entry && (*entry)->thread != thread; entry = &(*entry)->next) ;
        if ((gone = *entry)) *entry = gone->next;
        pthread_cond_broadcast( &guest_threads_cond );
        pthread_mutex_unlock( &guest_threads_mutex );
        free( gone );
        if (!attached_thread || process_detached) return;
        /* DLL_THREAD_DETACH */
        x86b_call( shutdown_thread, &call );
        __wine_embed_detach_thread();
        attached_thread = FALSE;
        return;
    }
    if (!NtCurrentTeb())
    {
        if ((status = __wine_embed_attach_thread( host( ready_gate ), NULL )))
        {
            fprintf( stderr, "x86bwine: cannot attach thread: %08x\n", (int)status );
            abort();
        }
        attached_thread = TRUE;
    }
    x86b_set_fs_base( thread, guest( NtCurrentTeb() ) + NtCurrentTeb()->WowTebOffset );
    /* DLL_THREAD_ATTACH, then stop at the ready gate */
    if (!guest_thread) Wow64LdrpInitialize( NULL );
}

/* A thread NtCreateThreadEx started that the server ended, stopped where nothing of the
 * host's runs on it (thread_quit): its request to end itself fails and ends it, as Wine
 * ends a thread whose server connection is gone. */
static void system_interrupt( x86b_thread *thread )
{
    NtTerminateThread( NtCurrentThread(), 0 );
}

static const x86b_system wine_system =
{
    system_query, system_map, system_protect, system_unmap, system_fault, system_thread, system_interrupt
};

/* Threads the guest creates */
static void thread_start(void)
{
    struct guest_thread *entry = malloc( sizeof(*entry) );

    guest_thread = TRUE;
    entry->thread = x86b_current_thread();
    entry->id = HandleToULong( NtCurrentTeb()->ClientId.UniqueThread );
    pthread_mutex_lock( &guest_threads_mutex );
    entry->next = guest_threads;
    guest_threads = entry;
    pthread_mutex_unlock( &guest_threads_mutex );
    Wow64LdrpInitialize( NULL );
}

/* The server ended a thread thread_start runs while it was running: its SIGQUIT handler. */
static void thread_quit( void *sigcontext )
{
    x86b_interrupt( sigcontext );
}

/* UTF-8 copy of a counted UTF-16 string */
static char *utf8( const UNICODE_STRING *str )
{
    const WCHAR *src = str ? str->Buffer : NULL;
    size_t len = src ? str->Length / sizeof(WCHAR) : 0, pos = 0;
    char *out = malloc( len * 3 + 1 );

    for (size_t i = 0; out && i < len; i++)
    {
        unsigned int ch = src[i];

        if (ch >= 0xd800 && ch < 0xdc00 && i + 1 < len && src[i + 1] >= 0xdc00 && src[i + 1] < 0xe000)
            ch = 0x10000 + ((ch - 0xd800) << 10) + (src[++i] - 0xdc00);
        else if (ch >= 0xd800 && ch < 0xe000) ch = 0xfffd;
        if (ch < 0x80) out[pos++] = ch;
        else if (ch < 0x800)
        {
            out[pos++] = 0xc0 | (ch >> 6);
            out[pos++] = 0x80 | (ch & 0x3f);
        }
        else if (ch < 0x10000)
        {
            out[pos++] = 0xe0 | (ch >> 12);
            out[pos++] = 0x80 | ((ch >> 6) & 0x3f);
            out[pos++] = 0x80 | (ch & 0x3f);
        }
        else
        {
            out[pos++] = 0xf0 | (ch >> 18);
            out[pos++] = 0x80 | ((ch >> 12) & 0x3f);
            out[pos++] = 0x80 | ((ch >> 6) & 0x3f);
            out[pos++] = 0x80 | (ch & 0x3f);
        }
    }
    if (out) out[pos] = 0;
    return out;
}

static x86bwine_message_box_fn message_box;

/* A message box of the guest (user32 raises it as a hard error, as the window station is
 * invisible): the host shows it. */
static NTSTATUS hard_error( NTSTATUS status, ULONG count, ULONG params_mask, void **params,
                            HARDERROR_RESPONSE_OPTION option, HARDERROR_RESPONSE *response )
{
    static const HARDERROR_RESPONSE responses[] =
    {
        [IDOK] = ResponseOk, [IDCANCEL] = ResponseCancel, [IDABORT] = ResponseAbort,
        [IDRETRY] = ResponseRetry, [IDIGNORE] = ResponseIgnore, [IDYES] = ResponseYes,
        [IDNO] = ResponseNo, [IDTRYAGAIN] = ResponseTryAgain, [IDCONTINUE] = ResponseContinue,
    };
    char *text, *caption;
    int id;

    if (status != STATUS_SERVICE_NOTIFICATION || count < 3 || (params_mask & 3) != 3 || !message_box)
        return STATUS_NOT_IMPLEMENTED;
    text = utf8( params[0] );
    caption = utf8( params[1] );
    id = message_box( text ? text : "", caption ? caption : "", (ULONG_PTR)params[2] );
    free( text );
    free( caption );
    if (response) *response = id > 0 && id < ARRAY_SIZE(responses) ? responses[id] : ResponseNotHandled;
    return STATUS_SUCCESS;
}

static struct wine_embed_ops embed_ops = { thread_start, thread_quit, NULL, hard_error };

/* Wait up to the given time for the guest thread with this id to end, or with id 0 for all
 * of them but the calling one. Returns how many are left. */
static unsigned int wait_guest_threads( DWORD id, time_t seconds )
{
    x86b_thread *self = id ? NULL : x86b_current_thread();
    struct timespec deadline;
    struct guest_thread *entry;
    unsigned int left;

    clock_gettime( CLOCK_REALTIME, &deadline );
    deadline.tv_sec += seconds;
    pthread_mutex_lock( &guest_threads_mutex );
    for (;;)
    {
        left = 0;
        for (entry = guest_threads; entry; entry = entry->next)
            if (id ? entry->id == id : entry->thread != self) left++;
        if (!left || pthread_cond_timedwait( &guest_threads_cond, &guest_threads_mutex, &deadline ) == ETIMEDOUT)
            break;
    }
    pthread_mutex_unlock( &guest_threads_mutex );
    return left;
}

/* NtTerminateThread from the guest, before it runs. The server signals a thread's handle
 * when it ends the thread, while a running one stops only when its SIGQUIT arrives
 * (thread_quit). On Windows the handle is signaled once the thread has stopped: another
 * thread NtCreateThreadEx started has stopped when the call returns, unless the call into
 * the host it is in takes longer. */
DECLSPEC_EXPORT void WINAPI BTCpuThreadTerm( HANDLE handle, LONG exit_code )
{
    THREAD_BASIC_INFORMATION info;
    struct guest_thread *entry;
    DWORD id;

    if (NtQueryInformationThread( handle, ThreadBasicInformation, &info, sizeof(info), NULL )) return;
    id = HandleToULong( info.ClientId.UniqueThread );
    if (id == HandleToULong( NtCurrentTeb()->ClientId.UniqueThread )) return;
    pthread_mutex_lock( &guest_threads_mutex );
    for (entry = guest_threads; entry && entry->id != id; entry = entry->next) ;
    pthread_mutex_unlock( &guest_threads_mutex );
    if (!entry || NtTerminateThread( handle, exit_code )) return;
    wait_guest_threads( id, 1 );
}

/* End the threads the guest created, as ExitProcess does before the DLLs' process detach:
 * each ends at once, or when the call into the host it is in returns (thread_quit). The
 * host's threads keep running. */
static void stop_guest_threads(void)
{
    x86b_thread *self = x86b_current_thread();
    struct guest_thread *entry;
    unsigned int count = 0, left;
    DWORD ids[256];

    pthread_mutex_lock( &guest_threads_mutex );
    for (entry = guest_threads; entry && count < ARRAY_SIZE(ids); entry = entry->next)
        if (entry->thread != self) ids[count++] = entry->id;
    pthread_mutex_unlock( &guest_threads_mutex );

    for (unsigned int i = 0; i < count; i++)
    {
        OBJECT_ATTRIBUTES attr = { sizeof(attr) };
        CLIENT_ID cid = { 0, ULongToHandle( ids[i] ) };
        HANDLE handle;

        if (NtOpenThread( &handle, THREAD_TERMINATE, &attr, &cid )) continue;
        NtTerminateThread( handle, 0 );
        NtClose( handle );
    }

    if ((left = wait_guest_threads( 0, 3 )))
        fprintf( stderr, "x86bwine: %u of %u guest threads still running at process detach\n", left, count );
}

/* NtTerminateProcess( 0, status ): the start of ExitProcess */
DECLSPEC_EXPORT void WINAPI BTCpuProcessTerm( HANDLE handle, BOOL after, ULONG status )
{
    if (handle || after) return;
    process_detached = TRUE;
    stop_guest_threads();
}

DECLSPEC_EXPORT int x86bwine_shutdown(void)
{
    x86b_call_desc call = { X86B_STDCALL, X86B_RET_NONE };
    x86b_gptr shutdown_process;
    unsigned int count = 0;
    struct guest_thread *entry;

    if (process_detached) return 0;
    process_detached = TRUE;
    pthread_mutex_lock( &guest_threads_mutex );
    for (entry = guest_threads; entry; entry = entry->next) count++;
    pthread_mutex_unlock( &guest_threads_mutex );
    stop_guest_threads();
    shutdown_process = guest( RtlFindExportedRoutineByName(
        (HMODULE)(ULONG_PTR)LdrSystemDllInitBlock.ntdll_handle, "LdrShutdownProcess" ));
    if (!shutdown_process) return -1;
    x86b_call( shutdown_process, &call );
    return count;
}

DECLSPEC_EXPORT int x86bwine_start( int argc, char *argv[], const char *image_name, x86bwine_message_box_fn box )
{
    NTSTATUS status;
    HMODULE ntdll;

    embed_ops.image_name = image_name ? strdup( image_name ) : NULL;
    message_box = box;
    if ((status = __wine_embed_init( x86b_base(), &embed_ops, argc, argv )))
    {
        fprintf( stderr, "x86bwine: cannot start Wine: %08x\n", (int)status );
        return -1;
    }
    x86bwine_process_init();
    if (x86b_set_system( &wine_system )) return -1;
    syscall_gate = x86b_make_host_stub( syscall_gate_fn, NULL, "system call" );
    unix_call_gate = x86b_make_host_stub( unix_call_gate_fn, NULL, "Unix call" );
    ready_gate = x86b_make_host_stub( ready_gate_fn, NULL, "thread ready" );
    if (!syscall_gate || !unix_call_gate || !ready_gate) return -1;
    ntdll = (HMODULE)(ULONG_PTR)LdrSystemDllInitBlock.ntdll_handle;
    shutdown_thread = guest( RtlFindExportedRoutineByName( ntdll, "LdrShutdownThread" ));

    /* The first thread runs the process initialization, then stops at the ready gate
     * instead of running the main image. */
    cpu_area()->Eax = ready_gate;
    x86b_current_thread();
    return 0;
}

DECLSPEC_EXPORT x86b_gptr x86bwine_ntdll(void)
{
    return guest( (void *)(ULONG_PTR)LdrSystemDllInitBlock.ntdll_handle );
}

DECLSPEC_EXPORT const char *x86bwine_directory(void)
{
    static char *directory;
    Dl_info info;
    char *path, *slash;

    if (directory || !dladdr( (void *)x86bwine_directory, &info ) || !info.dli_fname) return directory;
    if ((path = realpath( info.dli_fname, NULL )) && (slash = strrchr( path, '/' )))
    {
        *slash = 0;
        directory = path;
    }
    else free( path );
    return directory;
}
