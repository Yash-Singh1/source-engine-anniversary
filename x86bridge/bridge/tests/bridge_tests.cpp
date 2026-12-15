// Standalone test of the generated bridge adapters: loads bt_guest.dll (i686, built from
// bt_guest.cpp) through the PE loader and exercises both directions. No game files needed.
//
//   bridge_tests <directory containing bt_guest.dll>
#include "../../tests/quiet_crashes.h"
#include "bridgetest.h"
#include "x86bridge_pe.h"
#include "xb.h"
#include "xbgen.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

int failures = 0;
int checks = 0;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(cond)) {                                                                                                 \
            ++failures;                                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                            \
        }                                                                                                              \
    } while (0)

void test_return_slots() {
    const size_t page = size_t(sysconf(_SC_PAGESIZE));
    void *mapping = mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(mapping != MAP_FAILED);
    if (mapping == MAP_FAILED) return;
    const int protectedPage = mprotect(static_cast<char *>(mapping) + page, page, PROT_NONE);
    CHECK(protectedPage == 0);
    auto *last = reinterpret_cast<uint32_t *>(static_cast<char *>(mapping) + page - sizeof(uint32_t));
    *last = 0x12345678;
    const x86b_gptr small = xb::ret_slot(last, sizeof(*last));
    CHECK(small && *xb::gptr<uint32_t>(small) == *last);
    munmap(mapping, 2 * page);

    std::vector<unsigned char> bytes(80 * 1024, 0x5a);
    const x86b_gptr large = xb::ret_slot(bytes.data(), bytes.size());
    CHECK(large && memcmp(x86b_host(large), bytes.data(), bytes.size()) == 0);
    CHECK(*xb::gptr<uint32_t>(small) == 0x12345678);
}

std::mutex log_mutex;
std::vector<std::string> log_lines;
void capture_log(const char *line) {
    std::lock_guard lock(log_mutex);
    log_lines.push_back(line);
    fprintf(stderr, "[bridge] %s\n", line);
}
bool logged(const char *needle) {
    std::lock_guard lock(log_mutex);
    for (auto &l : log_lines)
        if (l.find(needle) != std::string::npos) return true;
    return false;
}

struct HostMulti : IBtMulti {
    int A1() override { return 111; }
    int A2(int v) override { return 112 + v; }
    int B1() override { return 121; }
    int B2(int x, int y) override { return 122 + x * y; }
    int M1() override { return 131; }
};

struct HostService : IBtHostService {
    HostMulti multi;
    std::string printed;
    std::atomic<unsigned> thread_calls{0};
    int Version() override { return 7; }
    int Over(int v) override {
        ++thread_calls;
        return 100 + v;
    }
    float Scale(float f, double d) override { return float(f * d); }
    int Over(float v) override { return 200 + int(v * 2); }
    double Half(double v) override { return v / 2; }
    int Over(const char *s) override { return 300 + int(strlen(s)); }
    long long Add64(long long a, unsigned int b) override { return a + b; }
    unsigned long long Mix64(unsigned long long a) override { return (a << 32) | (a >> 32); }
    BtVector Cross(BtVector a, const BtVector &b) override {
        return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    }
    BtColor Tint(BtColor c, int n) override {
        return {(unsigned char)(c.r + n), (unsigned char)(c.g + n), (unsigned char)(c.b + n), c.a};
    }
    BtBig MakeBig(int seed) override {
        BtBig b{};
        for (int i = 0; i < 6; ++i) b.v[i] = seed + i;
        b.d = 1.5;
        return b;
    }
    void GetSize(int &w, int &h) override {
        w = 640;
        h = 480;
    }
    bool IsPositive(int v) override { return v > 0; }
    short Neg16(short v) override { return short(-v); }
    unsigned char Low8(unsigned int v) override { return (unsigned char)v; }
    const char *Name() override {
        static std::string name;
        name = "host-service"; // host storage the guest must not see directly
        return name.c_str();
    }
    int Describe(char *buf, int maxlen) override {
        snprintf(buf, size_t(maxlen), "described");
        return int(strlen(buf));
    }
    int WideLen(const wchar_t *s) override { return int(wcslen(s)); }
    void WideName(wchar_t *buf, int maxchars) override {
        const wchar_t text[] = {L'w', 0xe9, 0x4e2d, 0};
        for (int i = 0; i < 4 && i < maxchars; ++i) buf[i] = text[i];
    }
    void Printf(const char *fmt, ...) override {
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        printed = buf;
    }
    int Nested(IBtGuestCallback *cb, int depth) override { return cb->Step(this, depth); }
    IBtHostService *Self() override { return this; }
    IBtGuestCallback *Echo(IBtGuestCallback *cb) override { return cb; }
    void *Query(const char *name) override { return strcmp(name, "BtHostService001") == 0 ? this : nullptr; }
    int TakesCallback(void (*fn)(int)) override {
        if (!fn) return 0;
        fn(42);
        return 1;
    }
    int Unmarshallable(int **) override { return 99; }
    IBtMulti *FindMulti(IBtMulti **out, int count) override {
        for (int i = 0; i < count; ++i) out[i] = i == 0 ? &multi : nullptr;
        return &multi;
    }
    float SumVectors(const BtVector *v, int count) override {
        float s = 0;
        for (int i = 0; i < count; ++i) s += v[i].x + v[i].y + v[i].z;
        return s;
    }
    IBtMulti *GetMulti() override { return &multi; }
    int TakeB(IBtBaseB *b) override { return b == static_cast<IBtBaseB *>(&multi) ? 1 : 0; }
    unsigned int ThreadCalls() override { return thread_calls; }
};

HostService service;

void *host_factory(const char *name, int *rc) {
    void *result = nullptr;
    if (strcmp(name, "BtHostService001") == 0) result = static_cast<IBtHostService *>(&service);
    else if (strcmp(name, "BtMulti001") == 0) result = static_cast<IBtMulti *>(&service.multi);
    if (rc) *rc = result ? 0 : 1;
    return result;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <directory with bt_guest.dll>\n", argv[0]);
        return 2;
    }
    x86bridge::quietCrashes();
    xb::set_log(capture_log);
    if (x86b_init() != 0) return 3;
    x86bp_config config{};
    config.main_image = X86B_HOST_EXE;
    config.bin_directory = argv[1];
    if (x86bp_init(&config) != 0) return 3;
    xbtest::register_versions();
    x86b_gptr module = x86bp_load("bt_guest.dll");
    if (!module) {
        fprintf(stderr, "cannot load bt_guest.dll: %s\n", x86bp_error());
        return 3;
    }
    auto guest_factory = xb::factory_to_host(x86bp_proc(module, "CreateInterface", 0));
    test_return_slots();
    // A 32-bit unsigned long -1 (an invalid index or handle) is the host's 64-bit -1, both ways.
    CHECK(xb::widen(0xFFFFFFFFu) == ~0ull && xb::widen(7) == 7);
    CHECK(xb::narrow(~0ull, false, "unsigned -1") == 0xFFFFFFFFu && !logged("unsigned -1"));
    CHECK(guest_factory != nullptr);
    int rc = -1;
    auto *root = static_cast<IBtGuestRoot *>(guest_factory("BtGuestRoot001", &rc));
    CHECK(root && rc == 0);
    rc = -1;
    CHECK(guest_factory("NotThere001", &rc) == nullptr && rc == 1);
    if (!root) return 1;

    // Factory plumbing both ways: the guest asks our factory for the host service.
    CHECK(root->Init(host_factory));

    // Guest -> host: every ABI case, checked inside the guest.
    int first_failure = root->RunAll();
    if (first_failure) fprintf(stderr, "guest check %d failed\n", first_failure);
    CHECK(first_failure == 0);
    CHECK(service.printed == "-42|str|2.25|8589934592|beef|wé|   ab|Z");
    if (service.printed != "-42|str|2.25|8589934592|beef|wé|   ab|Z") fprintf(stderr, "printed: %s\n", service.printed.c_str());
    CHECK(logged("unsupported IBtHostService::Unmarshallable"));
    CHECK(logged("bt_guest.dll+0x"));

    // Host -> guest.
    IBtGuestCallback *cb = root->GetCallback();
    CHECK(cb != nullptr);
    CHECK(root->GetCallback() == cb);                                       // same proxy
    CHECK(guest_factory("BtGuestCallback001", nullptr) == cb);              // factory result too
    CHECK(cb->Weight({1, 2, 3}) == 17.0f);                                  // by-value vector, float return
    CHECK(cb->Ratio(1, 4) == 0.25);                                         // double return
    CHECK(cb->Big(1LL << 40) == (1LL << 41) + 1);                           // 64-bit arg + EDX:EAX
    BtVector off = cb->Offset({1, 2, 3}, 2.0f);                             // const ref in, sret out
    CHECK(off.x == 3 && off.y == 0 && off.z == 6);
    BtColor shade = cb->Shade({100, 50, 20, 7});                            // 4-byte struct sret
    CHECK(shade.r == 50 && shade.g == 25 && shade.b == 10 && shade.a == 7);
    CHECK(cb->Over(5) == 1005);                                             // overloads, reordered slots
    CHECK(cb->Over("abc") == 2003);
    CHECK(cb->Even(4) && !cb->Even(3));                                     // bool in AL
    int fill[4] = {};
    cb->Fill(fill, 4);                                                      // annotated out array
    CHECK(fill[0] == 1 && fill[1] == 2 && fill[2] == 5 && fill[3] == 10);
    if (xb::g_abi_guard) {
        // ABI guard (ctest x86bridge-bridge-guard): a copy of one int where the guest writes four
        // is reported and the call goes on; a host read through a guest address that crossed as
        // opaque is reported and reads the real bytes; the alias maps back to the guest address.
        auto *proxy = dynamic_cast<xb::HostProxy *>(cb);
        CHECK(proxy != nullptr);
        int one = 0;
        if (proxy) {
            xb::Call c(proxy, 0, 9, "IBtGuestCallback::Fill (guard test)", false);
            c.ptr(c.inout(&one, sizeof(one)));
            c.u32(4);
            c.run(X86B_RET_NONE);
        }
        CHECK(one == 1);
        CHECK(logged("copy-overrun"));
        const x86b_gptr text = xb::intern("guarded text");
        const char *alias = static_cast<const char *>(xb::opaque_to_host(text));
        CHECK(alias != x86b_host(text));
        CHECK(strcmp(alias, "guarded text") == 0);
        CHECK(logged("host-deref-of-guest-opaque"));
        CHECK(x86b_guest(alias) == text);
        CHECK(xb::opaque_to_guest(alias) == text);
    }
    char text[8];
    CHECK(cb->Format(text, sizeof(text)) == 7 && strcmp(text, "guest-f") == 0); // out buffer
    cb->Log("x=%d %s %.1f %llu", 5, "hi", 2.5, 1ULL << 33);                 // host varargs
    char last[64];
    CHECK(root->LastLog(last, sizeof(last)) > 0 && strcmp(last, "x=5 hi 2.5 8589934592") == 0);
    // Nested host -> guest -> host -> guest.
    CHECK(cb->Step(&service, 4) == 11234);
    // Identity: our object reaches the guest as one pointer; its own object comes back as itself.
    CHECK(root->CheckIdentity(&service, &service, cb) == 0);
    x86b_gptr gsvc = xb::find_guest(static_cast<IBtHostService *>(&service), &xbtest::IF_IBtHostService);
    CHECK(gsvc != 0 && xb::to_guest(static_cast<IBtHostService *>(&service), xbtest::IF_IBtHostService) == gsvc);
    CHECK(xb::to_host<IBtHostService>(gsvc, xbtest::IF_IBtHostService) == &service);

    // Multiple inheritance on a guest object: second-base calls adjust the guest `this`.
    IBtMulti *gm = root->GetMulti();
    CHECK(gm != nullptr);
    CHECK(gm->A1() == 11 && gm->A2(1) == 13 && gm->M1() == 31);
    IBtBaseB *gb = gm;
    CHECK(gb->B1() == 21 && gb->B2(2, 3) == 28);
    CHECK(guest_factory("BtMulti001", nullptr) == gm);
    x86b_gptr gm_guest = xb::find_guest(gm, &xbtest::IF_IBtMulti);
    CHECK(gm_guest != 0 && xb::find_guest(gb, &xbtest::IF_IBtBaseB) == gm_guest + 4);
    CHECK(xb::to_host<IBtBaseB>(gm_guest + 4, xbtest::IF_IBtBaseB) == gb);

    // Calls from other host threads (each gets its own guest stack and scratch).
    {
        std::atomic<int> bad{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 3; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < 300; ++i) {
                    if (cb->Ratio(i, 4) != i / 4.0) ++bad;
                    if (cb->Over(i) != 1000 + i) ++bad;
                    if (root->ThreadWork(5) != 10) ++bad; // guest -> host from this thread
                    if (cb->Step(&service, 2) != 112) ++bad;
                    BtVector v = cb->Offset({float(i), 0, 1}, 1.0f);
                    if (v.x != i + 1.0f) ++bad;
                }
                (void)t;
            });
        }
        for (int i = 0; i < 300; ++i)
            if (cb->Over("main") != 2004) ++bad;
        for (auto &th : threads) th.join();
        CHECK(bad == 0);
        CHECK(service.thread_calls >= 3 * 300 * 5);
    }

    // Lifetime: host delete runs the guest's deleting destructor and drops the proxy.
    auto before = xb::registry_stats();
    IBtGuestCallback *extra = root->NewCallback();
    CHECK(extra && extra != cb);
    x86b_gptr extra_guest = xb::find_guest(extra, &xbtest::IF_IBtGuestCallback);
    CHECK(extra_guest != 0);
    int destroyed = root->Destroyed();
    delete extra;
    CHECK(root->Destroyed() == destroyed + 1);
    CHECK(xb::find_host(extra_guest, &xbtest::IF_IBtGuestCallback) == nullptr);
    // Release() is annotated to retire the proxy after the guest releases itself.
    IBtGuestCallback *extra2 = root->NewCallback();
    x86b_gptr extra2_guest = xb::find_guest(extra2, &xbtest::IF_IBtGuestCallback);
    extra2->Release();
    CHECK(root->Destroyed() == destroyed + 2);
    CHECK(xb::find_host(extra2_guest, &xbtest::IF_IBtGuestCallback) == nullptr);
    auto after = xb::registry_stats();
    CHECK(after.host_proxies == before.host_proxies);
    CHECK(after.retired == before.retired + 2);
    // A retired native object: stale guest calls report instead of crashing.
    xb::retire_native(static_cast<IBtMulti *>(&service.multi), &xbtest::IF_IBtMulti);
    CHECK(xb::find_guest(static_cast<IBtMulti *>(&service.multi), &xbtest::IF_IBtMulti) == 0);

    // Native slots (the engine's edict_t::m_pUnk) hear about every proxy they
    // were handed when it leaves the registry, and only about those.
    {
        static int slot_retires;
        slot_retires = 0;
        xb::set_slot_retire_hook([] { ++slot_retires; });
        IBtGuestCallback *plain = root->NewCallback();
        plain->Release();
        CHECK(slot_retires == 0);
        IBtGuestCallback *slotted = root->NewCallback();
        x86b_gptr slotted_guest = xb::find_guest(slotted, &xbtest::IF_IBtGuestCallback);
        CHECK(xb::host_of_for_slot(slotted_guest, &xbtest::IF_IBtGuestCallback) == slotted);
        slotted->Release();
        CHECK(slot_retires == 1);
        IBtGuestCallback *deleted = root->NewCallback();
        x86b_gptr deleted_guest = xb::find_guest(deleted, &xbtest::IF_IBtGuestCallback);
        CHECK(xb::host_of_for_slot(deleted_guest, &xbtest::IF_IBtGuestCallback) == deleted);
        delete deleted;
        CHECK(slot_retires == 2);
        xb::set_slot_retire_hook(nullptr);
    }

    // Method caches (IServerEntity::GetCollideable): the cached answer is a host proxy of another
    // guest object; once that proxy is retired or buried the cache maps the guest answer again
    // instead of returning the old proxy.
    {
        IBtGuestCallback *p1 = cb->Partner();
        CHECK(p1 != nullptr && p1 != cb);
        const x86b_gptr partner_guest = xb::find_guest(p1, &xbtest::IF_IBtGuestCallback);
        CHECK(partner_guest != 0);
        CHECK(cb->Partner() == p1); // cached
        CHECK(p1->Over(1) == 1001);
        p1->Release(); // retires p1 (the guest object stays)
        IBtGuestCallback *p2 = cb->Partner();
        CHECK(p2 != nullptr && xb::find_host(partner_guest, &xbtest::IF_IBtGuestCallback) == p2);
        CHECK(p2 && p2->Over(2) == 1002);
        CHECK(cb->Partner() == p2);
        CHECK(xb::bury_host(partner_guest, &xbtest::IF_IBtGuestCallback, "buried by the test"));
        CHECK(xb::find_host(partner_guest, &xbtest::IF_IBtGuestCallback) == nullptr);
        IBtGuestCallback *p3 = cb->Partner();
        CHECK(p3 != nullptr && p3 != p2 && xb::find_host(partner_guest, &xbtest::IF_IBtGuestCallback) == p3);
        CHECK(p3 && p3->Over(3) == 1003);

        // Proxy guard: the buried proxy (p2) is still allocated for its grace period; its trap
        // vtable forwards and logs the first call. The retired one (p1) is quarantined, and a
        // call through it reports the proxy and its retirement in the fault report.
        // (X86B_GRAVEYARD_MS ends the grace period at once: then p2 traps like p1.)
        if (!getenv("X86B_GRAVEYARD_MS")) {
            CHECK(p2->Over(4) == 1004);
            CHECK(logged("proxy guard: call on a buried host proxy"));
            char what[400] = "";
            CHECK(xb::pguard::describe(uint64_t(uintptr_t(p2)), what, sizeof(what)));
            CHECK(strstr(what, "a buried (still allocated) host proxy of IBtGuestCallback") != nullptr);
            CHECK(xb::pguard::describe(uint64_t(uintptr_t(p1)), what, sizeof(what)));
            CHECK(strstr(what, "a freed host proxy (quarantined) of IBtGuestCallback") != nullptr);
            char guest_text[32];
            snprintf(guest_text, sizeof(guest_text), "for guest 0x%08x", partner_guest);
            CHECK(strstr(what, guest_text) != nullptr && strstr(what, "retired (the mod released its object)"));
            CHECK(!xb::pguard::describe(uint64_t(uintptr_t(p3)), what, sizeof(what))); // live: not the guard's
            CHECK(xb::describe_guest_object(partner_guest, what, sizeof(what)));
            const auto before_guard = xb::pguard::stats();
            CHECK(before_guard.quarantined_now >= 1 && before_guard.buried >= 1);

            // The vtable slot of Over(int). A virtual member pointer holds its byte offset in the
            // vtable (the ARM C++ ABI flags virtual in the adjustment; generic Itanium adds 1).
            int (IBtGuestCallback::*over)(int) = &IBtGuestCallback::Over;
            uintptr_t over_ptr = 0;
            memcpy(&over_ptr, &over, sizeof(over_ptr));
#if defined(__aarch64__)
            const unsigned over_slot = unsigned(over_ptr / sizeof(void *));
#else
            const unsigned over_slot = unsigned((over_ptr - 1) / sizeof(void *));
#endif
            char crash_log[1024];
            snprintf(crash_log, sizeof(crash_log), "%s/proxy-guard-trap-%d.log", argv[1], int(getpid()));
            unlink(crash_log);
            fflush(nullptr);
            const pid_t child = fork();
            if (child == 0) {
                alarm(20);
                const int null = open("/dev/null", O_WRONLY);
                dup2(null, 2);
                x86b_set_crash_log(crash_log);
                const int answer = p1->Over(5); // through the trap: never returns
                _exit(answer == 1005 ? 3 : 4);
            }
            int status = 0;
            CHECK(child > 0 && waitpid(child, &status, 0) == child);
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGSEGV);
            std::string report;
            if (FILE *f = fopen(crash_log, "r")) {
                char buf[4096];
                for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) report.append(buf, n);
                fclose(f);
            }
            char expect[200];
            snprintf(expect, sizeof(expect), "proxy guard: call through a freed host proxy: vtable slot %u of IBtGuestCallback",
                     over_slot);
            CHECK(report.find(expect) != std::string::npos);
            snprintf(expect, sizeof(expect), "for guest 0x%08x)", partner_guest);
            CHECK(report.find(expect) != std::string::npos);
            CHECK(report.find("the proxy was retired (the mod released its object)") != std::string::npos);
            snprintf(expect, sizeof(expect), "proxy guard: guest 0x%08x now holds ", partner_guest);
            CHECK(report.find(expect) != std::string::npos);
            if (failures) fprintf(stderr, "trap report (%s):\n%s\n", crash_log, report.c_str());
            unlink(crash_log);
        }
    }

    // Call overhead (printed only).
    {
        using clock = std::chrono::steady_clock;
        auto t0 = clock::now();
        int sum = 0;
        for (int i = 0; i < 100000; ++i) sum += cb->Over(i);
        auto t1 = clock::now();
        root->ThreadWork(100000); // 100000 guest -> host calls
        auto t2 = clock::now();
        auto ns = [](auto d) { return double(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()) / 100000; };
        printf("call overhead: host->guest %.0f ns, guest->host %.0f ns per call (%d)\n", ns(t1 - t0), ns(t2 - t1), sum & 1);
    }

    auto stats = xb::registry_stats();
    printf("bridge tests: %d checks, %d failures; proxies: %zu guest, %zu host, %zu entries, %zu retired\n", checks,
           failures, stats.guest_proxies, stats.host_proxies, stats.entries, stats.retired);
    x86bp_free(module);
    x86b_shutdown();
    return failures ? 1 : 0;
}
