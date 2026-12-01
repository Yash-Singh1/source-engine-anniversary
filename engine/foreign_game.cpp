//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Game libraries that are 32-bit Windows DLLs (see foreign_game.h).
//
//=============================================================================//

#include "quakedef.h"
#include "foreign_game.h"
#include "filesystem_engine.h"
#include "cdll_int.h"
#include "eiface.h"
#include "tier0/guestwindow.h"

#ifdef GUESTWINDOW_REFS

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

static bool s_bProbed;

bool ForeignGame_Probed()
{
	return s_bProbed;
}

static uint32 ProbeInterface( CSysModule *pModule, const char *pLibrary, const char *pInterface )
{
	if ( !pModule || !Plat_IsForeignModule( pModule ) )
	{
		Msg( "x86bridge probe: %s is not a 32-bit Windows module\n", pLibrary );
		return 0;
	}
	int nReturnCode = 1;
	uint32 nGuest = Plat_ForeignCreateInterfaceRaw( pModule, pInterface, &nReturnCode );
	Msg( "x86bridge probe: %s CreateInterface(\"%s\") = guest 0x%08x, return code %d\n",
		 pLibrary, pInterface, nGuest, nReturnCode );
	return nGuest;
}

bool ForeignGame_ProbeInsteadOfRunning( CSysModule *pLoaded, bool bClient )
{
	if ( !Plat_IsForeignModule( pLoaded ) || Plat_ForeignFactoriesAdapted() )
		return false;

	Msg( "x86bridge probe: the mod's game libraries are 32-bit Windows DLLs and no interface "
		 "adapters are attached; probing them instead of starting the mod\n" );
	CSysModule *pClient = bClient ? pLoaded : g_pFileSystem->LoadModule( "client", "GAMEBIN", false );
	CSysModule *pServer = bClient ? g_pFileSystem->LoadModule( "server", "GAMEBIN", false ) : pLoaded;

	uint32 nClient = ProbeInterface( pClient, "client.dll", CLIENT_DLL_INTERFACE_VERSION );
	uint32 nServer = ProbeInterface( pServer, "server.dll", INTERFACEVERSION_SERVERGAMEDLL );
	bool bSuccess = nClient && nServer;
	Msg( "x86bridge probe: %s\n", bSuccess ? "both game interfaces obtained" : "FAILED" );

	if ( pServer )
		Sys_UnloadModule( pServer );
	if ( pClient )
		Sys_UnloadModule( pClient );
	Plat_ShutdownForeignModules();

	s_bProbed = bSuccess;
	return true;
}

#endif // GUESTWINDOW_REFS
