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

#if defined( OSX ) && defined( __aarch64__ )
// Call once CommandLine() holds the final -game and before leaving the starting
// directory. Returns -1 when the game runs natively. A mod that needs the bridge
// replaces this process; if the bridge cannot start, the player is told why and
// the launcher's exit code is returned.
int X86Bridge_Handoff( int argc, char **argv );
#endif

#endif // X86BRIDGE_HANDOFF_H
