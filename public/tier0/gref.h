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
	gref( decltype( nullptr ) ) {}

	gref &operator=( T *p ) { Set( p ); return *this; }
	gref &operator=( decltype( nullptr ) ) { m_Guest = 0; return *this; }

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

class gstr
{
public:
	gstr() = default;
	gstr( const char *p ) { Set( p ); }
	gstr( decltype( nullptr ) ) {}

	gstr &operator=( const char *p ) { Set( p ); return *this; }
	gstr &operator=( decltype( nullptr ) ) { m_Guest = 0; return *this; }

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

// Layout checks against the i386 numbers in x86bridge/docs/native-abi-layouts.md.
// They hold in the arm64 build (window layout) and the i386 build (original layout).
#define I386_LAYOUT_SIZE( type, size ) \
	static_assert( sizeof( type ) == ( size ), #type " must match its i386 size" )
#define I386_LAYOUT_OFFSET( type, field, offset ) \
	static_assert( offsetof( type, field ) == ( offset ), #type "::" #field " must match its i386 offset" )

#endif // TIER0_GREF_H
