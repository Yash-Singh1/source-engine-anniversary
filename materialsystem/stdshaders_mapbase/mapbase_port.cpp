//========= Mapbase v7.0 shaders on this engine ===============================
//
// Helpers for the port; see mapbase_port.h.
//=============================================================================

#include "shaderlib/BaseShader.h"
#include "shaderapi/ishaderdynamic.h"
#include "tier0/dbg.h"
#ifdef POSIX
#include <dlfcn.h>
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

// A 32-bit Windows client running in process through x86bridge stores the guest address
// of its ITexture. The bridge can name the host object behind a guest address through
// this optional export; without it those lights draw unshadowed.
typedef void *( *GuestObjectToHostFn )( unsigned int guest, const char *pInterface );

static GuestObjectToHostFn GuestObjectToHost()
{
#ifdef POSIX
	static GuestObjectToHostFn s_pfn = (GuestObjectToHostFn)dlsym( RTLD_DEFAULT, "x86bridge_guest_object_to_host" );
	return s_pfn;
#else
	return NULL;
#endif
}

ITexture *MapbaseFallbackFlashlightDepthTexture( IShaderDynamicAPI *pShaderAPI, int nSlot )
{
	const int nValue = pShaderAPI->GetIntRenderingParameter( INT_FLASHLIGHT_DEPTHTEXTURE_FALLBACK_FIRST + nSlot );
	if ( sizeof( ITexture * ) == sizeof( int ) )
		return (ITexture *)(intp)nValue;
	if ( !nValue )
		return NULL;

	if ( GuestObjectToHostFn pfn = GuestObjectToHost() )
		return (ITexture *)pfn( (unsigned int)nValue, "ITexture" );

	static bool s_bWarned;
	if ( !s_bWarned )
	{
		s_bWarned = true;
		DevMsg( "Mapbase shaders: the client's fallback flashlight depth textures are 32-bit pointers; those lights draw without shadows\n" );
	}
	return NULL;
}
