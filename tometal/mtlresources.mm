//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtlresources.mm: textures, surfaces, buffers, vertex declarations and queries for the Metal device.
//
// The texture owns the native storage. Sampling and rendering choose separate views,
// including the sRGB interpretation and the swizzle of formats without all four channels.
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
	// A8L8 needs a real alpha channel so sRGB decoding leaves alpha linear.
	{ D3DFMT_A8L8,			MTLPixelFormatBGRA8Unorm,		MTLPixelFormatBGRA8Unorm_sRGB,	NOSWZ,						false,	1,		2,		4,			kMtlConvA8L8ToBGRA8,	false,	false,	false },
	{ D3DFMT_DXT1,			MTLPixelFormatBC1_RGBA,			MTLPixelFormatBC1_RGBA_sRGB,		NOSWZ,						false,	4,		8,		8,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_DXT3,			MTLPixelFormatBC2_RGBA,			MTLPixelFormatBC2_RGBA_sRGB,	NOSWZ,						false,	4,		16,		16,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_DXT5,			MTLPixelFormatBC3_RGBA,			MTLPixelFormatBC3_RGBA_sRGB,	NOSWZ,						false,	4,		16,		16,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A16B16G16R16F,	MTLPixelFormatRGBA16Float,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		8,		8,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_A16B16G16R16,	MTLPixelFormatRGBA16Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		8,		8,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A32B32G32R32F,	MTLPixelFormatRGBA32Float,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		16,		16,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_R8G8B8,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatBGRA8Unorm_sRGB,	SWZ( Red, Green, Blue, One ),	true,	1,		3,		4,			kMtlConvRGB8ToBGRA8,	false,	false,	false },
	{ D3DFMT_A8,			MTLPixelFormatR8Unorm,			MTLPixelFormatInvalid,			SWZ( Zero, Zero, Zero, Red ),	true,	1,		1,		1,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_R5G6B5,		MTLPixelFormatB5G6R5Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		2,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_Q8W8V8U8,		MTLPixelFormatRGBA8Snorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_V8U8,			MTLPixelFormatRG8Snorm,			MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		2,			kMtlConvV8U8,			false,	false,	false },
	{ D3DFMT_R32F,			MTLPixelFormatR32Float,			MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_R16F,			MTLPixelFormatR16Float,			MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		2,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_G16R16F,		MTLPixelFormatRG16Float,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	true },
	{ D3DFMT_G16R16,		MTLPixelFormatRG16Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A2R10G10B10,	MTLPixelFormatBGR10A2Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
	{ D3DFMT_A2B10G10R10,	MTLPixelFormatRGB10A2Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		4,		4,			kMtlConvNone,			false,	false,	false },
};

// The Mac2 family's (Intel and AMD GPUs) replacements for Apple-only formats: the same texels in BGRA8.
static const MtlFormatInfo s_formatsMac2[] =
{
	{ D3DFMT_X1R5G5B5,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatInvalid,			SWZ( Red, Green, Blue, One ),	true,	1,		2,		4,			kMtlConv1555ToBGRA8,	false,	false,	false },
	{ D3DFMT_A1R5G5B5,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		4,			kMtlConv1555ToBGRA8,	false,	false,	false },
	{ D3DFMT_R5G6B5,		MTLPixelFormatBGRA8Unorm,		MTLPixelFormatInvalid,			NOSWZ,						false,	1,		2,		4,			kMtlConv565ToBGRA8,		false,	false,	false },
	{ D3DFMT_L8,			MTLPixelFormatBGRA8Unorm,		MTLPixelFormatBGRA8Unorm_sRGB,	NOSWZ,						false,	1,		1,		4,			kMtlConvL8ToBGRA8,		false,	false,	false },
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
			if ( m_fmt->hasSwizzle )
				m_texSampleViewSRGB = [base newTextureViewWithPixelFormat:m_fmt->mtlSRGB textureType:base.textureType levels:NSMakeRange( 0, base.mipmapLevelCount ) slices:NSMakeRange( 0, base.arrayLength * ( base.textureType == MTLTextureTypeCube ? 6 : 1 ) ) swizzle:m_fmt->swizzle];
			else
				m_texSampleViewSRGB = [base newTextureViewWithPixelFormat:m_fmt->mtlSRGB];
		}
		return m_texSampleViewSRGB;
	}
	if ( m_fmt->hasSwizzle )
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
	if ( m_nextResolve )
	{
		m_resolve = m_nextResolve;
		m_resolveSRGB = m_nextResolveSRGB;
		m_nextResolve = m_nextResolveSRGB = nil;
		m_texSampleView = m_texSampleViewSRGB = nil;
	}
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
	for ( LockState &l : m_locks )
		MtlFreeLockCopy( l );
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
	if ( !w || !h || !d || w > 16384 || h > 16384 || d > 2048 ||
		( rtype == D3DRTYPE_VOLUMETEXTURE && ( w > 2048 || h > 2048 || fmt->blockDim != 1 ) ) ||
		( fmt->blockDim > 1 && ( renderTarget || !dev->m_device.supportsBCTextureCompression ) ) ||
		( renderTarget && fmt->isDepth ) || depth != fmt->isDepth ||
		( fmt->isDepth && ( rtype == D3DRTYPE_CUBETEXTURE || rtype == D3DRTYPE_VOLUMETEXTURE ) ) ||
		( ( depth || renderTarget ) && pool != D3DPOOL_DEFAULT ) ||
		( depth && ( levels > 1 || ( usage & D3DUSAGE_AUTOGENMIPMAP ) ) ) ||
		( fmt->blockDim > 1 && ( usage & D3DUSAGE_AUTOGENMIPMAP ) ) ||
		![dev->m_device supportsTextureSampleCount:samples] )
		return nullptr;
	const double start = Plat_FloatTime();
	CMtlTex *tex = new CMtlTex;
	tex->m_lockable = !depth && !renderTarget;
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
	if ( tex->m_samples > 1 || depth )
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
	// All our views keep the same pixel layout, including linear/sRGB
	// pairs, swizzles and subresources. Requesting arbitrary format
	// reinterpretation can disable lossless compression on Apple GPUs.
	const bool apple = MtlGpu().apple;
	if ( !apple && ( fmt->mtlSRGB != MTLPixelFormatInvalid || fmt->hasSwizzle || rtype == D3DRTYPE_CUBETEXTURE || levels != 1 ) )
		u |= MTLTextureUsagePixelFormatView;
	td.usage = u;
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
		// Keep the resolve eligible for the same optimizations as the render target.
		MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt->mtl width:tex->m_width height:tex->m_height mipmapped:NO];
		rd.storageMode = MTLStorageModePrivate;
		rd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
		if ( !apple && fmt->mtlSRGB != MTLPixelFormatInvalid )
			rd.usage |= MTLTextureUsagePixelFormatView;
		tex->m_resolve = [dev->m_device newTextureWithDescriptor:rd];
		if ( !tex->m_resolve )
		{
			delete tex;
			return nullptr;
		}
	}

	tex->m_locks.resize( tex->m_faces * tex->m_levels );
	dev->m_hitchTextures++;
	dev->m_hitchTargets += renderTarget || depth;
	dev->m_hitchTextureMs += ( Plat_FloatTime() - start ) * 1000;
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
static bool MtlUploadRegion( CMtlDevice *dev, CMtlTex *tex, uint face, uint mip, uint x, uint y, uint z, uint w, uint h, uint d, const uint8 *src, uint srcPitch, uint srcSlicePitch )
{
	const MtlFormatInfo *f = tex->m_fmt;
	const uint block = f->blockDim;
	const uint blocksW = ( w + block - 1 ) / block;
	const uint blocksH = ( h + block - 1 ) / block;
	const uint dstPitch = blocksW * f->mtlBytesPerBlock;
	// Converted formats can need a larger staging buffer than the D3D lock.
	const size_t dstSlice = (size_t)dstPitch * blocksH;
	const size_t total = dstSlice * d;
	if ( !total || total > dev->m_device.maxBufferLength )
		return false;

	const double start = Plat_FloatTime();
	dev->BeginCommandBuffer();
	id<MTLBuffer> staging = nil;
	uint stagingOffset = 0;
	uint8 *dst;
	// Prefer already allocated ring space for larger uploads too. Keep
	// one-off load bursts from permanently growing the ring pool.
	if ( total <= ( 256u << 10 ) || ( dev->m_rings.size() <= 4 && dev->m_curRing &&
		dev->m_curRing->m_serial == dev->m_frameSerial &&
		total + ( ( dev->m_curRing->m_offset + 15u ) & ~15u ) <= dev->m_curRing->m_size ) )
		dst = (uint8 *)dev->RingAlloc( total, 16, &staging, &stagingOffset );
	else
	{
		staging = [dev->m_device newBufferWithLength:total options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
		dst = (uint8 *)[staging contents];
	}
	if ( !dst )
		return false;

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
		[blit generateMipmapsForTexture:tex->m_tex];
	if ( inFrame )
		dev->EndBlit( blit );
	dev->m_hitchUploadMs += ( Plat_FloatTime() - start ) * 1000;
	dev->m_hitchUploadBytes += total;
	return true;
}

static id<MTLBuffer> ReadRegion( CMtlDevice *dev, CMtlTex *tex, uint face, uint mip,
	MTLOrigin origin, MTLSize extent, uint mtlPitch, uint rows )
{
	dev->ResolveForRead( tex );
	id<MTLTexture> src = tex->m_resolve ? tex->m_resolve : tex->m_tex;
	const size_t bytes = (size_t)mtlPitch * rows * extent.depth;
	if ( bytes > dev->m_device.maxBufferLength )
		return nil;
	// Synchronous locks consume the bytes before returning, so a subsequent
	// lock can reuse this allocation. Don't retain unusually large captures.
	id<MTLBuffer> buf = dev->m_readbackBuffer;
	if ( !buf || buf.length < bytes )
	{
		buf = [dev->m_device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
		if ( buf && bytes <= ( 16u << 20 ) )
			dev->m_readbackBuffer = buf;
	}
	if ( !buf )
		return nil;
	dev->BeginCommandBuffer();
	id<MTLBlitCommandEncoder> blit = dev->FrameBlit();
	dev->TrackRead( tex );
	[blit copyFromTexture:src sourceSlice:( tex->m_rtype == D3DRTYPE_CUBETEXTURE ? face : 0 ) sourceLevel:mip sourceOrigin:origin
		sourceSize:extent toBuffer:buf destinationOffset:0 destinationBytesPerRow:mtlPitch destinationBytesPerImage:(size_t)mtlPitch * rows];
	dev->EndBlit( blit );
	dev->Commit( true );

	return buf;
}

// A save thumbnail only occupies a corner of the backbuffer. Copy that
// rectangle straight from the resolved image, without two full-size surfaces.
bool IDirect3DSurface9::ReadColorRect( int x, int y, int width, int height, D3DLOCKED_RECT *out )
{
	if ( !out || !m_tex || !m_tex->m_bRenderTarget || m_tex->m_rtype == D3DRTYPE_VOLUMETEXTURE ||
		m_tex->m_locks[m_face * m_tex->m_levels + m_mip].m_locked ||
		( m_desc.Format != D3DFMT_A8R8G8B8 && m_desc.Format != D3DFMT_X8R8G8B8 ) ||
		x < 0 || y < 0 || width <= 0 || height <= 0 ||
		(uint64)x + width > m_desc.Width || (uint64)y + height > m_desc.Height ||
		(uint64)width * height * 4 > ( 16u << 20 ) )
		return false;
	id<MTLBuffer> buf = ReadRegion( m_tex->m_dev, m_tex, m_face, m_mip,
		MTLOriginMake( x, y, 0 ), MTLSizeMake( width, height, 1 ), width * 4, height );
	if ( !buf )
		return false;
	out->Pitch = width * 4;
	out->pBits = buf.contents;
	return true;
}

// Read (face, mip) of the texture back into the lock staging memory (D3D layout). Waits for the GPU.
static bool MtlReadback( CMtlDevice *dev, CMtlTex *tex, uint face, uint mip, uint8 *dst, uint dstPitch )
{
	const MtlFormatInfo *f = tex->m_fmt;
	const uint w = tex->MipWidth( mip ), h = tex->MipHeight( mip );
	if ( f->isDepth )
	{
		memset( dst, 0, dstPitch * h );
		return true;
	}
	const uint mtlPitch = ( ( w + f->blockDim - 1 ) / f->blockDim ) * f->mtlBytesPerBlock;
	const uint rows = ( h + f->blockDim - 1 ) / f->blockDim;
	const uint depth = tex->MipDepth( mip );
	id<MTLBuffer> buf = ReadRegion( dev, tex, face, mip, MTLOriginMake( 0, 0, 0 ),
		MTLSizeMake( w, h, depth ), mtlPitch, rows );
	if ( !buf )
		return false;

	const uint8 *s = (const uint8 *)[buf contents];
	for ( uint row = 0; row < rows * depth; row++ )
	{
		const uint8 *in = s + (size_t)row * mtlPitch;
		uint8 *out = dst + row * dstPitch;
		MtlRowFromMetal( f, in, out, w, MIN( dstPitch, mtlPitch ) );
	}
	return true;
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
	return tex->m_pool == D3DPOOL_SYSTEMMEM || tex->m_pool == D3DPOOL_MANAGED || tex->m_rtype == D3DRTYPE_VOLUMETEXTURE || ( tex->m_usage & D3DUSAGE_DYNAMIC ) || l.m_relocks >= 2;
}

static void MtlReleaseLockCopy( CMtlTex *tex, CMtlTex::LockState &l )
{
	if ( l.m_data && !MtlKeepLockCopy( tex, l ) )
		MtlFreeLockCopy( l );
}

// ToGL's CGLMTex::Lock: a CPU copy of the whole slice, valid on return; the pointer is at the region.
static HRESULT MtlLock( CMtlTex *tex, uint face, uint mip, uint x0, uint y0, uint z0, uint x1, uint y1, uint z1, DWORD flags, void **ppBits, int *pPitch, int *pSlicePitch )
{
	const bool discard = ( flags & D3DLOCK_DISCARD ) != 0;
	const bool readOnly = ( flags & D3DLOCK_READONLY ) != 0;
	const uint b = tex->m_fmt->blockDim;
	if ( !tex->m_lockable || face >= tex->m_faces || mip >= tex->m_levels ||
		x0 >= x1 || y0 >= y1 || z0 >= z1 || x1 > tex->MipWidth( mip ) || y1 > tex->MipHeight( mip ) || z1 > tex->MipDepth( mip ) ||
		x0 % b || y0 % b || ( x1 % b && x1 != tex->MipWidth( mip ) ) || ( y1 % b && y1 != tex->MipHeight( mip ) ) ||
		( flags & D3DLOCK_NOOVERWRITE ) || ( discard && ( !( tex->m_usage & D3DUSAGE_DYNAMIC ) || readOnly ||
		x0 || y0 || z0 || x1 != tex->MipWidth( mip ) ||
		y1 != tex->MipHeight( mip ) || z1 != tex->MipDepth( mip ) ) ) )
		return D3DERR_INVALIDCALL;
	bool readback = false;
	CMtlDevice *dev = tex->m_dev;
	CMtlTex::LockState &l = tex->m_locks[face * tex->m_levels + mip];
	if ( l.m_locked )
		return D3DERR_INVALIDCALL;
	const uint pitch = tex->D3DPitch( mip );
	const uint rows = tex->D3DRows( mip );
	const uint depth = ( tex->m_rtype == D3DRTYPE_VOLUMETEXTURE ) ? tex->MipDepth( mip ) : 1;
	if ( rows > UINT_MAX / pitch )
		return E_OUTOFMEMORY;
	const uint slicePitch = pitch * rows;
	if ( !l.m_data )
	{
		if ( slicePitch > UINT_MAX / depth )
			return E_OUTOFMEMORY;
		l.m_data = (uint8 *)calloc( 1, slicePitch * depth );
		if ( !l.m_data )
			return E_OUTOFMEMORY;
		l.m_bytes = slicePitch * depth;
		g_mtlLockCopyBytes += l.m_bytes;
		l.m_pitch = pitch;
		l.m_slicePitch = slicePitch;
		// Read existing texels for a partial update, unless the lock discards the old data.
		const bool hadData = l.m_gpuHasData && !tex->m_bRenderTarget;
		readback = !discard && ( tex->m_bRenderTarget || hadData );
		if ( hadData && !discard && l.m_relocks < 255 )
			l.m_relocks++;
	}
	if ( readback && !MtlReadback( dev, tex, face, mip, l.m_data, pitch ) )
	{
		MtlFreeLockCopy( l );
		return E_OUTOFMEMORY;
	}
	const uint block = tex->m_fmt->blockDim;
	l.m_x = x0; l.m_y = y0; l.m_z = z0;
	l.m_w = x1 - x0; l.m_h = y1 - y0; l.m_d = z1 - z0;
	if ( !mip && !readOnly && !( flags & D3DLOCK_NO_DIRTY_UPDATE ) )
		tex->m_dirty = true;
	l.m_readOnly = readOnly;
	l.m_locked = true;
	*ppBits = l.m_data + z0 * slicePitch + ( y0 / block ) * pitch + ( x0 / block ) * tex->m_fmt->bytesPerBlock;
	*pPitch = pitch;
	if ( pSlicePitch )
		*pSlicePitch = slicePitch;
	return S_OK;
}

static HRESULT MtlUnlock( CMtlTex *tex, uint face, uint mip )
{
	if ( face >= tex->m_faces || mip >= tex->m_levels )
		return D3DERR_INVALIDCALL;
	CMtlTex::LockState &l = tex->m_locks[face * tex->m_levels + mip];
	if ( !l.m_locked )
		return D3DERR_INVALIDCALL;
	l.m_locked = false;
	if ( !l.m_readOnly )
	{
		const uint block = tex->m_fmt->blockDim;
		const uint x = ( l.m_x / block ) * block, y = ( l.m_y / block ) * block;
		const uint w = l.m_w + ( l.m_x - x ), h = l.m_h + ( l.m_y - y );
		const uint8 *src = l.m_data + l.m_z * l.m_slicePitch + ( y / block ) * l.m_pitch + ( x / block ) * tex->m_fmt->bytesPerBlock;
		if ( !MtlUploadRegion( tex->m_dev, tex, face, mip, x, y, l.m_z, w, h, l.m_d, src, l.m_pitch, l.m_slicePitch ) )
		{
			MtlFreeLockCopy( l );
			return E_OUTOFMEMORY;
		}
		l.m_gpuHasData = true;
	}
	MtlReleaseLockCopy( tex, l );
	return S_OK;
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
		m_tex->Release();
		m_tex = NULL;
	}
}

D3DRESOURCETYPE IDirect3DBaseTexture9::GetType()
{
	return m_restype;
}

DWORD IDirect3DBaseTexture9::GetLevelCount()
{
	return m_tex && !m_tex->m_bAutoMips ? m_tex->m_levels : 1;
}

HRESULT IDirect3DBaseTexture9::GetLevelDesc( UINT Level, D3DSURFACE_DESC *pDesc )
{
	if ( !m_tex || Level >= GetLevelCount() )
		return D3DERR_INVALIDCALL;
	*pDesc = m_descZero;
	pDesc->Width = m_tex->MipWidth( Level );
	pDesc->Height = m_tex->MipHeight( Level );
	return S_OK;
}

static IDirect3DSurface9 *NewViewSurface( IDirect3DDevice9 *dev, const D3DSURFACE_DESC &desc, CMtlTex *tex, int face, int mip )
{
	IDirect3DSurface9 *surf = new IDirect3DSurface9;
	tex->m_refs++;
	surf->m_restype = (D3DRESOURCETYPE)0;	// a view of a texture, not its owner
	surf->m_device = dev;
	surf->m_desc = desc;
	surf->m_desc.Type = D3DRTYPE_SURFACE;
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

static HRESULT LockRect2D( CMtlTex *tex, uint face, uint level, D3DLOCKED_RECT *lock, const RECT *rect, DWORD flags )
{
	if ( !lock || level >= tex->m_levels || ( level && tex->m_bAutoMips ) )
		return D3DERR_INVALIDCALL;
	const RECT r = rect ? *rect : RECT{ 0, 0, (int)tex->MipWidth( level ), (int)tex->MipHeight( level ) };
	return MtlLock( tex, face, level, r.left, r.top, 0, r.right, r.bottom, 1, flags, &lock->pBits, &lock->Pitch, nullptr );
}

HRESULT IDirect3DTexture9::LockRect( UINT level, D3DLOCKED_RECT *lock, const RECT *rect, DWORD flags )
{
	return LockRect2D( m_tex, 0, level, lock, rect, flags );
}

HRESULT IDirect3DTexture9::UnlockRect( UINT level )
{
	return MtlUnlock( m_tex, 0, level );
}

HRESULT IDirect3DCubeTexture9::LockRect( D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT *lock, const RECT *rect, DWORD flags )
{
	return LockRect2D( m_tex, face, level, lock, rect, flags );
}

HRESULT IDirect3DCubeTexture9::UnlockRect( D3DCUBEMAP_FACES face, UINT level )
{
	return MtlUnlock( m_tex, face, level );
}

HRESULT IDirect3DTexture9::GetSurfaceLevel( UINT Level, IDirect3DSurface9** ppSurfaceLevel )
{
	if ( !ppSurfaceLevel || Level >= GetLevelCount() )
		return D3DERR_INVALIDCALL;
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
	if ( !ppCubeMapSurface || Level >= GetLevelCount() || (uint)FaceType >= 6 )
		return D3DERR_INVALIDCALL;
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
	if ( !pLockedVolume || Level >= GetLevelCount() )
		return D3DERR_INVALIDCALL;
	uint x0 = 0, y0 = 0, z0 = 0, x1 = m_tex->MipWidth( Level ), y1 = m_tex->MipHeight( Level ), z1 = m_tex->MipDepth( Level );
	if ( pBox )
	{
		x0 = pBox->Left; y0 = pBox->Top; z0 = pBox->Front;
		x1 = pBox->Right; y1 = pBox->Bottom; z1 = pBox->Back;
	}
	return MtlLock( m_tex, 0, Level, x0, y0, z0, x1, y1, z1, Flags, &pLockedVolume->pBits, &pLockedVolume->RowPitch, &pLockedVolume->SlicePitch );
}

HRESULT IDirect3DVolumeTexture9::UnlockBox( UINT Level )
{
	return MtlUnlock( m_tex, 0, Level );
}

HRESULT IDirect3DVolumeTexture9::GetLevelDesc( UINT Level, D3DVOLUME_DESC *pDesc )
{
	if ( Level >= GetLevelCount() )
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
		if ( m_tex )
		{
			m_tex->Release();
		}
		m_tex = NULL;
		m_device = NULL;
	}
}

HRESULT IDirect3DSurface9::LockRect( D3DLOCKED_RECT* pLockedRect, CONST RECT* pRect, DWORD Flags )
{
	return LockRect2D( m_tex, m_face, m_mip, pLockedRect, pRect, Flags );
}

HRESULT IDirect3DSurface9::UnlockRect()
{
	return MtlUnlock( m_tex, m_face, m_mip );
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
	if ( !ppTexture )
		return D3DERR_INVALIDCALL;
	*ppTexture = NULL;
	const bool rt = ( Usage & D3DUSAGE_RENDERTARGET ) != 0;
	const bool depth = ( Usage & D3DUSAGE_DEPTHSTENCIL ) != 0;
	if ( pSharedHandle )
		return D3DERR_INVALIDCALL;
	CMtlTex *tex = MtlNewTex( m_mtl, D3DRTYPE_TEXTURE, Width, Height, 1, Levels, Usage, Format, Pool, 1, rt, depth, false, pDebugLabel );
	if ( !tex )
		return D3DERR_INVALIDCALL;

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
	if ( !ppCubeTexture )
		return D3DERR_INVALIDCALL;
	*ppCubeTexture = NULL;
	if ( pSharedHandle )
		return D3DERR_INVALIDCALL;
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
	if ( !ppVolumeTexture )
		return D3DERR_INVALIDCALL;
	*ppVolumeTexture = NULL;
	if ( pSharedHandle )
		return D3DERR_INVALIDCALL;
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
	surf->m_desc.Usage = tex->m_usage;
	surf->m_desc.Pool = tex->m_pool;
	surf->m_desc.MultiSampleType = ms;
	surf->m_desc.MultiSampleQuality = msq;
	surf->m_desc.Width = Width;
	surf->m_desc.Height = Height;
	return surf;
}

HRESULT IDirect3DDevice9::CreateRenderTarget( UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Lockable, IDirect3DSurface9** ppSurface, VD3DHANDLE* pSharedHandle, char *pDebugLabel )
{
	if ( !ppSurface )
		return D3DERR_INVALIDCALL;
	*ppSurface = NULL;
	if ( MultiSample == D3DMULTISAMPLE_NONMASKABLE || MultisampleQuality || pSharedHandle )
		return D3DERR_INVALIDCALL;
	CMtlTex *tex = MtlNewTex( m_mtl, D3DRTYPE_SURFACE, Width, Height, 1, 1, D3DUSAGE_RENDERTARGET, Format, D3DPOOL_DEFAULT,
		MultiSample > 1 ? MultiSample : 1, true, false, false, pDebugLabel ? pDebugLabel : "render target" );
	if ( !tex )
		return D3DERR_INVALIDCALL;
	tex->m_lockable = Lockable && tex->m_samples == 1;
	*ppSurface = NewOwningSurface( this, tex, Format, Width, Height, MultiSample, MultisampleQuality );
	return S_OK;
}

HRESULT IDirect3DDevice9::CreateOffscreenPlainSurface( UINT Width, UINT Height, D3DFORMAT Format, D3DPOOL Pool, IDirect3DSurface9** ppSurface, VD3DHANDLE* pSharedHandle )
{
	if ( !ppSurface )
		return D3DERR_INVALIDCALL;
	*ppSurface = NULL;
	if ( Pool == D3DPOOL_MANAGED || pSharedHandle )
		return D3DERR_INVALIDCALL;
	CMtlTex *tex = MtlNewTex( m_mtl, D3DRTYPE_SURFACE, Width, Height, 1, 1, 0, Format, Pool, 1, false, false, false, "offscreen plain surface" );
	if ( !tex )
		return D3DERR_INVALIDCALL;
	*ppSurface = NewOwningSurface( this, tex, Format, Width, Height, D3DMULTISAMPLE_NONE, 0 );
	return S_OK;
}

HRESULT IDirect3DDevice9::CreateDepthStencilSurface( UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Discard, IDirect3DSurface9** ppSurface, VD3DHANDLE* pSharedHandle )
{
	if ( !ppSurface )
		return D3DERR_INVALIDCALL;
	*ppSurface = NULL;
	if ( MultiSample == D3DMULTISAMPLE_NONMASKABLE || MultisampleQuality || pSharedHandle )
		return D3DERR_INVALIDCALL;
	CMtlTex *tex = MtlNewTex( m_mtl, D3DRTYPE_SURFACE, Width, Height, 1, 1, D3DUSAGE_DEPTHSTENCIL, Format, D3DPOOL_DEFAULT,
		MultiSample > 1 ? MultiSample : 1, false, true, false, "depth-stencil surface" );
	if ( !tex )
		return D3DERR_INVALIDCALL;
	tex->m_discard = Discard;
	*ppSurface = NewOwningSurface( this, tex, Format, Width, Height, MultiSample, MultisampleQuality );
	return S_OK;
}

static bool ValidRect( const RECT &r, uint w, uint h, uint block )
{
	return r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top &&
		(uint)r.right <= w && (uint)r.bottom <= h && !( r.left % block ) && !( r.top % block ) &&
		( !( r.right % block ) || r.right == w ) && ( !( r.bottom % block ) || r.bottom == h );
}

static bool Locked( const IDirect3DSurface9 *s )
{
	return s->m_tex->m_locks[s->m_face * s->m_tex->m_levels + s->m_mip].m_locked;
}

// A GPU copy supersedes any cached CPU data, including the retained copy of a dynamic texture.
static void InvalidateCopy( CMtlTex *tex, uint face, uint level )
{
	CMtlTex::LockState &copy = tex->m_locks[face * tex->m_levels + level];
	MtlFreeLockCopy( copy );
	copy.m_gpuHasData = true;
}

static void CopyRegion( CMtlDevice *dev, CMtlTex *src, uint srcFace, uint srcLevel, const RECT &r,
	CMtlTex *dst, uint dstFace, uint dstLevel, uint x, uint y )
{
	dev->BeginCommandBuffer();
	id<MTLBlitCommandEncoder> blit = dev->FrameBlit();
	dev->TrackRead( src );
	dev->TrackWrite( dst );
	[blit copyFromTexture:(src->m_resolve ? src->m_resolve : src->m_tex) sourceSlice:srcFace sourceLevel:srcLevel
		sourceOrigin:MTLOriginMake( r.left, r.top, 0 ) sourceSize:MTLSizeMake( r.right - r.left, r.bottom - r.top, src->MipDepth( srcLevel ) )
		toTexture:dst->m_tex destinationSlice:dstFace destinationLevel:dstLevel destinationOrigin:MTLOriginMake( x, y, 0 )];
	if ( dst->m_bAutoMips && !dstLevel && dst->m_levels > 1 )
		[blit generateMipmapsForTexture:dst->m_tex];
	dev->EndBlit( blit );
	InvalidateCopy( dst, dstFace, dstLevel );
	dev->TouchTexture( src );
	dev->TouchTexture( dst );
}

HRESULT IDirect3DDevice9::UpdateSurface( IDirect3DSurface9 *src, const RECT *rect, IDirect3DSurface9 *dst, const POINT *point )
{
	if ( !src || !dst || src->m_desc.Pool != D3DPOOL_SYSTEMMEM || dst->m_desc.Pool != D3DPOOL_DEFAULT ||
		src->m_desc.Format != dst->m_desc.Format || src->m_tex->m_bDepth || dst->m_tex->m_samples != 1 ||
		Locked( src ) || Locked( dst ) )
		return D3DERR_INVALIDCALL;
	const RECT r = rect ? *rect : RECT{ 0, 0, (int)src->m_desc.Width, (int)src->m_desc.Height };
	const uint x = point ? point->x : 0, y = point ? point->y : 0;
	const uint block = src->m_tex->m_fmt->blockDim;
	if ( !ValidRect( r, src->m_desc.Width, src->m_desc.Height, block ) || x >= dst->m_desc.Width || y >= dst->m_desc.Height ||
		!ValidRect( RECT{ (int)x, (int)y, (int)x + r.right - r.left, (int)y + r.bottom - r.top }, dst->m_desc.Width, dst->m_desc.Height, block ) )
		return D3DERR_INVALIDCALL;
	CopyRegion( m_mtl, src->m_tex, src->m_face, src->m_mip, r, dst->m_tex, dst->m_face, dst->m_mip, x, y );
	return S_OK;
}

HRESULT IDirect3DDevice9::UpdateTexture( IDirect3DBaseTexture9 *from, IDirect3DBaseTexture9 *to )
{
	if ( !from || !to )
		return D3DERR_INVALIDCALL;
	CMtlTex *src = from->m_tex, *dst = to->m_tex;
	if ( src->m_pool != D3DPOOL_SYSTEMMEM || dst->m_pool != D3DPOOL_DEFAULT || src->m_rtype != dst->m_rtype ||
		src->m_fmt != dst->m_fmt || src->m_bDepth || ( src->m_bAutoMips && !dst->m_bAutoMips ) )
		return D3DERR_INVALIDCALL;
	const uint levels = dst->m_bAutoMips ? 1 : dst->m_levels;
	if ( src->m_levels < levels )
		return D3DERR_INVALIDCALL;
	const uint base = dst->m_bAutoMips ? 0 : src->m_levels - levels;
	if ( src->MipWidth( base ) != dst->m_width || src->MipHeight( base ) != dst->m_height || src->MipDepth( base ) != dst->m_depth )
		return D3DERR_INVALIDCALL;
	for ( CMtlTex *t : { src, dst } )
		for ( const auto &lock : t->m_locks )
			if ( lock.m_locked )
				return D3DERR_INVALIDCALL;
	if ( !src->m_dirty )
		return S_OK;
	for ( uint face = 0; face < dst->m_faces; ++face )
		for ( uint level = 0; level < levels; ++level )
		{
			const RECT r = { 0, 0, (int)dst->MipWidth( level ), (int)dst->MipHeight( level ) };
			CopyRegion( m_mtl, src, face, base + level, r, dst, face, level, 0, 0 );
		}
	src->m_dirty = false;
	return S_OK;
}

HRESULT IDirect3DDevice9::GetRenderTargetData( IDirect3DSurface9 *src, IDirect3DSurface9 *dst )
{
	if ( !src || !dst || src->m_tex->m_samples != 1 || !src->m_tex->m_bRenderTarget ||
		dst->m_desc.Pool != D3DPOOL_SYSTEMMEM || src->m_desc.Format != dst->m_desc.Format ||
		src->m_desc.Width != dst->m_desc.Width || src->m_desc.Height != dst->m_desc.Height || Locked( src ) || Locked( dst ) )
		return D3DERR_INVALIDCALL;
	const RECT r = { 0, 0, (int)src->m_desc.Width, (int)src->m_desc.Height };
	CopyRegion( m_mtl, src->m_tex, src->m_face, src->m_mip, r, dst->m_tex, dst->m_face, dst->m_mip, 0, 0 );
	return S_OK;
}

HRESULT IDirect3DDevice9::GetFrontBufferData( UINT iSwapChain, IDirect3DSurface9* pDestSurface )
{
	return D3DERR_NOTAVAILABLE;
}

HRESULT IDirect3DDevice9::StretchRect( IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect, IDirect3DSurface9* pDestSurface, CONST RECT* pDestRect, D3DTEXTUREFILTERTYPE Filter )
{
	if ( !pSourceSurface || !pDestSurface || Locked( pSourceSurface ) || Locked( pDestSurface ) ||
		( Filter != D3DTEXF_NONE && Filter != D3DTEXF_POINT && Filter != D3DTEXF_LINEAR ) )
		return D3DERR_INVALIDCALL;
	CMtlDevice *dev = m_mtl;
	CMtlTex *src = pSourceSurface->m_tex, *dst = pDestSurface->m_tex;
	if ( !src || !dst || !src->m_tex || !dst->m_tex || src == dst || dst->m_samples > 1 ||
		src->m_pool != D3DPOOL_DEFAULT || dst->m_pool != D3DPOOL_DEFAULT || src->m_bDepth != dst->m_bDepth ||
		src->m_fmt->blockDim != 1 || dst->m_fmt->blockDim != 1 )
		return D3DERR_INVALIDCALL;
	const uint sw = src->MipWidth( pSourceSurface->m_mip ), sh = src->MipHeight( pSourceSurface->m_mip );
	const uint dw = dst->MipWidth( pDestSurface->m_mip ), dh = dst->MipHeight( pDestSurface->m_mip );
	RECT sr = pSourceRect ? *pSourceRect : RECT{ 0, 0, (LONG)sw, (LONG)sh };
	RECT dr = pDestRect ? *pDestRect : RECT{ 0, 0, (LONG)dw, (LONG)dh };
	if ( !ValidRect( sr, sw, sh, 1 ) || !ValidRect( dr, dw, dh, 1 ) )
		return D3DERR_INVALIDCALL;
	if ( src->m_bDepth && ( dev->m_inScene || src->m_discard || dst->m_discard || src->m_fmt != dst->m_fmt ||
		src->m_rtype != D3DRTYPE_SURFACE || dst->m_rtype != D3DRTYPE_SURFACE || src->m_samples > 1 ||
		Filter != D3DTEXF_NONE || sw != dw || sh != dh || sr.right - sr.left != sw || sr.bottom - sr.top != sh ||
		dr.right - dr.left != dw || dr.bottom - dr.top != dh ) )
		return D3DERR_INVALIDCALL;
	dev->ResolveForRead( src );		// MSAA sources: resolved now if their resolve is stale
	id<MTLTexture> srcTex = src->m_resolve ? src->m_resolve : src->m_tex;	// MSAA sources: the resolved copy
	const uint srcSlice = ( src->m_rtype == D3DRTYPE_CUBETEXTURE ) ? pSourceSurface->m_face : 0;
	const uint dstSlice = ( dst->m_rtype == D3DRTYPE_CUBETEXTURE ) ? pDestSurface->m_face : 0;

	dev->BeginCommandBuffer();
	const bool sameSize = ( sr.right - sr.left ) == ( dr.right - dr.left ) && ( sr.bottom - sr.top ) == ( dr.bottom - dr.top );
	// A raw copy between different D3D layouts would bypass the source channel mapping.
	const bool sameFormat = srcTex.pixelFormat == dst->m_tex.pixelFormat &&
		( src->m_fmt == dst->m_fmt || !src->m_fmt->hasSwizzle );
	if ( sameSize && sameFormat )
	{
		// A full copy out of an MSAA surface can give the resolve to
		// the destination. The samples remain intact for subsequent
		// draws or another read through the original attachment view.
		if ( src->m_resolve && !src->m_nextResolve && dst->m_bRenderTarget && dst->m_rtype == D3DRTYPE_TEXTURE &&
			dst->m_levels == 1 && sw == dw && sh == dh && sr.right - sr.left == sw && sr.bottom - sr.top == sh &&
			srcTex.usage == dst->m_tex.usage && srcTex.storageMode == dst->m_tex.storageMode &&
			src->m_fmt->mtlSRGB == dst->m_fmt->mtlSRGB )
		{
			// Both sets of previous users must finish before either
			// allocation is used through its new owner.
			id<MTLBlitCommandEncoder> blit = dev->FrameBlit();
			dev->TrackWrite( src );
			dev->TrackWrite( dst );
			dev->EndBlit( blit );
			id<MTLTexture> srgb = src->m_resolveSRGB;
			src->m_resolve = dst->m_tex;
			src->m_resolveSRGB = dst->m_texSRGB;
			src->m_resolveStale = true;
			dst->m_tex = srcTex;
			dst->m_texSRGB = srgb;
			dst->m_texSampleView = dst->m_texSampleViewSRGB = nil;
			InvalidateCopy( dst, 0, 0 );
			return S_OK;
		}
		CopyRegion( dev, src, srcSlice, pSourceSurface->m_mip, sr, dst, dstSlice, pDestSurface->m_mip, dr.left, dr.top );
		return S_OK;
	}
	if ( !dst->m_bRenderTarget )
		return D3DERR_INVALIDCALL;
	{
		if ( dev->m_defaultClear.Any() && dst == m_pDefaultColorSurface->m_tex )
			dev->RestoreDefaultClear( true );
		dev->EndPass();
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = dst->m_tex;
		rp.colorAttachments[0].level = pDestSurface->m_mip;
		rp.colorAttachments[0].slice = dstSlice;
		const bool full = !dr.left && !dr.top && dr.right == dw && dr.bottom == dh;
		rp.colorAttachments[0].loadAction = full ? MTLLoadActionDontCare : MTLLoadActionLoad;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		id<MTLRenderCommandEncoder> enc = [dev->m_cmd renderCommandEncoderWithDescriptor:rp];
		dev->BeginEncoder( enc, nil );
		dev->TrackRead( src );
		dev->TrackWrite( dst );
		MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
		desc.colorAttachments[0].pixelFormat = dst->m_tex.pixelFormat;
		id<MTLRenderPipelineState> pso = dev->UtilPipeline( 0x52454354ull ^ ( (uint64)dst->m_tex.pixelFormat << 32 ), @"util_rect_vs", @"util_blit_fs", desc );
		const MtlBlitRect r =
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
		id<MTLTexture> view = src->SampleTexture( false );
		if ( srcTex.textureType != MTLTextureType2D || pSourceSurface->m_mip || srcTex.mipmapLevelCount > 1 )
			view = [srcTex newTextureViewWithPixelFormat:srcTex.pixelFormat textureType:MTLTextureType2D
				levels:NSMakeRange( pSourceSurface->m_mip, 1 ) slices:NSMakeRange( srcSlice, 1 ) swizzle:src->m_fmt->swizzle];
		[enc setFragmentTexture:view atIndex:0];
		[enc setFragmentSamplerState:dev->GetSampler( sk ) atIndex:0];
		[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		dev->EndEncoder();
		[enc endEncoding];
		InvalidateCopy( dst, dstSlice, pDestSurface->m_mip );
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
	if ( !b->m_buf )
	{
		delete b;
		return nullptr;
	}
	V_strncpy( b->m_name, name, sizeof( b->m_name ) );
	return b;
}

// D3D9 lock semantics without stalls: DISCARD (or a plain lock of a buffer the GPU may still read) gets
// fresh storage; NOOVERWRITE writes in place. A plain lock keeps the old contents (copied over).
static void *MtlLockBuffer( CMtlBuffer *b, uint offset, uint size, DWORD flags )
{
	CMtlDevice *dev = b->m_dev;
	const uint64 lastUse = b->m_lastUseSerial.load( std::memory_order_relaxed );
	const uint64 done = dev->CompletedSerial();
	const bool busy = lastUse > done;
	if ( busy && !( flags & D3DLOCK_NOOVERWRITE ) )
	{
		CMtlBuffer::Backing *spare = nullptr;
		if ( b->m_bDynamic )
		{
			for ( auto &slot : b->m_spares )
			{
				if ( slot.serial <= done )
				{
					spare = &slot;
					break;
				}
			}
		}
		id<MTLBuffer> fresh = spare ? spare->buf : nil;
		if ( !fresh )
			fresh = [dev->m_device newBufferWithLength:b->m_size options:MtlBufferOptions( b )];
		if ( !fresh )
			return nullptr;
		if ( !( flags & D3DLOCK_DISCARD ) )
		{
			memcpy( [fresh contents], [b->m_buf contents], b->m_size );
			if ( b->m_bManaged )
				[fresh didModifyRange:NSMakeRange( 0, b->m_size )];
		}
		if ( spare )
		{
			spare->buf = b->m_buf;
			spare->serial = lastUse;
		}
		else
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
	if ( !ppVertexBuffer )
		return D3DERR_INVALIDCALL;
	*ppVertexBuffer = nullptr;
	if ( !Length || pSharedHandle )
		return D3DERR_INVALIDCALL;
	IDirect3DVertexBuffer9 *vb = new IDirect3DVertexBuffer9;
	vb->m_restype = D3DRTYPE_VERTEXBUFFER;
	vb->m_device = this;
	vb->m_vtxBuffer = MtlNewBuffer( m_mtl, Length, Usage, false, "vb" );
	if ( !vb->m_vtxBuffer )
	{
		delete vb;
		return E_OUTOFMEMORY;
	}
	vb->m_vtxDesc.Format = D3DFMT_VERTEXDATA;
	vb->m_vtxDesc.FVF = FVF;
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
	if ( !ppbData || m_vtxBuffer->m_bLocked || OffsetToLock >= m_vtxDesc.Size || SizeToLock > m_vtxDesc.Size - OffsetToLock ||
		( ( Flags & D3DLOCK_DISCARD ) && ( Flags & ( D3DLOCK_NOOVERWRITE | D3DLOCK_READONLY ) ) ) )
		return D3DERR_INVALIDCALL;
	*ppbData = MtlLockBuffer( m_vtxBuffer, OffsetToLock, SizeToLock, Flags );
	return *ppbData ? S_OK : E_OUTOFMEMORY;
}

HRESULT IDirect3DVertexBuffer9::Unlock()
{
	if ( !m_vtxBuffer->m_bLocked )
		return D3DERR_INVALIDCALL;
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
	if ( !ppIndexBuffer )
		return D3DERR_INVALIDCALL;
	*ppIndexBuffer = nullptr;
	if ( !Length || pSharedHandle || ( Format != D3DFMT_INDEX16 && Format != D3DFMT_INDEX32 ) )
		return D3DERR_INVALIDCALL;
	IDirect3DIndexBuffer9 *ib = new IDirect3DIndexBuffer9;
	ib->m_restype = D3DRTYPE_INDEXBUFFER;
	ib->m_device = this;
	ib->m_idxBuffer = MtlNewBuffer( m_mtl, Length, Usage, true, "ib" );
	ib->m_idxDesc.Format = Format;
	if ( !ib->m_idxBuffer )
	{
		delete ib;
		return E_OUTOFMEMORY;
	}
	ib->m_idxBuffer->m_indexType = ( Format == D3DFMT_INDEX32 ) ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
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
	if ( !ppbData || m_idxBuffer->m_bLocked || OffsetToLock >= m_idxDesc.Size || SizeToLock > m_idxDesc.Size - OffsetToLock ||
		( ( Flags & D3DLOCK_DISCARD ) && ( Flags & ( D3DLOCK_NOOVERWRITE | D3DLOCK_READONLY ) ) ) )
		return D3DERR_INVALIDCALL;
	*ppbData = MtlLockBuffer( m_idxBuffer, OffsetToLock, SizeToLock, Flags );
	return *ppbData ? S_OK : E_OUTOFMEMORY;
}

HRESULT IDirect3DIndexBuffer9::Unlock()
{
	if ( !m_idxBuffer->m_bLocked )
		return D3DERR_INVALIDCALL;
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
// Vertex declarations
// ------------------------------------------------------------------------------------------------

HRESULT IDirect3DDevice9::CreateVertexDeclaration( CONST D3DVERTEXELEMENT9* pVertexElements, IDirect3DVertexDeclaration9** ppDecl )
{
	if ( !ppDecl || !pVertexElements )
		return D3DERR_INVALIDCALL;
	*ppDecl = NULL;
	IDirect3DVertexDeclaration9 *decl9 = new IDirect3DVertexDeclaration9;
	decl9->m_device = this;
	decl9->m_elemCount = 0;
	uint64 hash = 1469598103934665603ull;
	for ( const D3DVERTEXELEMENT9 *src = pVertexElements; src->Stream != 0xFF; src++ )
	{
		if ( decl9->m_elemCount >= MAX_D3DVERTEXELEMENTS || src->Stream >= D3D_MAX_STREAMS ||
			src->Type >= D3DDECLTYPE_UNUSED || src->Usage > 15 || src->UsageIndex > 15 || ( src->Offset & 3 ) )
		{
			delete decl9;
			return D3DERR_INVALIDCALL;
		}
		D3DVERTEXELEMENT9 *elem = &decl9->m_elements[decl9->m_elemCount++];
		*elem = *src;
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
	if ( ppQuery )
		*ppQuery = nullptr;
	if ( Type != D3DQUERYTYPE_OCCLUSION && Type != D3DQUERYTYPE_EVENT )
	{
		return D3DERR_NOTAVAILABLE;
	}
	if ( !ppQuery )
		return S_OK;
	IDirect3DQuery9 *q = new IDirect3DQuery9;
	q->m_restype = D3DRTYPE_SURFACE;
	q->m_device = this;
	q->m_type = Type;
	q->m_query = new CMtlQuery;
	q->m_query->m_type = Type;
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
		{
			dev->SetVisDisabled();
			dev->m_activeOcclusion = nullptr;
			dev->m_activeOcclusionSlot = ~0u;
		}
		if ( dev && m_query )
			dev->ForgetQuery( m_query );
		delete m_query;
		m_query = NULL;
	}
}

HRESULT IDirect3DQuery9::Issue( DWORD dwIssueFlags )
{
	CMtlDevice *dev = m_device->Mtl();
	CMtlQuery *q = m_query;
	if ( dwIssueFlags != D3DISSUE_END && ( dwIssueFlags != D3DISSUE_BEGIN || m_type == D3DQUERYTYPE_EVENT ) )
		return D3DERR_INVALIDCALL;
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
		dev->m_activeOcclusion = q;
		dev->SetVisDisabled();
		dev->m_activeOcclusionSlot = ~0u;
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
		if ( !q->m_slots.empty() )
			dev->m_splitAfterPass = true;		// commit when this pass ends (mtl_occlusion_commit)
	}
	return S_OK;
}

HRESULT IDirect3DQuery9::GetData( void* pData, DWORD dwSize, DWORD dwGetDataFlags )
{
	CMtlDevice *dev = m_device->Mtl();
	CMtlQuery *q = m_query;
	if ( ( pData && dwSize != sizeof( DWORD ) ) || ( !pData && dwSize ) || ( dwGetDataFlags & ~D3DGETDATA_FLUSH ) )
		return D3DERR_INVALIDCALL;
	if ( q->m_bActive )
		return S_FALSE;
	const bool flush = ( dwGetDataFlags & D3DGETDATA_FLUSH ) != 0;
	if ( q->m_bOverflow )
		return D3DERR_NOTAVAILABLE;
	if ( !q->m_bDone )
	{
		if ( dev->CompletedSerial() < q->m_issueSerial )
		{
			if ( flush && dev->m_cmd && dev->m_frameSerial == q->m_issueSerial )
				dev->Commit( false );
			return S_FALSE;
		}
		uint64 total = q->m_harvested;
		for ( auto &s : q->m_slots )
		{
			const uint slot = s.second & 0xFFFF, buf = s.second >> 16;
			if ( s.first != dev->m_visBufferGen[buf] )
				dev->m_statOcclusionStale++;
			total += ( (const uint64 *)[dev->m_visBuffer[buf] contents] )[slot];
			dev->CountSlot( slot, ( (const uint64 *)[dev->m_visBuffer[buf] contents] )[slot] );
		}
		dev->ForgetQuery( q );
		if ( m_type == D3DQUERYTYPE_OCCLUSION )
			dev->m_statOcclusionReads++;
		q->m_result = total;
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
	for ( int i = 0; i < kMtlSamplerCount; i++ )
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

