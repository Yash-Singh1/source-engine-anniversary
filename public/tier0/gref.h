//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: 32-bit references into the guest window, for records stored in the
//			i386 layout (see tier0/guestwindow.h).
//
// gref<T>   a pointer field of an i386 record: a 32-bit guest address. Reads as
//			 T *; assigning a T * outside the window is a bug.
// gstr      a const char * field: assigning a host string interns a window copy.
// WindowNew<T>(args)
//			 construct an i386-layout object in window memory. Engine globals of
//			 such types become references: T &g_Name = *WindowNew<T>(...);
//
// In a 32-bit build these are a plain pointer, a plain const char * and a heap
// object, so the i386 layout there is the original one.
//=============================================================================//

#ifndef TIER0_GREF_H
#define TIER0_GREF_H
#pragma once

#include "tier0/guestwindow.h"
#include "tier0/dbg.h"
#include <new>

#ifdef GUESTWINDOW_REFS

template < class T >
class gref
{
public:
	gref() = default;
	gref( T *p ) { Set( p ); }

	gref &operator=( T *p ) { Set( p ); return *this; }

	operator T *() const { return Get(); }
	T *operator->() const { return Get(); }
	T &operator*() const { return *Get(); }

	T *Get() const { return (T *)GuestWindow_ToHost( m_Guest ); }
	uint32 Guest() const { return m_Guest; }
	void SetGuest( uint32 g ) { m_Guest = g; }

private:
	void Set( T *p )
	{
		AssertMsg( !p || GuestWindow_Contains( p ), "gref: pointer outside the guest window" );
		m_Guest = GuestWindow_ToGuest( p );
	}

	uint32 m_Guest = 0;
};

// Arithmetic and comparisons go through the T * conversion.

// A pointer field of an i386 record whose pointee is a native C++ object (an
// entity, a networkable): the four bytes hold what mod code expects there, and
// the native pointer lives in the slot's host shadow (tier0/guestwindow.h).
// Native writes store the pointer in the shadow and a marker in the slot. A
// guest object that mod code stored inline is resolved through
// GuestWindow_Resolve and cached for the current resolve epoch. The record
// must live in the window.
template < class T >
class hostslot
{
public:
	enum { kNative = 1 };	// slot value for a native object; never a guest address

	hostslot() = default;
	hostslot( const hostslot &other ) { CopyFrom( other ); }
	hostslot &operator=( const hostslot &other ) { CopyFrom( other ); return *this; }
	hostslot &operator=( T *p ) { Set( p ); return *this; }

	operator T *() const { return Get(); }
	T *operator->() const { return Get(); }

	T *Get() const
	{
		if ( !m_Guest )
			return NULL;
		GuestWindowShadow &shadow = Shadow();
		if ( shadow.nGuest == m_Guest && ( m_Guest == kNative || shadow.nEpoch == GuestWindow_ResolveEpoch() ) )
			return (T *)shadow.pHost;
		return Resolve();
	}

	void Set( T *p )
	{
		GuestWindowShadow &shadow = Shadow();
		shadow.pHost = p;
		shadow.nGuest = m_Guest = p ? kNative : 0;
		shadow.nEpoch = 0;
	}

	// For the adapter lane: a guest object and its native counterpart.
	void SetGuest( uint32 nGuest, T *pNative )
	{
		GuestWindowShadow &shadow = Shadow();
		shadow.pHost = pNative;
		shadow.nGuest = m_Guest = nGuest;
		shadow.nEpoch = GuestWindow_ResolveEpoch();
	}
	uint32 Guest() const { return m_Guest; }

private:
	GuestWindowShadow &Shadow() const
	{
		AssertMsg( GuestWindow_Contains( this ), "hostslot: record outside the guest window" );
		return g_pGuestWindowShadow[GuestWindow_ToGuest( this ) >> 2];
	}

	T *Resolve() const
	{
		// Read first: an invalidation during the resolve must expire this shadow.
		const uint32 nEpoch = GuestWindow_ResolveEpoch();
		// __PRETTY_FUNCTION__ names T ("... [T = IServerNetworkable]").
		T *p = (T *)GuestWindow_Resolve( m_Guest == kNative ? 0 : m_Guest, __PRETTY_FUNCTION__ );
		GuestWindowShadow &shadow = Shadow();
		shadow.pHost = p;
		shadow.nGuest = m_Guest;
		shadow.nEpoch = nEpoch;
		return p;
	}

	void CopyFrom( const hostslot &other )
	{
		if ( other.m_Guest == kNative || !other.m_Guest )
			Set( other.Get() );
		else
			SetGuest( other.m_Guest, other.Get() );
	}

	uint32 m_Guest = 0;
};

class gstr
{
public:
	gstr() = default;
	gstr( const char *p ) { Set( p ); }

	gstr &operator=( const char *p ) { Set( p ); return *this; }

	operator const char *() const { return Get(); }
	const char *Get() const { return (const char *)GuestWindow_ToHost( m_Guest ); }
	uint32 Guest() const { return m_Guest; }
	void SetGuest( uint32 g ) { m_Guest = g; }

private:
	void Set( const char *p ) { m_Guest = GuestWindow_ToGuest( p ? GuestWindow_String( p ) : NULL ); }

	uint32 m_Guest = 0;
};

#else // 32-bit

template < class T > using gref = T *;
template < class T > using hostslot = T *;
typedef const char *gstr;

#endif // GUESTWINDOW_REFS

template < class T, class... Args >
T *WindowNew( Args... args )
{
	void *pMem = GuestWindow_Alloc( sizeof( T ) );
	if ( !pMem )
		Error( "Cannot allocate %u bytes in the guest window\n", (unsigned)sizeof( T ) );
	return new ( pMem ) T( args... );
}

template < class T >
void WindowDelete( T *p )
{
	if ( p )
	{
		p->~T();
		GuestWindow_Free( p );
	}
}

// Owns one window object for a scope.
template < class T >
class CWindowScoped
{
public:
	template < class... Args >
	explicit CWindowScoped( Args... args ) : m_pObject( WindowNew<T>( args... ) ) {}
	~CWindowScoped() { WindowDelete( m_pObject ); }
	CWindowScoped( const CWindowScoped & ) = delete;
	CWindowScoped &operator=( const CWindowScoped & ) = delete;

	T &operator*() const { return *m_pObject; }
	T *operator->() const { return m_pObject; }
	T *Get() const { return m_pObject; }

private:
	T *m_pObject;
};

// Layout checks against the i386 numbers in x86bridge/docs/native-abi-layouts.md.
// They hold in the arm64 build (window layout) and the i386 build (original layout).
#define I386_LAYOUT_SIZE( type, size ) \
	static_assert( sizeof( type ) == ( size ), #type " must match its i386 size" )
#define I386_LAYOUT_OFFSET( type, field, offset ) \
	_Pragma( "clang diagnostic push" ) _Pragma( "clang diagnostic ignored \"-Winvalid-offsetof\"" ) \
	static_assert( offsetof( type, field ) == ( offset ), #type "::" #field " must match its i386 offset" ); \
	_Pragma( "clang diagnostic pop" )
// Classes with private fields befriend their checker: I386_LAYOUT_FRIEND( CFoo ) in
// the class, then I386_LAYOUT_CHECK( CFoo ) { I386_LAYOUT_OFFSET( ... ) ... } after it.
#define I386_LAYOUT_FRIEND( type ) friend struct I386Layout_##type
#define I386_LAYOUT_CHECK( type ) struct I386Layout_##type { static void Check(); }; inline void I386Layout_##type::Check()

#endif // TIER0_GREF_H
