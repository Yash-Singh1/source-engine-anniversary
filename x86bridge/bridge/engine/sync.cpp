// Transitions between host and guest code bring the records the bridge keeps in both
// layouts up to date: the side about to run sees what the other side wrote. Cvars, which
// every thread reads, synchronise on any thread under their own lock; the other records
// synchronise on the game thread only, and other threads (sound, material system) read
// whatever the game thread last published, as threads of a native game do.
#include "xbabi.h"
#include "xb.h"
#include "tier0/guestwindow.h"

#include <atomic>
#include <string.h>

namespace {

thread_local bool t_game = false;
std::atomic<bool> g_have_game{false};

void transition(int to_guest, int call, unsigned depth, x86b_gptr) {
    const bool outermost = call && depth == 1;
    xbabi::convars_transition(to_guest != 0, outermost);
    if (!t_game) return;
    if (to_guest) xbabi::globals_to_guest(outermost);
    else xbabi::globals_to_host();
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

bool on_game_thread() { return t_game; }

} // namespace xbabi
