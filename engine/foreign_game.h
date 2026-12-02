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

// A bridged mod's entity mouth (CMouthInfo, i386 layout) reaches the engine as a native copy
// (x86bridge/bridge/engine/speech.cpp); after writing it, the mixer hands it back.
class CMouthInfo;
void ForeignGame_StoreMouth( const CMouthInfo *pMouth );

// Storage the engine allocates for a game library to construct its own object in
// (CEngineSprite): the mod's heap when a bridged mod runs, else the C++ heap.
void *ForeignGame_AllocGameObject( size_t nSize );
void ForeignGame_FreeGameObject( void *pObject );

// Save and restore with a bridged mod: it reads CSaveRestoreData and typedescription_t in
// their i386 layouts. The bridge keeps an i386 twin of each CSaveRestoreData the engine
// passes (x86bridge/bridge/engine/saverestore.cpp); these reach it where no call does.
class CSaveRestoreData;
struct datamap_t;
struct typedescription_t;
bool ForeignGame_SaveInGuestLayout();
// What gpGlobals->pSaveData holds for pSaveData: the mod's twin, brought up to date.
CSaveRestoreData *ForeignGame_GuestSaveData( CSaveRestoreData *pSaveData );
void ForeignGame_SyncSaveData( CSaveRestoreData *pSaveData, bool bToGuest );
// Save memory was reset; forget every twin.
void ForeignGame_SaveMemoryFreed();
// One of the engine's own field tables in i386 layout, in the window. pOffsets gives the
// record's i386 field offsets in table order, or NULL when they match the native ones.
typedescription_t *ForeignGame_GuestFields( const datamap_t &map, const int *pOffsets = NULL );

#else // a 32-bit engine loads Windows game DLLs itself

inline bool ForeignGame_ProbeInsteadOfRunning( CSysModule *, bool ) { return false; }
inline bool ForeignGame_Probed() { return false; }
inline void ForeignGame_SyncClassIDs() {}
inline void ForeignGame_SyncBitWriter( class bf_write * ) {}
inline void ForeignGame_StoreMouth( const class CMouthInfo * ) {}
inline void *ForeignGame_AllocGameObject( size_t nSize ) { return new byte[ nSize ]; }
inline void ForeignGame_FreeGameObject( void *pObject ) { delete[] (byte *)pObject; }
class CSaveRestoreData;
inline bool ForeignGame_SaveInGuestLayout() { return false; }
inline CSaveRestoreData *ForeignGame_GuestSaveData( CSaveRestoreData *pSaveData ) { return pSaveData; }
inline void ForeignGame_SyncSaveData( CSaveRestoreData *, bool ) {}
inline void ForeignGame_SaveMemoryFreed() {}
#define ForeignGame_GuestFields( map, ... ) ( (map).dataDesc )

#endif // GUESTWINDOW_REFS

#endif // FOREIGN_GAME_H
