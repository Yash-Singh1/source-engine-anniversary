//========= Copyright Valve Corporation, All rights reserved. ============//
//                       TOGL CODE LICENSE (adapted from togl/linuxwin/dxabstract.cpp)
//
// mtld3d9.mm: IDirect3D9 for the Metal device.
//
// Everything the engine learns about the adapter must be what ToGL tells it on the same Mac, so that
// shaderapi chooses the same formats, combos and features with -metal as without it. So this file keeps
// ToGL's answers: the display DB and renderer records come from the launcher (as for ToGL), the D3D caps
// are ToGL's FillD3DCaps9, and the few answers ToGL reads from the GL context (texture size limits,
// uniform space, draw buffers, framebuffer-format completeness) are read from a GL 2.1 legacy context
// of the same kind (tometal's interop context), so they are identical by construction.
//
//==================================================================================================


#include "mtlinternal.h"
#include "appframework/ilaunchermgr.h"
#include "tier0/icommandline.h"
#include "tier1/tier1.h"
#include "tier2/tier2.h"
#include "mathlib/mathlib.h"
#include "materialsystem/IShader.h"

#include "tier0/memdbgon.h"

ILauncherMgr *g_pLauncherMgr = NULL;
static COpenGLEntryPoints s_MetalEntryPoints;
COpenGLEntryPoints *gGL = NULL;

CGLContextObj MtlInteropContext();		// mtlinterop.mm

// ------------------------------------------------------------------------------------------------------------------------------ //

COpenGLEntryPoints *ToGLConnectLibraries( CreateInterfaceFn factory )
{
	ConnectTier1Libraries( &factory, 1 );
	ConVar_Register();
	ConnectTier2Libraries( &factory, 1 );

	if ( !g_pFullFileSystem )
	{
		Warning( "ToMetal was unable to access the required interfaces!\n" );
	}

	// NOTE! : Overbright is 1.0 so that Hammer will work properly with the white bumped and unbumped lightmaps.
	MathLib_Init( 2.2f, 2.2f, 0.0f, 2.0f );

	g_pLauncherMgr = (ILauncherMgr *)factory( SDLMGR_INTERFACE_VERSION, NULL );

	static char s_vendor[] = "Apple";
	static char s_renderer[128] = "Metal";
	static char s_version[] = "Metal (tometal)";
	static char s_ext[] = "";
	id<MTLDevice> device = MTLCreateSystemDefaultDevice();
	if ( device )
		V_snprintf( s_renderer, sizeof( s_renderer ), "%s (Metal)", [[device name] UTF8String] );
	s_MetalEntryPoints.m_pGLDriverStrings[cGLVendorString] = s_vendor;
	s_MetalEntryPoints.m_pGLDriverStrings[cGLRendererString] = s_renderer;
	s_MetalEntryPoints.m_pGLDriverStrings[cGLVersionString] = s_version;
	s_MetalEntryPoints.m_pGLDriverStrings[cGLExtensionsString] = s_ext;
	s_MetalEntryPoints.m_nDriverProvider = cGLDriverProviderApple;
	gGL = &s_MetalEntryPoints;
	return gGL;
}

void ToGLDisconnectLibraries()
{
	DisconnectTier2Libraries();
	ConVar_Unregister();
	DisconnectTier1Libraries();
}

static GLMDisplayDB *GetDisplayDB( void )
{
	return g_pLauncherMgr->GetDisplayDB();
}

// Run a GL query on tometal's interop context (a CGL legacy 2.1 context like ToGL's), restoring
// whatever context the calling thread had.
template< typename F > static void WithQueryContext( F f )
{
	CGLContextObj ctx = MtlInteropContext();
	if ( !ctx )
		return;
	CGLContextObj prev = CGLGetCurrentContext();
	CGLSetCurrentContext( ctx );
	f();
	CGLSetCurrentContext( prev );
}

// ------------------------------------------------------------------------------------------------------------------------------ //

IDirect3D9::~IDirect3D9()
{
}

UINT IDirect3D9::GetAdapterCount()
{
	GLMDisplayDB *db = GetDisplayDB();
	return db->GetFakeAdapterCount();
}

static void FillD3DCaps9( const GLMRendererInfoFields &glmRendererInfo, D3DCAPS9* pCaps )
{
	// ToGL's FillD3DCaps9, value for value.
	Q_memset( pCaps, 0, sizeof(*pCaps) );

	pCaps->DeviceType					=	D3DDEVTYPE_HAL;
	pCaps->Caps							=	0;
	pCaps->Caps2						=	D3DCAPS2_DYNAMICTEXTURES;
	pCaps->CursorCaps					=	0;
	pCaps->DevCaps						=	D3DDEVCAPS_HWTRANSFORMANDLIGHT;
	pCaps->TextureCaps					=	D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_MIPCUBEMAP | D3DPTEXTURECAPS_NONPOW2CONDITIONAL | D3DPTEXTURECAPS_PROJECTED;
	pCaps->PrimitiveMiscCaps			=	0;
	pCaps->RasterCaps					=	D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS;
	pCaps->TextureFilterCaps			=	D3DPTFILTERCAPS_MINFANISOTROPIC | D3DPTFILTERCAPS_MAGFANISOTROPIC;

	GLint nMaxTextureSize = 16384, nMax3DTextureSize = 2048, uniformComponents = 0, drawBuffers = 0, colorAttachments = 0;
	WithQueryContext( [&]()
	{
		glGetIntegerv( GL_MAX_TEXTURE_SIZE, &nMaxTextureSize );
		glGetIntegerv( GL_MAX_3D_TEXTURE_SIZE, &nMax3DTextureSize );
		glGetIntegerv( GL_MAX_VERTEX_UNIFORM_COMPONENTS, &uniformComponents );
		glGetIntegerv( GL_MAX_DRAW_BUFFERS, &drawBuffers );
		glGetIntegerv( GL_MAX_COLOR_ATTACHMENTS_EXT, &colorAttachments );
	} );
	pCaps->MaxTextureWidth				=	nMaxTextureSize;
	pCaps->MaxTextureHeight				=	nMaxTextureSize;
	pCaps->MaxVolumeExtent				=	nMax3DTextureSize;
	Msg( "D3DCAPS9: MaxTextureWidth  - %d\n", pCaps->MaxTextureWidth );
	Msg( "D3DCAPS9: MaxTextureHeight - %d\n", pCaps->MaxTextureHeight );
	Msg( "D3DCAPS9: MaxVolumeExtent  - %d\n", pCaps->MaxVolumeExtent );

	pCaps->MaxTextureAspectRatio		=	0;
	pCaps->MaxAnisotropy				=	glmRendererInfo.m_maxAniso;
	pCaps->TextureOpCaps				=	D3DTEXOPCAPS_ADD | D3DTEXOPCAPS_MODULATE2X;
	pCaps->VertexProcessingCaps			=	D3DVTXPCAPS_TEXGEN_SPHEREMAP;
	pCaps->MaxActiveLights				=	8;

	pCaps->MaxUserClipPlanes			=	6;
	if ( CommandLine()->CheckParm( "-nouserclip" ) )
	{
		pCaps->MaxUserClipPlanes		=	0;
	}

	pCaps->MaxVertexBlendMatrices		=	0;
	pCaps->MaxVertexBlendMatrixIndex	=	0;
	pCaps->MaxPrimitiveCount			=	0x200000;
	pCaps->MaxStreams					=	D3D_MAX_STREAMS;

	pCaps->VertexShaderVersion			=	0x300;
	pCaps->MaxVertexShaderConst			=	DXABSTRACT_VS_PARAM_SLOTS;
	// Reserve one vec4 for vcscreen and one for the scalar control uniforms (as ToGL does on OSX).
	pCaps->MaxVertexShaderConst = MIN( DXABSTRACT_VS_PARAM_SLOTS, MAX( 0, uniformComponents / 4 - 2 ) );

	pCaps->PixelShaderVersion			=	0x300;
	pCaps->DevCaps2						=	D3DDEVCAPS2_STREAMOFFSET;
	pCaps->PS20Caps.NumInstructionSlots	=	512;
	pCaps->NumSimultaneousRTs			=	MAX( 1, MIN( 4, MIN( drawBuffers, colorAttachments ) ) );
	pCaps->MaxVertexShader30InstructionSlots	=	32768;
	pCaps->MaxPixelShader30InstructionSlots		=	32768;

	pCaps->FakeSRGBWrite			=	!glmRendererInfo.m_hasGammaWrites;
	pCaps->CanDoSRGBReadFromRTs		=	!glmRendererInfo.m_cantAttachSRGB;
	pCaps->MixedSizeTargets			=	glmRendererInfo.m_hasMixedAttachmentSizes;
}

HRESULT IDirect3D9::GetDeviceCaps(UINT Adapter, D3DDEVTYPE DeviceType, D3DCAPS9* pCaps)
{
	GLMDisplayDB *db = GetDisplayDB();
	int glmRendererIndex = -1;
	int glmDisplayIndex = -1;
	GLMRendererInfoFields	glmRendererInfo;
	GLMDisplayInfoFields	glmDisplayInfo;
	bool result = db->GetFakeAdapterInfo( Adapter, &glmRendererIndex, &glmDisplayIndex, &glmRendererInfo, &glmDisplayInfo ); (void)result;
	Assert (!result);
	FillD3DCaps9( glmRendererInfo, pCaps );
	return S_OK;
}

// ToGL's GLMDecode( eGL_RENDERER, ... ) table, for the same adapter strings.
static const char *DecodeRenderer( unsigned long value )
{
	static const struct { unsigned long value; const char *name; } s_table[] =
	{
		{ 0x00020200, "Generic" }, { 0x00020400, "GenericFloat" }, { 0x00020600, "AppleSW" },
		{ 0x00021000, "ATIRage128" }, { 0x00021200, "ATIRadeon" }, { 0x00021400, "ATIRagePro" },
		{ 0x00021600, "ATIRadeon8500" }, { 0x00021800, "ATIRadeon9700" }, { 0x00021900, "ATIRadeonX1000" },
		{ 0x00021A00, "ATIRadeonX2000" }, { 0x00022000, "NVGeForce2MX" }, { 0x00022200, "NVGeForce3" },
		{ 0x00022400, "NVGeForceFX" }, { 0x00022600, "NVGeForce8xxx" }, { 0x00023000, "VTBladeXP2" },
		{ 0x00024000, "Intel900" }, { 0x00024200, "IntelX3100" }, { 0x00040000, "Mesa3DFX" },
	};
	for ( size_t i = 0; i < ARRAYSIZE( s_table ); i++ )
		if ( s_table[i].value == value )
			return s_table[i].name;
	return "UNKNOWN";
}

HRESULT IDirect3D9::GetAdapterIdentifier( UINT Adapter, DWORD Flags, D3DADAPTER_IDENTIFIER9* pIdentifier )
{
	Assert( Flags == D3DENUM_WHQL_LEVEL );
	Q_memset( pIdentifier, 0, sizeof(*pIdentifier) );

	GLMDisplayDB *db = GetDisplayDB();
	int glmRendererIndex = -1;
	int glmDisplayIndex = -1;
	GLMRendererInfoFields	glmRendererInfo;
	GLMDisplayInfoFields	glmDisplayInfo;
	bool result = db->GetFakeAdapterInfo( Adapter, &glmRendererIndex, &glmDisplayIndex, &glmRendererInfo, &glmDisplayInfo ); (void)result;
	Assert (!result);

	// Same strings as ToGL ("OpenGL <renderer> (<id>)"): shaderapi and the config scripts match on them.
	const char *pRenderer = DecodeRenderer( glmRendererInfo.m_rendererID & 0x00FFFF00 );
	Q_snprintf( pIdentifier->Driver, sizeof(pIdentifier->Driver), "OpenGL %s (%08x)", pRenderer, glmRendererInfo.m_rendererID );
	Q_snprintf( pIdentifier->Description, sizeof(pIdentifier->Description), "%s - %dx%d - %dMB VRAM",
		pRenderer, glmDisplayInfo.m_displayPixelWidth, glmDisplayInfo.m_displayPixelHeight, glmRendererInfo.m_vidMemory >> 20 );

	pIdentifier->VendorId				= glmRendererInfo.m_pciVendorID;
	pIdentifier->DeviceId				= glmRendererInfo.m_pciDeviceID;
	pIdentifier->SubSysId				= 0;
	pIdentifier->Revision				= 0;
	pIdentifier->VideoMemory			= glmRendererInfo.m_vidMemory;
	return S_OK;
}

// ToGL's TestFramebufferFormat, run on the query context: the same FBO completeness test with the same
// GL formats (togl/linuxwin/cglmtex.cpp g_formatDescTable), so CheckDeviceFormat answers as on GL.
struct ToGLFormatDesc { D3DFORMAT d3d; GLenum intFormat, intFormatSRGB, dataFormat, dataType; uint chunkSize; };
static const ToGLFormatDesc *GetToGLFormatDesc( D3DFORMAT format )
{
	static const ToGLFormatDesc s_table[] =
	{
		{ D3DFMT_D16,			GL_DEPTH_COMPONENT16,				0,									GL_DEPTH_COMPONENT,		GL_UNSIGNED_SHORT,				1 },
		{ D3DFMT_D24X8,			GL_DEPTH_COMPONENT24,				0,									GL_DEPTH_COMPONENT,		GL_UNSIGNED_INT,				1 },
		{ D3DFMT_D24S8,			GL_DEPTH24_STENCIL8_EXT,			0,									GL_DEPTH_STENCIL_EXT,	GL_UNSIGNED_INT_24_8_EXT,		1 },
		{ D3DFMT_D32,			GL_DEPTH_COMPONENT24,				0,									GL_DEPTH_COMPONENT,		GL_UNSIGNED_INT,				1 },
		{ D3DFMT_A8R8G8B8,		GL_RGBA8,							GL_SRGB8_ALPHA8_EXT,				GL_BGRA,				GL_UNSIGNED_INT_8_8_8_8_REV,	1 },
		{ D3DFMT_A4R4G4B4,		GL_RGBA4,							0,									GL_BGRA,				GL_UNSIGNED_SHORT_4_4_4_4_REV,	1 },
		{ D3DFMT_X8R8G8B8,		GL_RGB8,							GL_SRGB8_EXT,						GL_BGRA,				GL_UNSIGNED_INT_8_8_8_8_REV,	1 },
		{ D3DFMT_X1R5G5B5,		GL_RGB5,							0,									GL_BGRA,				GL_UNSIGNED_SHORT_1_5_5_5_REV,	1 },
		{ D3DFMT_A1R5G5B5,		GL_RGB5_A1,							0,									GL_BGRA,				GL_UNSIGNED_SHORT_1_5_5_5_REV,	1 },
		{ D3DFMT_L8,			GL_LUMINANCE8,						GL_SLUMINANCE8_EXT,					GL_LUMINANCE,			GL_UNSIGNED_BYTE,				1 },
		{ D3DFMT_A8L8,			GL_LUMINANCE8_ALPHA8,				GL_SLUMINANCE8_ALPHA8_EXT,			GL_LUMINANCE_ALPHA,		GL_UNSIGNED_BYTE,				1 },
		{ D3DFMT_DXT1,			GL_COMPRESSED_RGB_S3TC_DXT1_EXT,	GL_COMPRESSED_SRGB_S3TC_DXT1_EXT,		GL_RGB,				GL_UNSIGNED_BYTE,				4 },
		{ D3DFMT_DXT3,			GL_COMPRESSED_RGBA_S3TC_DXT3_EXT,	GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT,	GL_RGBA,			GL_UNSIGNED_BYTE,				4 },
		{ D3DFMT_DXT5,			GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,	GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT,	GL_RGBA,			GL_UNSIGNED_BYTE,				4 },
		{ D3DFMT_A16B16G16R16F,	GL_RGBA16F_ARB,						0,									GL_RGBA,				GL_HALF_FLOAT_ARB,				1 },
		{ D3DFMT_A16B16G16R16,	GL_RGBA16,							0,									GL_RGBA,				GL_UNSIGNED_SHORT,				1 },
		{ D3DFMT_A32B32G32R32F,	GL_RGBA32F_ARB,						0,									GL_RGBA,				GL_FLOAT,						1 },
		{ D3DFMT_R8G8B8,		GL_RGB8,							GL_SRGB8_EXT,						GL_BGR,					GL_UNSIGNED_BYTE,				1 },
		{ D3DFMT_A8,			GL_ALPHA8,							0,									GL_ALPHA,				GL_UNSIGNED_BYTE,				1 },
		{ D3DFMT_R5G6B5,		GL_RGB,								GL_SRGB_EXT,						GL_RGB,					GL_UNSIGNED_SHORT_5_6_5,		1 },
		{ D3DFMT_Q8W8V8U8,		GL_RGBA8,							0,									GL_BGRA,				GL_UNSIGNED_INT_8_8_8_8_REV,	1 },
		{ D3DFMT_V8U8,			GL_RGB8,							0,									GL_RG,					GL_BYTE,						1 },
		{ D3DFMT_R32F,			GL_R32F,							0,									GL_RED,					GL_FLOAT,						1 },
		{ D3DFMT_R16F,			GL_R16F,							0,									GL_RED,					GL_HALF_FLOAT_ARB,				1 },
		{ D3DFMT_G16R16F,		GL_RG16F,							0,									GL_RG,					GL_HALF_FLOAT_ARB,				1 },
		{ D3DFMT_G16R16,		GL_RG16,							0,									GL_RG,					GL_UNSIGNED_SHORT,				1 },
		{ D3DFMT_A2R10G10B10,	GL_RGB10_A2,						0,									GL_RGBA,				GL_UNSIGNED_INT_2_10_10_10_REV,	1 },
		{ D3DFMT_A2B10G10R10,	GL_RGB10_A2,						0,									GL_BGRA,				GL_UNSIGNED_INT_2_10_10_10_REV,	1 },
	};
	for ( size_t i = 0; i < ARRAYSIZE( s_table ); i++ )
		if ( s_table[i].d3d == format )
			return &s_table[i];
	return NULL;
}

static bool TestFramebufferFormat( D3DFORMAT format, bool srgb )
{
	const ToGLFormatDesc *desc = GetToGLFormatDesc( format );
	if ( !desc || desc->chunkSize != 1 )
		return false;
	const GLenum internalFormat = srgb ? desc->intFormatSRGB : desc->intFormat;
	if ( !internalFormat )
		return false;

	// The answers cannot change while the game runs; cache them.
	static std::mutex s_mutex;
	static std::unordered_map< uint64, bool > s_cache;
	const uint64 key = ( (uint64)format << 1 ) | ( srgb ? 1 : 0 );
	{
		std::lock_guard< std::mutex > lock( s_mutex );
		auto it = s_cache.find( key );
		if ( it != s_cache.end() )
			return it->second;
	}

	bool complete = false;
	WithQueryContext( [&]()
	{
		GLuint texture, fbo;
		glGenTextures( 1, &texture );
		glBindTexture( GL_TEXTURE_2D, texture );
		glTexImage2D( GL_TEXTURE_2D, 0, internalFormat, 4, 4, 0, desc->dataFormat, desc->dataType, NULL );
		const bool depth = desc->dataFormat == GL_DEPTH_COMPONENT || desc->dataFormat == GL_DEPTH_STENCIL_EXT;
		glGenFramebuffersEXT( 1, &fbo );
		glBindFramebufferEXT( GL_FRAMEBUFFER_EXT, fbo );
		glFramebufferTexture2DEXT( GL_FRAMEBUFFER_EXT, depth ? GL_DEPTH_ATTACHMENT_EXT : GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, texture, 0 );
		if ( desc->dataFormat == GL_DEPTH_STENCIL_EXT )
			glFramebufferTexture2DEXT( GL_FRAMEBUFFER_EXT, GL_STENCIL_ATTACHMENT_EXT, GL_TEXTURE_2D, texture, 0 );
		glDrawBuffer( depth ? GL_NONE : GL_COLOR_ATTACHMENT0_EXT );
		glReadBuffer( depth ? GL_NONE : GL_COLOR_ATTACHMENT0_EXT );
		complete = glCheckFramebufferStatusEXT( GL_FRAMEBUFFER_EXT ) == GL_FRAMEBUFFER_COMPLETE_EXT;
		glBindFramebufferEXT( GL_FRAMEBUFFER_EXT, 0 );
		glBindTexture( GL_TEXTURE_2D, 0 );
		glDeleteFramebuffersEXT( 1, &fbo );
		glDeleteTextures( 1, &texture );
	} );

	// Metal must be able to do what GL says it can (Apple's GL runs on Metal; this only guards the mapping).
	const MtlFormatInfo *info = MtlGetFormatInfo( format );
	if ( complete && ( !info || info->mtl == MTLPixelFormatInvalid || ( srgb && info->mtlSRGB == MTLPixelFormatInvalid ) ) )
	{
		Warning( "tometal: GL renders %s format 0x%x but tometal has no Metal render format for it\n", srgb ? "sRGB" : "linear", format );
		complete = false;
	}

	std::lock_guard< std::mutex > lock( s_mutex );
	s_cache[key] = complete;
	return complete;
}

HRESULT IDirect3D9::CheckDeviceFormat(UINT Adapter,D3DDEVTYPE DeviceType,D3DFORMAT AdapterFormat,DWORD Usage,D3DRESOURCETYPE RType,D3DFORMAT CheckFormat)
{
	// ToGL's CheckDeviceFormat (dxabstract.cpp), table for table.
	HRESULT result = D3DERR_NOTAVAILABLE;

	GLMDisplayDB *db = GetDisplayDB();
	int glmRendererIndex = -1;
	int glmDisplayIndex = -1;
	GLMRendererInfoFields	glmRendererInfo;
	GLMDisplayInfoFields	glmDisplayInfo;
	bool dbresult = db->GetFakeAdapterInfo( Adapter, &glmRendererIndex, &glmDisplayIndex, &glmRendererInfo, &glmDisplayInfo ); (void)dbresult;
	Assert (!dbresult);

	DWORD	legalUsage = 0;
	switch( AdapterFormat )
	{
		case	D3DFMT_X8R8G8B8:
			switch( RType )
			{
				case	D3DRTYPE_TEXTURE:
					switch( CheckFormat )
					{
						case D3DFMT_DXT1:
						case D3DFMT_DXT3:
						case D3DFMT_DXT5:
							legalUsage	=	D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP | D3DUSAGE_QUERY_FILTER;
							legalUsage	|=	D3DUSAGE_QUERY_SRGBREAD;
						break;
						case D3DFMT_A8R8G8B8:
						case D3DFMT_A2R10G10B10:
						case D3DFMT_A2B10G10R10:
						case D3DFMT_R16F:
						case D3DFMT_G16R16F:
						case D3DFMT_G16R16:
						case D3DFMT_R32F:
						case D3DFMT_A16B16G16R16:
							legalUsage	=	D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP | D3DUSAGE_QUERY_FILTER;
							legalUsage |=	D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_SRGBWRITE | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING;
						break;
						case D3DFMT_A16B16G16R16F:
							legalUsage	=	D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP | D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_SRGBWRITE;
							if ( !glmRendererInfo.m_atiR5xx )
								legalUsage |= D3DUSAGE_QUERY_FILTER | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING;
						break;
						case D3DFMT_A32B32G32R32F:
							legalUsage	=	D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP | D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_SRGBWRITE;
							if ( !glmRendererInfo.m_atiR5xx && !glmRendererInfo.m_nvG7x )
								legalUsage |= D3DUSAGE_QUERY_FILTER | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING;
						break;
						case D3DFMT_R5G6B5:
							legalUsage	=	D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP | D3DUSAGE_QUERY_FILTER;
						break;
						case D3DFMT_R8G8B8:
							legalUsage	=	D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP | D3DUSAGE_QUERY_FILTER;
							legalUsage	|=	D3DUSAGE_QUERY_SRGBREAD;
						break;
						case D3DFMT_X8R8G8B8:
							legalUsage	=	D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP | D3DUSAGE_QUERY_FILTER;
							legalUsage	|=	D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_SRGBWRITE;
						break;
						case D3DFMT_L8:
						case D3DFMT_A8L8:
						case D3DFMT_A8:
						case D3DFMT_X1R5G5B5:
						case D3DFMT_A4R4G4B4:
						case D3DFMT_A1R5G5B5:
						case D3DFMT_V8U8:
						case D3DFMT_Q8W8V8U8:
						case D3DFMT_X8L8V8U8:
							legalUsage	=	D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP | D3DUSAGE_QUERY_FILTER;
						break;
						case D3DFMT_D16:
						case D3DFMT_D24S8:
						case D3DFMT_D24X8:
						case D3DFMT_D32:
							legalUsage =	D3DUSAGE_DYNAMIC | D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL;
						break;
						case D3DFMT_NV_INTZ:
						case D3DFMT_NV_RAWZ:
						case D3DFMT_NV_NULL:
						case D3DFMT_ATI_D16:
						case D3DFMT_ATI_D24S8:
						case D3DFMT_ATI_2N:
						case D3DFMT_ATI_1N:
							legalUsage = 0;
						break;
						default:
							Assert(!"Unknown check format");
							result = D3DERR_NOTAVAILABLE;
						break;
					}
					if ((Usage & legalUsage) == Usage)
						result = S_OK;
					else
						result = D3DERR_NOTAVAILABLE;
				break;

				case	D3DRTYPE_SURFACE:
					switch( static_cast<uint>(CheckFormat) )
					{
						case	0x434f5441:
						case	0x41415353:
							result = D3DERR_NOTAVAILABLE;
						break;
						case	D3DFMT_D24S8:
						case	D3DFMT_D24X8:
						case	D3DFMT_D32:
							result = S_OK;
						break;
					}
				break;

				default:
					Assert(!"Unknown resource type");
					result = D3DERR_NOTAVAILABLE;
				break;
			}
		break;

		default:
			Assert(!"Unknown adapter format");
			result = D3DERR_NOTAVAILABLE;
		break;
	}

	const DWORD framebufferUsage = D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL |
		D3DUSAGE_QUERY_SRGBWRITE | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING;
	if ( result == S_OK && ( ( Usage & framebufferUsage ) || RType == D3DRTYPE_SURFACE ) &&
		!TestFramebufferFormat( CheckFormat, ( Usage & D3DUSAGE_QUERY_SRGBWRITE ) != 0 ) )
	{
		result = D3DERR_NOTAVAILABLE;
	}
	return result;
}

UINT IDirect3D9::GetAdapterModeCount(UINT Adapter,D3DFORMAT Format)
{
	GLMDisplayDB *db = GetDisplayDB();
	int glmRendererIndex = -1;
	int glmDisplayIndex = -1;
	GLMRendererInfoFields	glmRendererInfo;
	GLMDisplayInfoFields	glmDisplayInfo;
	bool result = db->GetFakeAdapterInfo( Adapter, &glmRendererIndex, &glmDisplayIndex, &glmRendererInfo, &glmDisplayInfo ); (void)result;
	Assert (!result);
	return db->GetModeCount( glmRendererIndex, glmDisplayIndex );
}

HRESULT IDirect3D9::EnumAdapterModes(UINT Adapter,D3DFORMAT Format,UINT Mode,D3DDISPLAYMODE* pMode)
{
	Assert(Format==D3DFMT_X8R8G8B8);
	GLMDisplayDB *db = GetDisplayDB();
	int glmRendererIndex = -1;
	int glmDisplayIndex = -1;
	GLMRendererInfoFields		glmRendererInfo;
	GLMDisplayInfoFields		glmDisplayInfo;
	GLMDisplayModeInfoFields	glmModeInfo;
	bool result = db->GetFakeAdapterInfo( Adapter, &glmRendererIndex, &glmDisplayIndex, &glmRendererInfo, &glmDisplayInfo );
	Assert (!result);
	if (result) return D3DERR_NOTAVAILABLE;
	bool result2 = db->GetModeInfo( glmRendererIndex, glmDisplayIndex, Mode, &glmModeInfo );
	Assert( !result2 );
	if (result2) return D3DERR_NOTAVAILABLE;
	pMode->Width		= glmModeInfo.m_modePixelWidth;
	pMode->Height		= glmModeInfo.m_modePixelHeight;
	pMode->RefreshRate	= glmModeInfo.m_modeRefreshHz;
	pMode->Format		= Format;
	return S_OK;
}

HRESULT IDirect3D9::CheckDeviceType(UINT Adapter,D3DDEVTYPE DevType,D3DFORMAT AdapterFormat,D3DFORMAT BackBufferFormat,BOOL bWindowed)
{
	return S_OK;
}

HRESULT IDirect3D9::GetAdapterDisplayMode(UINT Adapter,D3DDISPLAYMODE* pMode)
{
	GLMDisplayDB *db = GetDisplayDB();
	int glmRendererIndex = -1;
	int glmDisplayIndex = -1;
	GLMRendererInfoFields		glmRendererInfo;
	GLMDisplayInfoFields		glmDisplayInfo;
	GLMDisplayModeInfoFields	glmModeInfo;
	bool result = db->GetFakeAdapterInfo( Adapter, &glmRendererIndex, &glmDisplayIndex, &glmRendererInfo, &glmDisplayInfo );
	Assert(!result);
	if (result)	return D3DERR_INVALIDCALL;
	bool modeResult = db->GetModeInfo( glmRendererIndex, glmDisplayIndex, -1, &glmModeInfo );
	Assert (!modeResult);
	if (modeResult)	return D3DERR_INVALIDCALL;
	pMode->Width		= glmModeInfo.m_modePixelWidth;
	pMode->Height		= glmModeInfo.m_modePixelHeight;
	pMode->RefreshRate	= glmModeInfo.m_modeRefreshHz;
	pMode->Format		= D3DFMT_X8R8G8B8;
	return S_OK;
}

HRESULT IDirect3D9::CheckDepthStencilMatch(UINT Adapter,D3DDEVTYPE DeviceType,D3DFORMAT AdapterFormat,D3DFORMAT RenderTargetFormat,D3DFORMAT DepthStencilFormat)
{
	HRESULT result = D3DERR_NOTAVAILABLE;
	if ( AdapterFormat == D3DFMT_X8R8G8B8 )
	{
		bool bDepthOk = (DepthStencilFormat == D3DFMT_D24S8) || (DepthStencilFormat == D3DFMT_D24X8) || (DepthStencilFormat == D3DFMT_D32);
		switch ( RenderTargetFormat )
		{
			case D3DFMT_A8R8G8B8: case D3DFMT_A32B32G32R32F: case D3DFMT_A16B16G16R16F: case D3DFMT_A2R10G10B10:
			case D3DFMT_A2B10G10R10: case D3DFMT_R16F: case D3DFMT_R32F: case D3DFMT_G16R16F: case D3DFMT_G16R16:
				if ( bDepthOk )
					result = S_OK;
				break;
			default:
				break;
		}
	}
	Assert( result == S_OK );
	return result;
}

HRESULT IDirect3D9::CheckDeviceMultiSampleType( UINT Adapter,D3DDEVTYPE DeviceType,D3DFORMAT SurfaceFormat,BOOL Windowed,D3DMULTISAMPLE_TYPE MultiSampleType,DWORD* pQualityLevels )
{
	GLMDisplayDB *db = GetDisplayDB();
	int glmRendererIndex = -1;
	int glmDisplayIndex = -1;
	GLMRendererInfoFields		glmRendererInfo;
	GLMDisplayInfoFields		glmDisplayInfo;
	bool result = db->GetFakeAdapterInfo( Adapter, &glmRendererIndex, &glmDisplayIndex, &glmRendererInfo, &glmDisplayInfo );
	Assert( !result );
	if ( result )
		return D3DERR_INVALIDCALL;

	if ( !CommandLine()->FindParm("-glmenabletrustmsaa") )
	{
		if ( ( glmRendererInfo.m_nvG7x || glmRendererInfo.m_atiR5xx ) && ( MultiSampleType > D3DMULTISAMPLE_NONE ) )
		{
			if ( pQualityLevels )
				*pQualityLevels = 0;
			return D3DERR_NOTAVAILABLE;
		}
	}

	switch ( MultiSampleType )
	{
		case D3DMULTISAMPLE_NONE:
			if ( pQualityLevels )
				*pQualityLevels = 1;
			return S_OK;
		case D3DMULTISAMPLE_2_SAMPLES:
		case D3DMULTISAMPLE_4_SAMPLES:
		case D3DMULTISAMPLE_6_SAMPLES:
		case D3DMULTISAMPLE_8_SAMPLES:
		{
			// As ToGL (the renderer's max sample count), and the Metal device must support it too.
			id<MTLDevice> device = MTLCreateSystemDefaultDevice();
			if ( glmRendererInfo.m_maxSamples >= (int)MultiSampleType && [device supportsTextureSampleCount:(NSUInteger)MultiSampleType] )
			{
				if ( pQualityLevels )
					*pQualityLevels = 1;
				return S_OK;
			}
			return D3DERR_NOTAVAILABLE;
		}
		default:
			if ( pQualityLevels )
				*pQualityLevels = 0;
			return D3DERR_NOTAVAILABLE;
	}
}

// ToGL defines this and sets it when its GL context is created (GLMContext: m_hasPerfPackage1, true on any
// current macOS). The client's copy (c_pixel_visibility.cpp) links to it by name: with 1 it tests light glows
// and sprites with occlusion queries, with 0 it skips them (glows then keep the brightness they start with).
static ConVar gl_can_query_fast( "gl_can_query_fast", "0" );

HRESULT IDirect3D9::CreateDevice(UINT Adapter,D3DDEVTYPE DeviceType,VD3DHWND hFocusWindow,DWORD BehaviorFlags,D3DPRESENT_PARAMETERS* pPresentationParameters,IDirect3DDevice9** ppReturnedDeviceInterface)
{
	*ppReturnedDeviceInterface = NULL;
	if ( DeviceType == D3DDEVTYPE_NULLREF )
	{
		Error( "tometal: the NULL device is not supported" );
		return E_FAIL;
	}
	if ( pPresentationParameters->AutoDepthStencilFormat != D3DFMT_D24S8 )
	{
		DXABSTRACT_BREAK_ON_ERROR();
		return D3DERR_NOTAVAILABLE;
	}

	IDirect3DDevice9Params	devparams;
	memset( &devparams, 0, sizeof(devparams) );
	devparams.m_adapter					= Adapter;
	devparams.m_deviceType				= DeviceType;
	devparams.m_focusWindow				= hFocusWindow;
	devparams.m_behaviorFlags			= BehaviorFlags;
	devparams.m_presentationParameters	= *pPresentationParameters;

	IDirect3DDevice9 *dev = new IDirect3DDevice9;
	HRESULT result = dev->Create( &devparams );
	if ( result == S_OK )
	{
		*ppReturnedDeviceInterface = dev;
		int rendererIndex = -1, displayIndex = -1;
		GLMRendererInfoFields rendererInfo;
		GLMDisplayInfoFields displayInfo;
		memset( &rendererInfo, 0, sizeof( rendererInfo ) );
		const bool failed = GetDisplayDB()->GetFakeAdapterInfo( Adapter, &rendererIndex, &displayIndex, &rendererInfo, &displayInfo );
		gl_can_query_fast.SetValue( ( !failed && rendererInfo.m_hasPerfPackage1 ) ? 1 : 0 );
	}
	else
		delete dev;
	return result;
}

// ------------------------------------------------------------------------------------------------------------------------------ //

IDirect3D9 *Direct3DCreate9(UINT SDKVersion)
{
	return new IDirect3D9;
}

void D3DPERF_SetOptions( DWORD dwOptions )
{
}

HRESULT D3DXCompileShader(
	LPCSTR                          pSrcData,
	UINT                            SrcDataLen,
	CONST D3DXMACRO*                pDefines,
	LPD3DXINCLUDE                   pInclude,
	LPCSTR                          pFunctionName,
	LPCSTR                          pProfile,
	DWORD                           Flags,
	LPD3DXBUFFER*                   ppShader,
	LPD3DXBUFFER*                   ppErrorMsgs,
	LPD3DXCONSTANTTABLE*            ppConstantTable)
{
	return E_FAIL;	// as ToGL: no runtime HLSL compiler
}

void toglGetClientRect( void *hWnd, RECT *destRect )
{
	// The D3D window is the SDL window: its client rect is the backbuffer-sized render area, as in ToGL.
	uint width = 0, height = 0;
	g_pLauncherMgr->RenderedSize( width, height, false );
	destRect->left = destRect->top = 0;
	destRect->right = width;
	destRect->bottom = height;
}
