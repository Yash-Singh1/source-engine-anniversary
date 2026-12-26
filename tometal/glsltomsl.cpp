//========= Copyright Valve Corporation, All rights reserved. ============//
//
// glsltomsl.cpp: ToGL GLSL 1.20 dialect -> MSL (see glsltomsl.h).
//
//==================================================================================================

#include "glsltomsl.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <set>

namespace
{

// The prelude and helpers go into an anonymous namespace; only the entry point is external. The types in the entry point's signature (state blocks, stage structs) stay outside:
// a function whose signature names an unnamed-namespace type has internal linkage, and the compiler drops it.
const char *s_preludeHead = R"MSL(#include <metal_stdlib>
using namespace metal;
// The pixel shader's output mode (tometal/DESIGN.md): 0 opaque, 1 alpha test, 2 blend. togl_dstN: blend mode, and
// colour attachment N is there and written, so the shader reads it.
constant uint togl_mode [[function_constant( 0 )]];
constant bool togl_dst0 [[function_constant( 1 )]];
constant bool togl_dst1 [[function_constant( 2 )]];
constant bool togl_dst2 [[function_constant( 3 )]];
constant bool togl_dst3 [[function_constant( 4 )]];
// TOGL_FBFETCH 0 (tometal's compile option on a GPU without programmable blending, MtlGpuCaps): the shader has no colour
// attachment inputs, which only Apple GPUs take.
#ifndef TOGL_FBFETCH
#define TOGL_FBFETCH 1
#endif
// The vertex input layout of a specialised vertex function (tometal/DESIGN.md): attribute i (togl_vl<i>) and stream
// stride (togl_vs<s>) as MtlVSState::attr and stride give them. Not defined: the function reads them from MtlVSState.
constant uint togl_vl0 [[function_constant( 8 )]];
constant uint togl_vl1 [[function_constant( 9 )]];
constant uint togl_vl2 [[function_constant( 10 )]];
constant uint togl_vl3 [[function_constant( 11 )]];
constant uint togl_vl4 [[function_constant( 12 )]];
constant uint togl_vl5 [[function_constant( 13 )]];
constant uint togl_vl6 [[function_constant( 14 )]];
constant uint togl_vl7 [[function_constant( 15 )]];
constant uint togl_vl8 [[function_constant( 16 )]];
constant uint togl_vl9 [[function_constant( 17 )]];
constant uint togl_vl10 [[function_constant( 18 )]];
constant uint togl_vl11 [[function_constant( 19 )]];
constant uint togl_vl12 [[function_constant( 20 )]];
constant uint togl_vl13 [[function_constant( 21 )]];
constant uint togl_vl14 [[function_constant( 22 )]];
constant uint togl_vl15 [[function_constant( 23 )]];
constant uint togl_vs0 [[function_constant( 24 )]];
constant uint togl_vs1 [[function_constant( 25 )]];
constant uint togl_vs2 [[function_constant( 26 )]];
constant uint togl_vs3 [[function_constant( 27 )]];
constant uint togl_vs4 [[function_constant( 28 )]];
constant bool togl_vfixed = is_function_constant_defined( togl_vs0 );
constant uint togl_va0 = is_function_constant_defined( togl_vl0 ) ? togl_vl0 : 0u;
constant uint togl_va1 = is_function_constant_defined( togl_vl1 ) ? togl_vl1 : 0u;
constant uint togl_va2 = is_function_constant_defined( togl_vl2 ) ? togl_vl2 : 0u;
constant uint togl_va3 = is_function_constant_defined( togl_vl3 ) ? togl_vl3 : 0u;
constant uint togl_va4 = is_function_constant_defined( togl_vl4 ) ? togl_vl4 : 0u;
constant uint togl_va5 = is_function_constant_defined( togl_vl5 ) ? togl_vl5 : 0u;
constant uint togl_va6 = is_function_constant_defined( togl_vl6 ) ? togl_vl6 : 0u;
constant uint togl_va7 = is_function_constant_defined( togl_vl7 ) ? togl_vl7 : 0u;
constant uint togl_va8 = is_function_constant_defined( togl_vl8 ) ? togl_vl8 : 0u;
constant uint togl_va9 = is_function_constant_defined( togl_vl9 ) ? togl_vl9 : 0u;
constant uint togl_va10 = is_function_constant_defined( togl_vl10 ) ? togl_vl10 : 0u;
constant uint togl_va11 = is_function_constant_defined( togl_vl11 ) ? togl_vl11 : 0u;
constant uint togl_va12 = is_function_constant_defined( togl_vl12 ) ? togl_vl12 : 0u;
constant uint togl_va13 = is_function_constant_defined( togl_vl13 ) ? togl_vl13 : 0u;
constant uint togl_va14 = is_function_constant_defined( togl_vl14 ) ? togl_vl14 : 0u;
constant uint togl_va15 = is_function_constant_defined( togl_vl15 ) ? togl_vl15 : 0u;
constant uint togl_vst0 = is_function_constant_defined( togl_vs0 ) ? togl_vs0 : 0u;
constant uint togl_vst1 = is_function_constant_defined( togl_vs1 ) ? togl_vs1 : 0u;
constant uint togl_vst2 = is_function_constant_defined( togl_vs2 ) ? togl_vs2 : 0u;
constant uint togl_vst3 = is_function_constant_defined( togl_vs3 ) ? togl_vs3 : 0u;
constant uint togl_vst4 = is_function_constant_defined( togl_vs4 ) ? togl_vs4 : 0u;

struct togl_VSState
{
	float4	vcscreen;
	float4	clip[2];
	int4	vi[16];
	int		vb[16];
	uint	clipMask;
	float	zfix[3];
	uint	attr[16];		// stream | type << 3 | read vertex 0 << 7 | offset << 16
	uint	stride[8];
	uint	length[8];		// bytes of the stream's buffer from its offset
};

struct togl_PSState
{
	int4	pi[16];
	int		pb[16];
	float	alphaRef;
	uint	alphaFunc;
	uint	alphaSaturate;
	uint	blendSrc;		// D3DBLEND
	uint	blendDst;
	uint	blendOp;		// D3DBLENDOP
	uint	writeMask;		// bits 4i..4i+3: colour target i's D3DCOLORWRITEENABLE (1..3: D3DRS_COLORWRITEENABLE1..3)
	uint	targetFlags;	// bit i: target i is floating point; bit 4 + i: target i has no alpha
};

namespace {
)MSL";

const char *s_prelude = R"MSL(
// GLSL names over MSL types and functions, so ToGL's GLSL body compiles unchanged.
typedef float2 vec2;
typedef float3 vec3;
typedef float4 vec4;
#define inversesqrt rsqrt
#define dFdx dfdx
#define dFdy dfdy
#define lessThan( a, b ) ( ( a ) < ( b ) )
#define lessThanEqual( a, b ) ( ( a ) <= ( b ) )
#define greaterThan( a, b ) ( ( a ) > ( b ) )
#define greaterThanEqual( a, b ) ( ( a ) >= ( b ) )
#define equal( a, b ) ( ( a ) == ( b ) )
#define notEqual( a, b ) ( ( a ) != ( b ) )

// GLSL constructors (vecN(...)): splat, truncation, concatenation and bool conversion.
inline float2 tm_vec2( float x ) { return float2( x ); }
inline float2 tm_vec2( float x, float y ) { return float2( x, y ); }
inline float2 tm_vec2( float2 v ) { return v; }
inline float2 tm_vec2( float3 v ) { return v.xy; }
inline float2 tm_vec2( float4 v ) { return v.xy; }
inline float2 tm_vec2( bool2 v ) { return float2( v ); }
inline float3 tm_vec3( float x ) { return float3( x ); }
inline float3 tm_vec3( float x, float y, float z ) { return float3( x, y, z ); }
inline float3 tm_vec3( float2 a, float b ) { return float3( a, b ); }
inline float3 tm_vec3( float a, float2 b ) { return float3( a, b ); }
inline float3 tm_vec3( float3 v ) { return v; }
inline float3 tm_vec3( float4 v ) { return v.xyz; }
inline float3 tm_vec3( bool3 v ) { return float3( v ); }
inline float4 tm_vec4( float x ) { return float4( x ); }
inline float4 tm_vec4( float x, float y, float z, float w ) { return float4( x, y, z, w ); }
inline float4 tm_vec4( float2 a, float b, float c ) { return float4( a, b, c ); }
inline float4 tm_vec4( float a, float2 b, float c ) { return float4( a, b, c ); }
inline float4 tm_vec4( float a, float b, float2 c ) { return float4( a, b, c ); }
inline float4 tm_vec4( float2 a, float2 b ) { return float4( a, b ); }
inline float4 tm_vec4( float3 a, float b ) { return float4( a, b ); }
inline float4 tm_vec4( float a, float3 b ) { return float4( a, b ); }
inline float4 tm_vec4( float4 v ) { return v; }
inline float4 tm_vec4( bool4 v ) { return float4( v ); }

// GLSL built-ins whose scalar/vector forms MSL spells differently.
inline float tm_mod( float x, float y ) { return x - y * floor( x / y ); }
#define TOGL_VEC_SHIMS( T ) \
	inline T tm_mod( T x, T y ) { return x - y * floor( x / y ); } \
	inline T tm_mod( T x, float y ) { return x - y * floor( x / y ); } \
	inline T tm_max( T a, T b ) { return max( a, b ); } \
	inline T tm_max( T a, float b ) { return max( a, T( b ) ); } \
	inline T tm_min( T a, T b ) { return min( a, b ); } \
	inline T tm_min( T a, float b ) { return min( a, T( b ) ); } \
	inline T tm_clamp( T x, T a, T b ) { return clamp( x, a, b ); } \
	inline T tm_clamp( T x, float a, float b ) { return clamp( x, T( a ), T( b ) ); } \
	inline T tm_mix( T x, T y, T a ) { return mix( x, y, a ); } \
	inline T tm_mix( T x, T y, float a ) { return mix( x, y, T( a ) ); } \
	inline T tm_step( T e, T x ) { return step( e, x ); } \
	inline T tm_step( float e, T x ) { return step( T( e ), x ); } \
	inline T tm_pow( T x, T y ) { return pow( x, y ); } \
	inline T tm_pow( T x, float y ) { return pow( x, T( y ) ); }
inline float tm_max( float a, float b ) { return max( a, b ); }
inline float tm_min( float a, float b ) { return min( a, b ); }
inline float tm_clamp( float x, float a, float b ) { return clamp( x, a, b ); }
inline float tm_mix( float x, float y, float a ) { return mix( x, y, a ); }
inline float tm_step( float e, float x ) { return step( e, x ); }
inline float tm_pow( float x, float y ) { return pow( x, y ); }
TOGL_VEC_SHIMS( float2 )
TOGL_VEC_SHIMS( float3 )
TOGL_VEC_SHIMS( float4 )

// D3D9's alpha test, run on colour 0 as the GL fixed-function test does (after GL's clamp of a fixed-point colour).
inline bool togl_alpha_pass( float a, constant togl_PSState &s )
{
	if ( s.alphaSaturate )
		a = saturate( a );
	switch ( s.alphaFunc )
	{
		case 1:		return false;				// D3DCMP_NEVER
		case 2:		return a < s.alphaRef;		// LESS
		case 3:		return a == s.alphaRef;		// EQUAL
		case 4:		return a <= s.alphaRef;		// LESSEQUAL
		case 5:		return a > s.alphaRef;		// GREATER
		case 6:		return a != s.alphaRef;		// NOTEQUAL
		case 7:		return a >= s.alphaRef;		// GREATEREQUAL
		default:	return true;				// ALWAYS
	}
}

// D3D9 blending as ToGL sets it up (the colour factors and op for alpha too), on one colour target.
inline float4 togl_blend_factor( uint f, float4 s, float4 d )
{
	switch ( f )
	{
		case 1:		return float4( 0.0 );				// ZERO
		case 3:		return s;							// SRCCOLOR
		case 4:		return 1.0 - s;						// INVSRCCOLOR
		case 5:		return float4( s.a );				// SRCALPHA
		case 6:		return float4( 1.0 - s.a );			// INVSRCALPHA
		case 7:		return float4( d.a );				// DESTALPHA
		case 8:		return float4( 1.0 - d.a );			// INVDESTALPHA
		case 9:		return d;							// DESTCOLOR
		case 10:	return 1.0 - d;						// INVDESTCOLOR
		case 11:	return float4( float3( min( s.a, 1.0 - d.a ) ), 1.0 );	// SRCALPHASAT
		default:	return float4( 1.0 );				// ONE
	}
}

inline float4 togl_blend( float4 s, float4 d, uint i, constant togl_PSState &st )
{
	if ( !( ( st.targetFlags >> i ) & 1u ) )
		s = saturate( s );		// a fixed-point target blends the clamped colour
	if ( ( st.targetFlags >> ( 4u + i ) ) & 1u )
		d.a = 1.0;				// a target without alpha (X8 formats) blends with a destination alpha of 1
	float4 r;
	switch ( st.blendOp )
	{
		case 2:		r = s * togl_blend_factor( st.blendSrc, s, d ) - d * togl_blend_factor( st.blendDst, s, d ); break;	// SUBTRACT
		case 3:		r = d * togl_blend_factor( st.blendDst, s, d ) - s * togl_blend_factor( st.blendSrc, s, d ); break;	// REVSUBTRACT
		case 4:		r = min( s, d ); break;		// MIN
		case 5:		r = max( s, d ); break;		// MAX
		default:	r = s * togl_blend_factor( st.blendSrc, s, d ) + d * togl_blend_factor( st.blendDst, s, d ); break;
	}
	const uint m = st.writeMask >> ( 4u * i );
	return select( d, r, bool4( ( m & 1u ) != 0, ( m & 2u ) != 0, ( m & 4u ) != 0, ( m & 8u ) != 0 ) );
}

// D3D9 vertex input, pulled from the stream buffers with the layout the draw gives (MtlVSState::attr).
inline uint togl_vstride( uint s, constant togl_VSState &st )
{
	if ( !togl_vfixed )
		return st.stride[s];
	return s == 0u ? togl_vst0 : s == 1u ? togl_vst1 : s == 2u ? togl_vst2 : s == 3u ? togl_vst3 : togl_vst4;
}

inline float4 togl_fetch( uint a, uint vid, constant togl_VSState &st, const device uchar *s0, const device uchar *s1,
	const device uchar *s2, const device uchar *s3, const device uchar *s4 )
{
	const uint type = ( a >> 3 ) & 15u;
	if ( type == 0u )
		return float4( 0.0, 0.0, 0.0, 1.0 );		// not in the declaration: GL's current attribute value
	const uint stream = a & 7u;
	const uint size = type <= 4u ? type * 4u : 4u;
	const uint at = ( ( a & 128u ) ? 0u : vid * togl_vstride( stream, st ) ) + ( a >> 16 );
	if ( at + size > st.length[stream] )
		return float4( 0.0, 0.0, 0.0, type <= 3u || type == 7u ? 1.0 : 0.0 );
	const device uchar *b = stream == 0u ? s0 : stream == 1u ? s1 : stream == 2u ? s2 : stream == 3u ? s3 : s4;
	const device uint *w = (const device uint *)( b + at );
	switch ( type )
	{
		case 1u:	return float4( as_type<float>( w[0] ), 0.0, 0.0, 1.0 );
		case 2u:	return float4( as_type<float>( w[0] ), as_type<float>( w[1] ), 0.0, 1.0 );
		case 3u:	return float4( as_type<float>( w[0] ), as_type<float>( w[1] ), as_type<float>( w[2] ), 1.0 );
		case 4u:	return float4( as_type<float>( w[0] ), as_type<float>( w[1] ), as_type<float>( w[2] ), as_type<float>( w[3] ) );
		case 5u:	return unpack_unorm4x8_to_float( w[0] );		// D3DCOLOR, UBYTE4N: bytes in memory order
		case 6u:	return float4( as_type<uchar4>( w[0] ) );		// UBYTE4
		default:	return float4( float2( as_type<short2>( w[0] ) ), 0.0, 1.0 );	// SHORT2
	}
}
)MSL";

bool IsIdentChar( char c )
{
	return isalnum( (unsigned char)c ) || c == '_';
}

// Replace whole-word identifier `from` (when followed by '(' after optional spaces) with `to`.
std::string RenameCalls( const std::string &s, const char *from, const char *to )
{
	std::string out;
	out.reserve( s.size() + 64 );
	const size_t n = strlen( from );
	size_t i = 0;
	while ( i < s.size() )
	{
		size_t p = s.find( from, i );
		if ( p == std::string::npos )
		{
			out.append( s, i, std::string::npos );
			break;
		}
		const bool leftOk = ( p == 0 ) || !IsIdentChar( s[p - 1] );
		size_t q = p + n;
		const bool rightIdent = q < s.size() && IsIdentChar( s[q] );
		size_t r = q;
		while ( r < s.size() && ( s[r] == ' ' || s[r] == '\t' ) )
			r++;
		if ( leftOk && !rightIdent && r < s.size() && s[r] == '(' )
		{
			out.append( s, i, p - i );
			out += to;
			i = q;
		}
		else
		{
			out.append( s, i, q - i );
			i = q;
		}
	}
	return out;
}

std::string ReplaceAll( std::string s, const std::string &from, const std::string &to )
{
	size_t p = 0;
	while ( ( p = s.find( from, p ) ) != std::string::npos )
	{
		s.replace( p, from.size(), to );
		p += to.size();
	}
	return s;
}

std::string Trim( const std::string &s )
{
	size_t a = 0, b = s.size();
	while ( a < b && isspace( (unsigned char)s[a] ) )
		a++;
	while ( b > a && isspace( (unsigned char)s[b - 1] ) )
		b--;
	return s.substr( a, b - a );
}

// Rewrite every call fn( args... ) using f( args ); args split at top-level commas.
template< typename F >
bool RewriteCalls( std::string &s, const char *fn, F f, std::string *error )
{
	const size_t n = strlen( fn );
	size_t i = 0;
	while ( ( i = s.find( fn, i ) ) != std::string::npos )
	{
		const bool leftOk = ( i == 0 ) || !IsIdentChar( s[i - 1] );
		size_t q = i + n;
		if ( !leftOk || ( q < s.size() && IsIdentChar( s[q] ) ) )
		{
			i = q;
			continue;
		}
		while ( q < s.size() && s[q] == ' ' )
			q++;
		if ( q >= s.size() || s[q] != '(' )
		{
			i = q;
			continue;
		}
		std::vector<std::string> args;
		int depth = 0;
		size_t start = q + 1, end = std::string::npos;
		for ( size_t k = q; k < s.size(); k++ )
		{
			const char c = s[k];
			if ( c == '(' )
				depth++;
			else if ( c == ')' )
			{
				depth--;
				if ( depth == 0 )
				{
					args.push_back( Trim( s.substr( start, k - start ) ) );
					end = k;
					break;
				}
			}
			else if ( c == ',' && depth == 1 )
			{
				args.push_back( Trim( s.substr( start, k - start ) ) );
				start = k + 1;
			}
		}
		if ( end == std::string::npos )
		{
			*error = std::string( "unbalanced call to " ) + fn;
			return false;
		}
		std::string repl;
		if ( !f( args, &repl ) )
		{
			*error = std::string( "unexpected arguments to " ) + fn;
			return false;
		}
		s.replace( i, end + 1 - i, repl );
		i += repl.size();
	}
	return true;
}

bool StartsWith( const std::string &s, const char *prefix )
{
	return s.compare( 0, strlen( prefix ), prefix ) == 0;
}

int ParseIndex( const std::string &name, const char *prefix )
{
	if ( !StartsWith( name, prefix ) )
		return -1;
	const char *p = name.c_str() + strlen( prefix );
	if ( !*p || !isdigit( (unsigned char)*p ) )
		return -1;
	return atoi( p );
}

// A shader family's variant (tometal/DESIGN.md): function constants that replace its combo register elements (32 + the
// element), bool registers (64 + n) and int registers (80 + n) where the pipeline defines them; the others are read
// from the state buffer.
std::string FamilyVariantConstants( int familyRegs )
{
	std::string o;
	char buf[256];
	for ( int i = 0; i < familyRegs * 4; i++ )
	{
		snprintf( buf, sizeof( buf ), "constant float togl_fs%d [[function_constant( %d )]];\nconstant bool togl_fd%d = is_function_constant_defined( togl_fs%d );\n"
			"constant float togl_fv%d = togl_fd%d ? togl_fs%d : 0.0;\n", i, 32 + i, i, i, i, i, i );
		o += buf;
	}
	for ( int i = 0; i < 16; i++ )
	{
		snprintf( buf, sizeof( buf ), "constant bool togl_bs%d [[function_constant( %d )]];\nconstant bool togl_bd%d = is_function_constant_defined( togl_bs%d );\n"
			"constant bool togl_bv%d = togl_bd%d ? togl_bs%d : false;\n", i, 64 + i, i, i, i, i, i );
		o += buf;
		snprintf( buf, sizeof( buf ), "constant int togl_is%d [[function_constant( %d )]];\nconstant bool togl_id%d = is_function_constant_defined( togl_is%d );\n"
			"constant int togl_iv%d = togl_id%d ? togl_is%d : 0;\n", i, 80 + i, i, i, i, i, i );
		o += buf;
	}
	return o;
}

// A varying's bit in MSLShaderInfo::varyingMask: oT<n> n, ocT<n> 16 + n; -1 for the colours, which every vertex
// function writes.
int VaryingSlot( const std::string &name )
{
	int n = -1;
	char tail;
	if ( sscanf( name.c_str(), "oT%d%c", &n, &tail ) == 1 && n >= 0 && n < 16 )
		return n;
	if ( sscanf( name.c_str(), "ocT%d%c", &n, &tail ) == 1 && n >= 0 && n < 8 )
		return 16 + n;
	return -1;
}

// The family program's combo registers at the start of its function: togl_fc<k> for c<familyReg + k>.
std::string FamilyComboRegisters( int familyRegs )
{
	std::string o;
	char buf[320];
	for ( int k = 0; k < familyRegs; k++ )
	{
		const int e = 4 * k;
		snprintf( buf, sizeof( buf ), "\tconst float4 togl_fc%d = float4( togl_fd%d ? togl_fv%d : togl_state.fc[%d].x, togl_fd%d ? togl_fv%d : togl_state.fc[%d].y, "
			"togl_fd%d ? togl_fv%d : togl_state.fc[%d].z, togl_fd%d ? togl_fv%d : togl_state.fc[%d].w );\n",
			k, e, e, k, e + 1, e + 1, k, e + 2, e + 2, k, e + 3, e + 3, k );
		o += buf;
	}
	return o;
}

} // namespace

bool GLSLToMSL( const std::string &glsl, bool vertex, std::string *msl, std::string *error, MSLShaderInfo *info, int familyReg, int familyRegs )
{
	*info = MSLShaderInfo();
	info->vertex = vertex;

	const char *mainMarker = "\nvoid main()\n{\n";
	const size_t mainPos = glsl.find( mainMarker );
	if ( mainPos == std::string::npos )
	{
		*error = "no main()";
		return false;
	}
	const std::string header = glsl.substr( 0, mainPos + 1 );
	std::string body = glsl.substr( mainPos + strlen( mainMarker ) );
	const size_t lastBrace = body.rfind( '}' );
	if ( lastBrace == std::string::npos )
	{
		*error = "no end of main()";
		return false;
	}
	body = body.substr( 0, lastBrace );

	struct Varying { std::string name; bool centroid; };
	std::vector<Varying> varyings;
	std::set<std::string> varyingNames;
	std::vector<int> attribs;
	std::vector<int> ints, bools;
	struct Sampler { int index; std::string type; };
	std::vector<Sampler> samplers;
	bool haveScreen = false;
	int constRegs = 0;

	// ---- header: declarations become interface, everything else (helpers, #define, comments) stays ----
	std::string keptHeader;
	size_t pos = 0;
	while ( pos < header.size() )
	{
		size_t eol = header.find( '\n', pos );
		if ( eol == std::string::npos )
			eol = header.size();
		const std::string line = header.substr( pos, eol - pos );
		pos = eol + 1;
		const std::string t = Trim( line );
		char name[128];
		int n;
		if ( StartsWith( t, "#version" ) || StartsWith( t, "#extension" ) || t == "invariant gl_Position;" || StartsWith( t, "OPTION " ) )
			continue;
		if ( sscanf( t.c_str(), "attribute vec4 %127[^;];", name ) == 1 )
		{
			const int idx = ParseIndex( name, "v" );
			if ( idx < 0 || idx > 15 )
			{
				*error = std::string( "unexpected attribute " ) + name;
				return false;
			}
			attribs.push_back( idx );
			info->attribMask |= 1u << idx;
			continue;
		}
		if ( sscanf( t.c_str(), "centroid varying vec4 %127[^;];", name ) == 1 || sscanf( t.c_str(), "varying vec4 %127[^;];", name ) == 1 )
		{
			const bool centroid = StartsWith( t, "centroid" );
			if ( varyingNames.insert( name ).second )
				varyings.push_back( { name, centroid } );
			else if ( centroid )
				for ( Varying &v : varyings )
					if ( v.name == name )
						v.centroid = true;
			continue;
		}
		if ( sscanf( t.c_str(), "uniform vec4 vc[%d];", &n ) == 1 || sscanf( t.c_str(), "uniform vec4 pc[%d];", &n ) == 1 )
		{
			constRegs = n;
			continue;
		}
		if ( StartsWith( t, "uniform vec4 vcbones[" ) )
		{
			*error = "bone uniform buffer is not used on Metal";
			return false;
		}
		if ( t == "uniform vec4 vcscreen;" )
		{
			haveScreen = true;
			continue;
		}
		if ( sscanf( t.c_str(), "uniform int i%d ;", &n ) == 1 )
		{
			ints.push_back( n );
			continue;
		}
		if ( sscanf( t.c_str(), "uniform bool b%d;", &n ) == 1 || sscanf( t.c_str(), "uniform bool fb%d;", &n ) == 1 )
		{
			bools.push_back( n );
			continue;
		}
		if ( t == "uniform float flSRGBWrite;" )
		{
			*error = "sRGB write emulation is not used on Metal";
			return false;
		}
		if ( sscanf( t.c_str(), "uniform sampler2DShadow sampler%d;", &n ) == 1 )
		{
			samplers.push_back( { n, "depth2d<float>" } );
			continue;
		}
		if ( sscanf( t.c_str(), "uniform sampler2D sampler%d;", &n ) == 1 )
		{
			samplers.push_back( { n, "texture2d<float>" } );
			continue;
		}
		if ( sscanf( t.c_str(), "uniform sampler3D sampler%d;", &n ) == 1 )
		{
			samplers.push_back( { n, "texture3d<float>" } );
			continue;
		}
		if ( sscanf( t.c_str(), "uniform samplerCube sampler%d;", &n ) == 1 )
		{
			samplers.push_back( { n, "texturecube<float>" } );
			continue;
		}
		if ( StartsWith( t, "const int i" ) )
		{
			keptHeader += "constant " + t.substr( 6 ) + "\n";
			continue;
		}
		if ( StartsWith( t, "uniform" ) || StartsWith( t, "attribute" ) || StartsWith( t, "varying" ) )
		{
			*error = "unhandled declaration: " + t;
			return false;
		}
		unsigned v = 0;
		if ( sscanf( t.c_str(), "//SAMPLERMASK-%x", &v ) == 1 )
			info->samplerMask = v;
		else if ( sscanf( t.c_str(), "//SAMPLERTYPES-%x", &v ) == 1 )
			info->samplerTypes = v;
		else if ( sscanf( t.c_str(), "//FRAGDATAMASK-%x", &v ) == 1 )
			info->fragDataMask = v;
		keptHeader += line + "\n";
	}

	// ---- body (and header helpers): GL-only fixups out, texture calls and GLSL built-ins in MSL form ----
	body = ReplaceAll( body, "vTempPos.z = vTempPos.z * vc[0].z - vTempPos.w; // z' = (2*z)-w\n", "" );
	body = ReplaceAll( body, "vTempPos.y = -vTempPos.y; // y' = -y \n", "" );
	if ( body.find( "gl_ClipVertex = vTempPos;" ) != std::string::npos )
	{
		info->usesClip = true;
		body = ReplaceAll( body, "gl_ClipVertex = vTempPos;", "togl_clipVertex = vTempPos;" );
	}
	body = ReplaceAll( body, "discard;", "discard_fragment();" );

	// A family program's combo registers (g_FamilyCombo, read directly) are togl_fc<k>: the state buffer's fc[], or a
	// variant's function constants.
	if ( familyRegs > 0 )
	{
		const std::string bank = vertex ? "vc[" : "pc[";
		std::string out;
		out.reserve( body.size() );
		size_t pos = 0;
		for ( size_t at; ( at = body.find( bank, pos ) ) != std::string::npos; )
		{
			const size_t digits = at + bank.size();
			size_t end = digits;
			while ( end < body.size() && isdigit( (unsigned char)body[end] ) )
				end++;
			const int reg = end > digits && end < body.size() && body[end] == ']' ? atoi( body.c_str() + digits ) : -1;
			const bool prefixOk = at == 0 || !IsIdentChar( body[at - 1] );
			out.append( body, pos, at - pos );
			if ( prefixOk && reg >= familyReg && reg < familyReg + familyRegs )
			{
				out += "togl_fc" + std::to_string( reg - familyReg );
				pos = end + 1;
			}
			else
			{
				out += bank;
				pos = digits;
			}
		}
		out.append( body, pos, std::string::npos );
		body.swap( out );
	}

	auto sampler = [&]( const std::string &arg, std::string *t, std::string *s ) -> bool
	{
		if ( ParseIndex( arg, "sampler" ) < 0 )
			return false;
		*t = arg + "_t";
		*s = arg + "_s";
		return true;
	};
	auto rewriteTex = [&]( std::string &code ) -> bool
	{
		std::string t, s;
		if ( !RewriteCalls( code, "texture2D", [&]( const std::vector<std::string> &a, std::string *r )
			{ if ( a.size() != 2 || !sampler( a[0], &t, &s ) ) return false; *r = t + ".sample( " + s + ", ( " + a[1] + " ) )"; return true; }, error ) )
			return false;
		if ( !RewriteCalls( code, "texture2DProj", [&]( const std::vector<std::string> &a, std::string *r )
			{ if ( a.size() != 2 || !sampler( a[0], &t, &s ) ) return false; *r = t + ".sample( " + s + ", ( " + a[1] + " ).xy / ( " + a[1] + " ).w )"; return true; }, error ) )
			return false;
		if ( !RewriteCalls( code, "texture2DLod", [&]( const std::vector<std::string> &a, std::string *r )
			{ if ( a.size() != 3 || !sampler( a[0], &t, &s ) ) return false; *r = t + ".sample( " + s + ", ( " + a[1] + " ), level( " + a[2] + " ) )"; return true; }, error ) )
			return false;
		if ( !RewriteCalls( code, "texture2DGradARB", [&]( const std::vector<std::string> &a, std::string *r )
			{ if ( a.size() != 4 || !sampler( a[0], &t, &s ) ) return false; *r = t + ".sample( " + s + ", ( " + a[1] + " ), gradient2d( " + a[2] + ", " + a[3] + " ) )"; return true; }, error ) )
			return false;
		// GL's shadow2D returns (r, r, r, 1) with the default DEPTH_TEXTURE_MODE (LUMINANCE).
		if ( !RewriteCalls( code, "shadow2D", [&]( const std::vector<std::string> &a, std::string *r )
			{ if ( a.size() != 2 || !sampler( a[0], &t, &s ) ) return false; *r = "float4( float3( " + t + ".sample_compare( " + s + ", ( " + a[1] + " ).xy, ( " + a[1] + " ).z ) ), 1.0 )"; return true; }, error ) )
			return false;
		if ( !RewriteCalls( code, "shadow2DLod", [&]( const std::vector<std::string> &a, std::string *r )
			{ if ( a.size() != 3 || !sampler( a[0], &t, &s ) ) return false; *r = "float4( float3( " + t + ".sample_compare( " + s + ", ( " + a[1] + " ).xy, ( " + a[1] + " ).z, level( " + a[2] + " ) ) ), 1.0 )"; return true; }, error ) )
			return false;
		if ( !RewriteCalls( code, "shadow2DGradARB", [&]( const std::vector<std::string> &a, std::string *r )
			{ if ( a.size() != 4 || !sampler( a[0], &t, &s ) ) return false; *r = "float4( float3( " + t + ".sample_compare( " + s + ", ( " + a[1] + " ).xy, ( " + a[1] + " ).z, gradient2d( " + a[2] + ", " + a[3] + " ) ) ), 1.0 )"; return true; }, error ) )
			return false;
		if ( !RewriteCalls( code, "texture3D", [&]( const std::vector<std::string> &a, std::string *r )
			{ if ( a.size() != 2 || !sampler( a[0], &t, &s ) ) return false; *r = t + ".sample( " + s + ", ( " + a[1] + " ) )"; return true; }, error ) )
			return false;
		if ( !RewriteCalls( code, "textureCube", [&]( const std::vector<std::string> &a, std::string *r )
			{ if ( a.size() != 2 || !sampler( a[0], &t, &s ) ) return false; *r = t + ".sample( " + s + ", ( " + a[1] + " ) )"; return true; }, error ) )
			return false;
		return true;
	};
	if ( !rewriteTex( body ) )
		return false;

	auto renameBuiltins = []( std::string code ) -> std::string
	{
		static const char *s_calls[][2] =
		{
			{ "vec2", "tm_vec2" }, { "vec3", "tm_vec3" }, { "vec4", "tm_vec4" },
			{ "mod", "tm_mod" }, { "max", "tm_max" }, { "min", "tm_min" }, { "clamp", "tm_clamp" },
			{ "mix", "tm_mix" }, { "step", "tm_step" }, { "pow", "tm_pow" },
		};
		for ( auto &c : s_calls )
			code = RenameCalls( code, c[0], c[1] );
		return code;
	};
	body = renameBuiltins( body );
	keptHeader = renameBuiltins( keptHeader );

	if ( body.find( "gl_FragDepth" ) != std::string::npos )
		info->writesDepth = true;
	const bool usesFragCoord = body.find( "togl_screenSpacePixelLocation" ) != std::string::npos || body.find( "gl_FragCoord" ) != std::string::npos;
	const bool usesFrontFacing = body.find( "gl_FrontFacing" ) != std::string::npos;
	const bool usesColor = body.find( "gl_Color" ) != std::string::npos;
	const bool usesSecondaryColor = body.find( "gl_SecondaryColor" ) != std::string::npos;
	const bool writesFrontColor = body.find( "gl_FrontColor" ) != std::string::npos;
	const bool writesFrontSecondary = body.find( "gl_FrontSecondaryColor" ) != std::string::npos;
	const bool writesFog = body.find( "gl_FogFragCoord" ) != std::string::npos;

	for ( const Sampler &s : samplers )
		info->samplerMask |= 1u << s.index;

	// ---- assemble ----
	std::string o;
	o.reserve( header.size() + body.size() + 4096 );
	if ( familyRegs > 0 )
	{
		// A family program's state also carries its combo registers (MtlVSState::fc, MtlPSState::fc, at the end).
		std::string head = s_preludeHead;
		head = ReplaceAll( head, "\tuint\tlength[8];\t\t// bytes of the stream's buffer from its offset\n};",
			"\tuint\tlength[8];\t\t// bytes of the stream's buffer from its offset\n\tfloat4\tfc[8];\n};" );
		head = ReplaceAll( head, "\tuint\ttargetFlags;\t// bit i: target i is floating point; bit 4 + i: target i has no alpha\n};",
			"\tuint\ttargetFlags;\t// bit i: target i is floating point; bit 4 + i: target i has no alpha\n\tfloat4\tfc[8];\n};" );
		if ( head.find( "fc[8]" ) == std::string::npos || head.find( "fc[8]", head.find( "fc[8]" ) + 1 ) == std::string::npos )
		{
			*error = "family state struct";
			return false;
		}
		o += head;
		o += FamilyVariantConstants( familyRegs );
	}
	else
		o += s_preludeHead;
	o += s_prelude;
	o += keptHeader;
	o += "\n";

	o += "} // namespace\n\n";

	if ( vertex )
	{
		o += "struct togl_VSOut\n{\n\tfloat4 gl_Position [[position, invariant]];\n";
		for ( const Varying &v : varyings )
		{
			o += "\tfloat4 " + v.name + " [[user(" + v.name + ")]];\n";
			info->varyings.push_back( v.name );
			if ( VaryingSlot( v.name ) >= 0 )
				info->varyingMask |= 1u << VaryingSlot( v.name );
		}
		// SM2 colours always go out (a PS reading gl_Color must find them, as GL's built-in varyings do).
		o += "\tfloat4 gl_FrontColor [[user(gl_Color)]];\n\tfloat4 gl_FrontSecondaryColor [[user(gl_SecondaryColor)]];\n";
		info->varyings.push_back( "gl_Color" );
		info->varyings.push_back( "gl_SecondaryColor" );
		if ( writesFog )
		{
			o += "\tfloat gl_FogFragCoord [[user(gl_Fog)]];\n";
			info->varyings.push_back( "gl_Fog" );
		}
		if ( info->usesClip )
			o += "\tfloat togl_clip [[clip_distance]] [2];\n";
		o += "};\n\n";
		o += "vertex togl_VSOut togl_main( uint togl_vid [[vertex_id]], constant float4 *vc [[buffer(0)]], constant togl_VSState &togl_state [[buffer(1)]]";
		if ( !attribs.empty() )
			o += ", const device uchar *togl_s0 [[buffer(2)]], const device uchar *togl_s1 [[buffer(3)]], const device uchar *togl_s2 [[buffer(4)]], const device uchar *togl_s3 [[buffer(5)]], const device uchar *togl_s4 [[buffer(6)]]";
		for ( const Sampler &s : samplers )
		{
			char buf[192];
			snprintf( buf, sizeof( buf ), ", %s sampler%d_t [[texture(%d)]], sampler sampler%d_s [[sampler(%d)]]", s.type.c_str(), s.index, s.index, s.index, s.index );
			o += buf;
		}
		o += " )\n{\n";
		for ( int a : attribs )
		{
			char buf[192];
			snprintf( buf, sizeof( buf ), "\tfloat4 v%d = togl_fetch( togl_vfixed ? togl_va%d : togl_state.attr[%d], togl_vid, togl_state, togl_s0, togl_s1, togl_s2, togl_s3, togl_s4 );\n", a, a, a );
			o += buf;
		}
		o += "\tfloat4 vcscreen = togl_state.vcscreen;\n";
		for ( int i : ints )
		{
			// The device fills the register ToGL uploads (i0, the light count) and a shader family's own; the rest stay 0.
			char buf[160];
			if ( familyRegs > 0 )
				snprintf( buf, sizeof( buf ), "\tint i%d = togl_id%d ? togl_iv%d : togl_state.vi[%d].x;\n", i, i, i, i );
			else
				snprintf( buf, sizeof( buf ), "\tint i%d = togl_state.vi[%d].x;\n", i, i );
			o += buf;
		}
		for ( int b : bools )
		{
			// The device fills the registers ToGL uploads (b0..b3) and a shader family's own; the rest stay 0.
			char buf[160];
			if ( familyRegs > 0 )
				snprintf( buf, sizeof( buf ), "\tbool b%d = togl_bd%d ? togl_bv%d : togl_state.vb[%d] != 0;\n", b, b, b, b );
			else
				snprintf( buf, sizeof( buf ), "\tbool b%d = togl_state.vb[%d] != 0;\n", b, b );
			o += buf;
		}
		o += FamilyComboRegisters( familyRegs );
		o += "\tfloat4 gl_Position = float4( 0.0 );\n";
		for ( const Varying &v : varyings )
			o += "\tfloat4 " + v.name + " = float4( 0.0 );\n";
		o += "\tfloat4 gl_FrontColor = float4( 0.0 );\n\tfloat4 gl_FrontSecondaryColor = float4( 0.0 );\n";
		if ( writesFog )
			o += "\tfloat gl_FogFragCoord = 0.0;\n";
		if ( info->usesClip )
			o += "\tfloat4 togl_clipVertex = float4( 0.0 );\n";
		o += "\t{\n";
		o += body;
		o += "\t}\n";
		// Precise depth (mtldevice.mm, MtlPreciseDepthParams): clip z and w come from two fp32 dot products of the
		// world position (coordinates up to ~16k) with cViewProj's z and w rows, and their rounding errors (~1e-3)
		// are independent, so z/w carries ~20-60 depth-buffer steps of noise per vertex at a few hundred units.
		// Surfaces closer than that z-fight per triangle (the bm_c2a5c cylinder store's OXYGEN label, 0.05 units
		// off its door). For the standard perspective z = A * w + B; a z the shader wrote within rounding noise of
		// that is recomputed from w, so z/w = A + B / w is exact to well under a step. Any other z (another
		// projection, screen-space quads, oblique or orthographic views: A = 0 there) is left as it was.
		o += "\tif ( togl_state.zfix[0] != 0.0 )\n\t{\n"
			"\t\tconst float togl_z = fma( togl_state.zfix[0], gl_Position.w, togl_state.zfix[1] );\n"
			"\t\tif ( abs( togl_z - gl_Position.z ) <= togl_state.zfix[2] )\n\t\t\tgl_Position.z = togl_z;\n\t}\n";
		o += "\ttogl_VSOut togl_out;\n\ttogl_out.gl_Position = gl_Position;\n";
		for ( const Varying &v : varyings )
			o += "\ttogl_out." + v.name + " = " + v.name + ";\n";
		// GL clamps the vertex colours to [0,1] (D3D9 vs_1/2 does the same for oD0/oD1).
		o += "\ttogl_out.gl_FrontColor = saturate( gl_FrontColor );\n\ttogl_out.gl_FrontSecondaryColor = saturate( gl_FrontSecondaryColor );\n";
		if ( writesFog )
			o += "\ttogl_out.gl_FogFragCoord = gl_FogFragCoord;\n";
		if ( info->usesClip )
		{
			// D3D9 user clip planes, in clip space as ToGL hands them to gl_ClipVertex; disabled planes clip nothing.
			o += "\ttogl_out.togl_clip[0] = ( togl_state.clipMask & 1u ) ? dot( togl_clipVertex, togl_state.clip[0] ) : 1.0;\n";
			o += "\ttogl_out.togl_clip[1] = ( togl_state.clipMask & 2u ) ? dot( togl_clipVertex, togl_state.clip[1] ) : 1.0;\n";
		}
		o += "\treturn togl_out;\n}\n";
	}
	else
	{
		// A family program reads every varying any of its combos reads; a pipeline whose vertex function does not write
		// one (its combo never reads it) leaves it out: function constant 96 + its slot false.
		if ( familyRegs > 0 )
		{
			for ( const Varying &v : varyings )
			{
				const int slot = VaryingSlot( v.name );
				if ( slot < 0 )
					continue;
				char buf[256];
				snprintf( buf, sizeof( buf ), "constant bool togl_hv%d [[function_constant( %d )]];\nconstant bool togl_in%d = is_function_constant_defined( togl_hv%d ) ? togl_hv%d : true;\n",
					slot, 96 + slot, slot, slot, slot );
				o += buf;
			}
		}
		o += "struct togl_PSIn\n{\n";
		if ( usesFragCoord || info->writesDepth )
			o += "\tfloat4 togl_FragCoord [[position]];\n";
		if ( usesFrontFacing )
			o += "\tbool togl_FrontFacing [[front_facing]];\n";
		for ( const Varying &v : varyings )
		{
			const int slot = VaryingSlot( v.name );
			const std::string gate = familyRegs > 0 && slot >= 0 ? ", function_constant( togl_in" + std::to_string( slot ) + " )" : "";
			o += "\tfloat4 " + v.name + " [[user(" + v.name + ")" + ( v.centroid ? ", centroid_perspective" : "" ) + gate + "]];\n";
			info->varyings.push_back( v.name );
			if ( slot >= 0 )
				info->varyingMask |= 1u << slot;
		}
		if ( usesColor )
		{
			o += "\tfloat4 gl_Color [[user(gl_Color)]];\n";
			info->varyings.push_back( "gl_Color" );
		}
		if ( usesSecondaryColor )
		{
			o += "\tfloat4 gl_SecondaryColor [[user(gl_SecondaryColor)]];\n";
			info->varyings.push_back( "gl_SecondaryColor" );
		}
		o += "};\n\nstruct togl_PSOut\n{\n";
		for ( int i = 0; i < 4; i++ )
		{
			if ( info->fragDataMask & ( 1u << i ) )
			{
				char buf[64];
				snprintf( buf, sizeof( buf ), "\tfloat4 c%d [[color(%d)]];\n", i, i );
				o += buf;
			}
		}
		if ( info->writesDepth )
			o += "\tfloat togl_depth [[depth(any)]];\n";
		if ( !info->fragDataMask && !info->writesDepth )
			o += "\tfloat4 c0 [[color(0)]];\n";
		o += "};\n\n";
		const bool emptyIn = varyings.empty() && !usesColor && !usesSecondaryColor && !usesFragCoord && !usesFrontFacing && !info->writesDepth;
		o += "fragment togl_PSOut togl_main( ";
		o += emptyIn ? "" : "togl_PSIn togl_in [[stage_in]], ";
		o += "constant float4 *pc [[buffer(0)]], constant togl_PSState &togl_state [[buffer(1)]]";
		// Blend mode reads the colour targets it writes (glDrawBuffers lists only those; the others keep their contents).
		const uint32_t written = info->fragDataMask ? ( info->fragDataMask & 15u ) : 1u;
		o += "\n#if TOGL_FBFETCH\n";
		for ( int i = 0; i < 4; i++ )
		{
			if ( written & ( 1u << i ) )
			{
				char buf[128];
				snprintf( buf, sizeof( buf ), ", float4 togl_d%d [[color(%d), function_constant(togl_dst%d)]]", i, i, i );
				o += buf;
			}
		}
		o += "\n#endif\n";
		for ( const Sampler &s : samplers )
		{
			char buf[192];
			snprintf( buf, sizeof( buf ), ", %s sampler%d_t [[texture(%d)]], sampler sampler%d_s [[sampler(%d)]]", s.type.c_str(), s.index, s.index, s.index, s.index );
			o += buf;
		}
		o += " )\n{\n";
		if ( usesFragCoord || info->writesDepth )
			o += "\tfloat4 gl_FragCoord = togl_in.togl_FragCoord;\n";
		if ( usesFrontFacing )
			o += "\tbool gl_FrontFacing = togl_in.togl_FrontFacing;\n";
		for ( const Varying &v : varyings )
		{
			const int slot = VaryingSlot( v.name );
			if ( familyRegs > 0 && slot >= 0 )
				o += "\tfloat4 " + v.name + " = togl_in" + std::to_string( slot ) + " ? togl_in." + v.name + " : float4( 0.0 );\n";
			else
				o += "\tfloat4 " + v.name + " = togl_in." + v.name + ";\n";
		}
		if ( usesColor )
			o += "\tfloat4 gl_Color = togl_in.gl_Color;\n";
		if ( usesSecondaryColor )
			o += "\tfloat4 gl_SecondaryColor = togl_in.gl_SecondaryColor;\n";
		for ( int i : ints )
		{
			// ToGL uploads no pixel shader int: the device fills a shader family's own, the rest stay 0.
			char buf[160];
			if ( familyRegs > 0 )
				snprintf( buf, sizeof( buf ), "\tint i%d = togl_id%d ? togl_iv%d : togl_state.pi[%d].x;\n", i, i, i, i );
			else
				snprintf( buf, sizeof( buf ), "\tint i%d = togl_state.pi[%d].x;\n", i, i );
			o += buf;
		}
		for ( int b : bools )
		{
			// The device fills the register ToGL uploads (fb0) and a shader family's own; the rest stay 0.
			char buf[160];
			if ( familyRegs > 0 )
				snprintf( buf, sizeof( buf ), "\tbool fb%d = togl_bd%d ? togl_bv%d : togl_state.pb[%d] != 0;\n", b, b, b, b );
			else
				snprintf( buf, sizeof( buf ), "\tbool fb%d = togl_state.pb[%d] != 0;\n", b, b );
			o += buf;
		}
		o += FamilyComboRegisters( familyRegs );
		o += "\tfloat4 gl_FragData[4] = { float4( 0.0 ), float4( 0.0 ), float4( 0.0 ), float4( 0.0 ) };\n";
		if ( info->writesDepth )
			o += "\tfloat gl_FragDepth = gl_FragCoord.z;\n";
		o += "\t{\n";
		o += body;
		o += "\t}\n";
		o += "\tif ( togl_mode != 0u && !togl_alpha_pass( gl_FragData[0].w, togl_state ) )\n\t\tdiscard_fragment();\n";
		o += "#if TOGL_FBFETCH\n";
		for ( int i = 0; i < 4; i++ )
		{
			if ( written & ( 1u << i ) )
			{
				char buf[160];
				snprintf( buf, sizeof( buf ), "\tif ( togl_dst%d )\n\t\tgl_FragData[%d] = togl_blend( gl_FragData[%d], togl_d%d, %du, togl_state );\n", i, i, i, i, i );
				o += buf;
			}
		}
		o += "#endif\n";
		o += "\ttogl_PSOut togl_out;\n";
		for ( int i = 0; i < 4; i++ )
		{
			if ( info->fragDataMask & ( 1u << i ) )
			{
				char buf[64];
				snprintf( buf, sizeof( buf ), "\ttogl_out.c%d = gl_FragData[%d];\n", i, i );
				o += buf;
			}
		}
		if ( !info->fragDataMask && !info->writesDepth )
			o += "\ttogl_out.c0 = gl_FragData[0];\n";
		if ( info->writesDepth )
			o += "\ttogl_out.togl_depth = gl_FragDepth;\n";
		o += "\treturn togl_out;\n}\n";
	}
	(void)haveScreen;
	(void)constRegs;
	*msl = o;
	return true;
}
