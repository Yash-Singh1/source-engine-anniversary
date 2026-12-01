//========= Mapbase v7.0 shaders on this engine ===============================
//
// Force-included into every file of game_shader_dx9_mapbase (see wscript). Mapbase
// appends a few entries to public/renderparm.h's enums; the engine's own header stops
// before them. The values follow the entries both headers share, so the indices the mod's
// client sets (SetIntRenderingParameter / SetFloatRenderingParameter, passed through
// unchanged) are the ones these shaders read.
//=============================================================================

#ifndef MAPBASE_PORT_H
#define MAPBASE_PORT_H

#include "renderparm.h"

enum
{
	VECTOR_RENDERPARM_WIND_DIRECTION = INT_RENDERPARM_DISTORTION_TYPE + 1,
};

enum
{
	INT_FLASHLIGHT_DEPTHTEXTURE_FALLBACK_FIRST = INT_RENDERPARM_BACK_BUFFER_INDEX + 1,
	INT_FLASHLIGHT_DEPTHTEXTURE_FALLBACK_LAST = INT_FLASHLIGHT_DEPTHTEXTURE_FALLBACK_FIRST + 4,
};

enum
{
	FLOAT_RENDERPARM_MINIMUMLIGHTING = 0,
};

// Mapbase's client keeps the shadow depth textures of projected textures beyond the
// engine's own in INT_FLASHLIGHT_DEPTHTEXTURE_FALLBACK_FIRST..LAST, as ITexture pointers
// cast to int. An int holds no 64-bit pointer, and a 32-bit Windows client running
// through x86bridge stores its own guest address there. The shaders read the slots
// through this function, which gives no texture (no shadow for that light) unless
// pointers fit in an int.
class ITexture;
class IShaderDynamicAPI;
ITexture *MapbaseFallbackFlashlightDepthTexture( IShaderDynamicAPI *pShaderAPI, int nSlot );

static_assert( VECTOR_RENDERPARM_WIND_DIRECTION < MAX_VECTOR_RENDER_PARMS, "vector render parameter out of range" );
static_assert( INT_FLASHLIGHT_DEPTHTEXTURE_FALLBACK_LAST < MAX_INT_RENDER_PARMS, "int render parameter out of range" );

#endif // MAPBASE_PORT_H
