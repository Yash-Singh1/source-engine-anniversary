//========= Copyright Valve Corporation, All rights reserved. ============//
//
// tometal_rendermechanism.h: the header set shaderapimetal sees instead of ToGL's
// GLMContext / CGLM* headers (selected by togl/rendermechanism.h under
// OSX + DX_TO_METAL_ABSTRACTION). ToGL's data-only headers are reused as they are:
// every D3D9 type comes from dxabstract_types.h, the display and renderer records from
// glmdisplay*.h, and the GLMPRINTF / GLMKnob debug glue from glmdebug.h / glmgrbasics.h.
//
//==================================================================================================
#ifndef TOMETAL_RENDERMECHANISM_H
#define TOMETAL_RENDERMECHANISM_H

#if !defined( OSX ) || !defined( DX_TO_METAL_ABSTRACTION )
#error tometal is the macOS Metal back end only
#endif

#include "togl/linuxwin/glmdebug.h"
#include "togl/linuxwin/glbase.h"
#include "togl/linuxwin/glmdisplay.h"
#include "togl/linuxwin/glmdisplaydb.h"
#include "togl/linuxwin/glmgrbasics.h"
#include "togl/linuxwin/dxabstract_types.h"
#include "tometal/dxabstract.h"

#endif // TOMETAL_RENDERMECHANISM_H
