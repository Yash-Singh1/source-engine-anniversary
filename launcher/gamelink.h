//===========================================================================//
//
// Purpose: Follow a sourcemods entry's "LinkedGameDir" to the game it stands for, and
//			mark games that ship only Windows game libraries.
//
//===========================================================================//

#ifndef GAMELINK_H
#define GAMELINK_H
#ifdef _WIN32
#pragma once
#endif

// launcher.cpp: replaces every -game on the command line with one -game pszGame.
void SetGameParameter( const char *pszGame );

#if defined( OSX ) && defined( __aarch64__ )
// When -game names a folder whose gameinfo.txt has "LinkedGameDir" (a sourcemods entry
// for a game Steam on macOS cannot start itself), points -game at that directory.
// Returns -1 to go on, or the exit code when the linked directory is missing.
int FollowGameLink();

// When the -game directory ships only 32-bit Windows game libraries (bin/client.dll and
// no native client), adds -x86bridge: tier1 loads those libraries through x86bridge
// (x86bridge/DESIGN.md), and the engine's mod-support paths for such games check it.
void MarkWindowsOnlyGame();
#endif

#endif // GAMELINK_H
