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

#else // a 32-bit engine loads Windows game DLLs itself

inline void ForeignGame_SyncClassIDs() {}
inline void ForeignGame_SyncBitWriter( class bf_write * ) {}
inline void ForeignGame_StoreMouth( const class CMouthInfo * ) {}
inline void *ForeignGame_AllocGameObject( size_t nSize ) { return new byte[ nSize ]; }
inline void ForeignGame_FreeGameObject( void *pObject ) { delete[] (byte *)pObject; }

#endif // GUESTWINDOW_REFS

#endif // FOREIGN_GAME_H
