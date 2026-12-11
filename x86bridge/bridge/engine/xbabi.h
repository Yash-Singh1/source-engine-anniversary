// Shared parts of libx86bridge_abi.dylib (bridge/engine).
#pragma once

#include "x86bridge.h"

#include <stddef.h>

namespace xbabi {

// Window memory the bridge owns: zero filled, 16-byte aligned.
void *window_alloc(size_t size);
void window_free(void *p);

// Records the bridge keeps in both layouts are synchronised on the thread that runs the game
// (the one that hands the mod its globals), at every transition between host and guest code.
void note_game_thread();
bool on_game_thread();

// Called at every synced transition (sync.cpp), installed when the bridge attaches.
void install_transition_hook();
// The mod's DLLs hand out an interface (sync.cpp keeps the methods of the top-level ones).
void note_dll_interface(const char *version, x86b_gptr object);

// convars.cpp
void install_convar_hooks();
void convars_transition(bool to_guest, bool top_level);

// saverestore.cpp: the i386 CSaveRestoreData's size.
constexpr size_t SaveDataGuestSize = 1440;

// records.cpp: CPlayerState and PVSInfo_t twins; their engine-side changes go back to the mod's
// records when the host stub they were handed over in returns to guest code, or, handed over
// outside a stub, when guest code next runs on the game thread.
void install_record_hooks();
void records_stub_entered(unsigned depth);
void records_to_guest(bool call, unsigned depth);

// datatables.cpp: class IDs the engine assigned, into the mod's client or server classes.
void class_ids_to_guest(bool server);
// speech.cpp: the engine's writes to mouth records, into the mod's.
void mouths_to_guest();

// globals.cpp
void install_globals_hooks();
void globals_to_guest(bool outermost);
void globals_to_host();

// edicts.cpp
void install_edict_hooks();
void edicts_transition(bool to_guest, bool call, bool server_entry);

} // namespace xbabi
