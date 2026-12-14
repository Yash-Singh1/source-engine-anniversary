//===========================================================================//
//
// Purpose: Follow a sourcemods entry's "LinkedGameDir" to the game it stands for, and
//			mark games that ship only Windows game libraries.
//
//===========================================================================//

#include "gamelink.h"

#if defined( OSX ) && defined( __aarch64__ )

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <SDL.h>

#include "tier0/icommandline.h"
#include "tier1/KeyValues.h"
#include "tier1/strtools.h"
#include "tier1/utlbuffer.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

static KeyValues *LoadGameInfo( const char *pModDir )
{
	char szFile[PATH_MAX];
	V_snprintf( szFile, sizeof( szFile ), "%s/gameinfo.txt", pModDir );
	FILE *fp = fopen( szFile, "rb" );
	if ( !fp )
		return NULL;

	CUtlBuffer text;
	char chunk[4096];
	while ( size_t nRead = fread( chunk, 1, sizeof( chunk ), fp ) )
	{
		text.Put( chunk, (int)nRead );
	}
	fclose( fp );
	// Two terminators, in case the file is UTF-16.
	text.PutChar( '\0' );
	text.PutChar( '\0' );

	KeyValues *pGameInfo = new KeyValues( "GameInfo" );
	if ( !pGameInfo->LoadFromBuffer( szFile, (const char *)text.Base() ) )
	{
		pGameInfo->deleteThis();
		return NULL;
	}
	return pGameInfo;
}

// The absolute directory -game names.
static bool GetModDir( char (&szModDir)[PATH_MAX] )
{
	const char *pGame = CommandLine()->ParmValue( "-game" );
	if ( !pGame || !pGame[0] )
		return false;

	char szStartDir[PATH_MAX];
	if ( !getcwd( szStartDir, sizeof( szStartDir ) ) )
		return false;
	const char *pBaseOverride = CommandLine()->ParmValue( "-basedir" );
	char szWorkingDir[PATH_MAX];
	V_MakeAbsolutePath( szWorkingDir, sizeof( szWorkingDir ), pBaseOverride ? pBaseOverride : ".", szStartDir );
	V_MakeAbsolutePath( szModDir, sizeof( szModDir ), pGame, szWorkingDir );
	V_RemoveDotSlashes( szModDir );
	V_StripTrailingSlash( szModDir );
	return true;
}

static bool IsFile( const char *pDir, const char *pName )
{
	char szPath[PATH_MAX];
	V_snprintf( szPath, sizeof( szPath ), "%s/%s", pDir, pName );
	struct stat info;
	return stat( szPath, &info ) == 0 && S_ISREG( info.st_mode );
}

// tier1/interface.cpp: false for a Mach-O built only for other architectures.
bool Sys_IsLoadableModule( const char *pPath );

// A library this process can load: an old mod's i386 client.dylib doesn't count.
static bool IsNativeLibrary( const char *pDir, const char *pName )
{
	char szPath[PATH_MAX];
	V_snprintf( szPath, sizeof( szPath ), "%s/%s", pDir, pName );
	return IsFile( pDir, pName ) && Sys_IsLoadableModule( szPath );
}

void MarkWindowsOnlyGame()
{
	char szModDir[PATH_MAX];
	if ( CommandLine()->FindParm( "-x86bridge" ) || !GetModDir( szModDir ) )
		return;
	if ( IsFile( szModDir, "bin/client.dll" ) && !IsNativeLibrary( szModDir, "bin/client" DLL_EXT_STRING ) &&
		 !IsNativeLibrary( szModDir, "bin/libclient" DLL_EXT_STRING ) )
	{
		fprintf( stderr, "%s has no game libraries for this Mac, only Windows ones: running them through x86bridge\n", szModDir );
		CommandLine()->AppendParm( "-x86bridge", NULL );
	}
}

// A game that Steam on macOS cannot install or start itself (a Windows-only standalone
// Source app, such as Entropy : Zero 2) is offered through a small folder in sourcemods:
// its gameinfo.txt carries the name, icon and SteamAppId 220 Steam needs to list and
// launch it, and "LinkedGameDir" names the real game directory. -game is pointed there,
// so the game runs exactly as with -game <real dir>.
int FollowGameLink()
{
	char szModDir[PATH_MAX];
	if ( !GetModDir( szModDir ) )
		return -1;

	KeyValues *pGameInfo = LoadGameInfo( szModDir );
	if ( !pGameInfo )
		return -1;
	const char *pLinked = pGameInfo->GetString( "LinkedGameDir", "" );
	if ( !pLinked[0] )
	{
		pGameInfo->deleteThis();
		return -1;
	}

	char szTarget[PATH_MAX];
	V_MakeAbsolutePath( szTarget, sizeof( szTarget ), pLinked, szModDir );
	V_RemoveDotSlashes( szTarget );
	V_StripTrailingSlash( szTarget );
	char szName[256];
	V_strcpy_safe( szName, pGameInfo->GetString( "game", V_UnqualifiedFileName( szModDir ) ) );
	pGameInfo->deleteThis();

	char szTargetInfo[PATH_MAX];
	V_snprintf( szTargetInfo, sizeof( szTargetInfo ), "%s/gameinfo.txt", szTarget );
	struct stat info;
	if ( stat( szTargetInfo, &info ) != 0 || !S_ISREG( info.st_mode ) )
	{
		char szMessage[2 * PATH_MAX + 512];
		V_snprintf( szMessage, sizeof( szMessage ),
			"%s is installed at \"%s\", which cannot be found. If it is on an external disk, "
			"connect the disk and try again.", szName, szTarget );
		fprintf( stderr, "%s\n", szMessage );
		fflush( stderr );
		if ( !getenv( "X86B_NO_DIALOG" ) )
		{
			SDL_ShowSimpleMessageBox( SDL_MESSAGEBOX_ERROR, "Cannot start this game", szMessage, NULL );
		}
		return 1;
	}

	// Steam launched this entry as Half-Life 2 (SteamAppId 220). The linked directory is a
	// Steam app of its own, which the player owns: report that app to Steam, so Steam shows
	// the game itself as running.
	KeyValues *pTargetInfo = LoadGameInfo( szTarget );
	const int nAppId = pTargetInfo ? pTargetInfo->GetInt( "FileSystem/SteamAppId", 0 ) : 0;
	if ( pTargetInfo )
		pTargetInfo->deleteThis();
	if ( nAppId > 0 )
	{
		char szAppId[32];
		V_snprintf( szAppId, sizeof( szAppId ), "%d", nAppId );
		setenv( "SteamAppId", szAppId, 1 );
		setenv( "SteamGameId", szAppId, 1 );
		fprintf( stderr, "%s: Steam app %s\n", szTarget, szAppId );
	}

	fprintf( stderr, "%s: linked game directory %s\n", szModDir, szTarget );
	SetGameParameter( szTarget );
	return -1;
}

#endif // OSX && __aarch64__
