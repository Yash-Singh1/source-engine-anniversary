//===========================================================================//
//
// Purpose: With -x86bridge_guest, hand mods that ship only Windows game libraries
//			to x86bridge-run, which runs them with a 32-bit Windows build of the
//			engine (see x86bridge/runner/NOTES.md). Without it, this engine loads
//			their DLLs in process.
//
//===========================================================================//

#include "x86bridge_handoff.h"

#if defined( OSX ) && defined( __aarch64__ )

#include <dirent.h>
#include <dlfcn.h>
#include <fnmatch.h>
#include <limits.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <mach/machine.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <SDL.h>

#include "tier0/icommandline.h"
#include "tier1/KeyValues.h"
#include "tier1/strtools.h"
#include "tier1/utlbuffer.h"
#include "tier1/utlvector.h"
#include "filesystem_init.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

#define GAMEINFOPATH_TOKEN		"|gameinfo_path|"
#define BASESOURCEPATHS_TOKEN	"|all_source_engine_paths|"

static bool IsDirectory( const char *pPath )
{
	struct stat st;
	return stat( pPath, &st ) == 0 && S_ISDIR( st.st_mode );
}

static bool IsRegularFile( const char *pPath )
{
	struct stat st;
	return stat( pPath, &st ) == 0 && S_ISREG( st.st_mode );
}

static bool IsSameFile( const char *pFirst, const char *pSecond )
{
	struct stat first, second;
	return stat( pFirst, &first ) == 0 && stat( pSecond, &second ) == 0 &&
		first.st_dev == second.st_dev && first.st_ino == second.st_ino;
}

// True when the absolute path is pDirectory or lies beneath it, however it is spelled.
static bool IsWithin( const char *pPath, const char *pDirectory )
{
	char szPath[PATH_MAX];
	V_strncpy( szPath, pPath, sizeof( szPath ) );
	while ( szPath[0] )
	{
		if ( IsSameFile( szPath, pDirectory ) )
			return true;
		char *pSlash = strrchr( szPath, '/' );
		if ( !pSlash )
			break;
		*pSlash = '\0';
	}
	return false;
}

static unsigned int ReadLittle( const unsigned char *pData, int nBytes )
{
	unsigned int nValue = 0;
	for ( int i = nBytes - 1; i >= 0; --i )
	{
		nValue = ( nValue << 8 ) | pData[i];
	}
	return nValue;
}

// A 32-bit x86 Windows library.
static bool IsPE32( const char *pPath )
{
	FILE *fp = fopen( pPath, "rb" );
	if ( !fp )
		return false;

	unsigned char dos[64];
	unsigned char pe[26];
	bool bResult = fread( dos, 1, sizeof( dos ), fp ) == sizeof( dos ) &&
		dos[0] == 'M' && dos[1] == 'Z' &&
		fseek( fp, (long)ReadLittle( dos + 0x3c, 4 ), SEEK_SET ) == 0 &&
		fread( pe, 1, sizeof( pe ), fp ) == sizeof( pe ) &&
		memcmp( pe, "PE\0\0", 4 ) == 0 &&
		ReadLittle( pe + 4, 2 ) == 0x14c &&		// IMAGE_FILE_MACHINE_I386
		ReadLittle( pe + 24, 2 ) == 0x10b;		// PE32
	fclose( fp );
	return bResult;
}

// A Mach-O library this process can load: arm64, alone or in a universal file.
static bool IsNativeLibrary( const char *pPath )
{
	FILE *fp = fopen( pPath, "rb" );
	if ( !fp )
		return false;

	bool bResult = false;
	uint32 header[2];
	if ( fread( header, sizeof( uint32 ), 2, fp ) == 2 )
	{
		if ( header[0] == MH_MAGIC_64 )
		{
			bResult = header[1] == (uint32)CPU_TYPE_ARM64;
		}
		else if ( header[0] == FAT_CIGAM || header[0] == FAT_CIGAM_64 )
		{
			// Universal headers are big-endian.
			size_t nEntrySize = header[0] == FAT_CIGAM ? sizeof( fat_arch ) : sizeof( fat_arch_64 );
			uint32 nArchitectures = __builtin_bswap32( header[1] );
			for ( uint32 i = 0; i < nArchitectures && i < 16 && !bResult; ++i )
			{
				uint32 nType;
				if ( fseek( fp, (long)( sizeof( fat_header ) + i * nEntrySize ), SEEK_SET ) != 0 ||
					 fread( &nType, sizeof( nType ), 1, fp ) != 1 )
					break;
				bResult = __builtin_bswap32( nType ) == (uint32)CPU_TYPE_ARM64;
			}
		}
	}
	fclose( fp );
	return bResult;
}

static bool HasPathID( const char *pPathIDs, const char *pPathID )
{
	CUtlStringList ids;
	V_SplitString( pPathIDs, "+", ids );
	FOR_EACH_VEC( ids, i )
	{
		Q_StripPrecedingAndTrailingWhitespace( ids[i] );
		if ( !V_stricmp( ids[i], pPathID ) )
			return true;
	}
	return false;
}

// The GameBin directories of gameinfo.txt, resolved as the file system mounts them.
static void FindGameBins( KeyValues *pSearchPaths, const char *pModDir, const char *pBaseDir, CUtlStringList &directories )
{
	for ( KeyValues *pCur = pSearchPaths->GetFirstValue(); pCur; pCur = pCur->GetNextValue() )
	{
		if ( !HasPathID( pCur->GetName(), "gamebin" ) )
			continue;

		const char *pLocation = pCur->GetString();
		const char *pLocationBase = pBaseDir;
		if ( Q_stristr( pLocation, GAMEINFOPATH_TOKEN ) == pLocation )
		{
			pLocation += strlen( GAMEINFOPATH_TOKEN );
			pLocationBase = pModDir;
		}
		else if ( Q_stristr( pLocation, BASESOURCEPATHS_TOKEN ) == pLocation )
		{
			pLocation += strlen( BASESOURCEPATHS_TOKEN );
		}

		char szPath[PATH_MAX];
		V_MakeAbsolutePath( szPath, sizeof( szPath ), pLocation, pLocationBase );
		V_FixSlashes( szPath );
		if ( !V_RemoveDotSlashes( szPath ) )
			continue;
		V_StripTrailingSlash( szPath );

		if ( !strchr( pLocation, '*' ) && !strchr( pLocation, '?' ) )
		{
			directories.CopyAndAddToTail( szPath );
			continue;
		}

		char *pPattern = strrchr( szPath, '/' );
		if ( !pPattern )
			continue;
		*pPattern++ = '\0';
		DIR *pDirectory = opendir( szPath );
		if ( !pDirectory )
			continue;
		while ( dirent *pEntry = readdir( pDirectory ) )
		{
			char szMatch[PATH_MAX];
			V_snprintf( szMatch, sizeof( szMatch ), "%s/%s", szPath, pEntry->d_name );
			if ( pEntry->d_name[0] != '.' && fnmatch( pPattern, pEntry->d_name, FNM_CASEFOLD ) == 0 && IsDirectory( szMatch ) )
			{
				directories.CopyAndAddToTail( szMatch );
			}
		}
		closedir( pDirectory );
	}
}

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

// True when the mod's own GameBin directories hold a Windows client or server
// library and neither one for this platform.
static bool IsWindowsOnlyMod( const char *pModDir, const char *pBaseDir )
{
	KeyValues *pGameInfo = LoadGameInfo( pModDir );
	if ( !pGameInfo )
		return false;

	bool bWindows = false;
	bool bNative = false;
	KeyValues *pFileSystemInfo = pGameInfo->FindKey( "FileSystem" );
	KeyValues *pSearchPaths = pFileSystemInfo ? pFileSystemInfo->FindKey( "SearchPaths" ) : NULL;
	if ( pSearchPaths )
	{
		CUtlStringList directories;
		FindGameBins( pSearchPaths, pModDir, pBaseDir, directories );
		FOR_EACH_VEC( directories, i )
		{
			// Mods also list the libraries of the games they build on.
			if ( !IsWithin( directories[i], pModDir ) )
				continue;

			static const char *s_pModules[] = { "client", "server" };
			for ( int j = 0; j < ARRAYSIZE( s_pModules ); ++j )
			{
				char szPath[PATH_MAX];
				V_snprintf( szPath, sizeof( szPath ), "%s/%s" DLL_EXT_STRING, directories[i], s_pModules[j] );
				bNative |= IsNativeLibrary( szPath );
				V_snprintf( szPath, sizeof( szPath ), "%s/lib%s" DLL_EXT_STRING, directories[i], s_pModules[j] );
				bNative |= IsNativeLibrary( szPath );
				V_snprintf( szPath, sizeof( szPath ), "%s/%s.dll", directories[i], s_pModules[j] );
				bWindows |= IsPE32( szPath );
			}
		}
	}
	pGameInfo->deleteThis();
	return bWindows && !bNative;
}

// Half-Life 2's own game directories are never handed off.
static bool IsStockGame( const char *pModDir, const char *pBaseDir )
{
	static const char *s_pGames[] = { "hl2", "hl2_complete", "episodic", "ep2", "lostcoast", "platform" };
	for ( int i = 0; i < ARRAYSIZE( s_pGames ); ++i )
	{
		char szGame[PATH_MAX];
		V_snprintf( szGame, sizeof( szGame ), "%s/%s", pBaseDir, s_pGames[i] );
		if ( IsSameFile( pModDir, szGame ) )
			return true;
	}
	return false;
}

static void ReportFailure( const char *pModDir, const char *pReason )
{
	char szMessage[2 * PATH_MAX + 512];
	V_snprintf( szMessage, sizeof( szMessage ),
		"\"%s\" ships only 32-bit Windows game libraries, which run through x86bridge. %s",
		V_UnqualifiedFileName( pModDir ), pReason );
	fprintf( stderr, "%s\n", szMessage );
	fflush( stderr );
	// X86B_NO_DIALOG is for unattended runs.
	if ( !getenv( "X86B_NO_DIALOG" ) )
	{
		SDL_ShowSimpleMessageBox( SDL_MESSAGEBOX_ERROR, "Cannot start this mod", szMessage, NULL );
	}
}

static const char *GetSetting( const char *pParm, const char *pVariable )
{
	const char *pValue = CommandLine()->ParmValue( pParm );
	if ( !pValue )
	{
		pValue = getenv( pVariable );
	}
	return pValue && pValue[0] ? pValue : NULL;
}

int X86Bridge_Handoff( int argc, char **argv )
{
	const char *pGame = CommandLine()->ParmValue( "-game" );
	if ( !pGame || CommandLine()->FindParm( "-nox86bridge" ) )
		return -1;

	// The engine opens -game relative to -basedir, or else the starting directory.
	char szStartDir[PATH_MAX];
	if ( !getcwd( szStartDir, sizeof( szStartDir ) ) )
		return -1;
	const char *pBaseOverride = CommandLine()->ParmValue( "-basedir" );
	char szWorkingDir[PATH_MAX];
	V_MakeAbsolutePath( szWorkingDir, sizeof( szWorkingDir ), pBaseOverride ? pBaseOverride : ".", szStartDir );
	V_RemoveDotSlashes( szWorkingDir );

	char szModDir[PATH_MAX];
	V_MakeAbsolutePath( szModDir, sizeof( szModDir ), pGame, szWorkingDir );
	V_FixSlashes( szModDir );
	if ( !V_RemoveDotSlashes( szModDir ) )
		return -1;
	V_StripTrailingSlash( szModDir );

	// Search paths in gameinfo.txt are relative to the directory above bin/.
	char szBaseDir[PATH_MAX];
	if ( !FileSystem_GetExecutableDir( szBaseDir, sizeof( szBaseDir ) ) )
		return -1;
	V_StripFilename( szBaseDir );
	V_RemoveDotSlashes( szBaseDir );

	const bool bStock = IsStockGame( szModDir, szBaseDir );
	const bool bWindowsOnly = !bStock && IsWindowsOnlyMod( szModDir, szBaseDir );
	fprintf( stderr, "x86bridge launcher: game %s (base %s): %s\n", szModDir, szBaseDir,
		bStock ? "stock game" : bWindowsOnly ? "Windows-only mod" : "native" );
	if ( !bWindowsOnly )
		return -1;

	// By default this engine runs the mod's DLLs itself (libx86bridge_host, loaded by tier0).
	// -x86bridge_guest hands the mod to the 32-bit Windows engine instead.
	if ( !CommandLine()->FindParm( "-x86bridge_guest" ) )
	{
		// Mods run with the legacy GameUI menu. Some (Entropy : Zero 2) turn GamepadUI on
		// themselves; their client honours -nogamepadui. -gamepadui opts back in.
		if ( !CommandLine()->FindParm( "-gamepadui" ) && !CommandLine()->FindParm( "-nogamepadui" ) )
		{
			CommandLine()->AppendParm( "-nogamepadui", NULL );
		}
		return -1;
	}

	char szReason[PATH_MAX + 512];

	// x86bridge-run is installed beside this library, with the guest engine in guest/.
	char szRunner[PATH_MAX] = "";
	const char *pRunnerOverride = getenv( "X86B_RUNNER" );
	if ( pRunnerOverride && pRunnerOverride[0] )
	{
		V_strncpy( szRunner, pRunnerOverride, sizeof( szRunner ) );
	}
	else
	{
		Dl_info info;
		char szLibrary[PATH_MAX];
		if ( dladdr( (const void *)&X86Bridge_Handoff, &info ) && realpath( info.dli_fname, szLibrary ) )
		{
			V_StripFilename( szLibrary );
			V_snprintf( szRunner, sizeof( szRunner ), "%s/x86bridge/x86bridge-run", szLibrary );
		}
	}
	if ( !IsRegularFile( szRunner ) || access( szRunner, X_OK ) != 0 )
	{
		V_snprintf( szReason, sizeof( szReason ),
			"This install does not include it (missing %s).\n\n"
			"Build x86bridge and run the install step again; see x86bridge/runner/NOTES.md.", szRunner );
		ReportFailure( szModDir, szReason );
		return 1;
	}

	const char *pGuest = getenv( "X86B_GUEST" );
	if ( ( pGuest && pGuest[0] ) || !( pRunnerOverride && pRunnerOverride[0] ) )
	{
		char szGuest[PATH_MAX];
		if ( pGuest && pGuest[0] )
		{
			V_strncpy( szGuest, pGuest, sizeof( szGuest ) );
		}
		else
		{
			V_strncpy( szGuest, szRunner, sizeof( szGuest ) );
			V_StripFilename( szGuest );
			V_strncat( szGuest, "/guest", sizeof( szGuest ) );
		}

		char szEngine[PATH_MAX], szLauncher[PATH_MAX];
		V_snprintf( szEngine, sizeof( szEngine ), "%s/hl2.exe", szGuest );
		V_snprintf( szLauncher, sizeof( szLauncher ), "%s/bin/launcher.dll", szGuest );
		if ( !IsRegularFile( szEngine ) || !IsRegularFile( szLauncher ) )
		{
			V_snprintf( szReason, sizeof( szReason ),
				"Its Windows build of the engine is missing (%s).\n\n"
				"Build x86bridge/guest-build and run the install step again; see x86bridge/runner/NOTES.md.", szGuest );
			ReportFailure( szModDir, szReason );
			return 1;
		}
	}

	// Half-Life 2's content is where the native game reads it, unless overridden.
	const char *pHL2 = GetSetting( "-x86bridge_hl2", "X86B_HL2_ROOT" );
	if ( !pHL2 )
	{
		pHL2 = pBaseOverride ? szWorkingDir : szBaseDir;
	}
	char szContent[PATH_MAX];
	V_snprintf( szContent, sizeof( szContent ), "%s/hl2/hl2_misc_dir.vpk", pHL2 );
	if ( !IsRegularFile( szContent ) )
	{
		V_snprintf( szReason, sizeof( szReason ),
			"It needs Half-Life 2, which is not installed in %s.\n\n"
			"Install the game's files there, or pass -x86bridge_hl2 <Half-Life 2 folder>.", pHL2 );
		ReportFailure( szModDir, szReason );
		return 1;
	}

	CUtlVector< const char * > args;
	args.AddToTail( szRunner );
	args.AddToTail( "--mod" );
	args.AddToTail( szModDir );
	args.AddToTail( "--hl2" );
	args.AddToTail( pHL2 );
	if ( const char *pStage = CommandLine()->ParmValue( "-x86bridge_stage" ) )
	{
		args.AddToTail( "--stage" );
		args.AddToTail( pStage );
	}
	if ( !getenv( "X86B_NO_DIALOG" ) )
	{
		args.AddToTail( "--alert" );
	}
	args.AddToTail( "--" );

	// Everything else goes to the guest engine. Steam adds its own -game before
	// the mod's, and the guest has no Steam connection for -steam.
	for ( int i = 1; i < argc; ++i )
	{
		if ( !V_stricmp( argv[i], "-game" ) || !V_stricmp( argv[i], "-basedir" ) ||
			 !V_stricmp( argv[i], "-x86bridge_hl2" ) || !V_stricmp( argv[i], "-x86bridge_stage" ) )
		{
			++i;
		}
		else if ( V_stricmp( argv[i], "-steam" ) && V_stricmp( argv[i], "-x86bridge_guest" ) )
		{
			args.AddToTail( argv[i] );
		}
	}
	args.AddToTail( NULL );

	fprintf( stderr, "Running \"%s\" through %s\n", szModDir, szRunner );
	fflush( NULL );
	execv( szRunner, const_cast< char *const * >( args.Base() ) );

	V_snprintf( szReason, sizeof( szReason ), "%s could not be started: %s.", szRunner, strerror( errno ) );
	ReportFailure( szModDir, szReason );
	return 1;
}

// A game that Steam on macOS cannot install or start itself (a Windows-only standalone
// Source app, such as Entropy : Zero 2) is offered through a small folder in sourcemods:
// its gameinfo.txt carries the name, icon and SteamAppId 220 Steam needs to list and
// launch it, and "LinkedGameDir" names the real game directory. -game is pointed there,
// so the game runs exactly as with -game <real dir>.
int X86Bridge_FollowGameLink()
{
	const char *pGame = CommandLine()->ParmValue( "-game" );
	if ( !pGame || !pGame[0] )
		return -1;

	char szStartDir[PATH_MAX];
	if ( !getcwd( szStartDir, sizeof( szStartDir ) ) )
		return -1;
	const char *pBaseOverride = CommandLine()->ParmValue( "-basedir" );
	char szWorkingDir[PATH_MAX];
	V_MakeAbsolutePath( szWorkingDir, sizeof( szWorkingDir ), pBaseOverride ? pBaseOverride : ".", szStartDir );
	char szModDir[PATH_MAX];
	V_MakeAbsolutePath( szModDir, sizeof( szModDir ), pGame, szWorkingDir );
	V_RemoveDotSlashes( szModDir );
	V_StripTrailingSlash( szModDir );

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
