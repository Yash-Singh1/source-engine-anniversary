//========= Copyright Valve Corporation, All rights reserved. ============//
#pragma once

#define METAL_SHADER_PRELOAD_INTERFACE_VERSION "MetalShaderPreload001"

class IMetalShaderPreload
{
public:
	// Called with the material system locked while the loading plaque is still visible.
	virtual void EndMapLoad() = 0;
};
