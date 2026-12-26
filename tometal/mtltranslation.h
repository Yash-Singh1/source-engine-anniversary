// Options shared by the renderer and offline shader compiler.
#pragma once

#include "../togl/linuxwin/dx9asmtogl2.h"

inline uint32 MtlTranslationOptions( bool vertex )
{
	uint32 options = D3DToGL_OptionUseEnvParams | D3DToGL_OptionLegacyTextureLOD | D3DToGL_OptionMetal;
	if ( vertex )
		options |= D3DToGL_OptionDoFixupZ | D3DToGL_OptionDoFixupY | D3DToGL_OptionDoUserClipPlanes;
	return options;
}
