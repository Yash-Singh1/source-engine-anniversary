//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: 
//
//=============================================================================//

#ifndef GLOBALVARS_BASE_H
#define GLOBALVARS_BASE_H

#ifdef _WIN32
#pragma once
#endif

#include "tier0/gref.h"

class CSaveRestoreData;

//-----------------------------------------------------------------------------
// Purpose: Global variables used by shared code
//
// 32-bit mod code reads these inline through gpGlobals, so the engine keeps
// them in the i386 layout in the guest window (tier0/guestwindow.h,
// x86bridge/docs/native-abi-layouts.md). Allocate with WindowNew.
//-----------------------------------------------------------------------------
class CGlobalVarsBase
{
public:

	CGlobalVarsBase( bool bIsClient );
	
	// This can be used to filter debug output or to catch the client or server in the act.
	bool IsClient() const;

	// for encoding m_flSimulationTime, m_flAnimTime
	int GetNetworkBase( int nTick, int nEntity );

public:
	
	// Absolute time (per frame still - Use Plat_FloatTime() for a high precision real time 
	//  perf clock, but not that it doesn't obey host_timescale/host_framerate)
	float			realtime;
	// Absolute frame counter
	int				framecount;
	// Non-paused frametime
	float			absoluteframetime;

	// Current time 
	//
	// On the client, this (along with tickcount) takes a different meaning based on what
	// piece of code you're in:
	// 
	//   - While receiving network packets (like in PreDataUpdate/PostDataUpdate and proxies),
	//     this is set to the SERVER TICKCOUNT for that packet. There is no interval between
	//     the server ticks.
	//     [server_current_Tick * tick_interval]
	//
	//   - While rendering, this is the exact client clock 
	//     [client_current_tick * tick_interval + interpolation_amount]
	//
	//   - During prediction, this is based on the client's current tick:
	//     [client_current_tick * tick_interval]
	float			curtime;
	
	// Time spent on last server or client frame (has nothing to do with think intervals)
	float			frametime;
	// current maxplayers setting
	int				maxClients;

	// Simulation ticks
	int				tickcount;

	// Simulation tick interval
	float			interval_per_tick;

	// interpolation amount ( client-only ) based on fraction of next tick which has elapsed
	float			interpolation_amount;
	int				simTicksThisFrame;

	int				network_protocol;

	// current saverestore data (window memory: SaveAllocMemory, or the mod's)
	gref<CSaveRestoreData> pSaveData;

private:
	I386_LAYOUT_FRIEND( CGlobalVarsBase );

	// Set to true in client code.
	bool			m_bClient;

	// 100 (i.e., tickcount is rounded down to this base and then the "delta" from this base is networked
	int				nTimestampNetworkingBase;   
	// 32 (entindex() % nTimestampRandomizeWindow ) is subtracted from gpGlobals->tickcount to set the networking basis, prevents
	//  all of the entities from forcing a new PackedEntity on the same tick (i.e., prevents them from getting lockstepped on this)
	int				nTimestampRandomizeWindow;  
	
};

I386_LAYOUT_CHECK( CGlobalVarsBase )
{
	I386_LAYOUT_SIZE( CGlobalVarsBase, 60 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, realtime, 0 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, framecount, 4 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, absoluteframetime, 8 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, curtime, 12 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, frametime, 16 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, maxClients, 20 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, tickcount, 24 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, interval_per_tick, 28 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, interpolation_amount, 32 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, simTicksThisFrame, 36 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, network_protocol, 40 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, pSaveData, 44 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, m_bClient, 48 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, nTimestampNetworkingBase, 52 );
	I386_LAYOUT_OFFSET( CGlobalVarsBase, nTimestampRandomizeWindow, 56 );
}

inline int CGlobalVarsBase::GetNetworkBase( int nTick, int nEntity )
{
	int nEntityMod = nEntity % nTimestampRandomizeWindow;
	int nBaseTick = nTimestampNetworkingBase * (int)( ( nTick - nEntityMod ) / nTimestampNetworkingBase );
	return nBaseTick;
}

inline CGlobalVarsBase::CGlobalVarsBase( bool bIsClient ) :
	m_bClient( bIsClient ),
	nTimestampNetworkingBase( 100 ),
	nTimestampRandomizeWindow( 32 )
{
}

inline bool CGlobalVarsBase::IsClient() const
{
	return m_bClient;
}

#endif // GLOBALVARS_BASE_H
