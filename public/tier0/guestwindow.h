//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: The 4 GiB guest window shared with 32-bit mod code.
//
// The native 64-bit engine can run a mod's 32-bit Windows game libraries in
// process (x86bridge). Those libraries read some engine records directly, so
// the engine keeps those records in the i386 layout inside one 4 GiB window of
// its own address space. A 32-bit guest address g is the host address
// base + g. See x86bridge/docs/native-abi-layouts.md.
//
// tier0 reserves the window the first time anything asks for it, before any
// shared record exists, and owns an arena in it for engine records. The
// x86bridge host library adopts the same window when a mod needs it.
//
// In a 32-bit build the whole address space is the window: references are
// plain pointers and the allocator is the C heap.
//=============================================================================//

#ifndef TIER0_GUESTWINDOW_H
#define TIER0_GUESTWINDOW_H
#pragma once

#include "tier0/platform.h"

#if defined( PLATFORM_64BITS ) && defined( POSIX )
#define GUESTWINDOW_REFS 1
#endif

#ifdef GUESTWINDOW_REFS

// Host address of guest address 0. Set before the first window allocation
// returns, so any nonzero reference can be converted without a check.
PLATFORM_INTERFACE uint8 *g_pGuestWindowBase;

// Reserve the window if needed and return its base, or NULL if it cannot be
// reserved.
PLATFORM_INTERFACE uint8 *GuestWindow_Base();

// Arena allocations inside the window: 16-byte aligned, zero filled, usable
// from static constructors. Free and Realloc accept NULL.
PLATFORM_INTERFACE void *GuestWindow_Alloc( size_t nSize );
PLATFORM_INTERFACE void *GuestWindow_Realloc( void *pMem, size_t nSize );
PLATFORM_INTERFACE void GuestWindow_Free( void *pMem );
PLATFORM_INTERFACE size_t GuestWindow_Size( const void *pMem );

// A window copy of a string that lives as long as the process. Equal strings
// share one copy. A string already in the window is returned unchanged.
PLATFORM_INTERFACE const char *GuestWindow_String( const char *pString );

// Host shadows of 32-bit slots. A slot at guest address g (4-byte aligned)
// that must refer to a native object has a 16-byte host entry at
// g_pGuestWindowShadow[g / 4]: the native pointer, the slot value it was made
// for and, for a guest object resolved through GuestWindow_Resolve, the
// resolve epoch it was resolved in. Reserved with the window; pages are
// committed when first touched.
struct GuestWindowShadow
{
	void *pHost;
	uint32 nGuest;
	uint32 nEpoch;
};
PLATFORM_INTERFACE GuestWindowShadow *g_pGuestWindowShadow;

// Turns a guest object written into a slot by mod code into the native object
// the engine uses (the adapter lane's proxy). pType names the slot's pointee
// type. Returns NULL when there is none.
typedef void *( *GuestWindowResolveFn )( uint32 nGuest, const char *pType );
PLATFORM_INTERFACE void GuestWindow_SetResolver( GuestWindowResolveFn pResolver );
PLATFORM_INTERFACE void *GuestWindow_Resolve( uint32 nGuest, const char *pType );

// A resolved shadow is good for the resolve epoch it was made in. The resolver
// starts a new epoch (GuestWindow_InvalidateResolved) when a native object it
// returned is destroyed: mod code frees its objects and stores new ones at the
// same address without telling the engine, so the slot value alone cannot tell
// a live shadow from one that names a destroyed proxy. Every resolved shadow
// is then resolved again on its next read. Native slots (Set) never expire.
PLATFORM_INTERFACE uint32 g_nGuestWindowResolveEpoch;
PLATFORM_INTERFACE void GuestWindow_InvalidateResolved();

inline uint32 GuestWindow_ResolveEpoch()
{
	return __atomic_load_n( &g_nGuestWindowResolveEpoch, __ATOMIC_ACQUIRE );
}

// Engine code about to hand an untyped pointer to mod code names the record it
// points to ("solid_t"), so the bridge can convert it. One note per thread;
// CGuestWindowRecordNote scopes it. GuestWindow_RecordType( p ) returns the
// type noted for p, or NULL.
PLATFORM_INTERFACE void GuestWindow_NoteRecord( const void *p, const char *pType );
PLATFORM_INTERFACE const char *GuestWindow_RecordType( const void *p );

// The guest range of tier0's arena, [*pStart, *pEnd). The bridge marks it as
// taken so guest allocations never land there.
PLATFORM_INTERFACE void GuestWindow_ArenaRange( uint32 *pStart, uint32 *pEnd );

inline bool GuestWindow_Contains( const void *p )
{
	return g_pGuestWindowBase && (uintp)p - (uintp)g_pGuestWindowBase < ( (uint64)1 << 32 );
}

inline uint32 GuestWindow_ToGuest( const void *p )
{
	return p ? (uint32)( (uintp)p - (uintp)g_pGuestWindowBase ) : 0;
}

inline void *GuestWindow_ToHost( uint32 g )
{
	return g ? g_pGuestWindowBase + g : NULL;
}

class CGuestWindowRecordNote
{
public:
	CGuestWindowRecordNote( const void *p, const char *pType ) { GuestWindow_NoteRecord( p, pType ); }
	~CGuestWindowRecordNote() { GuestWindow_NoteRecord( NULL, NULL ); }
};

#else // 32-bit: the address space is the window

#include <stdlib.h>
#include <string.h>

inline uint8 *GuestWindow_Base() { return NULL; }
inline void *GuestWindow_Alloc( size_t nSize ) { return calloc( 1, nSize ? nSize : 1 ); }
inline void *GuestWindow_Realloc( void *pMem, size_t nSize ) { return realloc( pMem, nSize ); }
inline void GuestWindow_Free( void *pMem ) { free( pMem ); }
inline const char *GuestWindow_String( const char *pString ) { return pString; }
inline bool GuestWindow_Contains( const void * ) { return true; }
inline uint32 GuestWindow_ToGuest( const void *p ) { return (uint32)(uintp)p; }
inline void *GuestWindow_ToHost( uint32 g ) { return (void *)(uintp)g; }
class CGuestWindowRecordNote
{
public:
	CGuestWindowRecordNote( const void *, const char * ) {}
};

#endif // GUESTWINDOW_REFS

//-----------------------------------------------------------------------------
// Foreign modules: Windows game libraries loaded through x86bridge.
//
// tier1's Sys_LoadModule falls back to these when a mod's bin directory holds a
// PE32 .dll and no native library. The x86bridge host library implements them;
// tier0 loads it on first use and keeps the module registry, so every module's
// copy of tier1 sees the same handles.
//-----------------------------------------------------------------------------
#ifdef GUESTWINDOW_REFS

typedef void *( *ForeignCreateInterfaceFn )( const char *pName, int *pReturnCode );

// True when pPath (a .dll) is a 32-bit x86 PE image.
PLATFORM_INTERFACE bool Plat_IsForeignModuleFile( const char *pPath );
// Load a PE32 module. Returns an opaque handle, or NULL with a console message.
PLATFORM_INTERFACE void *Plat_LoadForeignModule( const char *pPath );
PLATFORM_INTERFACE bool Plat_IsForeignModule( const void *hModule );
PLATFORM_INTERFACE void Plat_UnloadForeignModule( void *hModule );
// A host-callable CreateInterface for the module, or NULL.
PLATFORM_INTERFACE ForeignCreateInterfaceFn Plat_GetForeignFactory( void *hModule );
// Call the module's CreateInterface and return the raw 32-bit guest pointer,
// without any interface adapter. 0 on failure.
PLATFORM_INTERFACE uint32 Plat_ForeignCreateInterfaceRaw( void *hModule, const char *pName, int *pReturnCode );
// True once an interface adapter is attached, so the foreign factories return
// usable native interfaces.
PLATFORM_INTERFACE bool Plat_ForeignFactoriesAdapted();
// Unload every foreign module and stop the bridge. Call with no guest code running.
PLATFORM_INTERFACE void Plat_ShutdownForeignModules();

#else

inline bool Plat_IsForeignModuleFile( const char * ) { return false; }
inline void *Plat_LoadForeignModule( const char * ) { return NULL; }
inline bool Plat_IsForeignModule( const void * ) { return false; }
inline void Plat_UnloadForeignModule( void * ) {}

#endif // GUESTWINDOW_REFS

#endif // TIER0_GUESTWINDOW_H
