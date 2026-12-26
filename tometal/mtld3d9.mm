//========= Copyright Valve Corporation, All rights reserved. ============//
//                       TOGL CODE LICENSE (adapted from togl/linuxwin/dxabstract.cpp)
//
// mtld3d9.mm: IDirect3D9 for the Metal device.
//
#include "mtlinternal.h"
#include <IOKit/IOKitLib.h>
#include "SDL.h"
#include "tier1/checksum_crc.h"
#include "appframework/ilaunchermgr.h"
#include "tier0/icommandline.h"
#include "tier1/tier1.h"
#include "tier2/tier2.h"
#include "mathlib/mathlib.h"

#include "tier0/memdbgon.h"

ILauncherMgr *g_pLauncherMgr = NULL;
static COpenGLEntryPoints s_MetalEntryPoints;
COpenGLEntryPoints *gGL = NULL;

static id<MTLDevice> MetalDevice();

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
	id<MTLDevice> device = MetalDevice();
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

// The device renders every SDL display on the system default GPU.
static id<MTLDevice> MetalDevice()
{
	static id<MTLDevice> device = MTLCreateSystemDefaultDevice();
	return device;
}

IDirect3D9::~IDirect3D9()
{
}

UINT IDirect3D9::GetAdapterCount()
{
	if ( !MetalDevice() )
		return 0;
	const int displays = SDL_GetNumVideoDisplays();
	return MAX( 0, displays );
}

HRESULT IDirect3D9::GetDeviceCaps( UINT Adapter, D3DDEVTYPE DeviceType, D3DCAPS9 *pCaps )
{
	if ( !pCaps || Adapter >= GetAdapterCount() || DeviceType != D3DDEVTYPE_HAL )
		return D3DERR_INVALIDCALL;

	Q_memset( pCaps, 0, sizeof( *pCaps ) );
	pCaps->DeviceType = DeviceType;
	pCaps->Caps2 = D3DCAPS2_DYNAMICTEXTURES;
	pCaps->DevCaps = D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_HWRASTERIZATION;
	const DWORD D3DPMISCCAPS_INDEPENDENTWRITEMASKS = 0x00004000;
	const DWORD D3DPMISCCAPS_SEPARATEALPHABLEND = 0x00020000;
	pCaps->PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
		D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_INDEPENDENTWRITEMASKS |
		D3DPMISCCAPS_SEPARATEALPHABLEND | D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS;
	pCaps->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET;
	pCaps->TextureCaps = D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_MIPCUBEMAP | D3DPTEXTURECAPS_PROJECTED | D3DPTEXTURECAPS_ALPHA;
	pCaps->RasterCaps = D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS;
	pCaps->TextureFilterCaps = D3DPTFILTERCAPS_MINFANISOTROPIC | D3DPTFILTERCAPS_MAGFANISOTROPIC;

	// Mac2 and Apple silicon share these texture limits.
	pCaps->MaxTextureWidth = pCaps->MaxTextureHeight = pCaps->MaxTextureAspectRatio = 16384;
	pCaps->MaxVolumeExtent = 2048;
	pCaps->MaxAnisotropy = 16;
	pCaps->MaxSimultaneousTextures = 16;
	pCaps->CanDoSRGBReadFromRTs = true;
	pCaps->MixedSizeTargets = true;

	// ShaderAPI tests ADD and MODULATE2X for overbright lighting even on the programmable path.
	pCaps->TextureOpCaps = D3DTEXOPCAPS_ADD | D3DTEXOPCAPS_MODULATE2X;
	pCaps->MaxActiveLights = 4;
	pCaps->MaxUserClipPlanes = CommandLine()->CheckParm( "-nouserclip" ) ? 0 : 6;
	pCaps->MaxPrimitiveCount = 0x200000;
	pCaps->MaxStreams = D3D_MAX_STREAMS;
	pCaps->NumSimultaneousRTs = 4;
	pCaps->VertexShaderVersion = 0xfffe0300;
	pCaps->PixelShaderVersion = 0xffff0300;
	pCaps->MaxVertexShaderConst = kMtlFloat4Limit;
	pCaps->PS20Caps.NumInstructionSlots = 512;
	pCaps->MaxVertexShader30InstructionSlots = 32768;
	pCaps->MaxPixelShader30InstructionSlots = 32768;
	return S_OK;
}

static DWORD PCIProperty( io_registry_entry_t entry, CFStringRef key )
{
	CFTypeRef value = IORegistryEntrySearchCFProperty( entry, kIOServicePlane, key, kCFAllocatorDefault,
		kIORegistryIterateRecursively | kIORegistryIterateParents );
	DWORD result = 0;
	if ( value )
	{
		if ( CFGetTypeID( value ) == CFDataGetTypeID() && CFDataGetLength( (CFDataRef)value ) >= sizeof( result ) )
			CFDataGetBytes( (CFDataRef)value, CFRangeMake( 0, sizeof( result ) ), (UInt8 *)&result );
		CFRelease( value );
	}
	return result;
}

HRESULT IDirect3D9::GetAdapterIdentifier( UINT Adapter, DWORD Flags, D3DADAPTER_IDENTIFIER9 *pIdentifier )
{
	if ( !pIdentifier || Adapter >= GetAdapterCount() )
		return D3DERR_INVALIDCALL;

	id<MTLDevice> device = MetalDevice();
	Q_memset( pIdentifier, 0, sizeof( *pIdentifier ) );
	V_strncpy( pIdentifier->Driver, "Metal", sizeof( pIdentifier->Driver ) );
	V_strncpy( pIdentifier->Description, device.name.UTF8String, sizeof( pIdentifier->Description ) );

	if ( [device supportsFamily:MTLGPUFamilyApple1] )
	{
		// Integrated Apple GPUs have no PCI device ID. Keep the video config stable across boots.
		pIdentifier->VendorId = 0x106b;
		pIdentifier->DeviceId = CRC32_ProcessSingleBuffer( pIdentifier->Description, V_strlen( pIdentifier->Description ) ) & 0xffff;
	}
	else
	{
		io_registry_entry_t entry = IOServiceGetMatchingService( MACH_PORT_NULL, IORegistryEntryIDMatching( device.registryID ) );
		if ( entry )
		{
			pIdentifier->VendorId = PCIProperty( entry, CFSTR( "vendor-id" ) );
			pIdentifier->DeviceId = PCIProperty( entry, CFSTR( "device-id" ) );
			pIdentifier->Revision = PCIProperty( entry, CFSTR( "revision-id" ) );
			IOObjectRelease( entry );
		}
	}
	pIdentifier->VideoMemory = MIN( device.recommendedMaxWorkingSetSize, UINT32_MAX );
	return S_OK;
}

static bool IsFloat32( const MtlFormatInfo *info )
{
	return info->mtl == MTLPixelFormatR32Float || info->mtl == MTLPixelFormatRGBA32Float;
}

// Only expose render targets for which the device can both attach and sample the D3D layout.
static bool ColorTarget( const MtlFormatInfo *info )
{
	if ( info->blockDim != 1 || info->isDepth || info->conv != kMtlConvNone )
		return false;

	switch ( info->d3d )
	{
		case D3DFMT_A8:
		case D3DFMT_L8:
		case D3DFMT_A8L8:
		case D3DFMT_Q8W8V8U8:
			return false;
		default:
			return true;
	}
}

HRESULT IDirect3D9::CheckDeviceFormat( UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT AdapterFormat, DWORD Usage, D3DRESOURCETYPE RType, D3DFORMAT CheckFormat )
{
	if ( Adapter >= GetAdapterCount() || DeviceType != D3DDEVTYPE_HAL || AdapterFormat != D3DFMT_X8R8G8B8 )
		return D3DERR_NOTAVAILABLE;

	const MtlFormatInfo *info = MtlGetFormatInfo( CheckFormat );
	if ( !info || info->mtl == MTLPixelFormatInvalid )
		return D3DERR_NOTAVAILABLE;

	const bool surface = RType == D3DRTYPE_SURFACE;
	const bool volume = RType == D3DRTYPE_VOLUMETEXTURE;
	if ( !surface && !volume && RType != D3DRTYPE_TEXTURE && RType != D3DRTYPE_CUBETEXTURE )
		return D3DERR_NOTAVAILABLE;

	if ( info->isDepth )
	{
		if ( ( !surface && RType != D3DRTYPE_TEXTURE ) || CheckFormat == D3DFMT_D32 )
			return D3DERR_NOTAVAILABLE;
		return ( Usage & ~D3DUSAGE_DEPTHSTENCIL ) ? D3DERR_NOTAVAILABLE : S_OK;
	}

	id<MTLDevice> device = MetalDevice();
	if ( info->blockDim > 1 && ( volume || !device.supportsBCTextureCompression ) )
		return D3DERR_NOTAVAILABLE;

	const bool target = !volume && ColorTarget( info );
	if ( surface && !target )
		return D3DERR_NOTAVAILABLE;

	DWORD supported = 0;
	if ( !surface )
	{
		supported |= D3DUSAGE_QUERY_VERTEXTEXTURE;
		if ( !( Usage & D3DUSAGE_RENDERTARGET ) )
			supported |= D3DUSAGE_DYNAMIC;
		if ( info->mtlSRGB != MTLPixelFormatInvalid )
			supported |= D3DUSAGE_QUERY_SRGBREAD;
		if ( !IsFloat32( info ) || device.supports32BitFloatFiltering )
		{
			supported |= D3DUSAGE_QUERY_FILTER;
			if ( target && !( Usage & D3DUSAGE_RENDERTARGET ) )
				supported |= D3DUSAGE_AUTOGENMIPMAP;
		}
	}
	if ( target )
	{
		supported |= D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING;
		if ( info->mtlSRGB != MTLPixelFormatInvalid )
			supported |= D3DUSAGE_QUERY_SRGBWRITE;
	}

	return ( Usage & ~supported ) ? D3DERR_NOTAVAILABLE : S_OK;
}

UINT IDirect3D9::GetAdapterModeCount( UINT Adapter, D3DFORMAT Format )
{
	if ( Adapter >= GetAdapterCount() || Format != D3DFMT_X8R8G8B8 )
		return 0;
	const int modes = SDL_GetNumDisplayModes( Adapter );
	return MAX( 0, modes );
}

static void SetMode( D3DDISPLAYMODE *out, const SDL_DisplayMode &mode )
{
	out->Width = mode.w;
	out->Height = mode.h;
	out->RefreshRate = mode.refresh_rate;
	out->Format = D3DFMT_X8R8G8B8;
}

HRESULT IDirect3D9::EnumAdapterModes( UINT Adapter, D3DFORMAT Format, UINT Mode, D3DDISPLAYMODE *pMode )
{
	SDL_DisplayMode mode;
	if ( !pMode || Adapter >= GetAdapterCount() || Format != D3DFMT_X8R8G8B8 || SDL_GetDisplayMode( Adapter, Mode, &mode ) != 0 )
		return D3DERR_INVALIDCALL;
	SetMode( pMode, mode );
	return S_OK;
}

HRESULT IDirect3D9::CheckDeviceType( UINT Adapter, D3DDEVTYPE DevType, D3DFORMAT AdapterFormat, D3DFORMAT BackBufferFormat, BOOL bWindowed )
{
	if ( Adapter >= GetAdapterCount() || DevType != D3DDEVTYPE_HAL || AdapterFormat != D3DFMT_X8R8G8B8 )
		return D3DERR_NOTAVAILABLE;
	return BackBufferFormat == D3DFMT_A8R8G8B8 || BackBufferFormat == D3DFMT_X8R8G8B8 ? S_OK : D3DERR_NOTAVAILABLE;
}

HRESULT IDirect3D9::GetAdapterDisplayMode( UINT Adapter, D3DDISPLAYMODE *pMode )
{
	SDL_DisplayMode mode;
	if ( !pMode || Adapter >= GetAdapterCount() || SDL_GetCurrentDisplayMode( Adapter, &mode ) != 0 )
		return D3DERR_INVALIDCALL;
	SetMode( pMode, mode );
	return S_OK;
}

HRESULT IDirect3D9::CheckDepthStencilMatch( UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT AdapterFormat, D3DFORMAT RenderTargetFormat, D3DFORMAT DepthStencilFormat )
{
	if ( CheckDeviceFormat( Adapter, DeviceType, AdapterFormat, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, RenderTargetFormat ) != S_OK )
		return D3DERR_NOTAVAILABLE;
	return CheckDeviceFormat( Adapter, DeviceType, AdapterFormat, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_SURFACE, DepthStencilFormat );
}

HRESULT IDirect3D9::CheckDeviceMultiSampleType( UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT SurfaceFormat, BOOL Windowed, D3DMULTISAMPLE_TYPE MultiSampleType, DWORD *pQualityLevels )
{
	if ( pQualityLevels )
		*pQualityLevels = 0;
	if ( CheckDeviceFormat( Adapter, DeviceType, D3DFMT_X8R8G8B8, 0, D3DRTYPE_SURFACE, SurfaceFormat ) != S_OK )
		return D3DERR_NOTAVAILABLE;

	if ( MultiSampleType != D3DMULTISAMPLE_NONE )
	{
		id<MTLDevice> device = MetalDevice();
		if ( MultiSampleType == D3DMULTISAMPLE_NONMASKABLE || MultiSampleType > D3DMULTISAMPLE_16_SAMPLES ||
			 ![device supportsTextureSampleCount:MultiSampleType] ||
			 ( IsFloat32( MtlGetFormatInfo( SurfaceFormat ) ) && !device.supports32BitMSAA ) )
			return D3DERR_NOTAVAILABLE;
	}
	if ( pQualityLevels )
		*pQualityLevels = 1;
	return S_OK;
}

static ConVar gl_can_query_fast( "gl_can_query_fast", "0" );

HRESULT IDirect3D9::CreateDevice(UINT Adapter,D3DDEVTYPE DeviceType,VD3DHWND hFocusWindow,DWORD BehaviorFlags,D3DPRESENT_PARAMETERS* pPresentationParameters,IDirect3DDevice9** ppReturnedDeviceInterface)
{
	if ( !ppReturnedDeviceInterface || !pPresentationParameters )
		return D3DERR_INVALIDCALL;
	*ppReturnedDeviceInterface = NULL;
	D3DPRESENT_PARAMETERS pp = *pPresentationParameters;
	if ( pp.Windowed && pp.BackBufferFormat == D3DFMT_UNKNOWN )
		pp.BackBufferFormat = D3DFMT_X8R8G8B8;
	if ( CheckDeviceType( Adapter, DeviceType, D3DFMT_X8R8G8B8, pp.BackBufferFormat, pp.Windowed ) != S_OK ||
		 ( pp.EnableAutoDepthStencil && CheckDepthStencilMatch( Adapter, DeviceType, D3DFMT_X8R8G8B8, pp.BackBufferFormat, pp.AutoDepthStencilFormat ) != S_OK ) ||
		 CheckDeviceMultiSampleType( Adapter, DeviceType, pp.BackBufferFormat, pp.Windowed, pp.MultiSampleType, NULL ) != S_OK ||
		 ( pp.EnableAutoDepthStencil && CheckDeviceMultiSampleType( Adapter, DeviceType, pp.AutoDepthStencilFormat, pp.Windowed, pp.MultiSampleType, NULL ) != S_OK ) ||
		 pp.MultiSampleQuality != 0 )
	{
		return D3DERR_NOTAVAILABLE;
	}

	IDirect3DDevice9Params	devparams;
	memset( &devparams, 0, sizeof(devparams) );
	devparams.m_adapter					= Adapter;
	devparams.m_deviceType				= DeviceType;
	devparams.m_focusWindow				= hFocusWindow;
	devparams.m_behaviorFlags			= BehaviorFlags;
	devparams.m_presentationParameters	= pp;

	IDirect3DDevice9 *dev = new IDirect3DDevice9;
	HRESULT result = dev->Create( &devparams );
	if ( result == S_OK )
	{
		*pPresentationParameters = dev->m_params.m_presentationParameters;
		*ppReturnedDeviceInterface = dev;
		gl_can_query_fast.SetValue( 1 );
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
