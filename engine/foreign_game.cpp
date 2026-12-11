//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Game libraries that are 32-bit Windows DLLs (see foreign_game.h).
//
//=============================================================================//

#include "quakedef.h"
#include "foreign_game.h"
#include "tier0/guestwindow.h"
#include "tier0/guestheap.h"
#include "datamap.h"
#include "tier0/gref.h"
#include <dlfcn.h>

#ifdef GUESTWINDOW_REFS

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

void ForeignGame_SyncBitWriter( bf_write *pWriter )
{
	static void ( *s_pSync )( bf_write * ) = (void ( * )( bf_write * ))dlsym( RTLD_DEFAULT, "x86babi_sync_bf_write" );
	if ( s_pSync )
		s_pSync( pWriter );
}

void ForeignGame_StoreMouth( const CMouthInfo *pMouth )
{
	// Looked up once the adapters are attached; a native game never has them.
	static void ( *s_pStore )( const CMouthInfo * );
	if ( !s_pStore )
	{
		if ( !pMouth || !Plat_ForeignFactoriesAdapted() )
			return;
		s_pStore = (void ( * )( const CMouthInfo * ))dlsym( RTLD_DEFAULT, "x86babi_store_mouth" );
		if ( !s_pStore )
			return;
	}
	s_pStore( pMouth );
}

void *ForeignGame_AllocGameObject( size_t nSize )
{
	if ( uint32 nGuest = GuestHeap_Alloc( nSize ) )
	{
		memset( GuestWindow_ToHost( nGuest ), 0, nSize );
		return GuestWindow_ToHost( nGuest );
	}
	return new byte[ nSize ];
}

void ForeignGame_FreeGameObject( void *pObject )
{
	if ( pObject && GuestWindow_Contains( pObject ) )
		GuestHeap_Free( GuestWindow_ToGuest( pObject ) );
	else
		delete[] (byte *)pObject;
}

void ForeignGame_SyncClassIDs()
{
	// libx86bridge_abi.dylib (x86bridge/bridge/engine) is loaded globally by the bridge.
	static void ( *s_pSync )() = (void ( * )())dlsym( RTLD_DEFAULT, "x86babi_sync_class_ids" );
	if ( s_pSync )
		s_pSync();
}

#endif // GUESTWINDOW_REFS
