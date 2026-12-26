//========= Copyright Valve Corporation, All rights reserved. ============//
//
// glsltomsl.h: rewrite the GLSL 1.20 that ToGL's D3D9 translator (togl/linuxwin/dx9asmtogl2.cpp) emits
// into Metal Shading Language. Pure C++ (no Metal), so it can be checked offline over every combo.
//
// The translator's output is a closed dialect: declarations one per line (attribute / varying /
// uniform / sampler), helper functions in the header, then `void main() { ... }` with every statement
// on its own line. The rewriter keeps the header helpers and the body as they are (MSL is C++, and a
// prelude defines vec4 = float4 and GLSL-named shims), turns declarations into the entry point's
// stage-in / stage-out structs and arguments, rewrites the texture calls, and drops the two GL-only
// position fixups (z' = 2z - w, y' = -y): Metal clip space is D3D9's.
//
// MSL interface (must match tometal/mtlinternal.h):
//   vertex:   attributes vN pulled from the streams at buffer(2..6) (MtlVSState::attr); float4 vc[] at buffer(0);
//             MtlVSState at buffer(1) (a shader family's combo registers: its fc[]; PS likewise)
//   fragment: float4 pc[] at buffer(0); MtlPSState at buffer(1); samplerN as texture(N) + sampler(N)
//   varyings: [[user(<GLSL name>)]]; SM2 colours as user(gl_Color) / user(gl_SecondaryColor)
//   output mode: function constant 0 (uint: 0 opaque, 1 alpha test, 2 blend; tometal/DESIGN.md); 1..4 (bool):
//             blend mode reads colour target N; a shader family's variant: 32.. its combo register elements, 64.. its
//             bools, 80.. its ints; 96 + its varyingMask bit: a family program's varying input (false: the vertex function
//             does not write it, read as 0)
//
//==================================================================================================
#ifndef TOMETAL_GLSLTOMSL_H
#define TOMETAL_GLSLTOMSL_H

#include <string>
#include <vector>
#include <stdint.h>

struct MSLShaderInfo
{
	bool		vertex = false;
	uint32_t	attribMask = 0;			// VS: declared input registers vN
	uint32_t	samplerMask = 0;
	uint32_t	samplerTypes = 0;		// 2 bits per sampler (SAMPLER_TYPE_*)
	uint32_t	fragDataMask = 0;
	bool		writesDepth = false;
	bool		usesClip = false;
	std::vector<std::string>	varyings;	// VS outputs / PS inputs (user names)
	uint32_t	varyingMask = 0;		// the same: oT<n> bit n, ocT<n> bit 16 + n
};

// familyReg, familyRegs: a shader family's program (tometal/DESIGN.md) reads those float constants from the state
// buffer's fc[] (MtlVSState / MtlPSState).
bool GLSLToMSL( const std::string &glsl, bool vertex, std::string *msl, std::string *error, MSLShaderInfo *info,
	int familyReg = -1, int familyRegs = 0 );

#endif // TOMETAL_GLSLTOMSL_H
