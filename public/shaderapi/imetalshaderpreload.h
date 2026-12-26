//========= Copyright Valve Corporation, All rights reserved. ============//
#pragma once

#define METAL_SHADER_PRELOAD_INTERFACE_VERSION "MetalShaderPreload002"

class IMetalShaderPreload
{
public:
	// Called with the material system locked while the loading plaque is still visible.
	virtual void BeginMapLoad( const char *map ) = 0;
	virtual void EndMapLoad() = 0;
};
