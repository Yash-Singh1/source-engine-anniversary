#ifndef SHADERFILES_H
#define SHADERFILES_H

bool ShaderFileAvailable( const char *pName, bool bVertex );

inline bool ShaderPairAvailable( const char *pVertex, const char *pPixel )
{
	return ShaderFileAvailable( pVertex, true ) && ShaderFileAvailable( pPixel, false );
}

#endif
