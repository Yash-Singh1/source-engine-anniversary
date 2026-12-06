//===========================================================================//
//
// Purpose: Follow a sourcemods entry's "LinkedGameDir" to the game it stands for.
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
#endif

#endif // GAMELINK_H
