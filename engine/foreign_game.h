//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Game libraries that are 32-bit Windows DLLs, loaded in process
//			through x86bridge (see tier0/guestwindow.h).
//
//=============================================================================//

#ifndef FOREIGN_GAME_H
#define FOREIGN_GAME_H
#pragma once

#include "tier0/guestwindow.h"

class CSysModule;

#ifdef GUESTWINDOW_REFS

// Called after the client or server library loads. When it is a 32-bit Windows
// DLL and no interface adapters are attached yet, this loads the other game
// library too, asks both for their main interfaces, logs the raw guest pointers,
// unloads them and returns true: the engine then stops starting the mod and
// shuts down normally. Returns false otherwise.
bool ForeignGame_ProbeInsteadOfRunning( CSysModule *pLoaded, bool bClient );

// True after the probe ran; the engine exits with success.
bool ForeignGame_Probed();

#else // a 32-bit engine loads Windows game DLLs itself

inline bool ForeignGame_ProbeInsteadOfRunning( CSysModule *, bool ) { return false; }
inline bool ForeignGame_Probed() { return false; }

#endif // GUESTWINDOW_REFS

#endif // FOREIGN_GAME_H
