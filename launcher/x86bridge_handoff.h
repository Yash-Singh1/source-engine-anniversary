//===========================================================================//
//
// Purpose: Hand mods that ship only Windows game libraries to x86bridge-run
//			(see x86bridge/runner/NOTES.md).
//
//===========================================================================//

#ifndef X86BRIDGE_HANDOFF_H
#define X86BRIDGE_HANDOFF_H
#ifdef _WIN32
#pragma once
#endif

// launcher.cpp: replaces every -game on the command line with one -game pszGame.
void SetGameParameter( const char *pszGame );

#if defined( OSX ) && defined( __aarch64__ )
// Call once CommandLine() holds the final -game and before leaving the starting
// directory. Returns -1 when the game runs natively. A mod that needs the bridge
// replaces this process; if the bridge cannot start, the player is told why and
// the launcher's exit code is returned.
int X86Bridge_Handoff( int argc, char **argv );

// When -game names a folder whose gameinfo.txt has "LinkedGameDir" (a sourcemods entry
// for a game Steam on macOS cannot start itself), points -game at that directory.
// Returns -1 to go on, or the exit code when the linked directory is missing.
int X86Bridge_FollowGameLink();
#endif

#endif // X86BRIDGE_HANDOFF_H
