// Smoke test of the generated SDK adapters with real headers on both sides: the guest DLL
// (bt_sdk_guest.cpp) is compiled against Mapbase v7.0 for i686, this host side against the
// Anniversary headers. No game files needed.
//
//   bridge_sdk_tests <directory containing bt_sdk_guest.dll>
#include "../../tests/quiet_crashes.h"
#include "sdk_headers.h"
#include "x86bridge_pe.h"
#include "xb.h"
#include "xbgen.h"

#include <cstdio>
#include <map>
#include <string>

namespace {
int failures = 0, checks = 0;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(cond)) {                                                                                                 \
            ++failures;                                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                            \
        }                                                                                                              \
    } while (0)

std::string calls;
void record(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void record(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    calls += buf;
    calls += ';';
}
std::string vtext(const char *fmt, va_list ap) {
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    return buf;
}

struct FakeOverlay : IVDebugOverlay {
    void AddEntityTextOverlay(int ent, int line, float, int r, int, int, int, const char *fmt, ...) override {
        va_list ap;
        va_start(ap, fmt);
        record("ent %d %d %d %s", ent, line, r, vtext(fmt, ap).c_str());
        va_end(ap);
    }
    void AddBoxOverlay(const Vector &o, const Vector &mins, const Vector &maxs, const QAngle &a, int r, int g, int b,
                       int alpha, float d) override {
        record("box %g %g %g %g %g %d %g", o.x, mins.z, maxs.y, a.y, a.z, r + g + b + alpha, d);
    }
    void AddTriangleOverlay(const Vector &, const Vector &, const Vector &, int, int, int, int, bool, float) override {}
    void AddLineOverlay(const Vector &, const Vector &, int, int, int, bool, float) override {}
    void AddTextOverlay(const Vector &o, float d, const char *fmt, ...) override {
        va_list ap;
        va_start(ap, fmt);
        record("text %g %g %s", o.y, d, vtext(fmt, ap).c_str());
        va_end(ap);
    }
    void AddTextOverlay(const Vector &o, int line, float d, const char *fmt, ...) override {
        va_list ap;
        va_start(ap, fmt);
        record("textline %g %d %g %s", o.z, line, d, vtext(fmt, ap).c_str());
        va_end(ap);
    }
    void AddScreenTextOverlay(float, float, float, int, int, int, int, const char *) override {}
    void AddSweptBoxOverlay(const Vector &, const Vector &, const Vector &, const Vector &, const QAngle &, int, int,
                            int, int, float) override {}
    void AddGridOverlay(const Vector &) override {}
    int ScreenPosition(const Vector &p, Vector &screen) override {
        screen.Init(100, 200, p.z);
        return 1;
    }
    int ScreenPosition(float x, float y, Vector &screen) override {
        screen.Init(x, y, 0);
        return 0;
    }
    OverlayText_t *GetFirst() override { return nullptr; }
    OverlayText_t *GetNext(OverlayText_t *) override { return nullptr; }
    void ClearDeadOverlays() override {}
    void ClearAllOverlays() override {}
    void AddTextOverlayRGB(const Vector &, int line, float, float r, float, float, float a, const char *fmt, ...) override {
        va_list ap;
        va_start(ap, fmt);
        record("rgbf %d %g %g %s", line, r, a, vtext(fmt, ap).c_str());
        va_end(ap);
    }
    void AddTextOverlayRGB(const Vector &, int line, float, int r, int, int, int a, const char *fmt, ...) override {
        va_list ap;
        va_start(ap, fmt);
        record("rgbi %d %d %d %s", line, r, a, vtext(fmt, ap).c_str());
        va_end(ap);
    }
    void AddLineOverlayAlpha(const Vector &, const Vector &, int, int, int, int, bool, float) override {}
    void AddBoxOverlay2(const Vector &, const Vector &, const Vector &, const QAngle &, const Color &face,
                        const Color &edge, float) override {
        record("box2 %d %d", face.r() + face.a(), edge.g() + edge.b());
    }
};

struct FakeRandom : IUniformRandomStream {
    int seed = 0;
    void SetSeed(int s) override { seed = s; }
    float RandomFloat(float lo, float hi) override { return seed == 1234 ? (lo + hi) / 4 : -1; }
    int RandomInt(int lo, int hi) override { return seed == 1234 ? (lo + hi) / 2 + 1 : -1; }
    float RandomFloatExp(float lo, float hi, float e) override { return (lo + hi) * e * 0.75f; }
};

struct FakeEvent : IGameEvent {
    std::map<std::string, std::string> values;
    const char *GetName() const override { return "player_hurt"; }
    bool IsReliable() const override { return true; }
    bool IsLocal() const override { return false; }
    bool IsEmpty(const char *key) override { return !values.count(key); }
    bool GetBool(const char *key, bool def) override { return values.count(key) ? values[key] == "1" : def; }
    int GetInt(const char *key, int def) override { return values.count(key) ? atoi(values[key].c_str()) : def; }
    float GetFloat(const char *key, float def) override { return values.count(key) ? float(atof(values[key].c_str())) : def; }
    const char *GetString(const char *key, const char *def) override {
        return values.count(key) ? values[key].c_str() : def;
    }
    void SetBool(const char *key, bool v) override { values[key] = v ? "1" : "0"; }
    void SetInt(const char *key, int v) override { values[key] = std::to_string(v); }
    void SetFloat(const char *key, float v) override { values[key] = std::to_string(v); }
    void SetString(const char *key, const char *v) override { values[key] = v; }
};

struct FakeTrace : IEngineTrace {
    int GetPointContents(const Vector &, IHandleEntity **) override { return 0; }
    int GetPointContents_Collideable(ICollideable *, const Vector &) override { return 0; }
    void ClipRayToEntity(const Ray_t &ray, unsigned int mask, IHandleEntity *ent, trace_t *tr) override {
        tr->m_pEnt = reinterpret_cast<CBaseEntity *>(ent);
        const CBaseHandle &h = ent->GetRefEHandle(); // int-like reference return from the guest
        tr->hitbox = h.GetEntryIndex() * 100 + h.GetSerialNumber();
    }
    void ClipRayToCollideable(const Ray_t &, unsigned int, ICollideable *, trace_t *) override {}
    void TraceRay(const Ray_t &ray, unsigned int mask, ITraceFilter *filter, trace_t *tr) override {
        bool hit = filter->ShouldHitEntity(reinterpret_cast<IHandleEntity *>(&dummy_entity), mask);
        tr->startpos = ray.m_Start;
        tr->endpos = ray.m_Start + ray.m_Delta * 0.25f;
        tr->fraction = hit && filter->GetTraceType() == TRACE_ENTITIES_ONLY ? 0.25f : -1;
        tr->allsolid = true;
        tr->startsolid = false;
        tr->plane.normal.Init(0, 0, 1);
        static std::string surface = "concrete"; // host memory: must reach the guest as a window copy
        tr->surface.name = surface.c_str();
        tr->surface.surfaceProps = 31;
        tr->contents = int(mask);
        tr->hitgroup = 2;
        tr->physicsbone = 7;
        tr->m_pEnt = nullptr;
    }
    void SetupLeafAndEntityListRay(const Ray_t &, CTraceListData &) override {}
    void SetupLeafAndEntityListBox(const Vector &, const Vector &, CTraceListData &) override {}
    void TraceRayAgainstLeafAndEntityList(const Ray_t &, CTraceListData &, unsigned int, ITraceFilter *, trace_t *) override {}
    void SweepCollideable(ICollideable *, const Vector &, const Vector &, const QAngle &, unsigned int, ITraceFilter *,
                          trace_t *) override {}
    void EnumerateEntities(const Ray_t &, bool, IEntityEnumerator *) override {}
    void EnumerateEntities(const Vector &, const Vector &, IEntityEnumerator *) override {}
    ICollideable *GetCollideable(IHandleEntity *) override { return nullptr; }
    int GetStatByIndex(int, bool) override { return 0; }
    void GetBrushesInAABB(const Vector &, const Vector &maxs, CUtlVector<int> *out, int mask) override {
        out->AddToTail(mask);
        out->AddToTail(7);
        out->AddToTail(int(maxs.x));
    }
    CPhysCollide *GetCollidableFromDisplacementsInAABB(const Vector &, const Vector &) override { return nullptr; }
    bool GetBrushInfo(int brush, CUtlVector<Vector4D> *planes, int *contents) override {
        planes->AddToTail(Vector4D(0, 0, 1, 2));
        planes->AddToTail(Vector4D(1, 0, 0, float(brush)));
        *contents = 5;
        return true;
    }
    bool PointOutsideWorld(const Vector &) override { return false; }
    int GetLeafContainingPoint(const Vector &) override { return 0; }
    // A native IHandleEntity the guest filter sees (as a guest proxy).
    struct DummyEntity : IHandleEntity {
        CBaseHandle h;
        void SetRefEHandle(const CBaseHandle &v) override { h = v; }
        const CBaseHandle &GetRefEHandle() const override { return h; }
    } dummy_entity;
};

FakeTrace trace;
FakeOverlay overlay;
FakeRandom random_stream;

void *host_factory(const char *name, int *rc) {
    void *result = nullptr;
    if (!strcmp(name, VDEBUG_OVERLAY_INTERFACE_VERSION)) result = static_cast<IVDebugOverlay *>(&overlay);
    else if (!strcmp(name, VENGINE_CLIENT_RANDOM_INTERFACE_VERSION)) result = static_cast<IUniformRandomStream *>(&random_stream);
    else if (!strcmp(name, INTERFACEVERSION_ENGINETRACE_CLIENT)) result = static_cast<IEngineTrace *>(&trace);
    if (rc) *rc = result ? IFACE_OK : IFACE_FAILED;
    return result;
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    x86bridge::quietCrashes();
    if (x86b_init() != 0) return 3;
    x86bp_config config{};
    config.main_image = X86B_HOST_EXE;
    config.bin_directory = argv[1];
    if (x86bp_init(&config) != 0) return 3;
    xbgen::register_versions();
    static const xb::VersionEntry extra[] = {{"BtSdkListener001", &xbgen::IF_IGameEventListener2},
                                             {"BtSdkBot001", &xbgen::IF_IBotController}};
    xb::register_versions(extra, 2);
    // The guest DLL's IHandleEntity (no RTTI) stands in for a server entity: engine code takes
    // every IHandleEntity as an IServerUnknown, so the bridge makes no IHandleEntity-only proxy.
    xb::add_entity_module("bt_sdk_guest.dll", true);
    x86b_gptr module = x86bp_load("bt_sdk_guest.dll");
    if (!module) {
        fprintf(stderr, "cannot load bt_sdk_guest.dll: %s\n", x86bp_error());
        return 3;
    }

    // Guest -> host through the generated IVDebugOverlay / IUniformRandomStream adapters.
    uint32_t arg = xb::factory_to_guest(host_factory);
    x86b_call_desc d{X86B_CDECL, X86B_RET_U32, 0, 0, 0, &arg, 1};
    uint32_t failed = x86b_call(x86bp_proc(module, "bt_sdk_run", 0), &d).u32;
    if (failed) fprintf(stderr, "guest check %u failed\n", failed);
    CHECK(failed == 0);
    const char *expected = "box 1 6 8 20 30 10 0.5;text 2 2 text 5 five;textline 3 3 4 line 1.5;rgbf 1 0.5 1 rgbf;"
                           "rgbi 1 10 40 rgbi 9;box2 5 13;ent 3 1 255 ent x -1;";
    CHECK(calls == expected);
    if (calls != expected) fprintf(stderr, "calls: %s\n", calls.c_str());

    // Host -> guest through the generated ICenterPrint / IGameEventListener2 proxies.
    auto factory = reinterpret_cast<CreateInterfaceFn>(xb::factory_to_host(x86bp_proc(module, "CreateInterface", 0)));
    auto *center = static_cast<ICenterPrint *>(factory(VCENTERPRINT_INTERFACE_VERSION, nullptr));
    CHECK(center != nullptr);
    if (center) {
        char hello[] = "hello";
        wchar_t wide[] = L"wé";
        char x[] = "x";
        wchar_t wx[] = L"wx";
        center->SetTextColor(1, 2, 3, 4);
        center->Print(hello);
        center->Print(wide);
        center->ColorPrint(5, 6, 7, 8, x);
        center->ColorPrint(5, 6, 7, 8, wx);
        center->Clear();
    }
    auto *listener = static_cast<IGameEventListener2 *>(factory("BtSdkListener001", nullptr));
    CHECK(listener != nullptr);
    FakeEvent event;
    event.SetInt("userid", 12);
    event.SetFloat("scale", 1.5f);
    event.SetString("weapon", "crowbar");
    event.SetBool("headshot", true);
    if (listener) listener->FireGameEvent(&event);
    CHECK(event.GetInt("handled", 0) == 7 && std::string(event.GetString("by", "")) == "guest");

    // CBotCmd (a polymorphic record) in i386 layout, read back after the guest's call.
    auto *bot = static_cast<IBotController *>(factory("BtSdkBot001", nullptr));
    CHECK(bot != nullptr);
    if (bot) {
        CBotCmd cmd;
        cmd.command_number = 77;
        cmd.viewangles.Init(1, 90, 3);
        cmd.buttons = 8;
        cmd.impulse = 100;
        cmd.mousedy = -3;
        cmd.hasbeenpredicted = true;
        bot->RunPlayerMove(&cmd);
        CHECK(cmd.random_seed == 4242 && cmd.forwardmove == 250.0f && cmd.command_number == 77 && cmd.mousedy == -3);
    }

    x86b_call_desc none{X86B_CDECL, X86B_RET_U32, 0, 0, 0, nullptr, 0};
    const char *log = static_cast<const char *>(x86b_host(x86b_call(x86bp_proc(module, "bt_sdk_log", 0), &none).u32));
    const char *expected_log = "color:10;print:hello;wprint:wU+233;cprint:5008x;cwprint:6007wx;clear;"
                               "event:player_hurt:12:150:crowbar:1;move:77:90:108:-3:1;";
    CHECK(log && std::string(log) == expected_log);
    if (log && std::string(log) != expected_log) fprintf(stderr, "guest log: %s\n", log);

    printf("bridge SDK tests: %d checks, %d failures\n", checks, failures);
    x86bp_free(module);
    x86b_shutdown();
    return failures ? 1 : 0;
}
