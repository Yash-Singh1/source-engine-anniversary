//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Defines the more complete set of operations on the string_t defined
// 			These should be used instead of direct manipulation to allow more
//			flexibility in future ports or optimization.
//
// $NoKeywords: $
//=============================================================================//

#ifndef STRING_T_H
#define STRING_T_H

#if defined( _WIN32 )
#pragma once
#endif

#ifndef NO_STRING_T

#ifdef WEAK_STRING_T

typedef int	string_t;

//-----------------------------------------------------------------------------
// Purpose: The correct way to specify the NULL string as a constant.
//-----------------------------------------------------------------------------

#define NULL_STRING			0

//-----------------------------------------------------------------------------
// Purpose: Given a string_t, make a C string. By convention the result string 
// 			pointer should be considered transient and should not be stored.
//-----------------------------------------------------------------------------

#define STRING( offset )	( ( offset ) ? reinterpret_cast<const char *>( offset ) : "" )

//-----------------------------------------------------------------------------
// Purpose: Given a C string, obtain a string_t
//-----------------------------------------------------------------------------

#define MAKE_STRING( str )	( ( *str != 0 ) ? reinterpret_cast<int>( str ) : 0 )

//-----------------------------------------------------------------------------

#define IDENT_STRINGS( s1, s2 )	*((void **)&(s1)) == *((void **)&(s2))
typedef string_t gstring_t;

//-----------------------------------------------------------------------------

#else // Strong string_t

#include "tier0/guestwindow.h"

//-----------------------------------------------------------------------------

struct string_t
{
public:
	bool operator!() const							{ return ( pszValue == NULL );			}
	bool operator==( const string_t &rhs ) const	{ return ( pszValue == rhs.pszValue );	}
	bool operator!=( const string_t &rhs ) const	{ return ( pszValue != rhs.pszValue );	}
	bool operator<( const string_t &rhs ) const		{ return ((void *)pszValue < (void *)rhs.pszValue ); }

	const char *ToCStr() const						{ return ( pszValue ) ? pszValue : ""; 	}
	
protected:
	const char *pszValue;
};

//-----------------------------------------------------------------------------

struct castable_string_t : public string_t // string_t is used in unions, hence, no constructor allowed
{
	castable_string_t()							{ pszValue = NULL; }
	castable_string_t( const char *pszFrom )	{ pszValue = (pszFrom && *pszFrom) ? pszFrom : 0; }
};

//-----------------------------------------------------------------------------
// Purpose: The correct way to specify the NULL string as a constant.
//-----------------------------------------------------------------------------

//-----------------------------------------------------------------------------
// A string_t field of a record shared with 32-bit mod code (tier0/guestwindow.h):
// four bytes holding a guest window address. Assigning a string_t stores a window
// copy of its text; reading gives a string_t back.
//-----------------------------------------------------------------------------
#ifdef GUESTWINDOW_REFS
struct gstring_t
{
public:
	gstring_t() : m_Guest( 0 ) {}
	gstring_t( const string_t &other ) { Set( other.ToCStr() ); }
	gstring_t &operator=( const string_t &other ) { Set( other.ToCStr() ); return *this; }
	operator string_t() const { return castable_string_t( Get() ); }

	bool operator!() const { return m_Guest == 0; }
	bool operator==( const string_t &rhs ) const { return string_t( *this ) == rhs; }
	bool operator!=( const string_t &rhs ) const { return string_t( *this ) != rhs; }
	const char *ToCStr() const { return m_Guest ? Get() : ""; }

private:
	const char *Get() const { return (const char *)GuestWindow_ToHost( m_Guest ); }
	void Set( const char *p ) { m_Guest = ( p && *p ) ? GuestWindow_ToGuest( GuestWindow_String( p ) ) : 0; }

	uint32 m_Guest;
};
#else
typedef string_t gstring_t;
#endif

#define NULL_STRING			castable_string_t()

//-----------------------------------------------------------------------------
// Purpose: Given a string_t, make a C string. By convention the result string 
// 			pointer should be considered transient and should not be stored.
//-----------------------------------------------------------------------------

#define STRING( string_t_obj )	(string_t_obj).ToCStr()

//-----------------------------------------------------------------------------
// Purpose: Given a C string, obtain a string_t
//-----------------------------------------------------------------------------

#define MAKE_STRING( c_str )	castable_string_t( c_str )

//-----------------------------------------------------------------------------

#define IDENT_STRINGS( s1, s2 )	*((void **)&(s1)) == *((void **)&(s2))

//-----------------------------------------------------------------------------

inline void NetworkVarConstruct( string_t &x ) { x = NULL_STRING; }

#endif

#else	// NO_STRING_T

typedef const char *string_t;
#define NULL_STRING				0
#define STRING( c_str )			( c_str )
#define MAKE_STRING( c_str )	( c_str )
#define IDENT_STRINGS( s1, s2 )	*((void **)&(s1)) == *((void **)&(s2))
// See gstring_t above: a four-byte window string in shared records.
#include "tier0/gref.h"
typedef gstr gstring_t;

#endif	// NO_STRING_T

//=============================================================================

#endif // STRING_T_H
