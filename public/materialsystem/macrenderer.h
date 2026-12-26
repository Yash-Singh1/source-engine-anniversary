//========= Copyright Valve Corporation, All rights reserved. ============//
//
// The launcher runs before the game's MOD and ROOT_MOD search paths exist.
//
//===========================================================================//

#pragma once

#include <limits.h>
#include "tier0/icommandline.h"
#include "tier1/strtools.h"

#define MAC_VIDEO_CONFIG "videoconfig_mac.cfg"
#define MAC_METAL_START_MARKER "videoconfig_mac.pending"
#define MAC_RENDERER_SETTING "mat_renderer_mac"

inline void MacVideoFile( char *pPath, int nSize, const char *pName )
{
	const char *pGame = CommandLine()->ParmValue( "-game", CommandLine()->ParmValue( "-defaultgamedir", "hl2" ) );
	char gameDir[PATH_MAX];
	V_MakeAbsolutePath( gameDir, sizeof( gameDir ), pGame );
	V_ComposeFileName( gameDir, pName, pPath, nSize );
}
