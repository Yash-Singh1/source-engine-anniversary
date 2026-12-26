//========= Copyright Valve Corporation, All rights reserved. ============//
//                       TOGL CODE LICENSE (interface shape from togl/linuxwin/dxabstract.h)
//
// tometal/dxabstract.h: IDirect3D9 / IDirect3DDevice9 on Metal, for the macOS arm64 port.
//
// The public methods are the ones ToGL's dxabstract.h declares, with the same signatures, so
// materialsystem/shaderapidx9 compiles against this header unchanged (as shaderapimetal). The members
// are different: Metal objects live behind opaque pointers (struct CMtl*), defined only inside
// libtometal's Objective-C++ files, so this header stays plain C++.
//
// The inline setters latch D3D9 state and set dirty bits; everything is turned into Metal state at
// draw time (IDirect3DDevice9::FlushDrawState in tometal/mtldevice.mm).
//
//==================================================================================================
#ifndef TOMETAL_DXABSTRACT_H
#define TOMETAL_DXABSTRACT_H

#include "tier0/platform.h"
#include "tier0/dbg.h"
#include "tier0/threadtools.h"
#include "tier1/utlvector.h"
#include "tier1/interface.h"

#define	IUNKNOWN_ALLOC_SPEW 0

TOGL_INTERFACE void toglGetClientRect( VD3DHWND hWnd, RECT *destRect );
TOGL_INTERFACE void GLMDebugPrintf( const char *pMsg, ... ) FMTFUNCTION( 1, 2 );

// shaderapi reads two fields of ToGL's GL entry-point table (glentrypoints.h): the driver strings
// (SpewDriverInfo) and the driver provider (CHardwareConfig::SupportsBilinearPCFSampling). tometal
// answers them for the Metal device: provider Apple, as with Apple's GL, so shaderapi takes the
// same shadow-filtering path. Same enum values as glentrypoints.h.
enum GLDriverStrings_t
{
	cGLVendorString,
	cGLRendererString,
	cGLVersionString,
	cGLExtensionsString,

	cGLTotalDriverStrings
};

enum GLDriverProvider_t
{
	cGLDriverProviderUnknown,
	cGLDriverProviderNVIDIA,
	cGLDriverProviderAMD,
	cGLDriverProviderIntel,
	cGLDriverProviderIntelOpenSource,
	cGLDriverProviderApple,

	cGLTotalDriverProviders
};

class COpenGLEntryPoints
{
public:
	char *m_pGLDriverStrings[cGLTotalDriverStrings];
	GLDriverProvider_t m_nDriverProvider;
};

extern COpenGLEntryPoints *gGL;
TOGL_INTERFACE COpenGLEntryPoints *ToGLConnectLibraries( CreateInterfaceFn factory );
TOGL_INTERFACE void ToGLDisconnectLibraries();

struct TOGL_CLASS IUnknown
{
	int	m_refcount[2];
	bool m_mark;

	IUnknown()
	{
		m_refcount[0] = 1;
		m_refcount[1] = 0;
		m_mark = false;
	}

	virtual	~IUnknown()
	{
	}

	void AddRef( int which=0, char *comment = NULL )
	{
		Assert( which >= 0 );
		Assert( which < 2 );
		m_refcount[which]++;
	}

	ULONG __stdcall Release( int which=0, char *comment = NULL )
	{
		Assert( which >= 0 );
		Assert( which < 2 );
		m_refcount[which]--;
		if ( (!m_refcount[0]) && (!m_refcount[1]) )
		{
			delete this;
			return 0;
		}
		return m_refcount[0];
	}

	void SetMark( bool markValue, char *comment=NULL )
	{
		m_mark = markValue;
	}
};

// Opaque Metal-side objects (tometal/mtlinternal.h).
struct CMtlTex;
struct CMtlBuffer;
struct CMtlShader;
struct CMtlQuery;
struct CMtlDevice;

// Indices into a material's already loaded static shader sets. The row is
// opaque to shaderapi and only valid for the lifetime of this device.
// Pipeline state available from a material snapshot before it has a render target.
struct MtlSnapshotState
{
	uint16 shadowSamplers = 0;
	uint8 writeMask = 15;
	bool srgb = false, alphaToCoverage = false, alphaTest = false, blend = false;
	uint8 src = 0, dst = 0, op = 0, srcAlpha = 0, dstAlpha = 0, opAlpha = 0;
};

struct MtlPreloadCombo
{
	int vs, ps;
	int row;
	bool tryUncompressed;
};

#define	GLM_SAMPLER_COUNT	16
static const uint D3DVERTEXTEXTURESAMPLER1 = D3DVERTEXTEXTURESAMPLER0 + 1;
static const uint D3DVERTEXTEXTURESAMPLER2 = D3DVERTEXTEXTURESAMPLER0 + 2;
static const uint D3DVERTEXTEXTURESAMPLER3 = D3DVERTEXTEXTURESAMPLER0 + 3;
static const uint kMtlSamplerCount = GLM_SAMPLER_COUNT + 4;
static const D3DBLEND D3DBLEND_INVBLENDFACTOR = (D3DBLEND)15;
static const D3DPRIMITIVETYPE D3DPT_LINESTRIP = (D3DPRIMITIVETYPE)3;
static const D3DPRIMITIVETYPE D3DPT_TRIANGLEFAN = (D3DPRIMITIVETYPE)6;
static const D3DTEXTUREADDRESS D3DTADDRESS_MIRROR = (D3DTEXTUREADDRESS)3;
static const D3DTEXTUREADDRESS D3DTADDRESS_MIRRORONCE = (D3DTEXTUREADDRESS)4;

inline uint MtlSamplerIndex( DWORD stage )
{
	if ( stage < GLM_SAMPLER_COUNT )
		return stage;
	const uint i = stage - D3DVERTEXTEXTURESAMPLER0;
	return i < 4 ? GLM_SAMPLER_COUNT + i : kMtlSamplerCount;
}

// Register files, as ToGL sizes them (glmgr.h kGLMProgramParam*Limit).
#define	kMtlFloat4Limit		256
#define	kMtlBoolLimit		16
#define	kMtlInt4Limit		16

// ------------------------------------------------------------------------------------------------------------------------------ //
// INTERFACES
// ------------------------------------------------------------------------------------------------------------------------------ //

struct TOGL_CLASS IDirect3DResource9 : public IUnknown
{
	IDirect3DDevice9	*m_device;		// parent device
	D3DRESOURCETYPE		m_restype;

	DWORD SetPriority(DWORD PriorityNew);
};

struct TOGL_CLASS IDirect3DBaseTexture9 : public IDirect3DResource9						// "A Texture.."
{
	D3DSURFACE_DESC			m_descZero;			// desc of top level.
	CMtlTex					*m_tex;				// a CMtlTex can represent all forms of tex

	virtual					~IDirect3DBaseTexture9();
	D3DRESOURCETYPE	TOGLMETHODCALLTYPE GetType();
	DWORD TOGLMETHODCALLTYPE GetLevelCount();
	HRESULT TOGLMETHODCALLTYPE GetLevelDesc(UINT Level,D3DSURFACE_DESC *pDesc);
};

struct TOGL_CLASS IDirect3DTexture9 : public IDirect3DBaseTexture9							// "Texture 2D"
{
	IDirect3DSurface9 *m_surfZero;				// surf of top level.
	virtual ~IDirect3DTexture9();
	HRESULT TOGLMETHODCALLTYPE LockRect(UINT Level,D3DLOCKED_RECT* pLockedRect,CONST RECT* pRect,DWORD Flags);
	HRESULT TOGLMETHODCALLTYPE UnlockRect(UINT Level);
	HRESULT TOGLMETHODCALLTYPE GetSurfaceLevel(UINT Level,IDirect3DSurface9** ppSurfaceLevel);
};

struct TOGL_CLASS IDirect3DCubeTexture9 : public IDirect3DBaseTexture9						// "Texture Cube Map"
{
	IDirect3DSurface9		*m_surfZero[6];			// surfs of top level.
	virtual ~IDirect3DCubeTexture9();
	HRESULT LockRect( D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT *lock, const RECT *rect, DWORD flags );
	HRESULT UnlockRect( D3DCUBEMAP_FACES face, UINT level );
	HRESULT TOGLMETHODCALLTYPE GetCubeMapSurface(D3DCUBEMAP_FACES FaceType,UINT Level,IDirect3DSurface9** ppCubeMapSurface);
	HRESULT TOGLMETHODCALLTYPE GetLevelDesc(UINT Level,D3DSURFACE_DESC *pDesc);
};

struct TOGL_CLASS IDirect3DVolumeTexture9 : public IDirect3DBaseTexture9					// "Texture 3D"
{
	IDirect3DSurface9		*m_surfZero;			// surf of top level.
	D3DVOLUME_DESC			m_volDescZero;			// volume desc top level
	virtual ~IDirect3DVolumeTexture9();
	HRESULT TOGLMETHODCALLTYPE LockBox(UINT Level,D3DLOCKED_BOX* pLockedVolume,CONST D3DBOX* pBox,DWORD Flags);
	HRESULT TOGLMETHODCALLTYPE UnlockBox(UINT Level);
	HRESULT	TOGLMETHODCALLTYPE GetLevelDesc( UINT level, D3DVOLUME_DESC *pDesc );
};

// A "D3D surface" is a CMtlTex, a face, and a mip (or a standalone render target / depth buffer / sysmem surface).
struct TOGL_CLASS IDirect3DSurface9 : public IDirect3DResource9
{
	virtual ~IDirect3DSurface9();
	// Borrowed BGRA pixels, valid until the next readback on the device.
	bool ReadColorRect( int x, int y, int width, int height, D3DLOCKED_RECT *out );
	HRESULT TOGLMETHODCALLTYPE LockRect(D3DLOCKED_RECT* pLockedRect,CONST RECT* pRect,DWORD Flags);
	HRESULT TOGLMETHODCALLTYPE UnlockRect();
	HRESULT TOGLMETHODCALLTYPE GetDesc(D3DSURFACE_DESC *pDesc);

	D3DSURFACE_DESC			m_desc;
	CMtlTex					*m_tex;
	int						m_face;
	int						m_mip;
};

struct TOGL_CLASS IDirect3D9 : public IUnknown
{
	virtual	~IDirect3D9();

	UINT	TOGLMETHODCALLTYPE GetAdapterCount();

	HRESULT TOGLMETHODCALLTYPE GetDeviceCaps				(UINT Adapter,D3DDEVTYPE DeviceType,D3DCAPS9* pCaps);
	HRESULT TOGLMETHODCALLTYPE GetAdapterIdentifier			(UINT Adapter,DWORD Flags,D3DADAPTER_IDENTIFIER9* pIdentifier);
	HRESULT TOGLMETHODCALLTYPE CheckDeviceFormat			(UINT Adapter,D3DDEVTYPE DeviceType,D3DFORMAT AdapterFormat,DWORD Usage,D3DRESOURCETYPE RType,D3DFORMAT CheckFormat);
	UINT	TOGLMETHODCALLTYPE GetAdapterModeCount			(UINT Adapter,D3DFORMAT Format);
	HRESULT TOGLMETHODCALLTYPE EnumAdapterModes				(UINT Adapter,D3DFORMAT Format,UINT Mode,D3DDISPLAYMODE* pMode);
	HRESULT TOGLMETHODCALLTYPE CheckDeviceType				(UINT Adapter,D3DDEVTYPE DevType,D3DFORMAT AdapterFormat,D3DFORMAT BackBufferFormat,BOOL bWindowed);
	HRESULT TOGLMETHODCALLTYPE GetAdapterDisplayMode		(UINT Adapter,D3DDISPLAYMODE* pMode);
	HRESULT TOGLMETHODCALLTYPE CheckDepthStencilMatch		(UINT Adapter,D3DDEVTYPE DeviceType,D3DFORMAT AdapterFormat,D3DFORMAT RenderTargetFormat,D3DFORMAT DepthStencilFormat);
	HRESULT TOGLMETHODCALLTYPE CheckDeviceMultiSampleType	(UINT Adapter,D3DDEVTYPE DeviceType,D3DFORMAT SurfaceFormat,BOOL Windowed,D3DMULTISAMPLE_TYPE MultiSampleType,DWORD* pQualityLevels);

	HRESULT TOGLMETHODCALLTYPE CreateDevice					(UINT Adapter,D3DDEVTYPE DeviceType,VD3DHWND hFocusWindow,DWORD BehaviorFlags,D3DPRESENT_PARAMETERS* pPresentationParameters,IDirect3DDevice9** ppReturnedDeviceInterface);
};

struct TOGL_CLASS IDirect3DVertexDeclaration9 : public IUnknown
{
	IDirect3DDevice9		*m_device;
	uint					m_elemCount;
	D3DVERTEXELEMENT9		m_elements[ MAX_D3DVERTEXELEMENTS ];

	// (usage << 4 | usage index) -> element index + 1 (0 = not in this decl)
	uint8					m_VertexAttribDescToStreamIndex[256];
	uint32					m_nHash;			// layout identity for pipeline keys

	virtual					~IDirect3DVertexDeclaration9();
};

struct TOGL_CLASS IDirect3DQuery9 : public IDirect3DResource9	//was IUnknown
{
	D3DQUERYTYPE			m_type;		// D3DQUERYTYPE_OCCLUSION or D3DQUERYTYPE_EVENT
	CMtlQuery				*m_query;

	virtual					~IDirect3DQuery9();

	HRESULT					Issue(DWORD dwIssueFlags);
	HRESULT					GetData(void* pData,DWORD dwSize,DWORD dwGetDataFlags);
};

struct TOGL_CLASS IDirect3DVertexBuffer9 : public IDirect3DResource9	//was IUnknown
{
	CMtlBuffer				*m_vtxBuffer;
	D3DVERTEXBUFFER_DESC	m_vtxDesc;		// to satisfy GetDesc

	virtual					~IDirect3DVertexBuffer9();
	HRESULT					Lock(UINT OffsetToLock,UINT SizeToLock,void** ppbData,DWORD Flags);
	HRESULT					Unlock();
	void					UnlockActualSize( uint nActualSize, const void *pActualData = NULL );
};

struct TOGL_CLASS IDirect3DIndexBuffer9 : public IDirect3DResource9	//was IUnknown
{
	CMtlBuffer				*m_idxBuffer;
	D3DINDEXBUFFER_DESC		m_idxDesc;		// to satisfy GetDesc

	virtual					~IDirect3DIndexBuffer9();

	HRESULT					Lock(UINT OffsetToLock,UINT SizeToLock,void** ppbData,DWORD Flags);
	HRESULT					Unlock();
	void					UnlockActualSize( uint nActualSize, const void *pActualData = NULL );

	HRESULT					GetDesc(D3DINDEXBUFFER_DESC *pDesc);
};

// A shader family member (tometal/DESIGN.md): its combo's values, which its draws give the family program in the
// state buffer (g_FamilyCombo c<reg>.. as fc[], bool b0..15, int i0..15), and its combo's constant count and samplers.
struct MtlFamilyValues
{
	bool					member = false;
	uint8					reg = 0, regs = 0;		// g_FamilyCombo: c<reg> .. c<reg + regs - 1>
	int						staticIndex = 0, dynamicIndex = 0;
	uint64					originalKey = 0;		// combo's identity in recorded pair lists
	uint16					highWater = 0;			// the float constants its combo's own shader reads (ToGL's count)
	uint16					boolMask = 0, bools = 0;	// the bool registers the family sets, and their values
	uint16					intMask = 0;			// the int registers the family sets
	uint16					own = 0;				// index of the specialised pipeline values (MtlFamilyOwnId), 0: not drawn yet
	uint8					colorOutputs = 0;		// PS: the colour outputs its combo's own shader writes (bit n: oC<n>)
	uint8					ints[16] = {};			// and their values (.x, a loop count)
	uint					samplerMask = 0;
	float					consts[8][4] = {};
};

struct TOGL_CLASS IDirect3DPixelShader9 : public IDirect3DResource9	//was IUnknown
{
	CMtlShader				*m_shader;
	MtlFamilyValues			m_family;
	uint					m_pixHighWater;		// count of active constant slots referenced by shader.
	uint					m_pixSamplerMask;	// (1<<n) mask of samplers referenced by this pixel shader
	uint					m_pixSamplerTypes;  // SAMPLER_TYPE_2D, etc.
	uint					m_pixFragDataMask;  // (1<<n) mask of gl_FragData[n] referenced by this pixel shader

	virtual					~IDirect3DPixelShader9();
};

struct TOGL_CLASS IDirect3DVertexShader9 : public IDirect3DResource9	//was IUnknown
{
	CMtlShader				*m_shader;
	MtlFamilyValues			m_family;
	uint					m_vtxHighWater;		// count of active constant slots referenced by shader.
	uint					m_vtxHighWaterBone;
	unsigned char			m_vtxAttribMap[16];	// high nibble is usage, low nibble is usageindex, array position is attrib number
	uint					m_maxVertexAttrs;

	virtual					~IDirect3DVertexShader9();
};

typedef class CUtlMemory<D3DMATRIX> CD3DMATRIXAllocator;
typedef class CUtlVector<D3DMATRIX, CD3DMATRIXAllocator> CD3DMATRIXStack;

struct TOGL_CLASS ID3DXMatrixStack //: public IUnknown
{
	int	m_refcount[2];
	bool m_mark;
	CD3DMATRIXStack	m_stack;
	int						m_stackTop;	// top of stack is at the highest index, this is that index.  push increases, pop decreases.

	ID3DXMatrixStack();
	void  AddRef( int which=0, char *comment = NULL );
	ULONG Release( int which=0, char *comment = NULL );

	HRESULT	Create( void );

	D3DXMATRIX* GetTop();
	void Push();
	void Pop();
	void LoadIdentity();
	void LoadMatrix( const D3DXMATRIX *pMat );
	void MultMatrix( const D3DXMATRIX *pMat );
	void MultMatrixLocal( const D3DXMATRIX *pMat );
	HRESULT ScaleLocal(FLOAT x, FLOAT y, FLOAT z);
	HRESULT RotateAxisLocal(CONST D3DXVECTOR3* pV, FLOAT Angle);
	HRESULT TranslateLocal(FLOAT x, FLOAT y, FLOAT z);
};

typedef ID3DXMatrixStack* LPD3DXMATRIXSTACK;

// Dirty bits latched by the inline setters and consumed at draw time.
enum EMtlDirty
{
	kMtlDirtyPipeline		= 1 << 0,		// blend, write mask, alpha test/a2c, sRGB write, shaders
	kMtlDirtyDepthStencil	= 1 << 1,
	kMtlDirtyRaster			= 1 << 2,		// cull, fill mode, depth bias
	kMtlDirtyStencilRef		= 1 << 3,
	kMtlDirtyBlendColor		= 1 << 4,
	kMtlDirtyViewport		= 1 << 5,
	kMtlDirtyScissor		= 1 << 6,
	kMtlDirtyVSConst		= 1 << 7,
	kMtlDirtyPSConst		= 1 << 8,
	kMtlDirtyVertexBuffers	= 1 << 9,
	kMtlDirtyVSState		= 1 << 10,		// MtlVSState: clip planes, bool/int registers, the vertex input
	kMtlDirtyPSState		= 1 << 11,		// MtlPSState: alpha test, blend, the render targets' formats, bool/int registers
	kMtlDirtyAll			= 0xFFF
};

#define	kMtlRenderStateCount	256

struct TOGL_CLASS IDirect3DDevice9 : public IUnknown
{
	friend struct IDirect3DBaseTexture9;
	friend struct IDirect3DTexture9;
	friend struct IDirect3DCubeTexture9;
	friend struct IDirect3DVolumeTexture9;
	friend struct IDirect3DSurface9;
	friend struct IDirect3DVertexBuffer9;
	friend struct IDirect3DIndexBuffer9;
	friend struct IDirect3DPixelShader9;
	friend struct IDirect3DVertexShader9;
	friend struct IDirect3DQuery9;
	friend struct IDirect3DVertexDeclaration9;
	friend struct CMtlDevice;

	IDirect3DDevice9();
	virtual	~IDirect3DDevice9();

	// Create call invoked from IDirect3D9
	HRESULT	TOGLMETHODCALLTYPE Create( IDirect3DDevice9Params *params );

	//
	// Basics
	//
	HRESULT TOGLMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* pPresentationParameters);
	HRESULT TOGLMETHODCALLTYPE SetViewport(CONST D3DVIEWPORT9* pViewport);
	HRESULT TOGLMETHODCALLTYPE GetViewport(D3DVIEWPORT9* pViewport);
	HRESULT TOGLMETHODCALLTYPE BeginScene();
	HRESULT TOGLMETHODCALLTYPE Clear(DWORD Count,CONST D3DRECT* pRects,DWORD Flags,D3DCOLOR Color,float Z,DWORD Stencil);
	HRESULT TOGLMETHODCALLTYPE EndScene();
	HRESULT TOGLMETHODCALLTYPE Present(CONST RECT* pSourceRect,CONST RECT* pDestRect,VD3DHWND hDestWindowOverride,CONST RGNDATA* pDirtyRegion);

	// textures
	HRESULT TOGLMETHODCALLTYPE CreateTexture(UINT Width,UINT Height,UINT Levels,DWORD Usage,D3DFORMAT Format,D3DPOOL Pool,IDirect3DTexture9** ppTexture,VD3DHANDLE* pSharedHandle, char *debugLabel=NULL);
	HRESULT TOGLMETHODCALLTYPE CreateCubeTexture(UINT EdgeLength,UINT Levels,DWORD Usage,D3DFORMAT Format,D3DPOOL Pool,IDirect3DCubeTexture9** ppCubeTexture,VD3DHANDLE* pSharedHandle, char *debugLabel=NULL);
	HRESULT TOGLMETHODCALLTYPE CreateVolumeTexture(UINT Width,UINT Height,UINT Depth,UINT Levels,DWORD Usage,D3DFORMAT Format,D3DPOOL Pool,IDirect3DVolumeTexture9** ppVolumeTexture,VD3DHANDLE* pSharedHandle, char *debugLabel=NULL);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetTexture(DWORD Stage,IDirect3DBaseTexture9* pTexture);
	HRESULT TOGLMETHODCALLTYPE SetTextureNonInline(DWORD Stage,IDirect3DBaseTexture9* pTexture);

	HRESULT TOGLMETHODCALLTYPE GetTexture(DWORD Stage,IDirect3DBaseTexture9** ppTexture);

	// render targets, color and depthstencil, surfaces, blit
	HRESULT TOGLMETHODCALLTYPE CreateRenderTarget(UINT Width,UINT Height,D3DFORMAT Format,D3DMULTISAMPLE_TYPE MultiSample,DWORD MultisampleQuality,BOOL Lockable,IDirect3DSurface9** ppSurface,VD3DHANDLE* pSharedHandle, char *debugLabel=NULL);
	HRESULT TOGLMETHODCALLTYPE SetRenderTarget(DWORD RenderTargetIndex,IDirect3DSurface9* pRenderTarget);
	HRESULT TOGLMETHODCALLTYPE GetRenderTarget(DWORD RenderTargetIndex,IDirect3DSurface9** ppRenderTarget);

	HRESULT TOGLMETHODCALLTYPE CreateOffscreenPlainSurface(UINT Width,UINT Height,D3DFORMAT Format,D3DPOOL Pool,IDirect3DSurface9** ppSurface,VD3DHANDLE* pSharedHandle);

	HRESULT TOGLMETHODCALLTYPE CreateDepthStencilSurface(UINT Width,UINT Height,D3DFORMAT Format,D3DMULTISAMPLE_TYPE MultiSample,DWORD MultisampleQuality,BOOL Discard,IDirect3DSurface9** ppSurface,VD3DHANDLE* pSharedHandle);
	HRESULT TOGLMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* pNewZStencil);
	HRESULT TOGLMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** ppZStencilSurface);

	HRESULT UpdateSurface( IDirect3DSurface9 *src, const RECT *rect, IDirect3DSurface9 *dst, const POINT *point );
	HRESULT UpdateTexture( IDirect3DBaseTexture9 *src, IDirect3DBaseTexture9 *dst );
	HRESULT TOGLMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* pRenderTarget,IDirect3DSurface9* pDestSurface);
	HRESULT TOGLMETHODCALLTYPE GetFrontBufferData(UINT iSwapChain,IDirect3DSurface9* pDestSurface);
	HRESULT TOGLMETHODCALLTYPE StretchRect(IDirect3DSurface9* pSourceSurface,CONST RECT* pSourceRect,IDirect3DSurface9* pDestSurface,CONST RECT* pDestRect,D3DTEXTUREFILTERTYPE Filter);

	// pixel shaders
	HRESULT TOGLMETHODCALLTYPE CreatePixelShader(CONST DWORD* pFunction,IDirect3DPixelShader9** ppShader, const char *pShaderName, char *debugLabel = NULL, const uint32 *pCentroidMask = NULL );

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* pShader);
	HRESULT TOGLMETHODCALLTYPE SetPixelShaderNonInline(IDirect3DPixelShader9* pShader);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetPixelShaderConstantF(UINT StartRegister,CONST float* pConstantData,UINT Vector4fCount);
	HRESULT TOGLMETHODCALLTYPE SetPixelShaderConstantFNonInline(UINT StartRegister,CONST float* pConstantData,UINT Vector4fCount);

	HRESULT TOGLMETHODCALLTYPE SetPixelShaderConstantB(UINT StartRegister,CONST BOOL* pConstantData,UINT  BoolCount);
	HRESULT TOGLMETHODCALLTYPE SetPixelShaderConstantI(UINT StartRegister,CONST int* pConstantData,UINT Vector4iCount);

	// vertex shaders
	HRESULT TOGLMETHODCALLTYPE CreateVertexShader(CONST DWORD* pFunction,IDirect3DVertexShader9** ppShader, const char *pShaderName, char *debugLabel = NULL);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* pShader);
	HRESULT TOGLMETHODCALLTYPE SetVertexShaderNonInline(IDirect3DVertexShader9* pShader);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetVertexShaderConstantF(UINT StartRegister,CONST float* pConstantData,UINT Vector4fCount);
	HRESULT TOGLMETHODCALLTYPE SetVertexShaderConstantFNonInline(UINT StartRegister,CONST float* pConstantData,UINT Vector4fCount);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetVertexShaderConstantB(UINT StartRegister,CONST BOOL* pConstantData,UINT  BoolCount);
	HRESULT TOGLMETHODCALLTYPE SetVertexShaderConstantBNonInline(UINT StartRegister,CONST BOOL* pConstantData,UINT  BoolCount);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetVertexShaderConstantI(UINT StartRegister,CONST int* pConstantData,UINT Vector4iCount);
	HRESULT TOGLMETHODCALLTYPE SetVertexShaderConstantINonInline(UINT StartRegister,CONST int* pConstantData,UINT Vector4iCount);

	void SelectShaderPairs( const char *map );
	int FamilyProgramCount( const char *name, bool vertex, int staticIndex ) const;
	void WarmProgramPair( IDirect3DVertexShader9 *vs, IDirect3DPixelShader9 *ps, const MtlSnapshotState &state );
	// Fills matches and returns whether to try a default permutation on a miss.
	bool QueryShaderPair( const char *vsName, int vsStatic, const char *psName, int psStatic, CUtlVector<MtlPreloadCombo> &matches );
	bool CanPredictShaderPair();
	bool WarmShaderPair( IDirect3DVertexShader9 *vs, IDirect3DPixelShader9 *ps, int row, bool srgb, IDirect3DVertexShader9 *uncompressed = nullptr );
	void WaitPipelinesAhead( const char *pWhy );
	HRESULT TOGLMETHODCALLTYPE LinkShaderPair( IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps );
	HRESULT TOGLMETHODCALLTYPE ValidateShaderPair( IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps );

	// vertex buffers
	HRESULT TOGLMETHODCALLTYPE CreateVertexDeclaration(CONST D3DVERTEXELEMENT9* pVertexElements,IDirect3DVertexDeclaration9** ppDecl);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* pDecl);
	HRESULT TOGLMETHODCALLTYPE SetVertexDeclarationNonInline(IDirect3DVertexDeclaration9* pDecl);

	HRESULT TOGLMETHODCALLTYPE SetFVF(DWORD FVF);		// we might not be using these ?
	HRESULT TOGLMETHODCALLTYPE GetFVF(DWORD* pFVF);

	HRESULT CreateVertexBuffer(UINT Length,DWORD Usage,DWORD FVF,D3DPOOL Pool,IDirect3DVertexBuffer9** ppVertexBuffer,VD3DHANDLE* pSharedHandle);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetStreamSource(UINT StreamNumber,IDirect3DVertexBuffer9* pStreamData,UINT OffsetInBytes,UINT Stride);
	HRESULT SetStreamSourceNonInline(UINT StreamNumber,IDirect3DVertexBuffer9* pStreamData,UINT OffsetInBytes,UINT Stride);

	// index buffers
	HRESULT TOGLMETHODCALLTYPE CreateIndexBuffer(UINT Length,DWORD Usage,D3DFORMAT Format,D3DPOOL Pool,IDirect3DIndexBuffer9** ppIndexBuffer,VD3DHANDLE* pSharedHandle);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* pIndexData);
	HRESULT TOGLMETHODCALLTYPE SetIndicesNonInline(IDirect3DIndexBuffer9* pIndexData);

	// State management.
	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetRenderStateInline(D3DRENDERSTATETYPE State,DWORD Value);
	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetRenderStateConstInline(D3DRENDERSTATETYPE State,DWORD Value);
	HRESULT TOGLMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE State,DWORD Value);

	FORCEINLINE HRESULT TOGLMETHODCALLTYPE SetSamplerState(DWORD Sampler,D3DSAMPLERSTATETYPE Type,DWORD Value);
	HRESULT TOGLMETHODCALLTYPE SetSamplerStateNonInline(DWORD Sampler,D3DSAMPLERSTATETYPE Type,DWORD Value);

	FORCEINLINE void TOGLMETHODCALLTYPE SetSamplerStates(DWORD Sampler, DWORD AddressU, DWORD AddressV, DWORD AddressW, DWORD MinFilter, DWORD MagFilter, DWORD MipFilter, DWORD MinLod, float LodBias );
	void TOGLMETHODCALLTYPE SetSamplerStatesNonInline(DWORD Sampler, DWORD AddressU, DWORD AddressV, DWORD AddressW, DWORD MinFilter, DWORD MagFilter, DWORD MipFilter, DWORD MinLod, float LodBias );

	// Draw.
	HRESULT Draw( D3DPRIMITIVETYPE type, UINT first, UINT count, bool indexed, INT baseVertex );
	HRESULT TOGLMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE PrimitiveType,UINT StartVertex,UINT PrimitiveCount);
	HRESULT TOGLMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE PrimitiveType,INT BaseVertexIndex,UINT MinVertexIndex,UINT NumVertices,UINT startIndex,UINT primCount);
	HRESULT TOGLMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType,UINT MinVertexIndex,UINT NumVertices,UINT PrimitiveCount,CONST void* pIndexData,D3DFORMAT IndexDataFormat,CONST void* pVertexStreamZeroData,UINT VertexStreamZeroStride);
	HRESULT TOGLMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType,UINT PrimitiveCount,CONST void *pVertexStreamZeroData,UINT VertexStreamZeroStride);

	// misc
	BOOL TOGLMETHODCALLTYPE ShowCursor(BOOL bShow);
	HRESULT TOGLMETHODCALLTYPE ValidateDevice(DWORD* pNumPasses);
	HRESULT TOGLMETHODCALLTYPE SetMaterial(CONST D3DMATERIAL9* pMaterial);
	HRESULT TOGLMETHODCALLTYPE LightEnable(DWORD Index,BOOL Enable);
	HRESULT GetScissorRect( RECT *rect );
	HRESULT TOGLMETHODCALLTYPE SetScissorRect(CONST RECT* pRect);
	HRESULT TOGLMETHODCALLTYPE CreateQuery(D3DQUERYTYPE Type,IDirect3DQuery9** ppQuery);
	HRESULT TOGLMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* pCaps);
	HRESULT TOGLMETHODCALLTYPE TestCooperativeLevel();
	HRESULT TOGLMETHODCALLTYPE EvictManagedResources();
	HRESULT TOGLMETHODCALLTYPE SetLight(DWORD Index,CONST D3DLIGHT9*);
	void GetGammaRamp( UINT swapChain, D3DGAMMARAMP *ramp );
	void TOGLMETHODCALLTYPE SetGammaRamp(UINT iSwapChain,DWORD Flags,CONST D3DGAMMARAMP* pRamp);

	void TOGLMETHODCALLTYPE SaveGLState();
	void TOGLMETHODCALLTYPE RestoreGLState();

	HRESULT TOGLMETHODCALLTYPE SetClipPlane(DWORD Index,CONST float* pPlane);

	// fixed function: accepted and ignored, as in ToGL
	HRESULT TOGLMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE State,CONST D3DMATRIX* pMatrix);
	HRESULT TOGLMETHODCALLTYPE SetTextureStageState(DWORD Stage,D3DTEXTURESTAGESTATETYPE Type,DWORD Value);

	void TOGLMETHODCALLTYPE AcquireThreadOwnership( );
	void TOGLMETHODCALLTYPE ReleaseThreadOwnership( );
	inline DWORD TOGLMETHODCALLTYPE GetCurrentOwnerThreadId() const { return m_nCurOwnerThreadId; }

	FORCEINLINE void TOGLMETHODCALLTYPE SetMaxUsedVertexShaderConstantsHint( uint nMaxReg );
	void TOGLMETHODCALLTYPE SetMaxUsedVertexShaderConstantsHintNonInline( uint nMaxReg );

	void DumpStatsToConsole( const CCommand *pArgs );

	// tometal internals that the resource types call back into
	CMtlDevice *Mtl() const { return m_mtl; }

private:
	IDirect3DDevice9( const IDirect3DDevice9& );
	IDirect3DDevice9& operator= ( const IDirect3DDevice9& );

	void ReleasedTexture( IDirect3DBaseTexture9 *baseTex );
	void ReleasedSurface( IDirect3DSurface9 *surface );
	void ReleasedPixelShader( IDirect3DPixelShader9 *pixelShader );
	void ReleasedVertexShader( IDirect3DVertexShader9 *vertexShader );
	void ReleasedVertexBuffer( IDirect3DVertexBuffer9 *vertexBuffer );
	void ReleasedIndexBuffer( IDirect3DIndexBuffer9 *indexBuffer );
	void ReleasedVertexDeclaration( IDirect3DVertexDeclaration9 *pDecl );
	void ReleasedQuery( IDirect3DQuery9 *query );

	FORCEINLINE void MarkRenderStateDirty( D3DRENDERSTATETYPE State );

public:
	IDirect3DDevice9Params		m_params;						// mirror of the creation inputs

	// ---- D3D9 state, latched; read by tometal at draw time ----
	DWORD						m_nCurOwnerThreadId;
	uint32						m_nDirty;						// EMtlDirty
	uint32						m_nDirtyTextures;				// (1<<stage)
	uint32						m_nDirtySamplers;				// (1<<stage)

	IDirect3DSurface9			*m_pRenderTargets[4];
	IDirect3DSurface9			*m_pDepthStencil;
	IDirect3DSurface9			*m_pDefaultColorSurface;
	IDirect3DSurface9			*m_pDefaultDepthStencilSurface;
	bool						m_bRenderTargetsDirty;

	IDirect3DVertexDeclaration9	*m_pVertDecl;
	D3DStreamDesc				m_streams[ D3D_MAX_STREAMS ];
	D3DIndexDesc				m_indices;

	IDirect3DVertexShader9		*m_vertexShader;
	IDirect3DPixelShader9		*m_pixelShader;

	IDirect3DBaseTexture9		*m_textures[kMtlSamplerCount];

	DWORD						m_renderStates[kMtlRenderStateCount];
	DWORD						m_samplerStates[kMtlSamplerCount][D3DSAMP_SHADOWFILTER + 1];

	float						m_vsFloat[kMtlFloat4Limit][4];
	int							m_vsBool[kMtlBoolLimit];
	int							m_vsInt[kMtlInt4Limit][4];
	float						m_psFloat[kMtlFloat4Limit][4];
	int							m_psBool[kMtlBoolLimit];
	int							m_psInt[kMtlInt4Limit][4];
	uint						m_nMaxUsedVSConstantsHint;

	D3DVIEWPORT9				m_viewport;
	RECT						m_scissorRect;
	float						m_clipPlanes[6][4];

	CMtlDevice					*m_mtl;
};

FORCEINLINE void IDirect3DDevice9::MarkRenderStateDirty( D3DRENDERSTATETYPE State )
{
	switch ( State )
	{
		case D3DRS_ZENABLE:
		case D3DRS_ZWRITEENABLE:
		case D3DRS_ZFUNC:
		case D3DRS_STENCILENABLE:
		case D3DRS_STENCILFAIL:
		case D3DRS_STENCILZFAIL:
		case D3DRS_STENCILPASS:
		case D3DRS_STENCILFUNC:
		case D3DRS_STENCILMASK:
		case D3DRS_STENCILWRITEMASK:
		case D3DRS_TWOSIDEDSTENCILMODE:
		case D3DRS_CCW_STENCILFAIL:
		case D3DRS_CCW_STENCILZFAIL:
		case D3DRS_CCW_STENCILPASS:
		case D3DRS_CCW_STENCILFUNC:
			m_nDirty |= kMtlDirtyDepthStencil;
			break;
		case D3DRS_STENCILREF:
			m_nDirty |= kMtlDirtyStencilRef;
			break;
		case D3DRS_COLORWRITEENABLE:
		case D3DRS_COLORWRITEENABLE1:
		case D3DRS_COLORWRITEENABLE2:
		case D3DRS_COLORWRITEENABLE3:
		case D3DRS_ALPHABLENDENABLE:
		case D3DRS_BLENDOP:
		case D3DRS_SRCBLEND:
		case D3DRS_DESTBLEND:
		case D3DRS_SEPARATEALPHABLENDENABLE:
		case D3DRS_SRCBLENDALPHA:
		case D3DRS_DESTBLENDALPHA:
		case D3DRS_BLENDOPALPHA:
		case D3DRS_SRGBWRITEENABLE:
		case D3DRS_ADAPTIVETESS_Y:		// ToGL's alpha-to-coverage switch
		case D3DRS_ALPHATESTENABLE:
		case D3DRS_ALPHAFUNC:
			// The kind of draw picks the pipeline's output mode; the values are in the per-draw state block.
			m_nDirty |= kMtlDirtyPipeline | kMtlDirtyPSState;
			break;
		case D3DRS_ALPHAREF:
			m_nDirty |= kMtlDirtyPSState;
			break;
		case D3DRS_CLIPPLANEENABLE:
			m_nDirty |= kMtlDirtyVSState;
			break;
		case D3DRS_CULLMODE:
		case D3DRS_FILLMODE:
		case D3DRS_DEPTHBIAS:
		case D3DRS_SLOPESCALEDEPTHBIAS:
			m_nDirty |= kMtlDirtyRaster;
			break;
		case D3DRS_SCISSORTESTENABLE:
			m_nDirty |= kMtlDirtyScissor;
			break;
		case D3DRS_BLENDFACTOR:
			m_nDirty |= kMtlDirtyBlendColor | kMtlDirtyPSState;
			break;
		default:
			break;
	}
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetRenderStateInline( D3DRENDERSTATETYPE State, DWORD Value )
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	if ( (uint)State >= kMtlRenderStateCount )
		return SetRenderState( State, Value );
	if ( m_renderStates[State] != Value )
	{
		m_renderStates[State] = Value;
		MarkRenderStateDirty( State );
		if ( State == D3DRS_SRGBWRITEENABLE )
			m_bRenderTargetsDirty = true;
	}
	return S_OK;
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetRenderStateConstInline( D3DRENDERSTATETYPE State, DWORD Value )
{
	return SetRenderStateInline( State, Value );
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetSamplerState( DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value )
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	Sampler = MtlSamplerIndex( Sampler );
	if ( Sampler >= kMtlSamplerCount || (uint)Type > D3DSAMP_SHADOWFILTER )
		return D3DERR_INVALIDCALL;
	if ( m_samplerStates[Sampler][Type] != Value )
	{
		m_samplerStates[Sampler][Type] = Value;
		m_nDirtySamplers |= 1u << Sampler;
		if ( Type == D3DSAMP_SRGBTEXTURE )
			m_nDirtyTextures |= 1u << Sampler;		// selects the sRGB view of the texture
	}
	return S_OK;
}

FORCEINLINE void TOGLMETHODCALLTYPE IDirect3DDevice9::SetSamplerStates(
	DWORD Sampler, DWORD AddressU, DWORD AddressV, DWORD AddressW,
	DWORD MinFilter, DWORD MagFilter, DWORD MipFilter, DWORD MinLod,
	float LodBias)
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	Sampler = MtlSamplerIndex( Sampler );
	if ( Sampler >= kMtlSamplerCount )
		return;
	DWORD *s = m_samplerStates[Sampler];
	s[D3DSAMP_ADDRESSU] = AddressU;
	s[D3DSAMP_ADDRESSV] = AddressV;
	s[D3DSAMP_ADDRESSW] = AddressW;
	s[D3DSAMP_MINFILTER] = MinFilter;
	s[D3DSAMP_MAGFILTER] = MagFilter;
	s[D3DSAMP_MIPFILTER] = MipFilter;
	s[D3DSAMP_MAXMIPLEVEL] = MinLod;
	memcpy( &s[D3DSAMP_MIPMAPLODBIAS], &LodBias, sizeof( LodBias ) );
	m_nDirtySamplers |= 1u << Sampler;
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetTexture(DWORD Stage,IDirect3DBaseTexture9* pTexture)
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	Stage = MtlSamplerIndex( Stage );
	if ( Stage >= kMtlSamplerCount )
		return D3DERR_INVALIDCALL;
	if ( m_textures[Stage] != pTexture )
	{
		m_textures[Stage] = pTexture;
		m_nDirtyTextures |= 1u << Stage;
	}
	return S_OK;
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetIndices(IDirect3DIndexBuffer9* pIndexData)
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	m_indices.m_idxBuffer = pIndexData;
	return S_OK;
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetStreamSource(UINT StreamNumber,IDirect3DVertexBuffer9* pStreamData,UINT OffsetInBytes,UINT Stride)
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	if ( StreamNumber >= D3D_MAX_STREAMS || ( pStreamData &&
		( OffsetInBytes >= pStreamData->m_vtxDesc.Size || ( OffsetInBytes & 3 ) || ( Stride & 3 ) ) ) )
		return D3DERR_INVALIDCALL;
	if ( !pStreamData )
	{
		OffsetInBytes = 0;
		Stride = 0;
	}
	D3DStreamDesc &s = m_streams[ StreamNumber ];
	s.m_vtxBuffer = pStreamData;
	s.m_offset = OffsetInBytes;
	s.m_stride = Stride;
	m_nDirty |= kMtlDirtyVertexBuffers;
	return S_OK;
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetVertexShaderConstantF(UINT StartRegister,CONST float* pConstantData,UINT Vector4fCount)	// groups of 4 floats!
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	if ( !pConstantData || StartRegister >= kMtlFloat4Limit || Vector4fCount > kMtlFloat4Limit - StartRegister )
		return D3DERR_INVALIDCALL;
	memcpy( m_vsFloat[StartRegister], pConstantData, Vector4fCount * 4 * sizeof( float ) );
	m_nDirty |= kMtlDirtyVSConst;
	return S_OK;
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetVertexShaderConstantB(UINT StartRegister,CONST BOOL* pConstantData,UINT  BoolCount)
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	if ( !pConstantData || StartRegister >= kMtlBoolLimit || BoolCount > kMtlBoolLimit - StartRegister )
		return D3DERR_INVALIDCALL;
	memcpy( &m_vsBool[StartRegister], pConstantData, BoolCount * sizeof( int ) );
	m_nDirty |= kMtlDirtyVSState;
	return S_OK;
}

FORCEINLINE HRESULT IDirect3DDevice9::SetVertexShaderConstantI(UINT StartRegister,CONST int* pConstantData,UINT Vector4iCount)		// groups of 4 ints!
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	if ( !pConstantData || StartRegister >= kMtlInt4Limit || Vector4iCount > kMtlInt4Limit - StartRegister )
		return D3DERR_INVALIDCALL;
	memcpy( m_vsInt[StartRegister], pConstantData, Vector4iCount * 4 * sizeof( int ) );
	m_nDirty |= kMtlDirtyVSState;
	return S_OK;
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetPixelShaderConstantF(UINT StartRegister,CONST float* pConstantData,UINT Vector4fCount)
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	if ( !pConstantData || StartRegister >= kMtlFloat4Limit || Vector4fCount > kMtlFloat4Limit - StartRegister )
		return D3DERR_INVALIDCALL;
	memcpy( m_psFloat[StartRegister], pConstantData, Vector4fCount * 4 * sizeof( float ) );
	m_nDirty |= kMtlDirtyPSConst;
	return S_OK;
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetVertexShader(IDirect3DVertexShader9* pShader)
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	if ( m_vertexShader != pShader )
	{
		if ( ( m_vertexShader && m_vertexShader->m_family.member ) || ( pShader && pShader->m_family.member ) )
			m_nDirty |= kMtlDirtyVSState;
		m_vertexShader = pShader;
		m_nDirtyTextures |= 0xF0000;
		m_nDirtySamplers |= 0xF0000;
		m_nDirty |= kMtlDirtyPipeline | kMtlDirtyVSConst;
	}
	return S_OK;
}

FORCEINLINE HRESULT TOGLMETHODCALLTYPE IDirect3DDevice9::SetPixelShader(IDirect3DPixelShader9* pShader)
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	// Two members of one program may sample different textures. Compare the
	// handles so depth classification and feedback checks see every new binding.
	if ( m_pixelShader != pShader )
	{
		if ( ( m_pixelShader && m_pixelShader->m_family.member ) || ( pShader && pShader->m_family.member ) )
			m_nDirty |= kMtlDirtyPSState;
		m_pixelShader = pShader;
		m_nDirty |= kMtlDirtyPipeline | kMtlDirtyPSConst;
		m_nDirtyTextures = ~0u;
		m_nDirtySamplers = ~0u;
	}
	return S_OK;
}

FORCEINLINE HRESULT IDirect3DDevice9::SetVertexDeclaration(IDirect3DVertexDeclaration9* pDecl)
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	if ( m_pVertDecl != pDecl )
	{
		m_pVertDecl = pDecl;
		m_nDirty |= kMtlDirtyVertexBuffers;
	}
	return S_OK;
}

FORCEINLINE void IDirect3DDevice9::SetMaxUsedVertexShaderConstantsHint( uint nMaxReg )
{
	Assert( GetCurrentOwnerThreadId() == ThreadGetCurrentId() );
	m_nMaxUsedVSConstantsHint = nMaxReg;
}

// ------------------------------------------------------------------------------------------------------------------------------ //
// D3DX
// ------------------------------------------------------------------------------------------------------------------------------ //
struct ID3DXInclude
{
	virtual HRESULT Open(D3DXINCLUDE_TYPE IncludeType, LPCSTR pFileName, LPCVOID pParentData, LPCVOID *ppData, UINT *pBytes);
	virtual HRESULT Close(LPCVOID pData);
};
typedef ID3DXInclude* LPD3DXINCLUDE;


struct TOGL_CLASS ID3DXBuffer : public IUnknown
{
	void* GetBufferPointer();
	DWORD GetBufferSize();
};

typedef ID3DXBuffer* LPD3DXBUFFER;

class ID3DXConstantTable : public IUnknown
{
};
typedef ID3DXConstantTable* LPD3DXCONSTANTTABLE;

TOGL_INTERFACE const char* D3DXGetPixelShaderProfile( IDirect3DDevice9 *pDevice );

TOGL_INTERFACE D3DXMATRIX* D3DXMatrixMultiply( D3DXMATRIX *pOut, CONST D3DXMATRIX *pM1, CONST D3DXMATRIX *pM2 );
TOGL_INTERFACE D3DXVECTOR3* D3DXVec3TransformCoord( D3DXVECTOR3 *pOut, CONST D3DXVECTOR3 *pV, CONST D3DXMATRIX *pM );

TOGL_INTERFACE HRESULT D3DXCreateMatrixStack( DWORD Flags, LPD3DXMATRIXSTACK* ppStack);
TOGL_INTERFACE void D3DXMatrixIdentity( D3DXMATRIX * );

TOGL_INTERFACE D3DXINLINE D3DXVECTOR3* D3DXVec3Subtract( D3DXVECTOR3 *pOut, CONST D3DXVECTOR3 *pV1, CONST D3DXVECTOR3 *pV2 )
{
	pOut->x = pV1->x - pV2->x;
	pOut->y = pV1->y - pV2->y;
	pOut->z = pV1->z - pV2->z;
	return pOut;
}

TOGL_INTERFACE D3DXINLINE D3DXVECTOR3* D3DXVec3Cross( D3DXVECTOR3 *pOut, CONST D3DXVECTOR3 *pV1, CONST D3DXVECTOR3 *pV2 )
{
	D3DXVECTOR3 v;

	v.x = pV1->y * pV2->z - pV1->z * pV2->y;
	v.y = pV1->z * pV2->x - pV1->x * pV2->z;
	v.z = pV1->x * pV2->y - pV1->y * pV2->x;

	*pOut = v;
	return pOut;
}

TOGL_INTERFACE D3DXINLINE FLOAT D3DXVec3Dot( CONST D3DXVECTOR3 *pV1, CONST D3DXVECTOR3 *pV2 )
{
	return pV1->x * pV2->x + pV1->y * pV2->y + pV1->z * pV2->z;
}

TOGL_INTERFACE D3DXMATRIX* D3DXMatrixInverse( D3DXMATRIX *pOut, FLOAT *pDeterminant, CONST D3DXMATRIX *pM );
TOGL_INTERFACE D3DXMATRIX* D3DXMatrixTranspose( D3DXMATRIX *pOut, CONST D3DXMATRIX *pM );
TOGL_INTERFACE D3DXPLANE* D3DXPlaneNormalize( D3DXPLANE *pOut, CONST D3DXPLANE *pP);
TOGL_INTERFACE D3DXVECTOR4* D3DXVec4Transform( D3DXVECTOR4 *pOut, CONST D3DXVECTOR4 *pV, CONST D3DXMATRIX *pM );
TOGL_INTERFACE D3DXVECTOR4* D3DXVec4Normalize( D3DXVECTOR4 *pOut, CONST D3DXVECTOR4 *pV );
TOGL_INTERFACE D3DXMATRIX* D3DXMatrixTranslation( D3DXMATRIX *pOut, FLOAT x, FLOAT y, FLOAT z );
TOGL_INTERFACE D3DXMATRIX* D3DXMatrixOrthoOffCenterRH( D3DXMATRIX *pOut, FLOAT l, FLOAT r, FLOAT b, FLOAT t, FLOAT zn,FLOAT zf );
TOGL_INTERFACE D3DXMATRIX* D3DXMatrixPerspectiveRH( D3DXMATRIX *pOut, FLOAT w, FLOAT h, FLOAT zn, FLOAT zf );
TOGL_INTERFACE D3DXMATRIX* D3DXMatrixPerspectiveOffCenterRH( D3DXMATRIX *pOut, FLOAT l, FLOAT r, FLOAT b, FLOAT t, FLOAT zn, FLOAT zf );
TOGL_INTERFACE D3DXPLANE* D3DXPlaneTransform( D3DXPLANE *pOut, CONST D3DXPLANE *pP, CONST D3DXMATRIX *pM );

TOGL_INTERFACE IDirect3D9 *Direct3DCreate9(UINT SDKVersion);

TOGL_INTERFACE void D3DPERF_SetOptions( DWORD dwOptions );

TOGL_INTERFACE HRESULT D3DXCompileShader(
	LPCSTR                          pSrcData,
	UINT                            SrcDataLen,
	CONST D3DXMACRO*                pDefines,
	LPD3DXINCLUDE                   pInclude,
	LPCSTR                          pFunctionName,
	LPCSTR                          pProfile,
	DWORD                           Flags,
	LPD3DXBUFFER*                   ppShader,
	LPD3DXBUFFER*                   ppErrorMsgs,
	LPD3DXCONSTANTTABLE*            ppConstantTable);

// fake D3D usage constant for SRGB tex creation
#define D3DUSAGE_TEXTURE_SRGB (0x80000000L)

#endif // TOMETAL_DXABSTRACT_H
