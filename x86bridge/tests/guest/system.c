/* system.dll: Win32 services a mod uses, called from wine_tests.cpp. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <string.h>

__declspec(dllexport) DWORD tick(void)
{
    return GetTickCount();
}

/* The bytes read, or minus the Win32 error. */
__declspec(dllexport) int read_file(const char *path, char *buffer, int size)
{
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD got = 0;
    BOOL ok;

    if (file == INVALID_HANDLE_VALUE) return -(int)GetLastError();
    ok = ReadFile(file, buffer, size, &got, NULL);
    CloseHandle(file);
    return ok ? (int)got : -(int)GetLastError();
}

static DWORD WINAPI twice(void *arg)
{
    Sleep(1);
    return *(DWORD *)arg * 2;
}

/* Four threads, each returning twice its value: the sum, or a negative step. */
__declspec(dllexport) int threads(int value)
{
    HANDLE handles[4];
    DWORD values[4], code, sum = 0;
    int i;

    for (i = 0; i < 4; i++)
    {
        values[i] = value + i;
        if (!(handles[i] = CreateThread(NULL, 0, twice, &values[i], 0, NULL))) return -1;
    }
    if (WaitForMultipleObjects(4, handles, TRUE, 10000) != WAIT_OBJECT_0) return -2;
    for (i = 0; i < 4; i++)
    {
        if (!GetExitCodeThread(handles[i], &code)) return -3;
        sum += code;
        CloseHandle(handles[i]);
    }
    return sum;
}

/* TerminateThread on threads running their own code, blocked in a wait, and sleeping
 * (non-alertable Sleep, which waits without the server): each has stopped when
 * TerminateThread returns (the bridge waits a second for one that has not), and its handle
 * is signaled with the exit code. Returns 1, or a negative step. */
static volatile LONG terminate_spins;

static DWORD WINAPI terminate_spinning(void *arg)
{
    for (;;) terminate_spins++;
    return 0;
}

static DWORD WINAPI terminate_waiting(void *event)
{
    WaitForSingleObject(event, INFINITE);
    return 0;
}

static DWORD WINAPI terminate_sleeping(void *time)
{
    Sleep((DWORD)(ULONG_PTR)time);
    return 0;
}

static int terminate_one(LPTHREAD_START_ROUTINE start, void *arg, DWORD code, int step)
{
    HANDLE thread = CreateThread(NULL, 0, start, arg, 0, NULL);
    DWORD exit_code = 0, time;

    if (!thread) return step;
    if (start == terminate_spinning) while (!terminate_spins) Sleep(1);
    else Sleep(50);
    time = GetTickCount();
    if (!TerminateThread(thread, code)) return step - 1;
    if (GetTickCount() - time > 500) return step - 2;
    if (WaitForSingleObject(thread, 5000) != WAIT_OBJECT_0) return step - 3;
    if (!GetExitCodeThread(thread, &exit_code) || exit_code != code) return step - 4;
    CloseHandle(thread);
    return 1;
}

__declspec(dllexport) int terminate_threads(void)
{
    HANDLE event = CreateEventA(NULL, TRUE, FALSE, NULL);
    LONG spins;
    int result;

    if ((result = terminate_one(terminate_spinning, NULL, 0x5eed, -10)) != 1) return result;
    spins = terminate_spins;
    Sleep(50);
    if (terminate_spins != spins) return -20;
    if ((result = terminate_one(terminate_waiting, event, 0xe7e47, -30)) != 1) return result;
    if ((result = terminate_one(terminate_sleeping, (void *)INFINITE, 0x51ee9, -40)) != 1) return result;
    if ((result = terminate_one(terminate_sleeping, (void *)600000, 0x10e9, -50)) != 1) return result;
    CloseHandle(event);
    return 1;
}

/* A UDP datagram to itself on the loopback interface: 1, or a negative step. */
__declspec(dllexport) int udp_loopback(void)
{
    struct sockaddr_in address = { AF_INET };
    int length = sizeof(address), result = 1;
    char buffer[8];
    WSADATA data;
    SOCKET s;

    if (WSAStartup(MAKEWORD(2, 2), &data)) return -1;
    if ((s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)) == INVALID_SOCKET) result = -2;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (result > 0 && bind(s, (struct sockaddr *)&address, sizeof(address))) result = -3;
    if (result > 0 && getsockname(s, (struct sockaddr *)&address, &length)) result = -4;
    if (result > 0 && sendto(s, "ping", 4, 0, (struct sockaddr *)&address, length) != 4) result = -5;
    if (result > 0 && (recv(s, buffer, sizeof(buffer), 0) != 4 || memcmp(buffer, "ping", 4))) result = -6;
    if (s != INVALID_SOCKET) closesocket(s);
    WSACleanup();
    return result;
}

/* A TCP connection to itself on the loopback interface, and getaddrinfo as fmod uses it:
 * 1, or a negative step. */
__declspec(dllexport) int tcp_loopback(void)
{
    struct sockaddr_in address = { AF_INET };
    struct addrinfo hints = { 0 }, *info = NULL;
    int length = sizeof(address), result = 1;
    SOCKET listener, client = INVALID_SOCKET, server = INVALID_SOCKET;
    char buffer[8];
    WSADATA data;

    if (WSAStartup(MAKEWORD(2, 2), &data)) return -1;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo("localhost", "80", &hints, &info) || !info) result = -2;
    else freeaddrinfo(info);
    if ((listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == INVALID_SOCKET) result = -3;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (result > 0 && (bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 1)))
        result = -4;
    if (result > 0 && getsockname(listener, (struct sockaddr *)&address, &length)) result = -5;
    if (result > 0 && ((client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == INVALID_SOCKET ||
                       connect(client, (struct sockaddr *)&address, length)))
        result = -6;
    if (result > 0 && (server = accept(listener, NULL, NULL)) == INVALID_SOCKET) result = -7;
    if (result > 0 && send(client, "pong", 4, 0) != 4) result = -8;
    if (result > 0 && (recv(server, buffer, sizeof(buffer), 0) != 4 || memcmp(buffer, "pong", 4))) result = -9;
    if (server != INVALID_SOCKET) closesocket(server);
    if (client != INVALID_SOCKET) closesocket(client);
    if (listener != INVALID_SOCKET) closesocket(listener);
    WSACleanup();
    return result;
}

/* GetModuleFileNameA(NULL) into buffer: its length. */
__declspec(dllexport) DWORD module_name(char *buffer, DWORD size)
{
    return GetModuleFileNameA(NULL, buffer, size);
}

/* The process's window station into buffer; 1 if the desktop window exists and no window
 * of the engine's class does (the engine's window is the host's), else a negative step. */
__declspec(dllexport) int window_station(char *buffer, DWORD size)
{
    if (!GetUserObjectInformationA(GetProcessWindowStation(), UOI_NAME, buffer, size, NULL)) return -1;
    if (!GetDesktopWindow()) return -2;
    if (FindWindowA("Valve001", NULL)) return -3;
    return 1;
}

__declspec(dllexport) int message_box(void)
{
    /* "Grüße" */
    static const WCHAR text[] = { 'G','r',0xfc,0xdf,'e',0 };
    return MessageBoxA(NULL, "Engine error", "Mod", MB_YESNO | MB_ICONERROR | MB_DEFBUTTON2) * 100
           + MessageBoxW(NULL, text, NULL, MB_OK);
}

/* tier0's CWorkerThread as SDK 2013 mods subclass it (CAchievementSaveThread): the worker
   doubles each call's parameter until a call of 0, which it answers with 1. Returns the sum of
   the replies, or a negative step. */
typedef struct { void **vtable; char state[252]; } worker_thread;
typedef void *(__thiscall *worker_fn)(worker_thread *);
typedef int (__thiscall *call_fn)(worker_thread *, unsigned, unsigned, int, void *);
typedef int (__thiscall *wait_fn)(worker_thread *, unsigned *);
typedef void (__thiscall *reply_fn)(worker_thread *, unsigned);
typedef int (__thiscall *start_fn)(worker_thread *, unsigned);
typedef int (__thiscall *peek_fn)(worker_thread *, unsigned *, void **);
static wait_fn wait_for_call;
static reply_fn reply;

static unsigned __thiscall worker_run(worker_thread *self)
{
    unsigned call;
    while (wait_for_call(self, &call)) {
        reply(self, call ? call * 2 : 1);
        if (!call) break;
    }
    return 0;
}

__declspec(dllexport) int worker_channel(void)
{
    HMODULE tier0 = GetModuleHandleA("tier0.dll");
    worker_fn create = (worker_fn)GetProcAddress(tier0, "??0CWorkerThread@@QAE@XZ");
    worker_fn destroy = (worker_fn)GetProcAddress(tier0, "??1CWorkerThread@@UAE@XZ");
    start_fn start = (start_fn)GetProcAddress(tier0, "?Start@CThread@@UAE_NI@Z");
    call_fn call_worker = (call_fn)GetProcAddress(tier0, "?CallWorker@CWorkerThread@@QAEHII_NPAVCFunctor@@@Z");
    peek_fn peek = (peek_fn)GetProcAddress(tier0, "?PeekCall@CWorkerThread@@QAE_NPAIPAPAVCFunctor@@@Z");
    static void *vtable[8];
    static worker_thread worker;
    int total;
    wait_for_call = (wait_fn)GetProcAddress(tier0, "?WaitForCall@CWorkerThread@@QAE_NPAI@Z");
    reply = (reply_fn)GetProcAddress(tier0, "?Reply@CWorkerThread@@QAEXI@Z");
    if (!create || !destroy || !start || !call_worker || !peek || !wait_for_call || !reply) return -1;
    create(&worker);
    memcpy(vtable, worker.vtable, sizeof(vtable));
    vtable[3] = (void *)worker_run;
    worker.vtable = vtable;
    if (peek(&worker, NULL, NULL)) return -2;
    if (call_worker(&worker, 21, INFINITE, 1, NULL) != -1) return -3; /* not started: WTCR_FAIL */
    if (!start(&worker, 0)) return -4;
    total = call_worker(&worker, 21, INFINITE, 1, NULL);
    total += call_worker(&worker, 100, INFINITE, 1, NULL);
    total += call_worker(&worker, 0, INFINITE, 1, NULL);
    destroy(&worker);
    return total;
}

/* tier0's CThread::Stop and Terminate as the SDK 2013 Shader Editor's thread pool uses them:
   a thread that stops itself ends with Stop's code and runs no further; a busy thread that
   another thread stops (a no-op) and terminates has ended when Terminate returns.
   Returns 1, or a negative step. */
typedef void (__thiscall *stop_fn)(worker_thread *, int);
typedef int (__thiscall *terminate_fn)(worker_thread *, int);
typedef HANDLE (__thiscall *handle_fn)(worker_thread *);
static stop_fn thread_stop_fn;
static volatile LONG stop_passed, busy_spins;

static unsigned __thiscall stopping_run(worker_thread *self)
{
    thread_stop_fn(self, 7);
    stop_passed = 1;
    return 0;
}

static unsigned __thiscall spinning_run(worker_thread *self)
{
    for (;;) InterlockedIncrement(&busy_spins);
    return 0;
}

__declspec(dllexport) int thread_stop(void)
{
    HMODULE tier0 = GetModuleHandleA("tier0.dll");
    worker_fn create = (worker_fn)GetProcAddress(tier0, "??0CThread@@QAE@XZ");
    worker_fn destroy = (worker_fn)GetProcAddress(tier0, "??1CThread@@UAE@XZ");
    start_fn start = (start_fn)GetProcAddress(tier0, "?Start@CThread@@UAE_NI@Z");
    terminate_fn terminate = (terminate_fn)GetProcAddress(tier0, "?Terminate@CThread@@QAE_NH@Z");
    handle_fn handle_of = (handle_fn)GetProcAddress(tier0, "?GetThreadHandle@CThread@@QAEPAXXZ");
    static void *stopping_vtable[8], *spinning_vtable[8];
    static worker_thread stopping, spinning;
    DWORD code = 0;
    LONG count;
    thread_stop_fn = (stop_fn)GetProcAddress(tier0, "?Stop@CThread@@QAEXH@Z");
    if (!create || !destroy || !start || !terminate || !handle_of || !thread_stop_fn) return -1;
    create(&stopping);
    memcpy(stopping_vtable, stopping.vtable, sizeof(stopping_vtable));
    stopping_vtable[3] = (void *)stopping_run;
    stopping.vtable = stopping_vtable;
    if (!start(&stopping, 0)) return -2;
    if (WaitForSingleObject(handle_of(&stopping), 5000) != WAIT_OBJECT_0) return -3;
    if (!GetExitCodeThread(handle_of(&stopping), &code) || code != 7 || stop_passed) return -4;
    destroy(&stopping);
    create(&spinning);
    memcpy(spinning_vtable, spinning.vtable, sizeof(spinning_vtable));
    spinning_vtable[3] = (void *)spinning_run;
    spinning.vtable = spinning_vtable;
    if (!start(&spinning, 0)) return -5;
    while (!busy_spins) Sleep(1);
    thread_stop_fn(&spinning, 0);
    if (!terminate(&spinning, 0)) return -6;
    count = busy_spins;
    Sleep(50);
    if (busy_spins != count) return -7;
    destroy(&spinning);
    return 1;
}

/* tier0's CThreadMutex as the SDK's Win32 headers use it: the exports for construction,
   Lock and Unlock, inline EnterCriticalSection and LeaveCriticalSection on the same object.
   Returns 1, or a negative step. */
__declspec(dllexport) int thread_mutex(void)
{
    HMODULE tier0 = GetModuleHandleA("tier0.dll");
    worker_fn create = (worker_fn)GetProcAddress(tier0, "??0CThreadMutex@@QAE@XZ");
    worker_fn destroy = (worker_fn)GetProcAddress(tier0, "??1CThreadMutex@@QAE@XZ");
    worker_fn lock = (worker_fn)GetProcAddress(tier0, "?Lock@CThreadMutex@@QAEXXZ");
    worker_fn unlock = (worker_fn)GetProcAddress(tier0, "?Unlock@CThreadMutex@@QAEXXZ");
    static union { CRITICAL_SECTION section; char bytes[32]; } mutex;
    worker_thread *self = (worker_thread *)&mutex;
    if (!create || !destroy || !lock || !unlock) return -1;
    create(self);
    lock(self);
    LeaveCriticalSection(&mutex.section);
    if (mutex.section.RecursionCount != 0 || mutex.section.LockCount != -1) return -2;
    EnterCriticalSection(&mutex.section);
    EnterCriticalSection(&mutex.section);
    unlock(self);
    if (mutex.section.RecursionCount != 1) return -3;
    unlock(self);
    if (!TryEnterCriticalSection(&mutex.section)) return -4;
    LeaveCriticalSection(&mutex.section);
    destroy(self);
    return 1;
}

/* A TrueType face through FreeType: the face's height in pixels, or a negative step. */
__declspec(dllexport) int font_height(void)
{
    HDC dc = CreateCompatibleDC(NULL);
    HFONT font = CreateFontA(-20, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Tahoma");
    char face[64] = "";
    TEXTMETRICA metrics;
    int result;

    if (!dc || !font) return -1;
    SelectObject(dc, font);
    if (!GetTextFaceA(dc, sizeof(face), face) || lstrcmpiA(face, "Tahoma")) result = -2;
    else if (!GetTextMetricsA(dc, &metrics) || !(metrics.tmPitchAndFamily & TMPF_TRUETYPE)) result = -3;
    else result = metrics.tmHeight;
    DeleteObject(font);
    DeleteDC(dc);
    return result;
}

/* The wave output devices winmm finds through MMDevAPI (a COM class from the prefix). */
__declspec(dllexport) UINT wave_devices(void)
{
    return waveOutGetNumDevs();
}

/* Guest threads that never end by themselves, for x86bp_shutdown: one blocked in a wait,
 * one sleeping in a loop. spins counts the loop; spins_at_detach is its value when this
 * DLL's process detach ran. */
__declspec(dllexport) volatile LONG spins;
__declspec(dllexport) volatile LONG spins_at_detach = -1;

static DWORD WINAPI blocked(void *event)
{
    WaitForSingleObject(event, INFINITE);
    return 0;
}

static DWORD WINAPI spinning(void *arg)
{
    for (;;)
    {
        InterlockedIncrement(&spins);
        Sleep(1);
    }
    return 0;
}

__declspec(dllexport) int start_workers(void)
{
    HANDLE event = CreateEventA(NULL, TRUE, FALSE, NULL), a, b;

    if (!event || !(a = CreateThread(NULL, 0, blocked, event, 0, NULL)) ||
        !(b = CreateThread(NULL, 0, spinning, NULL, 0, NULL)))
        return 0;
    CloseHandle(a);
    CloseHandle(b);
    while (spins < 10) Sleep(1);
    return 1;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_DETACH && reserved) spins_at_detach = spins;  /* process exit */
    return TRUE;
}

/* QueryPerformanceCounter, a system call, in a loop: the last value. */
__declspec(dllexport) LONGLONG counter_loop(int count)
{
    LARGE_INTEGER value = { 0 };
    while (count-- > 0) QueryPerformanceCounter(&value);
    return value.QuadPart;
}

/* vstdlib's g_pThreadPool as SDK 2013 code drives it. With no worker threads a job runs when
   it is added: AddJob runs a CJob (status JOB_OK, its event set, its references balanced);
   AddFunctor and AddFunctorInternal run CFunctors of both SDK vtable orders and hand back or
   release the job, which releases the functor. Returns 1, or a negative step. */
typedef struct {
    void **vtable;
    volatile LONG refs;
    int status, priority;
    char mutex[32];
    unsigned char flags;
    char servicing;
    short reserved;
    int pool_data;
    void *pool;
    HANDLE event;
    char event_owned;
    char description[32];
    int ran, cleaned;
} pool_job;
typedef struct { void **vtable; volatile LONG refs; int calls, deleted; } pool_functor;
#define POOL_SLOT(object, slot) ((*(void ***)(object))[slot])
typedef int (__thiscall *pool_int_fn)(void *);
typedef void (__thiscall *pool_job_fn)(void *, void *);
typedef int (__thiscall *pool_wait_fn)(void *, void **, int, int, unsigned);
typedef void (__thiscall *pool_functor_fn)(void *, void *, void **, const char *, unsigned);
typedef void *(__thiscall *pool_object_fn)(void *);
typedef void *(__thiscall *pool_ctor_fn)(void *, int);

static int __thiscall job_add_ref(pool_job *self) { return InterlockedIncrement(&self->refs); }
static int __thiscall job_release(pool_job *self) { return InterlockedDecrement(&self->refs); }
static void *__thiscall job_destroy(pool_job *self, unsigned flags) { return self; }
static const char *__thiscall job_describe(pool_job *self) { return self->description; }
static void __thiscall job_set_description(pool_job *self, const char *text) { }
static int __thiscall job_execute(pool_job *self) { self->ran++; return 0; }
static int __thiscall job_abort(pool_job *self, int discard) { return 3; }
static void __thiscall job_cleanup(pool_job *self) { self->cleaned++; }
static void *job_vtable[] = { job_add_ref, job_release, job_destroy, job_describe, job_set_description,
                              job_execute, job_abort, job_cleanup };

static int __thiscall functor_add_ref(pool_functor *self) { return InterlockedIncrement(&self->refs); }
static int __thiscall functor_release(pool_functor *self) { return InterlockedDecrement(&self->refs); }
static void __thiscall functor_call(pool_functor *self) { self->calls++; }
static void *__thiscall __attribute__((noinline)) functor_destroy(pool_functor *self, unsigned flags)
{
    if (flags & 1) self->deleted = 1;
    return self;
}
static void *old_functor_vtable[] = { functor_add_ref, functor_release, functor_call, functor_destroy };
static void *new_functor_vtable[] = { functor_add_ref, functor_release, functor_destroy, functor_call };

static int pool_functors(void **pool, void **vtable, int step)
{
    pool_functor functor = { vtable, 1, 0, 0 };
    void *job = NULL;
    ((pool_functor_fn)POOL_SLOT(pool, 16))(pool, &functor, &job, "functor", 0); /* AddFunctor */
    if (!job || functor.calls != 1 || ((int *)job)[2] != 0 || functor.refs != 2) return step - 1;
    if (WaitForSingleObject(((HANDLE *)job)[15], 0) != WAIT_OBJECT_0) return step - 2;
    ((pool_int_fn)(*(void ***)job)[1])(job); /* the caller's release frees the job */
    if (functor.refs != 1 || functor.deleted) return step - 3;
    ((pool_functor_fn)POOL_SLOT(pool, 21))(pool, &functor, NULL, NULL, 0); /* AddFunctorInternal */
    if (functor.calls != 2 || functor.refs != 0 || functor.deleted) return step - 4;
    return 1;
}

__declspec(dllexport) int thread_pool(void)
{
    HMODULE vstdlib = GetModuleHandleA("vstdlib.dll"), tier0 = GetModuleHandleA("tier0.dll");
    void ***shared = (void ***)GetProcAddress(vstdlib, "g_pThreadPool");
    void **(*create_pool)(void) = (void **(*)(void))GetProcAddress(vstdlib, "CreateThreadPool");
    void (*destroy_pool)(void *) = (void (*)(void *))GetProcAddress(vstdlib, "DestroyThreadPool");
    pool_object_fn mutex_ctor = (pool_object_fn)GetProcAddress(tier0, "??0CThreadMutex@@QAE@XZ");
    pool_ctor_fn event_ctor = (pool_ctor_fn)GetProcAddress(tier0, "??0CThreadEvent@@QAE@_N@Z");
    void **pool, **own, *jobs[1];
    pool_job job;
    int result;
    if (!shared || !*shared || !create_pool || !destroy_pool || !mutex_ctor || !event_ctor) return -1;
    pool = (void **)*shared;
    if (((pool_int_fn)POOL_SLOT(pool, 7))(pool) != 0) return -2; /* NumThreads */
    memset(&job, 0, sizeof(job));
    job.vtable = job_vtable;
    job.refs = 1;
    job.status = 4; /* JOB_STATUS_UNSERVICED */
    job.priority = 1;
    mutex_ctor(job.mutex);
    job.servicing = -1;
    job.pool_data = -1;
    event_ctor(&job.event, 1);
    ((pool_job_fn)POOL_SLOT(pool, 14))(pool, &job); /* AddJob */
    if (job.ran != 1 || job.cleaned != 1 || job.status != 0 || job.refs != 1) return -3;
    if (WaitForSingleObject(job.event, 0) != WAIT_OBJECT_0) return -4;
    jobs[0] = &job;
    if (((pool_wait_fn)POOL_SLOT(pool, 11))(pool, jobs, 1, 1, INFINITE) != WAIT_OBJECT_0) return -5; /* YieldWait */
    if (((pool_int_fn)POOL_SLOT(pool, 9))(pool) != 0 || ((pool_int_fn)POOL_SLOT(pool, 9))(pool) != 1) return -6;
    if (((pool_int_fn)POOL_SLOT(pool, 10))(pool) != 2 || ((pool_int_fn)POOL_SLOT(pool, 10))(pool) != 1) return -7;
    if ((result = pool_functors(pool, old_functor_vtable, -10)) != 1) return result;
    if ((result = pool_functors(pool, new_functor_vtable, -20)) != 1) return result;
    if (((int *)((pool_object_fn)POOL_SLOT(pool, 22))(pool))[2] != 0) return -8; /* GetDummyJob */
    own = create_pool();
    if (!own || own == pool || ((pool_int_fn)POOL_SLOT(own, 7))(own) != 0) return -9;
    destroy_pool(own);
    return 1;
}
