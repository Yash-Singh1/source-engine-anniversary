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

// The engine assigned class IDs to the native copies of a bridged mod's client or
// server classes; copy them into the mod's own records.
void ForeignGame_SyncClassIDs();

// A bridged mod filled an engine bit writer through a window copy; bring it back.
class bf_write;
void ForeignGame_SyncBitWriter( bf_write *pWriter );

// Storage the engine allocates for a game library to construct its own object in
// (CEngineSprite): the mod's heap when a bridged mod runs, else the C++ heap.
void *ForeignGame_AllocGameObject( size_t nSize );
void ForeignGame_FreeGameObject( void *pObject );

#else // a 32-bit engine loads Windows game DLLs itself

inline bool ForeignGame_ProbeInsteadOfRunning( CSysModule *, bool ) { return false; }
inline bool ForeignGame_Probed() { return false; }
inline void ForeignGame_SyncClassIDs() {}
inline void ForeignGame_SyncBitWriter( class bf_write * ) {}
inline void *ForeignGame_AllocGameObject( size_t nSize ) { return new byte[ nSize ]; }
inline void ForeignGame_FreeGameObject( void *pObject ) { delete[] (byte *)pObject; }

#endif // GUESTWINDOW_REFS

#endif // FOREIGN_GAME_H
