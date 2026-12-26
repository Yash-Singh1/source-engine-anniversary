//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtlresources.mm: textures, surfaces, buffers, vertex declarations and queries for the Metal device.
//
// Formats: each D3D9 format maps to the Metal format that holds what ToGL's GL texture holds
// (togl/linuxwin/cglmtex.cpp g_formatDescTable), so sampling returns the same values:
//  - L8 / A8L8 are GL luminance formats: R8 / RG8 with an (R,R,R,1) / (R,R,R,G) swizzle.
//  - Intel and AMD GPUs (Mac2, MtlGpuCaps) have no packed 16-bit formats and no R8 / RG8 sRGB: those, and L8 / A8L8,
//    are expanded to BGRA8 there.
//  - X8R8G8B8 is GL_RGB8: alpha reads 1 (swizzle A = 1).
//  - DXT1 is GL_COMPRESSED_RGB_S3TC_DXT1: alpha reads 1 (swizzle A = 1).
//  - A2R10G10B10 / A2B10G10R10 keep ToGL's channel order (GL_RGBA / GL_BGRA with _2_10_10_10_REV).
//  - R8G8B8 is GL_RGB8 too: expanded to BGRA8, alpha reads 1. A4R4G4B4 is expanded to BGRA8 (exact).
//    D24S8 is Depth32Float_Stencil8.
//  - Formats whose alpha reads 1 (GL RGB formats) blend with a destination alpha of 1, as GL and D3D9 do for
//    targets without alpha (MtlRgbOnly, MtlPSState::targetFlags).
// sRGB is a view of the same texture, chosen per sampler (D3DSAMP_SRGBTEXTURE) and per draw
// (D3DRS_SRGBWRITEENABLE), as GL_EXT_texture_sRGB_decode and GL_FRAMEBUFFER_SRGB do for ToGL.
//
//==================================================================================================

#include "mtlinternal.h"
#include "tier1/strtools.h"

#include "tier0/memdbgon.h"

// ------------------------------------------------------------------------------------------------
// Formats
// ------------------------------------------------------------------------------------------------

#define SWZ( r, g, b, a ) MTLTextureSwizzleChannelsMake( MTLTextureSwizzle##r, MTLTextureSwizzle##g, MTLTextureSwizzle##b, MTLTextureSwizzle##a )
#define NOSWZ SWZ( Red, Green, Blue, Alpha )

static const MtlFormatInfo s_formats[] =
{
	//	d3d					mtl								mtlSRGB							swizzle						hasSwz	block	bytes	mtlBytes	conv					depth	stencil	float
	{ D3DFMT_D16,			MTLPixelFormatDepth16Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		2,			kMtlConvD16,			true,	false,	false },
	{ D3DFMT_D24X8,			MTLPixelFormatDepth32Float,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvD24S8,			true,	false,	false },
	{ D3DFMT_D24S8,			MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatInvalid,		NOSWZ,						false,	1,		4,		8,			kMtlConvD24S8,			true,	true,	false },
	{ D3DFMT_D32,			MTLPixelFormatDepth32Float,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvD24S8,			true,	false,	false },
	{ D3DFMT_A8R8G8B8,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatBGRA8Unorm_sRGB,	NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A4R4G4B4,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		4,			kMtlConv4444ToBGRA8,	false,	false,	false },
	{ D3DFMT_X8R8G8B8,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatBGRA8Unorm_sRGB,	SWZ( Red, Green, Blue, One ),	true,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_X1R5G5B5,		MTLPixelFormatBGR5A1Unorm,		MTLPixelFormatInvalid,			SWZ( Red, Green, Blue, One ),	true,	1,		2,		2,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A1R5G5B5,		MTLPixelFormatBGR5A1Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		2,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_L8,			MTLPixelFormatR8Unorm,			MTLPixelFormatR8Unorm_sRGB,		SWZ( Red, Red, Red, One ),	true,	1,		1,		1,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A8L8,			MTLPixelFormatRG8Unorm,			MTLPixelFormatRG8Unorm_sRGB,	SWZ( Red, Red, Red, Green ),	true,	1,		2,		2,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_DXT1,			MTLPixelFormatBC1_RGBA,			MTLPixelFormatBC1_RGBA_sRGB,	SWZ( Red, Green, Blue, One ),	true,	4,		8,		8,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_DXT3,			MTLPixelFormatBC2_RGBA,			MTLPixelFormatBC2_RGBA_sRGB,	NOSWZ,						false,	4,		16,		16,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_DXT5,			MTLPixelFormatBC3_RGBA,			MTLPixelFormatBC3_RGBA_sRGB,	NOSWZ,						false,	4,		16,		16,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A16B16G16R16F,	MTLPixelFormatRGBA16Float,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		8,		8,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_A16B16G16R16,	MTLPixelFormatRGBA16Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		8,		8,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A32B32G32R32F,	MTLPixelFormatRGBA32Float,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		16,		16,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_R8G8B8,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatBGRA8Unorm_sRGB,	SWZ( Red, Green, Blue, One ),	true,	1,		3,		4,			kMtlConvRGB8ToBGRA8,	false,	false,	false },
	{ D3DFMT_A8,			MTLPixelFormatA8Unorm,			MTLPixelFormatInvalid,			NOSWZ,						false,	1,		1,		1,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_R5G6B5,		MTLPixelFormatB5G6R5Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		2,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_Q8W8V8U8,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_V8U8,			MTLPixelFormatRG8Snorm,			MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		2,			kMtlConvV8U8,			false,	false,	false },
	{ D3DFMT_R32F,			MTLPixelFormatR32Float,			MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_R16F,			MTLPixelFormatR16Float,			MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		2,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_G16R16F,		MTLPixelFormatRG16Float,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_G16R16,		MTLPixelFormatRG16Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A2R10G10B10,	MTLPixelFormatRGB10A2Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A2B10G10R10,	MTLPixelFormatBGR10A2Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
};

// The Mac2 family's (Intel and AMD GPUs) replacements for Apple-only formats: the same texels in BGRA8.
static const MtlFormatInfo s_formatsMac2[] =
{
	{ D3DFMT_X1R5G5B5,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatInvalid,			SWZ( Red, Green, Blue, One ),	true,	1,		2,		4,			kMtlConv1555ToBGRA8,	false,	false,	false },
	{ D3DFMT_A1R5G5B5,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		4,			kMtlConv1555ToBGRA8,	false,	false,	false },
	{ D3DFMT_R5G6B5,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		4,			kMtlConv565ToBGRA8,		false,	false,	false },
	{ D3DFMT_L8,			MTLPixelFormatBGRA8Unorm,		MTLPixelFormatBGRA8Unorm_sRGB,	NOSWZ,						false,	1,		1,		4,			kMtlConvL8ToBGRA8,		false,	false,	false },
	{ D3DFMT_A8L8,			MTLPixelFormatBGRA8Unorm,		MTLPixelFormatBGRA8Unorm_sRGB,	NOSWZ,						false,	1,		2,		4,			kMtlConvA8L8ToBGRA8,	false,	false,	false },
};

const MtlFormatInfo *MtlGetFormatInfo( D3DFORMAT format )
{
	if ( !MtlGpu().apple )
	{
		for ( size_t i = 0; i < ARRAYSIZE( s_formatsMac2 ); i++ )
			if ( s_formatsMac2[i].d3d == format )
				return &s_formatsMac2[i];
	}
	for ( size_t i = 0; i < ARRAYSIZE( s_formats ); i++ )
		if ( s_formats[i].d3d == format )
			return &s_formats[i];
	return nullptr;
}

std::atomic<int64> g_mtlLockCopyBytes{ 0 };

void MtlFreeLockCopy( CMtlTex::LockState &l )
{
	if ( !l.m_data )
		return;
	g_mtlLockCopyBytes -= l.m_bytes;
	free( l.m_data );
	l.m_data = nullptr;
	l.m_bytes = 0;
}

// A4R4G4B4 has no exact Metal equivalent with the same bit order; 4-bit to 8-bit by x*17 is exact.
static inline uint8 Expand5( uint v ) { return (uint8)( ( v << 3 ) | ( v >> 2 ) ); }
static inline uint8 Expand6( uint v ) { return (uint8)( ( v << 2 ) | ( v >> 4 ) ); }

// One row of w texels from D3D layout (s) to the Metal texture's (o).
static void MtlRowToMetal( const MtlFormatInfo *f, const uint8 *s, uint8 *o, uint w, uint blocksW )
{
	const uint16 *p = (const uint16 *)s;
	switch ( f->conv )
	{
		case kMtlConvRGB8ToBGRA8:
			for ( uint i = 0; i < w; i++ )
			{
				o[i * 4 + 0] = s[i * 3 + 0];
				o[i * 4 + 1] = s[i * 3 + 1];
				o[i * 4 + 2] = s[i * 3 + 2];
				o[i * 4 + 3] = 255;
			}
			break;
		case kMtlConv4444ToBGRA8:
			for ( uint i = 0; i < w; i++ )
			{
				const uint16 v = p[i];
				o[i * 4 + 0] = ( v & 0xF ) * 17;			// B
				o[i * 4 + 1] = ( ( v >> 4 ) & 0xF ) * 17;	// G
				o[i * 4 + 2] = ( ( v >> 8 ) & 0xF ) * 17;	// R
				o[i * 4 + 3] = ( ( v >> 12 ) & 0xF ) * 17;	// A
			}
			break;
		case kMtlConv1555ToBGRA8:
			for ( uint i = 0; i < w; i++ )
			{
				const uint16 v = p[i];
				o[i * 4 + 0] = Expand5( v & 0x1F );
				o[i * 4 + 1] = Expand5( ( v >> 5 ) & 0x1F );
				o[i * 4 + 2] = Expand5( ( v >> 10 ) & 0x1F );
				o[i * 4 + 3] = ( v & 0x8000 ) ? 255 : 0;
			}
			break;
		case kMtlConv565ToBGRA8:
			for ( uint i = 0; i < w; i++ )
			{
				const uint16 v = p[i];
				o[i * 4 + 0] = Expand5( v & 0x1F );
				o[i * 4 + 1] = Expand6( ( v >> 5 ) & 0x3F );
				o[i * 4 + 2] = Expand5( ( v >> 11 ) & 0x1F );
				o[i * 4 + 3] = 255;
			}
			break;
		case kMtlConvL8ToBGRA8:
			for ( uint i = 0; i < w; i++ )
			{
				o[i * 4 + 0] = o[i * 4 + 1] = o[i * 4 + 2] = s[i];
				o[i * 4 + 3] = 255;
			}
			break;
		case kMtlConvA8L8ToBGRA8:
			for ( uint i = 0; i < w; i++ )
			{
				o[i * 4 + 0] = o[i * 4 + 1] = o[i * 4 + 2] = s[i * 2 + 0];
				o[i * 4 + 3] = s[i * 2 + 1];
			}
			break;
		default:
			memcpy( o, s, blocksW * f->bytesPerBlock );
			break;
	}
}

// One row back from the Metal texture's layout (in) to D3D's (out); copy: the bytes of an unconverted row.
static void MtlRowFromMetal( const MtlFormatInfo *f, const uint8 *in, uint8 *out, uint w, uint copy )
{
	uint16 *p = (uint16 *)out;
	switch ( f->conv )
	{
		case kMtlConvRGB8ToBGRA8:
			for ( uint i = 0; i < w; i++ )
			{
				out[i * 3 + 0] = in[i * 4 + 0];
				out[i * 3 + 1] = in[i * 4 + 1];
				out[i * 3 + 2] = in[i * 4 + 2];
			}
			break;
		case kMtlConv4444ToBGRA8:
			for ( uint i = 0; i < w; i++ )
				p[i] = (uint16)( ( in[i * 4 + 0] / 17 ) | ( ( in[i * 4 + 1] / 17 ) << 4 ) | ( ( in[i * 4 + 2] / 17 ) << 8 ) | ( ( in[i * 4 + 3] / 17 ) << 12 ) );
			break;
		case kMtlConv1555ToBGRA8:
			for ( uint i = 0; i < w; i++ )
				p[i] = (uint16)( ( in[i * 4 + 0] >> 3 ) | ( ( in[i * 4 + 1] >> 3 ) << 5 ) | ( ( in[i * 4 + 2] >> 3 ) << 10 ) | ( in[i * 4 + 3] >= 128 ? 0x8000 : 0 ) );
			break;
		case kMtlConv565ToBGRA8:
			for ( uint i = 0; i < w; i++ )
				p[i] = (uint16)( ( in[i * 4 + 0] >> 3 ) | ( ( in[i * 4 + 1] >> 2 ) << 5 ) | ( ( in[i * 4 + 2] >> 3 ) << 11 ) );
			break;
		case kMtlConvL8ToBGRA8:
			for ( uint i = 0; i < w; i++ )
				out[i] = in[i * 4 + 2];
			break;
		case kMtlConvA8L8ToBGRA8:
			for ( uint i = 0; i < w; i++ )
			{
				out[i * 2 + 0] = in[i * 4 + 2];
				out[i * 2 + 1] = in[i * 4 + 3];
			}
			break;
		default:
			memcpy( out, in, copy );
			break;
	}
}

// ------------------------------------------------------------------------------------------------
// CMtlTex
// ------------------------------------------------------------------------------------------------

uint CMtlTex::D3DPitch( uint mip ) const
{
	const uint b = m_fmt->blockDim;
	return ( ( MipWidth( mip ) + b - 1 ) / b ) * m_fmt->bytesPerBlock;
}

uint CMtlTex::D3DRows( uint mip ) const
{
	const uint b = m_fmt->blockDim;
	return ( MipHeight( mip ) + b - 1 ) / b;
}

id<MTLTexture> CMtlTex::SampleTexture( bool srgb )
{
	if ( !m_tex )
		return nil;
	// With GL_EXT_texture_sRGB_decode (Apple GL has it) ToGL makes every texture whose format has an sRGB
	// twin an sRGB GL texture and lets each sampler's D3DSAMP_SRGBTEXTURE decode or skip (CGLMTexLayout
	// creation, GLMTexSamplingParams): render targets included, so the sampler state decides here too.
	id<MTLTexture> base = m_resolve ? m_resolve : m_tex;
	if ( srgb && m_fmt->mtlSRGB != MTLPixelFormatInvalid )
	{
		if ( !m_texSampleViewSRGB )
		{
			if ( m_fmt->hasSwizzle && m_bRenderTarget )
				m_texSampleViewSRGB = [base newTextureViewWithPixelFormat:m_fmt->mtlSRGB textureType:base.textureType levels:NSMakeRange( 0, base.mipmapLevelCount ) slices:NSMakeRange( 0, base.arrayLength * ( base.textureType == MTLTextureTypeCube ? 6 : 1 ) ) swizzle:m_fmt->swizzle];
			else
				m_texSampleViewSRGB = [base newTextureViewWithPixelFormat:m_fmt->mtlSRGB];
		}
		return m_texSampleViewSRGB;
	}
	if ( m_fmt->hasSwizzle && m_bRenderTarget )
	{
		// Render targets can't carry a swizzle; sample them through a swizzled view.
		if ( !m_texSampleView )
			m_texSampleView = [base newTextureViewWithPixelFormat:base.pixelFormat textureType:base.textureType levels:NSMakeRange( 0, base.mipmapLevelCount ) slices:NSMakeRange( 0, base.arrayLength * ( base.textureType == MTLTextureTypeCube ? 6 : 1 ) ) swizzle:m_fmt->swizzle];
		return m_texSampleView;
	}
	return base;
}

id<MTLTexture> CMtlTex::RenderTexture( bool srgb )
{
	if ( !m_tex )
		return nil;
	// SRGBWRITEENABLE (GL_FRAMEBUFFER_SRGB) encodes into any of those sRGB GL textures.
	if ( srgb && m_fmt->mtlSRGB != MTLPixelFormatInvalid && m_bRenderTarget )
	{
		if ( !m_texSRGB )
			m_texSRGB = [m_tex newTextureViewWithPixelFormat:m_fmt->mtlSRGB];
		return m_texSRGB;
	}
	return m_tex;
}

// Metal resolves only into a texture of the attachment's pixel format: an sRGB-writing pass on an MSAA target
// resolves into an sRGB view of the resolve texture (the same bytes GL's sRGB resolve blit writes).
id<MTLTexture> CMtlTex::ResolveTexture( bool srgb )
{
	if ( !m_resolve )
		return nil;
	id<MTLTexture> render = RenderTexture( srgb );
	if ( render.pixelFormat == m_resolve.pixelFormat )
		return m_resolve;
	if ( !m_resolveSRGB )
		m_resolveSRGB = [m_resolve newTextureViewWithPixelFormat:render.pixelFormat];
	return m_resolveSRGB;
}

CMtlTex::~CMtlTex()
{
	if ( m_dev )
		m_dev->ForgetTexture( this );
	if ( m_ioSurface )
		MtlDestroySharedTexture( this );
	for ( LockState &l : m_locks )
		MtlFreeLockCopy( l );
	free( m_sysmem );
	delete m_feedbackCopy;
	if ( m_dev )
	{
		m_dev->Retire( m_tex );
		m_dev->Retire( m_texSRGB );
		m_dev->Retire( m_texSampleView );
		m_dev->Retire( m_texSampleViewSRGB );
		m_dev->Retire( m_resolve );
		m_dev->Retire( m_resolveSRGB );
	}
}

static CMtlTex *MtlNewTex( CMtlDevice *dev, D3DRESOURCETYPE rtype, uint w, uint h, uint d, uint levels, DWORD usage, D3DFORMAT format,
	D3DPOOL pool, uint samples, bool renderTarget, bool depth, bool cpuReadable, const char *name )
{
	const MtlFormatInfo *fmt = MtlGetFormatInfo( format );
	if ( !fmt )
	{
		Warning( "tometal: unsupported texture format 0x%x (%s)\n", format, name ? name : "?" );
		return nullptr;
	}
	CMtlTex *tex = new CMtlTex;
	tex->m_dev = dev;
	tex->m_fmt = fmt;
	tex->m_rtype = rtype;
	tex->m_width = MAX( 1u, w );
	tex->m_height = MAX( 1u, h );
	tex->m_depth = MAX( 1u, d );
	tex->m_faces = ( rtype == D3DRTYPE_CUBETEXTURE ) ? 6 : 1;
	tex->m_usage = usage;
	tex->m_pool = pool;
	tex->m_samples = MAX( 1u, samples );
	tex->m_bRenderTarget = renderTarget;
	tex->m_bDepth = depth || fmt->isDepth;
	tex->m_bAutoMips = ( usage & D3DUSAGE_AUTOGENMIPMAP ) != 0;
	V_strncpy( tex->m_name, name ? name : "", sizeof( tex->m_name ) );

	uint maxLevels = 1;
	for ( uint s = MAX( tex->m_width, MAX( tex->m_height, tex->m_depth ) ); s > 1; s >>= 1 )
		maxLevels++;
	tex->m_levels = ( levels == 0 || tex->m_bAutoMips ) ? maxLevels : MIN( levels, maxLevels );
	if ( tex->m_samples > 1 )
		tex->m_levels = 1;

	MTLTextureDescriptor *td = [MTLTextureDescriptor new];
	switch ( rtype )
	{
		case D3DRTYPE_CUBETEXTURE:		td.textureType = MTLTextureTypeCube; break;
		case D3DRTYPE_VOLUMETEXTURE:	td.textureType = MTLTextureType3D; break;
		default:						td.textureType = tex->m_samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D; break;
	}
	td.pixelFormat = fmt->mtl;
	td.width = tex->m_width;
	td.height = tex->m_height;
	td.depth = ( rtype == D3DRTYPE_VOLUMETEXTURE ) ? tex->m_depth : 1;
	td.mipmapLevelCount = tex->m_levels;
	td.sampleCount = tex->m_samples;
	td.storageMode = cpuReadable ? MTLStorageModeShared : MTLStorageModePrivate;
	MTLTextureUsage u = MTLTextureUsageShaderRead;
	if ( renderTarget || tex->m_bDepth )
		u |= MTLTextureUsageRenderTarget;
	if ( fmt->mtlSRGB != MTLPixelFormatInvalid || ( fmt->hasSwizzle && renderTarget ) )
		u |= MTLTextureUsagePixelFormatView;
	td.usage = u;
	if ( fmt->hasSwizzle && !renderTarget )
		td.swizzle = fmt->swizzle;
	if ( tex->m_bDepth && tex->m_samples == 1 && !cpuReadable )
		td.storageMode = MTLStorageModePrivate;

	tex->m_tex = [dev->m_device newTextureWithDescriptor:td];
	if ( !tex->m_tex )
	{
		Warning( "tometal: texture %ux%ux%u format %d (%s) failed\n", tex->m_width, tex->m_height, tex->m_depth, (int)fmt->mtl, name ? name : "?" );
		delete tex;
		return nullptr;
	}
	if ( name && *name )
		tex->m_tex.label = [NSString stringWithUTF8String:name];

	if ( tex->m_samples > 1 && !tex->m_bDepth )
	{
		// The single-sample copy every pass resolves into (StretchRect, Present and sampling read it).
		MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt->mtl width:tex->m_width height:tex->m_height mipmapped:NO];
		rd.storageMode = MTLStorageModePrivate;
		rd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | ( fmt->mtlSRGB != MTLPixelFormatInvalid ? MTLTextureUsagePixelFormatView : 0 );
		tex->m_resolve = [dev->m_device newTextureWithDescriptor:rd];
	}

	tex->m_locks.resize( tex->m_faces * tex->m_levels );
	return tex;
}

CMtlTex *MtlNewFeedbackCopy( CMtlTex *t, const char *name )
{
	// Same format, size, type and mips as what draws sample (the resolved copy of an MSAA target).
	const uint levels = t->m_resolve ? 1 : t->m_levels;
	return MtlNewTex( t->m_dev, t->m_rtype, t->m_width, t->m_height, t->m_depth, levels, 0, t->m_fmt->d3d, D3DPOOL_DEFAULT, 1,
		false, t->m_bDepth, false, name );
}

// Upload (face, mip, region) from D3D-layout memory to the texture, converting if needed.
static void MtlUploadRegion( CMtlDevice *dev, CMtlTex *tex, uint face, uint mip, uint x, uint y, uint z, uint w, uint h, uint d, const uint8 *src, uint srcPitch, uint srcSlicePitch )
{
	const MtlFormatInfo *f = tex->m_fmt;
	const uint block = f->blockDim;
	const uint blocksW = ( w + block - 1 ) / block;
	const uint blocksH = ( h + block - 1 ) / block;
	const uint dstPitch = blocksW * f->mtlBytesPerBlock;
	const uint dstSlice = dstPitch * blocksH;
	const uint total = dstSlice * d;
	if ( !total )
		return;

	dev->BeginCommandBuffer();
	id<MTLBuffer> staging = nil;
	uint stagingOffset = 0;
	uint8 *dst;
	if ( total <= ( 256u << 10 ) )
		dst = (uint8 *)dev->RingAlloc( total, 16, &staging, &stagingOffset );
	else
	{
		staging = [dev->m_device newBufferWithLength:total options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
		dst = (uint8 *)[staging contents];
	}

	for ( uint zz = 0; zz < d; zz++ )
	{
		for ( uint row = 0; row < blocksH; row++ )
		{
			const uint8 *s = src + zz * srcSlicePitch + row * srcPitch;
			uint8 *o = dst + zz * dstSlice + row * dstPitch;
			MtlRowToMetal( f, s, o, w, blocksW );
		}
	}

	// Ordering: if the open frame already sampled this texture, the copy must land between those draws and
	// the next ones, so it goes into the frame (ending the pass). Otherwise it goes into the upload command
	// buffer, which is committed before the frame, after every earlier frame.
	// The upload blit cannot wait for encoders of the open frame (it is committed first), so uploads that depend
	// on one go into the frame too (CMtlDevice::UploadNeedsFrame).
	const bool inFrame = dev->UploadNeedsFrame( tex );
	id<MTLBlitCommandEncoder> blit = inFrame ? dev->FrameBlit() : dev->UploadBlitFor( tex );
	if ( inFrame )
		dev->TrackWrite( tex );
	const uint slice = ( tex->m_rtype == D3DRTYPE_CUBETEXTURE ) ? face : 0;
	[blit copyFromBuffer:staging sourceOffset:stagingOffset sourceBytesPerRow:dstPitch sourceBytesPerImage:dstSlice
		sourceSize:MTLSizeMake( MIN( w, tex->MipWidth( mip ) - x ), MIN( h, tex->MipHeight( mip ) - y ), d )
		toTexture:tex->m_tex destinationSlice:slice destinationLevel:mip destinationOrigin:MTLOriginMake( x, y, z )];
	if ( tex->m_bAutoMips && mip == 0 && tex->m_levels > 1 )
	{
		[blit generateMipmapsForTexture:tex->m_tex];
		// The other levels now hold texels a CPU copy of them doesn't: a later lock reads them back.
		for ( uint level = 1; level < tex->m_levels; level++ )
		{
			CMtlTex::LockState &l = tex->m_locks[face * tex->m_levels + level];
			l.m_gpuHasData = true;
			MtlFreeLockCopy( l );
		}
	}
	if ( inFrame )
		dev->EndBlit( blit );
}

// Read (face, mip) of the texture back into the lock staging memory (D3D layout). Waits for the GPU.
static void MtlReadback( CMtlDevice *dev, CMtlTex *tex, uint face, uint mip, uint8 *dst, uint dstPitch )
{
	const MtlFormatInfo *f = tex->m_fmt;
	const uint w = tex->MipWidth( mip ), h = tex->MipHeight( mip );
	dev->ResolveForRead( tex );
	id<MTLTexture> src = tex->m_resolve ? tex->m_resolve : tex->m_tex;
	if ( f->isDepth )
	{
		memset( dst, 0, dstPitch * h );		// ToGL never reads depth back for the engine
		return;
	}
	const uint mtlPitch = ( ( w + f->blockDim - 1 ) / f->blockDim ) * f->mtlBytesPerBlock;
	const uint rows = ( h + f->blockDim - 1 ) / f->blockDim;
	id<MTLBuffer> buf = [dev->m_device newBufferWithLength:mtlPitch * rows options:MTLResourceStorageModeShared];
	dev->BeginCommandBuffer();
	id<MTLBlitCommandEncoder> blit = dev->FrameBlit();
	dev->TrackRead( tex );
	[blit copyFromTexture:src sourceSlice:( tex->m_rtype == D3DRTYPE_CUBETEXTURE ? face : 0 ) sourceLevel:mip sourceOrigin:MTLOriginMake( 0, 0, 0 )
		sourceSize:MTLSizeMake( w, h, 1 ) toBuffer:buf destinationOffset:0 destinationBytesPerRow:mtlPitch destinationBytesPerImage:mtlPitch * rows];
	dev->EndBlit( blit );
	dev->Commit( true );

	const uint8 *s = (const uint8 *)[buf contents];
	for ( uint row = 0; row < rows; row++ )
	{
		const uint8 *in = s + row * mtlPitch;
		uint8 *out = dst + row * dstPitch;
		MtlRowFromMetal( f, in, out, w, MIN( dstPitch, mtlPitch ) );
	}
}

// The CPU copy of a slice lives from Lock to Unlock, as ToGL's backing store does for 2D and cube textures
// (CGLMTex::Unlock frees it; the next Lock copies the slice out of GL again). Kept after Unlock only where
// that would read back too often:
//  - volume textures: ToGL keeps their backing too, and the readback path does not take them;
//  - dynamic textures, locked every frame;
//  - a slice that keeps being locked after its copy was freed (lightmap pages: a dynamic light locks the whole
//    page and writes one surface, so the rest must be the texture's texels). Two readbacks, then it stays; a
//    texture uploaded again once (a reload) reads back once and is freed again.
// Render targets never keep one: every lock reads the texels back, as ToGL's does.
static bool MtlKeepLockCopy( const CMtlTex *tex, const CMtlTex::LockState &l )
{
	if ( tex->m_bRenderTarget || tex->m_bDepth )
		return false;
	return tex->m_rtype == D3DRTYPE_VOLUMETEXTURE || ( tex->m_usage & D3DUSAGE_DYNAMIC ) || l.m_relocks >= 2;
}

static void MtlReleaseLockCopy( CMtlTex *tex, CMtlTex::LockState &l )
{
	if ( l.m_data && !MtlKeepLockCopy( tex, l ) )
		MtlFreeLockCopy( l );
}

// ToGL's CGLMTex::Lock: a CPU copy of the whole slice, valid on return; the pointer is at the region.
static HRESULT MtlLock( CMtlTex *tex, uint face, uint mip, uint x0, uint y0, uint z0, uint x1, uint y1, uint z1, bool readback, bool discard, void **ppBits, int *pPitch, int *pSlicePitch )
{
	CMtlDevice *dev = tex->m_dev;
	CMtlTex::LockState &l = tex->m_locks[face * tex->m_levels + mip];
	const uint pitch = tex->D3DPitch( mip );
	const uint rows = tex->D3DRows( mip );
	const uint depth = ( tex->m_rtype == D3DRTYPE_VOLUMETEXTURE ) ? tex->MipDepth( mip ) : 1;
	const uint slicePitch = pitch * rows;
	if ( !l.m_data )
	{
		l.m_data = (uint8 *)calloc( 1, slicePitch * depth );
		l.m_bytes = slicePitch * depth;
		g_mtlLockCopyBytes += l.m_bytes;
		l.m_pitch = pitch;
		l.m_slicePitch = slicePitch;
		// ToGL copies the slice out of GL if GL holds data the CPU copy doesn't (a render target, a slice
		// uploaded before, or a readback); DISCARD needs none. Unlock uploads the whole locked region.
		const bool hadData = l.m_gpuHasData && !tex->m_bRenderTarget;
		readback = readback || tex->m_bRenderTarget || ( hadData && !discard );
		if ( hadData && !discard && l.m_relocks < 255 )
			l.m_relocks++;
	}
	if ( readback && tex->m_tex && tex->m_rtype != D3DRTYPE_VOLUMETEXTURE )
		MtlReadback( dev, tex, face, mip, l.m_data, pitch );
	const uint block = tex->m_fmt->blockDim;
	l.m_x = x0; l.m_y = y0; l.m_z = z0;
	l.m_w = x1 - x0; l.m_h = y1 - y0; l.m_d = z1 - z0;
	l.m_readOnly = false;
	*ppBits = l.m_data + z0 * slicePitch + ( y0 / block ) * pitch + ( x0 / block ) * tex->m_fmt->bytesPerBlock;
	*pPitch = pitch;
	if ( pSlicePitch )
		*pSlicePitch = pitch;	// ToGL reports the row pitch here too; shaderapi locks volume slices one at a time
	return S_OK;
}

// bUpload false: a read-only lock ends (nothing to write back).
static void MtlUnlock( CMtlTex *tex, uint face, uint mip, bool bUpload = true )
{
	CMtlTex::LockState &l = tex->m_locks[face * tex->m_levels + mip];
	if ( !l.m_data )
		return;
	if ( bUpload && tex->m_tex && !tex->m_bDepth )
	{
		const uint block = tex->m_fmt->blockDim;
		const uint x = ( l.m_x / block ) * block, y = ( l.m_y / block ) * block;
		const uint w = l.m_w + ( l.m_x - x ), h = l.m_h + ( l.m_y - y );
		const uint8 *src = l.m_data + l.m_z * l.m_slicePitch + ( y / block ) * l.m_pitch + ( x / block ) * tex->m_fmt->bytesPerBlock;
		MtlUploadRegion( tex->m_dev, tex, face, mip, x, y, l.m_z, MAX( 1u, w ), MAX( 1u, h ), MAX( 1u, l.m_d ), src, l.m_pitch, l.m_slicePitch );
		l.m_gpuHasData = true;
	}
	MtlReleaseLockCopy( tex, l );
}

// ------------------------------------------------------------------------------------------------
// D3D texture objects
// ------------------------------------------------------------------------------------------------

DWORD IDirect3DResource9::SetPriority( DWORD PriorityNew )
{
	return 0;
}

IDirect3DBaseTexture9::~IDirect3DBaseTexture9()
{
	if ( m_device )
	{
		m_device->ReleasedTexture( this );
		delete m_tex;
		m_tex = NULL;
	}
}

D3DRESOURCETYPE IDirect3DBaseTexture9::GetType()
{
	return m_restype;
}

DWORD IDirect3DBaseTexture9::GetLevelCount()
{
	return m_tex ? m_tex->m_levels : 1;
}

HRESULT IDirect3DBaseTexture9::GetLevelDesc( UINT Level, D3DSURFACE_DESC *pDesc )
{
	if ( !m_tex || Level >= m_tex->m_levels )
		return D3DERR_INVALIDCALL;
	*pDesc = m_descZero;
	pDesc->Width = m_tex->MipWidth( Level );
	pDesc->Height = m_tex->MipHeight( Level );
	return S_OK;
}

static IDirect3DSurface9 *NewViewSurface( IDirect3DDevice9 *dev, const D3DSURFACE_DESC &desc, CMtlTex *tex, int face, int mip )
{
	IDirect3DSurface9 *surf = new IDirect3DSurface9;
	surf->m_restype = (D3DRESOURCETYPE)0;	// a view of a texture, not its owner
	surf->m_device = dev;
	surf->m_desc = desc;
	surf->m_desc.Width = tex->MipWidth( mip );
	surf->m_desc.Height = tex->MipHeight( mip );
	surf->m_tex = tex;
	surf->m_face = face;
	surf->m_mip = mip;
	return surf;
}

IDirect3DTexture9::~IDirect3DTexture9()
{
	if ( m_surfZero )
	{
		m_surfZero->Release( 0 );
		m_surfZero = NULL;
	}
}

HRESULT IDirect3DTexture9::LockRect( UINT Level, D3DLOCKED_RECT* pLockedRect, CONST RECT* pRect, DWORD Flags )
{
	DXABSTRACT_BREAK_ON_ERROR();		// as ToGL: shaderapi locks the surfaces
	return S_OK;
}

HRESULT IDirect3DTexture9::UnlockRect( UINT Level )
{
	DXABSTRACT_BREAK_ON_ERROR();
	return S_OK;
}

HRESULT IDirect3DTexture9::GetSurfaceLevel( UINT Level, IDirect3DSurface9** ppSurfaceLevel )
{
	*ppSurfaceLevel = NewViewSurface( m_device, m_descZero, m_tex, 0, Level );
	return S_OK;
}

IDirect3DCubeTexture9::~IDirect3DCubeTexture9()
{
	for ( int i = 0; i < 6; i++ )
	{
		if ( m_surfZero[i] )
		{
			m_surfZero[i]->Release( 0 );
			m_surfZero[i] = NULL;
		}
	}
}

HRESULT IDirect3DCubeTexture9::GetCubeMapSurface( D3DCUBEMAP_FACES FaceType, UINT Level, IDirect3DSurface9** ppCubeMapSurface )
{
	*ppCubeMapSurface = NewViewSurface( m_device, m_descZero, m_tex, FaceType, Level );
	return S_OK;
}

HRESULT IDirect3DCubeTexture9::GetLevelDesc( UINT Level, D3DSURFACE_DESC *pDesc )
{
	return IDirect3DBaseTexture9::GetLevelDesc( Level, pDesc );
}

IDirect3DVolumeTexture9::~IDirect3DVolumeTexture9()
{
	if ( m_surfZero )
	{
		m_surfZero->Release( 0 );
		m_surfZero = NULL;
	}
}

HRESULT IDirect3DVolumeTexture9::LockBox( UINT Level, D3DLOCKED_BOX* pLockedVolume, CONST D3DBOX* pBox, DWORD Flags )
{
	uint x0 = 0, y0 = 0, z0 = 0, x1 = m_tex->MipWidth( Level ), y1 = m_tex->MipHeight( Level ), z1 = m_tex->MipDepth( Level );
	if ( pBox )
	{
		x0 = pBox->Left; y0 = pBox->Top; z0 = pBox->Front;
		x1 = pBox->Right; y1 = pBox->Bottom; z1 = pBox->Back;
	}
	void *bits;
	int pitch, slice;
	MtlLock( m_tex, 0, Level, x0, y0, z0, x1, y1, z1, false, ( Flags & D3DLOCK_DISCARD ) != 0, &bits, &pitch, &slice );
	pLockedVolume->RowPitch = pitch;
	pLockedVolume->SlicePitch = slice;
	pLockedVolume->pBits = bits;
	return S_OK;
}

HRESULT IDirect3DVolumeTexture9::UnlockBox( UINT Level )
{
	MtlUnlock( m_tex, 0, Level );
	return S_OK;
}

HRESULT IDirect3DVolumeTexture9::GetLevelDesc( UINT Level, D3DVOLUME_DESC *pDesc )
{
	if ( Level >= m_tex->m_levels )
		return D3DERR_INVALIDCALL;
	*pDesc = m_volDescZero;
	pDesc->Width = m_tex->MipWidth( Level );
	pDesc->Height = m_tex->MipHeight( Level );
	pDesc->Depth = m_tex->MipDepth( Level );
	return S_OK;
}

IDirect3DSurface9::~IDirect3DSurface9()
{
	if ( m_device )
	{
		m_device->ReleasedSurface( this );
		if ( m_restype != 0 )		// a render target / depth / plain surface owns its texture
		{
			delete m_tex;
		}
		m_tex = NULL;
		m_device = NULL;
	}
}

HRESULT IDirect3DSurface9::LockRect( D3DLOCKED_RECT* pLockedRect, CONST RECT* pRect, DWORD Flags )
{
	uint x0 = 0, y0 = 0, x1 = m_tex->MipWidth( m_mip ), y1 = m_tex->MipHeight( m_mip );
	if ( pRect )
	{
		x0 = pRect->left; y0 = pRect->top; x1 = pRect->right; y1 = pRect->bottom;
	}
	// ToGL: READONLY | NOSYSLOCK smells like a readback; force the texels out.
	const bool readback = ( Flags & ( D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK ) ) == ( D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK );
	void *bits;
	int pitch;
	MtlLock( m_tex, m_face, m_mip, x0, y0, 0, x1, y1, 1, readback, ( Flags & D3DLOCK_DISCARD ) != 0, &bits, &pitch, NULL );
	m_tex->m_locks[m_face * m_tex->m_levels + m_mip].m_readOnly = ( Flags & D3DLOCK_READONLY ) != 0;
	pLockedRect->Pitch = pitch;
	pLockedRect->pBits = bits;
	return S_OK;
}

HRESULT IDirect3DSurface9::UnlockRect()
{
	CMtlTex::LockState &l = m_tex->m_locks[m_face * m_tex->m_levels + m_mip];
	MtlUnlock( m_tex, m_face, m_mip, !l.m_readOnly && !m_tex->m_bSysmemOnly );
	return S_OK;
}

HRESULT IDirect3DSurface9::GetDesc( D3DSURFACE_DESC *pDesc )
{
	*pDesc = m_desc;
	return S_OK;
}

// ------------------------------------------------------------------------------------------------
// Texture creation (device)
// ------------------------------------------------------------------------------------------------

static void FillDescZero( D3DSURFACE_DESC *desc, D3DFORMAT format, D3DRESOURCETYPE type, DWORD usage, D3DPOOL pool, UINT w, UINT h )
{
	memset( desc, 0, sizeof( *desc ) );
	desc->Format = format;
	desc->Type = type;
	desc->Usage = usage;
	desc->Pool = pool;
	desc->MultiSampleType = D3DMULTISAMPLE_NONE;
	desc->MultiSampleQuality = 0;
	desc->Width = w;
	desc->Height = h;
}

HRESULT IDirect3DDevice9::CreateTexture( UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture, VD3DHANDLE* pSharedHandle, char *pDebugLabel )
{
	*ppTexture = NULL;
	const bool rt = ( Usage & D3DUSAGE_RENDERTARGET ) != 0;
	const bool depth = ( Usage & D3DUSAGE_DEPTHSTENCIL ) != 0;
	CMtlTex *tex;
	if ( pSharedHandle )
	{
		// The Qt UI's texture: an IOSurface the engine samples and BlackMesaUI renders into with GL.
		tex = new CMtlTex;
		tex->m_dev = m_mtl;
		tex->m_fmt = MtlGetFormatInfo( Format );
		tex->m_rtype = D3DRTYPE_TEXTURE;
		tex->m_width = Width;
		tex->m_height = Height;
		tex->m_levels = 1;
		tex->m_usage = Usage;
		tex->m_pool = Pool;
		tex->m_locks.resize( 1 );
		V_strncpy( tex->m_name, pDebugLabel ? pDebugLabel : "shared", sizeof( tex->m_name ) );
		if ( !tex->m_fmt || !MtlCreateSharedTexture( m_mtl, tex ) )
		{
			delete tex;
			return D3DERR_INVALIDCALL;
		}
		*pSharedHandle = tex->m_pSharedHandle;
	}
	else
	{
		tex = MtlNewTex( m_mtl, D3DRTYPE_TEXTURE, Width, Height, 1, Levels, Usage, Format, Pool, 1, rt, depth, false, pDebugLabel );
		if ( !tex )
			return D3DERR_INVALIDCALL;
	}

	IDirect3DTexture9 *dxtex = new IDirect3DTexture9;
	dxtex->m_restype = D3DRTYPE_TEXTURE;
	dxtex->m_device = this;
	FillDescZero( &dxtex->m_descZero, Format, D3DRTYPE_TEXTURE, Usage, Pool, Width, Height );
	dxtex->m_tex = tex;
	dxtex->m_surfZero = NewViewSurface( this, dxtex->m_descZero, tex, 0, 0 );
	*ppTexture = dxtex;
	return S_OK;
}

HRESULT IDirect3DDevice9::CreateCubeTexture( UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DCubeTexture9** ppCubeTexture, VD3DHANDLE* pSharedHandle, char *pDebugLabel )
{
	*ppCubeTexture = NULL;
	const bool rt = ( Usage & D3DUSAGE_RENDERTARGET ) != 0;
	CMtlTex *tex = MtlNewTex( m_mtl, D3DRTYPE_CUBETEXTURE, EdgeLength, EdgeLength, 1, Levels, Usage, Format, Pool, 1, rt, false, false, pDebugLabel );
	if ( !tex )
		return D3DERR_INVALIDCALL;
	IDirect3DCubeTexture9 *dxtex = new IDirect3DCubeTexture9;
	dxtex->m_restype = D3DRTYPE_CUBETEXTURE;
	dxtex->m_device = this;
	FillDescZero( &dxtex->m_descZero, Format, D3DRTYPE_CUBETEXTURE, Usage, Pool, EdgeLength, EdgeLength );
	dxtex->m_tex = tex;
	for ( int face = 0; face < 6; face++ )
		dxtex->m_surfZero[face] = NewViewSurface( this, dxtex->m_descZero, tex, face, 0 );
	*ppCubeTexture = dxtex;
	return S_OK;
}

HRESULT IDirect3DDevice9::CreateVolumeTexture( UINT Width, UINT Height, UINT Depth, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DVolumeTexture9** ppVolumeTexture, VD3DHANDLE* pSharedHandle, char *pDebugLabel )
{
	*ppVolumeTexture = NULL;
	CMtlTex *tex = MtlNewTex( m_mtl, D3DRTYPE_VOLUMETEXTURE, Width, Height, Depth, Levels, Usage, Format, Pool, 1, false, false, false, pDebugLabel );
	if ( !tex )
		return D3DERR_INVALIDCALL;
	IDirect3DVolumeTexture9 *dxtex = new IDirect3DVolumeTexture9;
	dxtex->m_restype = D3DRTYPE_VOLUMETEXTURE;
	dxtex->m_device = this;
	FillDescZero( &dxtex->m_descZero, Format, D3DRTYPE_VOLUMETEXTURE, Usage, Pool, Width, Height );
	dxtex->m_tex = tex;
	dxtex->m_surfZero = NewViewSurface( this, dxtex->m_descZero, tex, 0, 0 );
	memset( &dxtex->m_volDescZero, 0, sizeof( dxtex->m_volDescZero ) );
	dxtex->m_volDescZero.Format = Format;
	dxtex->m_volDescZero.Type = D3DRTYPE_VOLUMETEXTURE;
	dxtex->m_volDescZero.Usage = Usage;
	dxtex->m_volDescZero.Pool = Pool;
	dxtex->m_volDescZero.Width = Width;
	dxtex->m_volDescZero.Height = Height;
	dxtex->m_volDescZero.Depth = Depth;
	*ppVolumeTexture = dxtex;
	return S_OK;
}

static IDirect3DSurface9 *NewOwningSurface( IDirect3DDevice9 *dev, CMtlTex *tex, D3DFORMAT Format, UINT Width, UINT Height, D3DMULTISAMPLE_TYPE ms, DWORD msq )
{
	IDirect3DSurface9 *surf = new IDirect3DSurface9;
	surf->m_restype = D3DRTYPE_SURFACE;
	surf->m_device = dev;
	surf->m_tex = tex;
	surf->m_face = 0;
	surf->m_mip = 0;
	memset( &surf->m_desc, 0, sizeof( surf->m_desc ) );
	surf->m_desc.Format = Format;
	surf->m_desc.Type = D3DRTYPE_SURFACE;
	surf->m_desc.Usage = 0;
	surf->m_desc.Pool = D3DPOOL_DEFAULT;
	surf->m_desc.MultiSampleType = ms;
	surf->m_desc.MultiSampleQuality = msq;
	surf->m_desc.Width = Width;
	surf->m_desc.Height = Height;
	return surf;
}

HRESULT IDirect3DDevice9::CreateRenderTarget( UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Lockable, IDirect3DSurface9** ppSurface, VD3DHANDLE* pSharedHandle, char *pDebugLabel )
{
	*ppSurface = NULL;
	CMtlTex *tex = MtlNewTex( m_mtl, D3DRTYPE_SURFACE, Width, Height, 1, 1, D3DUSAGE_RENDERTARGET, Format, D3DPOOL_DEFAULT,
		MultiSample > 1 ? MultiSample : 1, true, false, false, pDebugLabel ? pDebugLabel : "render target" );
	if ( !tex )
		return D3DERR_INVALIDCALL;
	*ppSurface = NewOwningSurface( this, tex, Format, Width, Height, MultiSample, MultisampleQuality );
	return S_OK;
}

HRESULT IDirect3DDevice9::CreateOffscreenPlainSurface( UINT Width, UINT Height, D3DFORMAT Format, D3DPOOL Pool, IDirect3DSurface9** ppSurface, VD3DHANDLE* pSharedHandle )
{
	*ppSurface = NULL;
	// ToGL makes a renderable GL texture; readbacks land here (GetRenderTargetData) and are locked by the CPU.
	CMtlTex *tex = MtlNewTex( m_mtl, D3DRTYPE_SURFACE, Width, Height, 1, 1, D3DUSAGE_RENDERTARGET, Format, Pool, 1, true, false, false, "offscreen plain surface" );
	if ( !tex )
		return D3DERR_INVALIDCALL;
	*ppSurface = NewOwningSurface( this, tex, Format, Width, Height, D3DMULTISAMPLE_NONE, 0 );
	return S_OK;
}

HRESULT IDirect3DDevice9::CreateDepthStencilSurface( UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Discard, IDirect3DSurface9** ppSurface, VD3DHANDLE* pSharedHandle )
{
	*ppSurface = NULL;
	Assert( ( Format == D3DFMT_D16 ) || ( Format == D3DFMT_D24X8 ) || ( Format == D3DFMT_D24S8 ) );
	CMtlTex *tex = MtlNewTex( m_mtl, D3DRTYPE_SURFACE, Width, Height, 1, 1, D3DUSAGE_DEPTHSTENCIL, Format, D3DPOOL_DEFAULT,
		MultiSample > 1 ? MultiSample : 1, false, true, false, "depth-stencil surface" );
	if ( !tex )
		return D3DERR_INVALIDCALL;
	*ppSurface = NewOwningSurface( this, tex, Format, Width, Height, MultiSample, MultisampleQuality );
	return S_OK;
}

HRESULT IDirect3DDevice9::GetRenderTargetData( IDirect3DSurface9* pRenderTarget, IDirect3DSurface9* pDestSurface )
{
	// As ToGL: a blit; the lock that follows reads the destination back.
	return StretchRect( pRenderTarget, NULL, pDestSurface, NULL, D3DTEXF_NONE );
}

HRESULT IDirect3DDevice9::GetFrontBufferData( UINT iSwapChain, IDirect3DSurface9* pDestSurface )
{
	DXABSTRACT_BREAK_ON_ERROR();	// as ToGL
	return S_OK;
}

HRESULT IDirect3DDevice9::StretchRect( IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect, IDirect3DSurface9* pDestSurface, CONST RECT* pDestRect, D3DTEXTUREFILTERTYPE Filter )
{
	CMtlDevice *dev = m_mtl;
	CMtlTex *src = pSourceSurface->m_tex, *dst = pDestSurface->m_tex;
	if ( !src || !dst || !src->m_tex || !dst->m_tex )
		return S_OK;
	if ( dst->m_samples > 1 )
	{
		Assert( !"No path yet for blitting into an MSAA tex" );		// as ToGL
		return S_OK;
	}
	const uint sw = src->MipWidth( pSourceSurface->m_mip ), sh = src->MipHeight( pSourceSurface->m_mip );
	const uint dw = dst->MipWidth( pDestSurface->m_mip ), dh = dst->MipHeight( pDestSurface->m_mip );
	RECT sr = pSourceRect ? *pSourceRect : RECT{ 0, 0, (LONG)sw, (LONG)sh };
	RECT dr = pDestRect ? *pDestRect : RECT{ 0, 0, (LONG)dw, (LONG)dh };
	dev->ResolveForRead( src );		// MSAA sources: resolved now if their resolve is stale
	id<MTLTexture> srcTex = src->m_resolve ? src->m_resolve : src->m_tex;	// MSAA sources: the resolved copy
	const uint srcSlice = ( src->m_rtype == D3DRTYPE_CUBETEXTURE ) ? pSourceSurface->m_face : 0;
	const uint dstSlice = ( dst->m_rtype == D3DRTYPE_CUBETEXTURE ) ? pDestSurface->m_face : 0;

	dev->BeginCommandBuffer();
	const bool sameSize = ( sr.right - sr.left ) == ( dr.right - dr.left ) && ( sr.bottom - sr.top ) == ( dr.bottom - dr.top );
	const bool sameFormat = srcTex.pixelFormat == dst->m_tex.pixelFormat;
	if ( sameSize && sameFormat && sr.right > sr.left && sr.bottom > sr.top )
	{
		// glBlitFramebuffer with equal rects is an exact copy (ToGL disables sRGB for blits).
		id<MTLBlitCommandEncoder> blit = dev->FrameBlit();
		dev->TrackRead( src );
		dev->TrackWrite( dst );
		[blit copyFromTexture:srcTex sourceSlice:srcSlice sourceLevel:pSourceSurface->m_mip
			sourceOrigin:MTLOriginMake( sr.left, sr.top, 0 ) sourceSize:MTLSizeMake( sr.right - sr.left, sr.bottom - sr.top, 1 )
			toTexture:dst->m_tex destinationSlice:dstSlice destinationLevel:pDestSurface->m_mip destinationOrigin:MTLOriginMake( dr.left, dr.top, 0 )];
		dev->EndBlit( blit );
	}
	else if ( !dst->m_bDepth )
	{
		// A scaling blit: draw the source rect into the destination rect, nearest or linear as GL would.
		dev->EndPass();
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = dst->m_tex;
		rp.colorAttachments[0].level = pDestSurface->m_mip;
		rp.colorAttachments[0].slice = dstSlice;
		rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		id<MTLRenderCommandEncoder> enc = [dev->m_cmd renderCommandEncoderWithDescriptor:rp];
		dev->BeginEncoder( enc, nil );
		dev->TrackRead( src );
		dev->TrackWrite( dst );
		MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
		desc.colorAttachments[0].pixelFormat = dst->m_tex.pixelFormat;
		id<MTLRenderPipelineState> pso = dev->UtilPipeline( 0x52454354ull ^ ( (uint64)dst->m_tex.pixelFormat << 32 ), @"util_rect_vs", @"util_blit_fs", desc );
		struct { float dst[4]; float src[4]; float dstSize[2]; float srcSize[2]; } r =
		{
			{ (float)dr.left, (float)dr.top, (float)dr.right, (float)dr.bottom },
			{ (float)sr.left, (float)sr.top, (float)sr.right, (float)sr.bottom },
			{ (float)dw, (float)dh }, { (float)sw, (float)sh }
		};
		MtlSamplerKey sk;
		memset( &sk, 0, sizeof( sk ) );
		sk.addrU = sk.addrV = sk.addrW = D3DTADDRESS_CLAMP;
		sk.minF = sk.magF = ( Filter == D3DTEXF_LINEAR ) ? D3DTEXF_LINEAR : D3DTEXF_POINT;
		sk.aniso = 1;
		[enc setRenderPipelineState:pso];
		[enc setVertexBytes:&r length:sizeof( r ) atIndex:0];
		id<MTLTexture> view = srcTex;
		if ( srcTex.textureType != MTLTextureType2D )
			view = [srcTex newTextureViewWithPixelFormat:srcTex.pixelFormat textureType:MTLTextureType2D levels:NSMakeRange( pSourceSurface->m_mip, 1 ) slices:NSMakeRange( srcSlice, 1 )];
		[enc setFragmentTexture:view atIndex:0];
		[enc setFragmentSamplerState:dev->GetSampler( sk ) atIndex:0];
		[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		dev->EndEncoder();
		[enc endEncoding];
		m_bRenderTargetsDirty = true;
	}
	dev->TouchTexture( src );
	dev->TouchTexture( dst );
	return S_OK;
}

// ------------------------------------------------------------------------------------------------
// Buffers
// ------------------------------------------------------------------------------------------------

static MTLResourceOptions MtlBufferOptions( const CMtlBuffer *b )
{
	return ( b->m_bManaged ? MTLResourceStorageModeManaged : MTLResourceStorageModeShared ) | MTLResourceCPUCacheModeWriteCombined;
}

static void MtlUnlockBuffer( CMtlBuffer *b )
{
	if ( b->m_bManaged && b->m_bLocked && b->m_lockOffset < b->m_size )
		[b->m_buf didModifyRange:NSMakeRange( b->m_lockOffset, MIN( b->m_lockSize, b->m_size - b->m_lockOffset ) )];
	b->m_bLocked = false;
}

static CMtlBuffer *MtlNewBuffer( CMtlDevice *dev, uint size, DWORD usage, bool index, const char *name )
{
	CMtlBuffer *b = new CMtlBuffer;
	b->m_dev = dev;
	b->m_size = MAX( 4u, size );
	b->m_bDynamic = ( usage & D3DUSAGE_DYNAMIC ) != 0;
	b->m_bIndex = index;
	// A discrete GPU reads shared buffers over the bus at every draw: static data lives in its memory (managed).
	b->m_bManaged = !b->m_bDynamic && !MtlGpu().unifiedMemory;
	b->m_buf = [dev->m_device newBufferWithLength:b->m_size options:MtlBufferOptions( b )];
	V_strncpy( b->m_name, name, sizeof( b->m_name ) );
	return b;
}

// D3D9 lock semantics without stalls: DISCARD (or a plain lock of a buffer the GPU may still read) gets
// fresh storage; NOOVERWRITE writes in place. A plain lock keeps the old contents (copied over).
static void *MtlLockBuffer( CMtlBuffer *b, uint offset, uint size, DWORD flags )
{
	CMtlDevice *dev = b->m_dev;
	const uint64 lastUse = b->m_lastUseSerial.load( std::memory_order_relaxed );
	const bool busy = lastUse != 0 && lastUse > dev->CompletedSerial();
	if ( busy && !( flags & D3DLOCK_NOOVERWRITE ) )
	{
		id<MTLBuffer> fresh = [dev->m_device newBufferWithLength:b->m_size options:MtlBufferOptions( b )];
		if ( !( flags & D3DLOCK_DISCARD ) )
		{
			memcpy( [fresh contents], [b->m_buf contents], b->m_size );
			if ( b->m_bManaged )
				[fresh didModifyRange:NSMakeRange( 0, b->m_size )];
		}
		dev->Retire( b->m_buf );
		b->m_buf = fresh;
		b->m_lastUseSerial.store( 0, std::memory_order_relaxed );
		b->m_nRevision++;
		dev->m_d3d->m_nDirty |= kMtlDirtyVertexBuffers;
	}
	b->m_bLocked = true;
	b->m_lockOffset = offset;
	b->m_lockSize = size ? size : b->m_size - offset;
	return (uint8 *)[b->m_buf contents] + offset;
}

HRESULT IDirect3DDevice9::CreateVertexBuffer( UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool, IDirect3DVertexBuffer9** ppVertexBuffer, VD3DHANDLE* pSharedHandle )
{
	IDirect3DVertexBuffer9 *vb = new IDirect3DVertexBuffer9;
	vb->m_restype = D3DRTYPE_VERTEXBUFFER;
	vb->m_device = this;
	vb->m_vtxBuffer = MtlNewBuffer( m_mtl, Length, Usage, false, "vb" );
	vb->m_vtxDesc.Type = D3DRTYPE_VERTEXBUFFER;
	vb->m_vtxDesc.Usage = Usage;
	vb->m_vtxDesc.Pool = Pool;
	vb->m_vtxDesc.Size = Length;
	*ppVertexBuffer = vb;
	return S_OK;
}

IDirect3DVertexBuffer9::~IDirect3DVertexBuffer9()
{
	if ( m_device )
	{
		m_device->ReleasedVertexBuffer( this );
		if ( m_vtxBuffer )
		{
			m_vtxBuffer->m_dev->Retire( m_vtxBuffer->m_buf );
			delete m_vtxBuffer;
			m_vtxBuffer = NULL;
		}
	}
}

HRESULT IDirect3DVertexBuffer9::Lock( UINT OffsetToLock, UINT SizeToLock, void** ppbData, DWORD Flags )
{
	*ppbData = MtlLockBuffer( m_vtxBuffer, OffsetToLock, SizeToLock, Flags );
	return S_OK;
}

HRESULT IDirect3DVertexBuffer9::Unlock()
{
	MtlUnlockBuffer( m_vtxBuffer );
	return S_OK;
}

void IDirect3DVertexBuffer9::UnlockActualSize( uint nActualSize, const void *pActualData )
{
	if ( pActualData && nActualSize )
		memcpy( m_vtxBuffer->Contents() + m_vtxBuffer->m_lockOffset, pActualData, MIN( nActualSize, m_vtxBuffer->m_size - m_vtxBuffer->m_lockOffset ) );
	MtlUnlockBuffer( m_vtxBuffer );
}

HRESULT IDirect3DDevice9::CreateIndexBuffer( UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DIndexBuffer9** ppIndexBuffer, VD3DHANDLE* pSharedHandle )
{
	IDirect3DIndexBuffer9 *ib = new IDirect3DIndexBuffer9;
	ib->m_restype = D3DRTYPE_INDEXBUFFER;
	ib->m_device = this;
	ib->m_idxBuffer = MtlNewBuffer( m_mtl, Length, Usage, true, "ib" );
	ib->m_idxBuffer->m_indexType = ( Format == D3DFMT_INDEX32 ) ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
	ib->m_idxDesc.Format = Format;
	ib->m_idxDesc.Type = D3DRTYPE_INDEXBUFFER;
	ib->m_idxDesc.Usage = Usage;
	ib->m_idxDesc.Pool = Pool;
	ib->m_idxDesc.Size = Length;
	*ppIndexBuffer = ib;
	return S_OK;
}

IDirect3DIndexBuffer9::~IDirect3DIndexBuffer9()
{
	if ( m_device )
	{
		m_device->ReleasedIndexBuffer( this );
		if ( m_idxBuffer )
		{
			m_idxBuffer->m_dev->Retire( m_idxBuffer->m_buf );
			delete m_idxBuffer;
			m_idxBuffer = NULL;
		}
	}
}

HRESULT IDirect3DIndexBuffer9::Lock( UINT OffsetToLock, UINT SizeToLock, void** ppbData, DWORD Flags )
{
	*ppbData = MtlLockBuffer( m_idxBuffer, OffsetToLock, SizeToLock, Flags );
	return S_OK;
}

HRESULT IDirect3DIndexBuffer9::Unlock()
{
	MtlUnlockBuffer( m_idxBuffer );
	return S_OK;
}

void IDirect3DIndexBuffer9::UnlockActualSize( uint nActualSize, const void *pActualData )
{
	if ( pActualData && nActualSize )
		memcpy( m_idxBuffer->Contents() + m_idxBuffer->m_lockOffset, pActualData, MIN( nActualSize, m_idxBuffer->m_size - m_idxBuffer->m_lockOffset ) );
	MtlUnlockBuffer( m_idxBuffer );
}

HRESULT IDirect3DIndexBuffer9::GetDesc( D3DINDEXBUFFER_DESC *pDesc )
{
	*pDesc = m_idxDesc;
	return S_OK;
}

// ------------------------------------------------------------------------------------------------
// Vertex declarations (ToGL's CreateVertexDeclaration rules)
// ------------------------------------------------------------------------------------------------

HRESULT IDirect3DDevice9::CreateVertexDeclaration( CONST D3DVERTEXELEMENT9* pVertexElements, IDirect3DVertexDeclaration9** ppDecl )
{
	*ppDecl = NULL;
	IDirect3DVertexDeclaration9 *decl9 = new IDirect3DVertexDeclaration9;
	decl9->m_device = this;
	decl9->m_elemCount = 0;
	uint streamOffsets[D3D_MAX_STREAMS];
	memset( streamOffsets, 0, sizeof( streamOffsets ) );
	uint64 hash = 1469598103934665603ull;
	for ( const D3DVERTEXELEMENT9 *src = pVertexElements; src->Stream != 0xFF; src++ )
	{
		if ( decl9->m_elemCount >= MAX_D3DVERTEXELEMENTS || src->Stream >= D3D_MAX_STREAMS )
		{
			delete decl9;
			return D3DERR_INVALIDCALL;
		}
		D3DVERTEXELEMENT9 *elem = &decl9->m_elements[decl9->m_elemCount++];
		*elem = *src;
		int bytes;
		switch ( src->Type )
		{
			case D3DDECLTYPE_FLOAT1:	bytes = 4; break;
			case D3DDECLTYPE_FLOAT2:	bytes = 8; break;
			case D3DDECLTYPE_FLOAT3:	bytes = 12; break;
			case D3DDECLTYPE_FLOAT4:	bytes = 16; break;
			case D3DDECLTYPE_D3DCOLOR:
			case D3DDECLTYPE_UBYTE4:
			case D3DDECLTYPE_UBYTE4N:	bytes = 4; break;
			case D3DDECLTYPE_SHORT2:	bytes = 4; break;
			default:
				// ToGL supports exactly these element types.
				DXABSTRACT_BREAK_ON_ERROR();
				delete decl9;
				return D3DERR_INVALIDCALL;
		}
		// ToGL ignores the declared offset and packs each stream's elements in declaration order.
		if ( elem->Offset != streamOffsets[elem->Stream] )
		{
			static int s_warned = 0;
			if ( s_warned++ < 8 )
				Warning( "tometal: vertex element offset %u differs from ToGL's packed offset %u (usage %d.%d); using ToGL's\n", elem->Offset, streamOffsets[elem->Stream], elem->Usage, elem->UsageIndex );
		}
		elem->Offset = (WORD)streamOffsets[elem->Stream];
		streamOffsets[elem->Stream] += bytes;
		const uint8 *p = (const uint8 *)elem;
		for ( size_t i = 0; i < sizeof( *elem ); i++ )
			hash = ( hash ^ p[i] ) * 1099511628211ull;
	}
	memset( decl9->m_VertexAttribDescToStreamIndex, 0xFF, sizeof( decl9->m_VertexAttribDescToStreamIndex ) );
	for ( uint j = 0; j < decl9->m_elemCount; j++ )
	{
		const uint packed = ( decl9->m_elements[j].Usage << 4 ) | decl9->m_elements[j].UsageIndex;
		decl9->m_VertexAttribDescToStreamIndex[packed] = j;
	}
	decl9->m_nHash = (uint32)( hash ^ ( hash >> 32 ) );
	*ppDecl = decl9;
	return S_OK;
}

IDirect3DVertexDeclaration9::~IDirect3DVertexDeclaration9()
{
	if ( m_device )
		m_device->ReleasedVertexDeclaration( this );
}

// ------------------------------------------------------------------------------------------------
// Queries
// ------------------------------------------------------------------------------------------------

HRESULT IDirect3DDevice9::CreateQuery( D3DQUERYTYPE Type, IDirect3DQuery9** ppQuery )
{
	if ( Type != D3DQUERYTYPE_OCCLUSION && Type != D3DQUERYTYPE_EVENT )
	{
		*ppQuery = NULL;
		return D3DERR_NOTAVAILABLE;
	}
	IDirect3DQuery9 *q = new IDirect3DQuery9;
	q->m_restype = D3DRTYPE_SURFACE;
	q->m_device = this;
	q->m_type = Type;
	q->m_query = new CMtlQuery;
	q->m_query->m_type = Type;
	if ( Type == D3DQUERYTYPE_OCCLUSION )
		CMtlQuery::s_occlusionCreatesOrDeletes++;
	*ppQuery = q;
	return S_OK;
}

IDirect3DQuery9::~IDirect3DQuery9()
{
	if ( m_device )
	{
		m_device->ReleasedQuery( this );
		CMtlDevice *dev = m_device->Mtl();
		if ( dev && dev->m_activeOcclusion == m_query )
			dev->m_activeOcclusion = nullptr;
		if ( dev && m_query )
			dev->ForgetQuery( m_query );
		if ( m_query && m_query->m_type == D3DQUERYTYPE_OCCLUSION )
			CMtlQuery::s_occlusionCreatesOrDeletes++;
		delete m_query;
		m_query = NULL;
	}
}

uint CMtlQuery::s_occlusionCreatesOrDeletes = 0;

HRESULT IDirect3DQuery9::Issue( DWORD dwIssueFlags )
{
	CMtlDevice *dev = m_device->Mtl();
	CMtlQuery *q = m_query;
	if ( dwIssueFlags & D3DISSUE_BEGIN )
	{
		q->m_startThread = ThreadGetCurrentId();
		q->m_startDraws = dev->m_drawsOrClears;
		q->m_startFrame = dev->m_presents;
		q->m_startCreates = CMtlQuery::s_occlusionCreatesOrDeletes;
	}
	if ( dwIssueFlags & D3DISSUE_END )
	{
		q->m_endThread = ThreadGetCurrentId();
		q->m_endDraws = dev->m_drawsOrClears;
		q->m_endFrame = dev->m_presents;
		q->m_endCreates = CMtlQuery::s_occlusionCreatesOrDeletes;
	}
	if ( m_type == D3DQUERYTYPE_EVENT )
	{
		if ( dwIssueFlags & D3DISSUE_END )
		{
			dev->BeginCommandBuffer();
			q->m_issueSerial = dev->m_frameSerial;
			q->m_bDone = false;
		}
		return S_OK;
	}
	// Occlusion: count samples in every render pass between BEGIN and END.
	if ( dwIssueFlags & D3DISSUE_BEGIN )
	{
		if ( dev->m_activeOcclusion && dev->m_activeOcclusion != q )
			dev->m_activeOcclusion->m_bActive = false;
		dev->ForgetQuery( q );
		q->m_slots.clear();
		q->m_harvested = 0;
		q->m_bActive = true;
		q->m_bDone = false;
		q->m_bOverflow = false;
		q->m_result = 0;
		q->m_logId = MtlTestLogQueryBegin();
		dev->m_activeOcclusion = q;
		if ( dev->m_enc && dev->m_visNext < kMtlVisSlots )
		{
			dev->m_activeOcclusionSlot = dev->m_visNext++;
			q->m_slots.push_back( std::make_pair( dev->m_visBufferGen[dev->m_visIndex], dev->m_activeOcclusionSlot | ( dev->m_visIndex << 16 ) ) );
			dev->SetVisCounting( dev->m_activeOcclusionSlot );
		}
		else if ( dev->m_enc )
			q->m_bOverflow = true;
	}
	if ( dwIssueFlags & D3DISSUE_END )
	{
		if ( dev->m_activeOcclusion == q )
		{
			dev->SetVisDisabled();
			dev->m_activeOcclusion = nullptr;
			dev->m_activeOcclusionSlot = ~0u;
		}
		q->m_bActive = false;
		dev->BeginCommandBuffer();
		q->m_issueSerial = dev->m_frameSerial;
		if ( !q->m_slots.empty() && !q->m_bPending )
		{
			q->m_bPending = true;
			dev->m_pendingOcclusion.push_back( q );
		}
		if ( !q->m_slots.empty() )
			dev->m_splitAfterPass = true;		// commit when this pass ends (mtl_occlusion_commit)
	}
	return S_OK;
}

HRESULT IDirect3DQuery9::GetData( void* pData, DWORD dwSize, DWORD dwGetDataFlags )
{
	CMtlDevice *dev = m_device->Mtl();
	CMtlQuery *q = m_query;
	if ( pData && dwSize >= sizeof( DWORD ) )
		*(DWORD *)pData = 0;
	if ( q->m_bActive )
		return S_FALSE;
	const bool flush = ( dwGetDataFlags & D3DGETDATA_FLUSH ) != 0;
	if ( m_type == D3DQUERYTYPE_OCCLUSION )
	{
		const ThreadId_t self = ThreadGetCurrentId();
		if ( q->m_startThread != self || q->m_endThread != self || q->m_startDraws == q->m_endDraws ||
			q->m_startFrame != q->m_endFrame || q->m_startCreates != q->m_endCreates || q->m_bOverflow )
		{
			if ( flush && dev->m_cmd )
				dev->Commit( false );		// ToGL glFlush()es here
			if ( q->m_logId )
				MtlProbeLog( "query %u: not available (threads %d draws %u..%u frames %llu..%llu overflow %d)\n", q->m_logId,
					q->m_startThread == self && q->m_endThread == self, q->m_startDraws, q->m_endDraws,
					(unsigned long long)q->m_startFrame, (unsigned long long)q->m_endFrame, q->m_bOverflow );
			return D3DERR_NOTAVAILABLE;
		}
	}
	if ( !q->m_bDone )
	{
		if ( dev->CompletedSerial() < q->m_issueSerial )
		{
			// D3DGETDATA_FLUSH: ToGL waits for the answer (CGLMQuery::Complete) and returns it.
			if ( !flush )
				return S_FALSE;
			dev->WaitForSerial( q->m_issueSerial );
		}
		uint64 total = q->m_harvested;
		if ( q->m_logId )
			MtlProbeLog( "query %u read: issued in cmd %llu, completed %llu, current cmd %llu, vis buffer %d gen %llu\n", q->m_logId,
				(unsigned long long)q->m_issueSerial, (unsigned long long)dev->CompletedSerial(), (unsigned long long)dev->m_frameSerial,
				dev->m_visIndex, (unsigned long long)dev->m_visBufferGen[dev->m_visIndex] );
		for ( auto &s : q->m_slots )
		{
			if ( q->m_logId )
				MtlProbeLog( "query %u read: slot %u buffer %u gen %llu (now %llu, written by cmd %llu) = %llu\n", q->m_logId, s.second & 0xFFFF, s.second >> 16,
					(unsigned long long)s.first, (unsigned long long)dev->m_visBufferGen[s.second >> 16], (unsigned long long)dev->m_visBufferSerial[s.second >> 16],
					(unsigned long long)( (const uint64 *)[dev->m_visBuffer[s.second >> 16] contents] )[s.second & 0xFFFF] );
			const uint slot = s.second & 0xFFFF, buf = s.second >> 16;
			if ( s.first != dev->m_visBufferGen[buf] )
				dev->m_statOcclusionStale++;		// only without mtl_occlusion_harvest: another frame's count
			total += ( (const uint64 *)[dev->m_visBuffer[buf] contents] )[slot];
			dev->CountSlot( slot, ( (const uint64 *)[dev->m_visBuffer[buf] contents] )[slot] );
		}
		dev->ForgetQuery( q );
		dev->m_statOcclusionReads++;
		q->m_result = total;
		if ( q->m_logId )
		{
			MtlProbeLog( "query %u: %llu samples (%llu harvested, %zu slots)\n", q->m_logId, (unsigned long long)total,
				(unsigned long long)q->m_harvested, q->m_slots.size() );
			MtlTestLogQueryVariants( dev, q->m_logId );
			q->m_logId = 0;
		}
		q->m_bDone = true;
	}
	if ( pData )
	{
		if ( m_type == D3DQUERYTYPE_EVENT )
		{
			if ( dwSize >= sizeof( BOOL ) )
				*(BOOL *)pData = TRUE;
		}
		else if ( dwSize >= sizeof( DWORD ) )
			*(DWORD *)pData = (DWORD)MIN( q->m_result, (uint64)0xFFFFFFFF );
	}
	return S_OK;
}

// ------------------------------------------------------------------------------------------------
// Released objects: scrub the device's references (as ToGL does)
// ------------------------------------------------------------------------------------------------

void IDirect3DDevice9::ReleasedTexture( IDirect3DBaseTexture9 *baseTex )
{
	for ( int i = 0; i < GLM_SAMPLER_COUNT; i++ )
	{
		if ( m_textures[i] == baseTex )
		{
			m_textures[i] = NULL;
			m_nDirtyTextures |= 1u << i;
		}
	}
}

void IDirect3DDevice9::ReleasedSurface( IDirect3DSurface9 *surface )
{
	for ( int i = 0; i < 4; i++ )
	{
		if ( m_pRenderTargets[i] == surface )
		{
			m_pRenderTargets[i] = NULL;
			m_bRenderTargetsDirty = true;
		}
	}
	if ( m_pDepthStencil == surface )
	{
		m_pDepthStencil = NULL;
		m_bRenderTargetsDirty = true;
	}
}

void IDirect3DDevice9::ReleasedPixelShader( IDirect3DPixelShader9 *pixelShader )
{
	if ( m_pixelShader == pixelShader )
	{
		m_pixelShader = NULL;
		m_nDirty |= kMtlDirtyPipeline;
	}
}

void IDirect3DDevice9::ReleasedVertexShader( IDirect3DVertexShader9 *vertexShader )
{
	if ( m_vertexShader == vertexShader )
	{
		m_vertexShader = NULL;
		m_nDirty |= kMtlDirtyPipeline;
	}
}

void IDirect3DDevice9::ReleasedVertexBuffer( IDirect3DVertexBuffer9 *vertexBuffer )
{
	for ( int i = 0; i < D3D_MAX_STREAMS; i++ )
	{
		if ( m_streams[i].m_vtxBuffer == vertexBuffer )
		{
			m_streams[i].m_vtxBuffer = NULL;
			m_streams[i].m_stride = 0;
			m_streams[i].m_offset = 0;
			m_nDirty |= kMtlDirtyVertexBuffers | kMtlDirtyPipeline;
		}
	}
}

void IDirect3DDevice9::ReleasedIndexBuffer( IDirect3DIndexBuffer9 *indexBuffer )
{
	if ( m_indices.m_idxBuffer == indexBuffer )
		m_indices.m_idxBuffer = NULL;
}

void IDirect3DDevice9::ReleasedVertexDeclaration( IDirect3DVertexDeclaration9 *pDecl )
{
	if ( m_pVertDecl == pDecl )
	{
		m_pVertDecl = NULL;
		m_nDirty |= kMtlDirtyPipeline;
	}
}

void IDirect3DDevice9::ReleasedQuery( IDirect3DQuery9 *query )
{
}

