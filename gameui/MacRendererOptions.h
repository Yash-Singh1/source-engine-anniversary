//========= Copyright Valve Corporation, All rights reserved. ============//

#pragma once

#include "materialsystem/macrenderer.h"
#include "vgui/ILocalize.h"
#include "tier3/tier3.h"

inline const char *MacRendererLabel()
{
	return g_pVGuiLocalize && g_pVGuiLocalize->Find( "#GameUI_Renderer" ) ? "#GameUI_Renderer" : "Renderer";
}

inline const char *MacRendererRestartText()
{
	return g_pVGuiLocalize && g_pVGuiLocalize->Find( "#GameUI_RendererRestart" ) ?
		"#GameUI_RendererRestart" : "Takes effect after restarting the game.";
}
