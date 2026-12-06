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

bool ForeignGame_SaveInGuestLayout()
{
	return Plat_ForeignFactoriesAdapted();
}

CSaveRestoreData *ForeignGame_GuestSaveData( CSaveRestoreData *pSaveData )
{
	static void *( *s_pGuest )( CSaveRestoreData * ) = (void *( * )( CSaveRestoreData * ))dlsym( RTLD_DEFAULT, "x86babi_save_data_guest" );
	if ( !pSaveData || !s_pGuest || !ForeignGame_SaveInGuestLayout() )
		return pSaveData;
	return (CSaveRestoreData *)s_pGuest( pSaveData );
}

void ForeignGame_SyncSaveData( CSaveRestoreData *pSaveData, bool bToGuest )
{
	static void ( *s_pSync )( CSaveRestoreData *, int ) = (void ( * )( CSaveRestoreData *, int ))dlsym( RTLD_DEFAULT, "x86babi_save_data_sync" );
	if ( pSaveData && s_pSync && ForeignGame_SaveInGuestLayout() )
		s_pSync( pSaveData, bToGuest ? 1 : 0 );
}

void ForeignGame_SaveMemoryFreed()
{
	static void ( *s_pForget )() = (void ( * )())dlsym( RTLD_DEFAULT, "x86babi_save_data_forget" );
	if ( s_pForget )
		s_pForget();
}

// typedescription_t as the mod's save code walks it (x86bridge/docs/native-abi-layouts.md).
struct typedescription_i386
{
	int32	fieldType;
	uint32	fieldName;
	int32	fieldOffset[ TD_OFFSET_COUNT ];
	uint16	fieldSize;
	int16	flags;
	uint32	externalName;
	uint32	pSaveRestoreOps;
	uint32	inputFunc;
	uint32	td;
	int32	fieldSizeInBytes;
	uint32	override_field;
	int32	override_count;
	float	fieldTolerance;
};
I386_LAYOUT_CHECK( typedescription_i386 )
{
	I386_LAYOUT_SIZE( typedescription_i386, 52 );
	I386_LAYOUT_OFFSET( typedescription_i386, fieldSize, 16 );
	I386_LAYOUT_OFFSET( typedescription_i386, fieldSizeInBytes, 36 );
}

static uint32 GuestString( const char *pString )
{
	return ( pString && *pString ) ? GuestWindow_ToGuest( GuestWindow_String( pString ) ) : 0;
}

typedescription_t *ForeignGame_GuestFields( const datamap_t &map, const int *pOffsets )
{
	if ( !ForeignGame_SaveInGuestLayout() )
		return map.dataDesc;

	// The engine has a handful of these tables; each is converted once.
	static struct { const datamap_t *pMap; typedescription_i386 *pFields; } s_Tables[16];
	static int s_nTables;
	for ( int i = 0; i < s_nTables; i++ )
	{
		if ( s_Tables[i].pMap == &map )
			return (typedescription_t *)s_Tables[i].pFields;
	}

	const int nFields = map.dataNumFields;
	typedescription_i386 *pOut = (typedescription_i386 *)GuestWindow_Alloc( sizeof( typedescription_i386 ) * MAX( nFields, 1 ) );
	memset( pOut, 0, sizeof( typedescription_i386 ) * MAX( nFields, 1 ) );
	for ( int i = 0; i < nFields; i++ )
	{
		const typedescription_t &in = map.dataDesc[i];
		// Only plain fields: the engine's records have no save ops, input functions or embedded maps.
		Assert( !in.pSaveRestoreOps && !in.td && !in.override_field );
		typedescription_i386 &out = pOut[i];
		out.fieldType = in.fieldType;
		out.fieldName = GuestString( in.fieldName );
		out.fieldOffset[ TD_OFFSET_NORMAL ] = pOffsets ? pOffsets[i] : in.fieldOffset[ TD_OFFSET_NORMAL ];
		out.fieldOffset[ TD_OFFSET_PACKED ] = pOffsets ? pOffsets[i] : in.fieldOffset[ TD_OFFSET_PACKED ];
		out.fieldSize = in.fieldSize;
		out.flags = in.flags;
		out.externalName = GuestString( in.externalName );
		out.fieldSizeInBytes = in.fieldSizeInBytes;
		if ( pOffsets )
		{
			// A record in its i386 layout: pointers and string_t are four bytes.
			switch ( in.fieldType )
			{
			case FIELD_EDICT:
			case FIELD_CLASSPTR:
			case FIELD_STRING:
			case FIELD_MODELNAME:
			case FIELD_SOUNDNAME:
			case FIELD_FUNCTION:
				out.fieldSizeInBytes = 4 * in.fieldSize;
				break;
			default:
				break;
			}
		}
		out.fieldTolerance = in.fieldTolerance;
	}
	if ( s_nTables < (int)ARRAYSIZE( s_Tables ) )
	{
		s_Tables[ s_nTables ].pMap = &map;
		s_Tables[ s_nTables ].pFields = pOut;
		s_nTables++;
	}
	return (typedescription_t *)pOut;
}

void ForeignGame_SyncClassIDs()
{
	// libx86bridge_abi.dylib (x86bridge/bridge/engine) is loaded globally by the bridge.
	static void ( *s_pSync )() = (void ( * )())dlsym( RTLD_DEFAULT, "x86babi_sync_class_ids" );
	if ( s_pSync )
		s_pSync();
}

#endif // GUESTWINDOW_REFS
