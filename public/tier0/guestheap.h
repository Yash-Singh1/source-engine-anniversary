//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: The heap 32-bit mod code allocates from (its g_pMemAlloc), for
//			engine code that grows or frees containers the mod owns.
//
// The x86bridge host library installs it when it starts. Addresses are 32-bit
// guest addresses (tier0/guestwindow.h). See tier1/utl_i386.h.
//=============================================================================//

#ifndef TIER0_GUESTHEAP_H
#define TIER0_GUESTHEAP_H
#pragma once

#include "tier0/guestwindow.h"

#ifdef GUESTWINDOW_REFS

struct GuestHeapFuncs_t
{
	uint32 ( *pAlloc )( size_t nSize, int bClear );
	uint32 ( *pRealloc )( uint32 nGuest, size_t nSize );
	int ( *pFree )( uint32 nGuest );
	size_t ( *pSize )( uint32 nGuest );
};

PLATFORM_INTERFACE void GuestHeap_Install( const GuestHeapFuncs_t *pFuncs );
// 0 (and no allocation) until a bridge is running.
PLATFORM_INTERFACE uint32 GuestHeap_Alloc( size_t nSize );
PLATFORM_INTERFACE uint32 GuestHeap_Realloc( uint32 nGuest, size_t nSize );
PLATFORM_INTERFACE void GuestHeap_Free( uint32 nGuest );

#endif // GUESTWINDOW_REFS

#endif // TIER0_GUESTHEAP_H
