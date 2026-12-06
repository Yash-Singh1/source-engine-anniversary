// i686 test DLL for the bridge adapters (no CRT). Built with clang -target
// i686-pc-windows-msvc and lld-link, loaded through the PE loader by bridge_tests.
//
// It implements IBtGuestRoot / IBtGuestCallback / IBtMulti (host -> guest) and calls the
// host's IBtHostService and IBtMulti (guest -> host). RunAll returns 0 or the number of the
// first failed check.
#include <stdarg.h>
#include "bridgetest.h"

extern "C" {
int _fltused = 0;
int __cdecl _purecall() { __builtin_trap(); }
void *__cdecl memcpy(void *d, const void *s, unsigned n) {
    char *dc = (char *)d;
    const char *sc = (const char *)s;
    while (n--) *dc++ = *sc++;
    return d;
}
void *__cdecl memset(void *d, int c, unsigned n) {
    char *dc = (char *)d;
    while (n--) *dc++ = (char)c;
    return d;
}
int __stdcall DllMain(void *, unsigned, void *) { return 1; }
}
void operator delete(void *, unsigned) noexcept {}
void operator delete(void *) noexcept {}
inline void *operator new(unsigned, void *p) noexcept { return p; }

static int str_eq(const char *a, const char *b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
static int str_len(const char *s) {
    int n = 0;
    while (s[n]) ++n;
    return n;
}
static void str_copy(char *d, const char *s, int max) {
    int i = 0;
    for (; s[i] && i + 1 < max; ++i) d[i] = s[i];
    if (max) d[i] = 0;
}

static IBtHostService *g_svc;
static int g_callback_value;
static void on_callback(int v) { g_callback_value = v; }
static char g_log[256];
static int g_destroyed;
static volatile long g_thread_counter;

class Callback : public IBtGuestCallback {
public:
    int id;
    unsigned counter = 0;
    explicit Callback(int i) : id(i) {}
    ~Callback() override { ++g_destroyed; }
    int Step(IBtHostService *svc, int depth) override {
        ++counter;
        if (depth <= 0) return 1;
        // host -> guest -> host -> guest ...
        return 10 * svc->Nested(this, depth - 1) + depth;
    }
    float Weight(BtVector v) override { return v.x + 2 * v.y + 4 * v.z; }
    double Ratio(int a, int b) override { return (double)a / (double)b; }
    long long Big(long long v) override { return v * 2 + 1; }
    BtVector Offset(const BtVector &v, float d) override { return {v.x + d, v.y - d, v.z * d}; }
    BtColor Shade(BtColor c) override { return {(unsigned char)(c.r / 2), (unsigned char)(c.g / 2), (unsigned char)(c.b / 2), c.a}; }
    int Over(int v) override { return v + 1000; }
    int Over(const char *s) override { return str_len(s) + 2000; }
    void Fill(int *out, int count) override {
        for (int i = 0; i < count; ++i) out[i] = i * i + id;
    }
    int Format(char *buf, int maxlen) override {
        str_copy(buf, "guest-format", maxlen);
        return str_len(buf);
    }
    void Log(const char *fmt, ...) override {
        // The bridge formats on the host and passes ("%s", text).
        va_list ap;
        va_start(ap, fmt);
        const char *text = str_eq(fmt, "%s") ? va_arg(ap, const char *) : "bad-format";
        va_end(ap);
        str_copy(g_log, text, sizeof(g_log));
    }
    unsigned int Counter() override { return counter; }
    bool Even(int v) override { return (v & 1) == 0; }
    void Release() override { ++g_destroyed; }
    IBtGuestCallback *Partner() override;
};

class Multi : public IBtMulti {
public:
    int A1() override { return 11; }
    int A2(int v) override { return 12 + v; }
    int B1() override { return 21; }
    int B2(int x, int y) override { return 22 + x * y; }
    int M1() override { return 31; }
};

static Callback *g_callback;
static Callback *g_partner;
static Multi *g_multi;
IBtGuestCallback *Callback::Partner() { return g_partner; }
alignas(8) static char g_callback_mem[sizeof(Callback)];
alignas(8) static char g_partner_mem[sizeof(Callback)];
alignas(8) static char g_extra_mem[8][sizeof(Callback)];
alignas(8) static char g_multi_mem[sizeof(Multi)];
static int g_extra;

#define CHECK(n, cond)                                                                                                 \
    do {                                                                                                               \
        if (!(cond)) return n;                                                                                         \
    } while (0)

static int run_all() {
    IBtHostService *s = g_svc;
    CHECK(1, s && s->Version() == 7);
    // Overloads: each must reach its own host method despite the reordered guest slots.
    CHECK(2, s->Over(5) == 105);
    CHECK(3, s->Over(2.5f) == 205);
    CHECK(4, s->Over("abcd") == 304);
    // x87 float / double returns and float/double arguments.
    CHECK(5, s->Scale(1.5f, 4.0) == 6.0f);
    CHECK(6, s->Half(9.0) == 4.5);
    // 64-bit arguments and EDX:EAX returns.
    CHECK(7, s->Add64(0x100000000LL, 5u) == 0x100000005LL);
    CHECK(8, s->Mix64(0x0123456789abcdefULL) == 0x89abcdef01234567ULL);
    // by-value structs and MSVC hidden struct returns (even 4-byte ones from methods).
    BtVector a = {1, 2, 3}, b = {4, 5, 6};
    BtVector c = s->Cross(a, b);
    CHECK(9, c.x == -3 && c.y == 6 && c.z == -3);
    BtColor col = s->Tint({10, 20, 30, 40}, 5);
    CHECK(10, col.r == 15 && col.g == 25 && col.b == 35 && col.a == 40);
    BtBig big = s->MakeBig(3);
    CHECK(11, big.v[0] == 3 && big.v[5] == 8 && big.d == 1.5);
    int w = 0, h = 0;
    s->GetSize(w, h);
    CHECK(12, w == 640 && h == 480);
    CHECK(13, s->IsPositive(3) && !s->IsPositive(-3));
    CHECK(14, s->Neg16(1234) == -1234);
    CHECK(15, s->Low8(0x1234) == 0x34);
    const char *name = s->Name();
    CHECK(16, name && str_eq(name, "host-service"));
    CHECK(17, s->Name() == name); // interned once
    char buf[32];
    CHECK(18, s->Describe(buf, sizeof(buf)) == 9 && str_eq(buf, "described"));
    CHECK(19, s->WideLen(L"wideé中") == 6);
    wchar_t wbuf[16];
    s->WideName(wbuf, 16);
    CHECK(20, wbuf[0] == L'w' && wbuf[2] == 0x4e2d && wbuf[3] == 0);
    s->Printf("%d|%s|%.2f|%lld|%x|%ls|%5s|%c", -42, "str", 2.25, 0x200000000LL, 0xbeef, L"wé", "ab", 'Z');
    // Nested host -> guest -> host -> guest recursion starting in the guest.
    CHECK(21, s->Nested(g_callback, 3) == g_callback->Step(s, 3));
    // Identity: the same native object always gives the same guest pointer.
    CHECK(22, s->Self() == s);
    // Round trip: our own object comes back as the same pointer.
    CHECK(23, s->Echo(g_callback) == g_callback);
    // QueryInterface-style void* returns wrapped by factory name.
    CHECK(24, (IBtHostService *)s->Query("BtHostService001") == s);
    CHECK(25, s->Query("NoSuchInterface") == 0);
    // Guest function pointer called by the host through a trampoline.
    CHECK(26, s->TakesCallback(&on_callback) == 1 && g_callback_value == 42);
    CHECK(33, s->TakesCallback(0) == 0);
    // Unsupported method: logged by the bridge, returns zero.
    CHECK(34, s->Unmarshallable(0) == 0);
    BtVector vs[3] = {{1, 1, 1}, {2, 2, 2}, {3, 3, 3}};
    CHECK(27, s->SumVectors(vs, 3) == 18.0f);
    // Multiple inheritance on a host object: calls through the second base adjust `this`.
    IBtMulti *m = s->GetMulti();
    CHECK(28, m && m->A1() == 111 && m->A2(1) == 113);
    IBtBaseB *mb = m;
    CHECK(29, mb->B1() == 121 && mb->B2(2, 3) == 128 && m->M1() == 131);
    CHECK(30, (void *)mb != (void *)m);
    // The base subobject goes back to the host as the native base pointer.
    CHECK(31, s->TakeB(mb) == 1);
    CHECK(32, s->GetMulti() == m);
    IBtMulti *found[2] = {0, (IBtMulti *)1};
    CHECK(35, s->FindMulti(found, 2) == m && found[0] == m && found[1] == 0);
    return 0;
}

class Root : public IBtGuestRoot {
public:
    bool Init(CreateInterfaceFn factory) override {
        int rc = -1;
        g_svc = (IBtHostService *)factory("BtHostService001", &rc);
        if (!g_svc || rc != 0) return false;
        rc = -1;
        void *none = factory("Missing001", &rc);
        return none == 0 && rc == 1;
    }
    int RunAll() override { return run_all(); }
    IBtGuestCallback *GetCallback() override { return g_callback; }
    IBtGuestCallback *NewCallback() override {
        if (g_extra == 8) return 0;
        return new (g_extra_mem[g_extra]) Callback(100 + g_extra++);
    }
    IBtMulti *GetMulti() override { return g_multi; }
    int CheckIdentity(IBtHostService *a, IBtHostService *b, IBtGuestCallback *mine) override {
        if (a != b) return 1;
        if (a != g_svc) return 2;
        if (mine != g_callback) return 3;
        return 0;
    }
    int Destroyed() override { return g_destroyed; }
    int LastLog(char *buf, int maxlen) override {
        str_copy(buf, g_log, maxlen);
        return str_len(g_log);
    }
    int ThreadWork(int rounds) override {
        // Guest -> host calls from whichever host thread called us.
        int sum = 0;
        for (int i = 0; i < rounds; ++i) {
            sum += g_svc->Over(i) - 100;
            __atomic_fetch_add(&g_thread_counter, 1, __ATOMIC_SEQ_CST);
        }
        return sum;
    }
};

alignas(8) static char g_root_mem[sizeof(Root)];
static Root *g_root;

extern "C" __declspec(dllexport) void *__cdecl CreateInterface(const char *name, int *rc) {
    if (!g_root) {
        g_root = new (g_root_mem) Root();
        g_callback = new (g_callback_mem) Callback(1);
        g_partner = new (g_partner_mem) Callback(2);
        g_multi = new (g_multi_mem) Multi();
    }
    void *result = 0;
    if (str_eq(name, "BtGuestRoot001")) result = g_root;
    else if (str_eq(name, "BtGuestCallback001")) result = (IBtGuestCallback *)g_callback;
    else if (str_eq(name, "BtMulti001")) result = (IBtMulti *)g_multi;
    if (rc) *rc = result ? 0 : 1;
    return result;
}
