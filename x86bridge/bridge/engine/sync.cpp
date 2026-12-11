// Transitions between host and guest code bring the records the bridge keeps in both
// layouts up to date: the side about to run sees what the other side wrote. Cvars, which
// every thread reads, synchronise on any thread under their own lock; the other records
// synchronise on the game thread only, and other threads (sound, material system) read
// whatever the game thread last published, as threads of a native game do.
#include "sdk_headers.h"
#include "xbabi.h"
#include "xb.h"
#include "sdk_conv.h"
#include "tier0/guestwindow.h"
#include "eiface.h"
#include "cdll_int.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string.h>
#include <vector>

namespace {

thread_local bool t_game = false;
std::atomic<bool> g_have_game{false};

// The methods of the mod's top-level interfaces: the engine enters the mod through them a few
// times a frame, so records that cannot see every change refresh at their outermost calls.
// Tables are immutable once published (interfaces arrive while the DLLs load).
enum class Entry : uint8_t { None, Server, Client };
struct EntryTable {
    std::vector<std::pair<x86b_gptr, Entry>> fns; // sorted
    x86b_gptr low = ~0u, high = 0;
};
std::atomic<const EntryTable *> g_entries{nullptr};
std::mutex g_entriesLock;

Entry entryOf(x86b_gptr function) {
    const EntryTable *t = g_entries.load(std::memory_order_acquire);
    if (!t || function < t->low || function > t->high) return Entry::None;
    auto it = std::lower_bound(t->fns.begin(), t->fns.end(), std::make_pair(function, Entry::None));
    return it != t->fns.end() && it->first == function ? it->second : Entry::None;
}

// The executable section of the PE image holding a guest code address.
bool codeSection(x86b_gptr address, x86b_gptr &begin, x86b_gptr &end) {
    for (x86b_gptr image = address & ~0xffffu; image >= 0x10000; image -= 0x10000) {
        const auto *p = static_cast<const uint8_t *>(x86b_host(image));
        if (p[0] != 'M' || p[1] != 'Z') continue;
        uint32_t nt;
        memcpy(&nt, p + 0x3c, 4);
        if (nt > 0x1000 || memcmp(p + nt, "PE\0\0", 4) != 0) continue;
        uint16_t sections, optional;
        memcpy(&sections, p + nt + 6, 2);
        memcpy(&optional, p + nt + 20, 2);
        const uint8_t *s = p + nt + 24 + optional;
        for (uint16_t i = 0; i < sections; ++i, s += 40) {
            uint32_t size, rva, flags;
            memcpy(&size, s + 8, 4), memcpy(&rva, s + 12, 4), memcpy(&flags, s + 36, 4);
            if ((flags & 0x20000000) && address >= image + rva && address < image + rva + size) {
                begin = image + rva, end = image + rva + size;
                return true;
            }
        }
        return false;
    }
    return false;
}

// Every method of a guest object's vftable (they run up to the first entry outside its code).
void noteEntries(const char *version, x86b_gptr object, Entry kind) {
    const uint32_t vfptr = *static_cast<const uint32_t *>(x86b_host(object));
    const auto *slots = static_cast<const uint32_t *>(vfptr ? x86b_host(vfptr) : nullptr);
    x86b_gptr begin, end;
    if (!slots || !codeSection(slots[0], begin, end)) {
        xb::log("%s 0x%08x: no vftable in a PE image; its calls refresh nothing", version, object);
        return;
    }
    std::lock_guard guard(g_entriesLock);
    const EntryTable *old = g_entries.load(std::memory_order_relaxed);
    auto *t = new EntryTable(old ? *old : EntryTable{});
    size_t n = 0;
    for (; slots[n] >= begin && slots[n] < end; ++n) {
        t->fns.emplace_back(slots[n], kind);
        t->low = (std::min)(t->low, slots[n]);
        t->high = (std::max)(t->high, slots[n]);
    }
    std::sort(t->fns.begin(), t->fns.end());
    g_entries.store(t, std::memory_order_release); // the old table stays: a reader may hold it
    xb::log("%s 0x%08x: %zu top-level methods", version, object, n);
}

void transition(int to_guest, int call, unsigned depth, x86b_gptr function) {
    const Entry entry = call && depth == 1 ? entryOf(function) : Entry::None;
    xbabi::convars_transition(to_guest != 0, entry != Entry::None);
    if (to_guest) xbsdk::counters_to_guest();
    else xbsdk::refs_to_host();
    if (!t_game) return;
    if (to_guest) {
        xbabi::globals_to_guest(call && depth == 1);
        xbabi::records_to_guest(call != 0, depth);
        xbabi::mouths_to_guest();
        if (entry != Entry::None) xbabi::class_ids_to_guest(entry == Entry::Server);
    } else {
        xbabi::globals_to_host();
        if (!call) xbabi::records_stub_entered(depth);
    }
    xbabi::edicts_transition(to_guest != 0, call != 0, entry == Entry::Server);
}

} // namespace

namespace xbabi {

void *window_alloc(size_t size) {
    void *p = GuestWindow_Alloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void window_free(void *p) { GuestWindow_Free(p); }

void note_game_thread() {
    if (t_game) return;
    if (g_have_game.exchange(true)) {
        xb::log("records are synchronised on one game thread; another thread handed over a record");
        return;
    }
    t_game = true;
}

void install_transition_hook() { x86b_set_transition_hook(transition); }

void note_dll_interface(const char *version, x86b_gptr object) {
    if (!strcmp(version, INTERFACEVERSION_SERVERGAMEDLL) || !strcmp(version, INTERFACEVERSION_SERVERGAMECLIENTS) ||
        !strcmp(version, INTERFACEVERSION_SERVERGAMEENTS))
        noteEntries(version, object, Entry::Server);
    else if (!strcmp(version, CLIENT_DLL_INTERFACE_VERSION))
        noteEntries(version, object, Entry::Client);
}

bool on_game_thread() { return t_game; }

} // namespace xbabi
