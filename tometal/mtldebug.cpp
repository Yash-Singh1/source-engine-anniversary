//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtldebug.cpp: the debug glue libtogl exports (glmgrbasics.cpp) and the D3D9 translator and shaderapi
// call, in their release-build form (GLMDEBUG is 0 in release builds, so most of it is quiet).
//
//==================================================================================================

#include "togl/rendermechanism.h"
#include "tier0/dbg.h"
#include "tier1/strtools.h"

#include "tier0/memdbgon.h"

void GLMDebugPrintf( const char *pMsg, ... )
{
	char buf[4096];
	va_list args;
	va_start( args, pMsg );
	V_vsnprintf( buf, sizeof( buf ), pMsg, args );
	va_end( args );
	DevMsg( "%s", buf );
}

const char *GLMDecode( GLMThing_t type, unsigned long value )
{
	return "UNKNOWN";
}

const char *GLMDecodeMask( GLMThing_t type, unsigned long value )
{
	return "UNKNOWN";
}

float GLMKnob( char *knobname, float *setvalue )
{
	return 0.0f;
}

float GLMKnobToggle( char *knobname )
{
	return 0.0f;
}

void GLMBeginPIXEvent( const char *str )
{
}

void GLMEndPIXEvent( void )
{
}
