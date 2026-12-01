//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: 
//
// $NoKeywords: $
//=============================================================================//

#ifndef PLAYERSTATE_H
#define PLAYERSTATE_H
#ifdef _WIN32
#pragma once
#endif

#include "edict.h"
#include "networkvar.h"
// Only care about this stuff in game/client .dlls
#if defined( CLIENT_DLL )
#include "predictable_entity.h"
#endif

class CPlayerState
{
public:
	DECLARE_CLASS_NOBASE( CPlayerState );
	DECLARE_EMBEDDED_NETWORKVAR();
	
	// This virtual method is necessary to generate a vtable in all cases
	// (DECLARE_PREDICTABLE will generate a vtable also)!
	virtual ~CPlayerState() {}

	// true if the player is dead
	CNetworkVar( bool, deadflag );	
	// Viewing angle (player only)
	QAngle		v_angle;		
	
// The client .dll only cares about deadflag
//  the game and engine .dlls need to worry about the rest of this data
#if !defined( CLIENT_DLL )
	// Player's network name
	string_t	netname;
	// 0:nothing, 1:force view angles, 2:add avelocity
	int			fixangle;
	// delta angle for fixangle == FIXANGLE_RELATIVE
	QAngle		anglechange;
	// flag to single the HLTV/Replay fake client, not transmitted
	bool		hltv;
	bool		replay;
	int			frags;
	int			deaths;
#endif

// NOTE:  Only care about this stuff in game/client dlls
// Put at end in case it has any effect on size of structure
#if defined( GAME_DLL )
	DECLARE_SIMPLE_DATADESC();
#endif

#if defined( CLIENT_DLL )
	DECLARE_PREDICTABLE();
#endif
};

#if !defined( CLIENT_DLL ) && !defined( GAME_DLL )
#include "tier0/gref.h"
#include "tier0/guestwindow.h"

#ifdef GUESTWINDOW_REFS
// The player state of a 32-bit Windows game library (x86bridge): its i386 layout. The
// engine reads and writes whichever layout the object's address says it is.
struct CPlayerState_i386
{
	uint32		m_vtable;
	bool		deadflag;
	QAngle		v_angle;
	uint32		netname;
	int			fixangle;
	QAngle		anglechange;
	bool		hltv;
	bool		replay;
	int			frags;
	int			deaths;
};
I386_LAYOUT_CHECK( CPlayerState_i386 )
{
	I386_LAYOUT_SIZE( CPlayerState_i386, 52 );
	I386_LAYOUT_OFFSET( CPlayerState_i386, v_angle, 8 );
	I386_LAYOUT_OFFSET( CPlayerState_i386, fixangle, 24 );
	I386_LAYOUT_OFFSET( CPlayerState_i386, anglechange, 28 );
	I386_LAYOUT_OFFSET( CPlayerState_i386, hltv, 40 );
	I386_LAYOUT_OFFSET( CPlayerState_i386, frags, 44 );
}
#define PLAYERSTATE_REF_FIELD( type, name ) \
	type &name() const { return GuestWindow_Contains( m_p ) ? ( (CPlayerState_i386 *)m_p )->name : m_p->name; }
#else
#define PLAYERSTATE_REF_FIELD( type, name ) \
	type &name() const { return m_p->name; }
#endif

// The engine's view of IServerGameClients::GetPlayerState.
class CPlayerStateRef
{
public:
	explicit CPlayerStateRef( CPlayerState *p ) : m_p( p ) {}
	bool IsValid() const { return m_p != NULL; }
#ifdef GUESTWINDOW_REFS
	bool deadflag() const { return GuestWindow_Contains( m_p ) ? ( (CPlayerState_i386 *)m_p )->deadflag : (bool)m_p->deadflag; }
#else
	bool deadflag() const { return m_p->deadflag; }
#endif
	PLAYERSTATE_REF_FIELD( QAngle, v_angle )
	PLAYERSTATE_REF_FIELD( int, fixangle )
	PLAYERSTATE_REF_FIELD( QAngle, anglechange )
	PLAYERSTATE_REF_FIELD( bool, hltv )
	PLAYERSTATE_REF_FIELD( bool, replay )
	PLAYERSTATE_REF_FIELD( int, frags )
	PLAYERSTATE_REF_FIELD( int, deaths )

private:
	CPlayerState *m_p;
};
#undef PLAYERSTATE_REF_FIELD
#endif // !CLIENT_DLL && !GAME_DLL

#endif // PLAYERSTATE_H
