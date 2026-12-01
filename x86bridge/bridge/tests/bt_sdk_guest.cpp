// i686 smoke-test DLL compiled against the Mapbase v7.0 SDK headers (the ABI RTBR uses),
// with no CRT. It calls host objects through the generated SDK adapters
// (IVDebugOverlay, IUniformRandomStream, IGameEvent) and implements ICenterPrint and
// IGameEventListener2 for the host. Built by bridge/CMakeLists.txt; run by bridge_sdk_tests.
#include "tier1/interface.h"
#include "mathlib/vector.h"
#include "Color.h"
#include "engine/ivdebugoverlay.h"
#include "vstdlib/random.h"
#include "igameevents.h"
#include "ivguicenterprint.h"

extern "C" {
int _fltused = 0;
int __cdecl _purecall() { __builtin_trap(); }
void *__cdecl memcpy(void *d, const void *s, size_t n) {
    char *dc = (char *)d;
    const char *sc = (const char *)s;
    while (n--) *dc++ = *sc++;
    return d;
}
void *__cdecl memset(void *d, int c, size_t n) {
    char *dc = (char *)d;
    while (n--) *dc++ = (char)c;
    return d;
}
int __stdcall DllMain(void *, unsigned, void *) { return 1; }
}
void operator delete(void *, unsigned int) noexcept {}
void operator delete(void *) noexcept {}

static int same(const char *a, const char *b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

// What the host's calls into this DLL left behind, read back through bt_sdk_log().
static char g_log[512];
static int g_log_len;
static void put(const char *s) {
    while (*s && g_log_len < (int)sizeof(g_log) - 1) g_log[g_log_len++] = *s++;
    g_log[g_log_len] = 0;
}
static void put_int(int v) {
    char buf[16];
    int n = 0;
    unsigned u = v < 0 ? (unsigned)-v : (unsigned)v;
    do buf[n++] = (char)('0' + u % 10); while (u /= 10);
    if (v < 0) buf[n++] = '-';
    char out[17];
    for (int i = 0; i < n; ++i) out[i] = buf[n - 1 - i];
    out[n] = 0;
    put(out);
}
static void put_w(const wchar_t *w) {
    for (; *w; ++w) {
        if (*w < 0x80) {
            char c[2] = {(char)*w, 0};
            put(c);
        } else {
            put("U+");
            put_int((int)*w);
        }
    }
}

class CenterPrint : public ICenterPrint {
public:
    void SetTextColor(int r, int g, int b, int a) override {
        put("color:");
        put_int(r + g + b + a);
        put(";");
    }
    void Print(char *text) override {
        put("print:");
        put(text);
        put(";");
    }
    void Print(wchar_t *text) override {
        put("wprint:");
        put_w(text);
        put(";");
    }
    void ColorPrint(int r, int g, int b, int a, char *text) override {
        put("cprint:");
        put_int(r * 1000 + a);
        put(text);
        put(";");
    }
    void ColorPrint(int r, int g, int b, int a, wchar_t *text) override {
        put("cwprint:");
        put_int(g * 1000 + b);
        put_w(text);
        put(";");
    }
    void Clear() override { put("clear;"); }
};

class Listener : public IGameEventListener2 {
public:
    void FireGameEvent(IGameEvent *event) override {
        put("event:");
        put(event->GetName());
        put(":");
        put_int(event->GetInt("userid", -1));
        put(":");
        put_int((int)(event->GetFloat("scale", 0.0f) * 100));
        put(":");
        put(event->GetString("weapon", "none"));
        put(":");
        put_int(event->GetBool("headshot", false));
        put(";");
        event->SetInt("handled", 7);
        event->SetString("by", "guest");
    }
};

alignas(8) static char g_center_mem[sizeof(CenterPrint)];
alignas(8) static char g_listener_mem[sizeof(Listener)];

#define CHECK(n, cond)                                                                                                 \
    do {                                                                                                               \
        if (!(cond)) return n;                                                                                         \
    } while (0)

extern "C" __declspec(dllexport) int __cdecl bt_sdk_run(CreateInterfaceFn factory) {
    int rc = -1;
    IVDebugOverlay *overlay = (IVDebugOverlay *)factory(VDEBUG_OVERLAY_INTERFACE_VERSION, &rc);
    CHECK(1, overlay && rc == IFACE_OK);
    IUniformRandomStream *random = (IUniformRandomStream *)factory("VEngineRandom001", 0);
    CHECK(2, random != 0);
    CHECK(3, factory("NoSuchThing001", &rc) == 0 && rc == IFACE_FAILED);

    random->SetSeed(1234);
    CHECK(4, random->RandomInt(1, 6) == 4);
    CHECK(5, random->RandomFloat(0.0f, 2.0f) == 0.5f);
    CHECK(6, random->RandomFloatExp(1.0f, 3.0f, 2.0f) == 6.0f);

    Vector a(1, 2, 3), b(4, 5, 6);
    QAngle ang(10, 20, 30);
    overlay->AddBoxOverlay(a, b, Vector(7, 8, 9), ang, 1, 2, 3, 4, 0.5f);
    // Overloads that MSVC reorders in the vftable.
    overlay->AddTextOverlay(a, 2.0f, "text %d %s", 5, "five");
    overlay->AddTextOverlay(a, 3, 4.0f, "line %.1f", 1.5);
    overlay->AddTextOverlayRGB(a, 1, 2.0f, 0.5f, 0.25f, 1.0f, 1.0f, "rgbf");
    overlay->AddTextOverlayRGB(a, 1, 2.0f, 10, 20, 30, 40, "rgbi %d", 9);
    Vector screen;
    CHECK(7, overlay->ScreenPosition(a, screen) == 1 && screen.x == 100 && screen.z == 3);
    CHECK(8, overlay->ScreenPosition(0.25f, 0.5f, screen) == 0 && screen.x == 0.25f && screen.y == 0.5f);
    overlay->AddBoxOverlay2(a, b, b, ang, Color(1, 2, 3, 4), Color(5, 6, 7, 8), 1.0f);
    overlay->AddEntityTextOverlay(3, 1, 2.0f, 255, 0, 0, 255, "ent %s %d", "x", -1);
    return 0;
}

extern "C" __declspec(dllexport) const char *__cdecl bt_sdk_log() { return g_log; }

extern "C" __declspec(dllexport) void *__cdecl CreateInterface(const char *name, int *rc) {
    static CenterPrint *center;
    static Listener *listener;
    if (!center) {
        center = new (g_center_mem) CenterPrint();
        listener = new (g_listener_mem) Listener();
    }
    void *result = 0;
    if (same(name, VCENTERPRINT_INTERFACE_VERSION)) result = (ICenterPrint *)center;
    else if (same(name, "BtSdkListener001")) result = (IGameEventListener2 *)listener;
    if (rc) *rc = result ? IFACE_OK : IFACE_FAILED;
    return result;
}
