//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtlinternal.h: libtometal's Metal-side objects (Objective-C++, ARC). Not seen by shaderapimetal.
//
//==================================================================================================
#ifndef TOMETAL_MTLINTERNAL_H
#define TOMETAL_MTLINTERNAL_H

// Objective-C's BOOL is a 1-byte bool; Valve's (tier0/basetypes.h) is an int, and the D3D9 structs that
// shaderapimetal shares with this library (D3DPRESENT_PARAMETERS, CreateRenderTarget's Lockable, the bool
// constants...) use Valve's. So the Apple headers see their BOOL under another name, and every tometal file
// uses Valve's BOOL, as shaderapimetal does. YES / NO still convert.
#define BOOL TOMETAL_OBJC_BOOL
#define GL_SILENCE_DEPRECATION 1
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <IOSurface/IOSurface.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl.h>
#import <OpenGL/glext.h>
#import <OpenGL/CGLIOSurface.h>
#include <dispatch/dispatch.h>
#undef BOOL

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "togl/rendermechanism.h"
#include "tier1/convar.h"

// ------------------------------------------------------------------------------------------------
// Formats
// ------------------------------------------------------------------------------------------------

enum EMtlUploadConversion
{
	kMtlConvNone = 0,
	kMtlConvRGB8ToBGRA8,		// D3DFMT_R8G8B8 (BGR bytes) -> BGRA8, alpha 255
	kMtlConvV8U8,				// D3DFMT_V8U8 -> RG8Snorm (same bytes, as ToGL hands GL signed bytes)
	kMtlConvD24S8,				// D3DFMT_D24S8 / D24X8 / D32 locks: ToGL-style 24.8 integers <-> Depth32Float
	kMtlConvD16,
	kMtlConv4444ToBGRA8,		// D3DFMT_A4R4G4B4 -> BGRA8 (exact)
	// Mac2 GPUs (Intel, AMD) have no packed 16-bit formats and no R8 / RG8 sRGB: expanded to BGRA8 (MtlGpuCaps::apple).
	kMtlConv1555ToBGRA8,		// D3DFMT_A1R5G5B5 / X1R5G5B5
	kMtlConv565ToBGRA8,			// D3DFMT_R5G6B5
	kMtlConvL8ToBGRA8,			// D3DFMT_L8 -> (L, L, L, 255)
	kMtlConvA8L8ToBGRA8,		// D3DFMT_A8L8 -> (L, L, L, A)
};

struct MtlFormatInfo
{
	D3DFORMAT			d3d;
	MTLPixelFormat		mtl;			// linear (sampled and rendered)
	MTLPixelFormat		mtlSRGB;		// sRGB view, or Invalid
	MTLTextureSwizzleChannels swizzle;	// sampling swizzle (L8, A8L8, X8R8G8B8 ...)
	bool				hasSwizzle;
	uint				blockDim;		// 1, or 4 for BC formats
	uint				bytesPerBlock;	// D3D-side bytes per texel (or per 4x4 block)
	uint				mtlBytesPerBlock;	// Metal-side bytes per texel/block after conversion
	EMtlUploadConversion conv;
	bool				isDepth;
	bool				hasStencil;
	bool				isFloat;		// float colour target (no [0,1] clamp before alpha test)
};

const MtlFormatInfo *MtlGetFormatInfo( D3DFORMAT format );

// What the system's Metal device offers beyond the Mac2 family, the GPUs of Intel Macs (Intel and AMD: immediate-mode,
// no tile memory). -mtl_emulate_nonapple takes every Mac2 path on an Apple GPU too.
struct MtlGpuCaps
{
	bool	apple;			// Apple GPU family: colour attachment reads (programmable blending), packed 16-bit and R8 / RG8 sRGB
							// formats, shared-storage textures
	bool	unifiedMemory;	// no (a discrete GPU): static vertex and index buffers are managed, flushed at unlock
	bool	emulated;		// -mtl_emulate_nonapple
};
const MtlGpuCaps &MtlGpu();
int MtlFenceMode();		// mtl_fence: 0 off, 1 per-texture dependency fences (default), 2 one fence ordering every encoder

// ToGL's GL texture for this format has no alpha (GL_RGB8, GL_RGB5, ...): sampling reads alpha 1 and, as a
// render target, blending sees a destination alpha of 1.
inline bool MtlRgbOnly( const MtlFormatInfo *f ) { return f->hasSwizzle && f->swizzle.alpha == MTLTextureSwizzleOne; }

// ------------------------------------------------------------------------------------------------
// Resources
// ------------------------------------------------------------------------------------------------

struct CMtlDevice;

// An encoder of the frame command buffer (or the upload command buffer's blit), for dependency tracking:
// its id and the frame serial of the command buffer that holds it. id 0 = none.
struct MtlEncRef
{
	uint64	id;
	uint64	serial;
};
static const uint64 kMtlUploadEnc = ~0ull;	// MtlEncRef::id of the upload blit (m_uploadFence)
static const uint kMtlFencePool = 1024;		// encoder fences, by encoder id modulo this
static const uint kMtlPreWaitFrames = 300;		// CMtlDevice::m_passPreWaits: frames an unused entry is kept
static const uint kMtlPreWaitMax = 64;

// The present thread's mailbox (vsync off, mtl_present_thread 1). Present copies the finished backbuffer into a
// free staging slot inside the frame command buffer. When that command buffer completes, the slot becomes the
// newest finished frame; one still waiting goes back to free (the newer frame replaces it). The present thread
// always takes the newest finished frame, so it never waits behind the frames still queued on the GPU, and the
// render thread never waits for it. Slots: one per frame command buffer in flight being written
// (CMtlDevice::m_maxInflight, 3), the frame waiting, and the one the thread's present command buffer draws from.
// Shared (std::shared_ptr) with the completion handlers, which can run after the device is deleted.
static const int kMtlPresentSlots = 5;
struct MtlPresentMailbox
{
	enum State { kFree, kWriting, kReady, kReading };
	std::mutex				mutex;
	std::condition_variable	cv;
	State					state[kMtlPresentSlots] = {};
	uint64					frame[kMtlPresentSlots] = {};	// Present number copied into the slot
	uint					gen[kMtlPresentSlots] = {};		// generation it was copied in
	id<MTLTexture>			tex[kMtlPresentSlots];			// replaced only by the render thread, while it writes the slot
	int						ready = -1;			// newest finished frame, waiting for the thread
	int						reading = -1;		// the slot of the thread's present command buffer in flight
	double					readingSince = 0;
	uint					generation = 0;		// DrainPresentThread: frames copied before it are not shown
	// DrainPresentThread gave up waiting for the present in flight: that command buffer may never complete, and every
	// one behind it on the thread's queue would wait for it. The thread replaces its queue before its next present
	// (clearing reading alone would let the next present go onto the stalled queue).
	bool					replaceQueue = false;
	bool					quit = false;
	uint64					replaced = 0;		// finished frames a newer one replaced before the thread took them
	uint64					failedFrames = 0, failedPresents = 0, lostPresents = 0;

	void FrameDone( int slot, uint g, bool failed );	// a frame command buffer that copied into slot completed
	void PresentDone( int slot, bool failed );			// the thread's present command buffer completed
};

struct CMtlTex
{
	CMtlDevice				*m_dev = nullptr;
	const MtlFormatInfo		*m_fmt = nullptr;
	D3DRESOURCETYPE			m_rtype = D3DRTYPE_TEXTURE;
	uint					m_width = 0, m_height = 0, m_depth = 1;
	uint					m_levels = 1;
	uint					m_faces = 1;
	uint					m_samples = 1;
	DWORD					m_usage = 0;
	D3DPOOL					m_pool = D3DPOOL_DEFAULT;
	bool					m_bRenderTarget = false;
	bool					m_bDepth = false;
	bool					m_bSysmemOnly = false;	// offscreen plain sysmem surface: CPU memory, no Metal texture
	bool					m_bAutoMips = false;
	char					m_name[64] = {};

	id<MTLTexture>			m_tex = nil;			// linear-format texture (all faces/mips)
	id<MTLTexture>			m_texSRGB = nil;		// sRGB view (lazily created)
	id<MTLTexture>			m_texSampleView = nil;	// swizzled view for sampling (lazily created)
	id<MTLTexture>			m_texSampleViewSRGB = nil;
	id<MTLTexture>			m_resolve = nil;		// single-sample resolve target for an MSAA render target
	id<MTLTexture>			m_resolveSRGB = nil;	// its sRGB view: what an sRGB-writing pass resolves into

	// Shareable (Qt UI) texture: IOSurface shared with a GL rectangle texture.
	IOSurfaceRef			m_ioSurface = nullptr;
	GLMTexSharedHandle_t	*m_pSharedHandle = nullptr;
	id<MTLTexture>			m_uiSnapshot[3] = { nil, nil, nil };
	id<MTLTexture>			m_uiSnapshotSRGB[3] = { nil, nil, nil };	// sRGB views of the snapshots (what the engine samples)
	uint64					m_uiSnapshotSerial = 0;
	int						m_uiSnapshotIndex = 0;
	double					m_createdTime = 0;		// shareable UI texture: when it was made (coverage log)
	uint					m_uiChecks = 0;

	// CPU memory: sysmem surfaces, and the per-(face,mip) lock staging
	uint8					*m_sysmem = nullptr;
	uint					m_sysmemPitch = 0;
	struct LockState
	{
		uint8				*m_data = nullptr;
		uint				m_pitch = 0;
		uint				m_slicePitch = 0;
		uint				m_x = 0, m_y = 0, m_z = 0, m_w = 0, m_h = 0, m_d = 0;
		bool				m_readOnly = false;
		bool				m_gpuHasData = false;	// the texture holds texels for this slice (uploaded or generated)
		uint8				m_relocks = 0;			// locks that had to read the texels back (the copy had been freed)
		uint				m_bytes = 0;			// size of m_data
	};
	std::vector<LockState>	m_locks;			// faces * levels

	std::atomic<uint64>		m_lastUseSerial{ 0 };	// frame command buffer that last referenced it

	// Dependency tracking (CMtlDevice::TrackRead / TrackWrite, render thread only): the encoder that last
	// wrote any view of this texture, and the encoders that read any view of it since, oldest first.
	MtlEncRef				m_writer = { 0, 0 };
	// Every reader since the last write whose command buffer has not completed: no fixed cap. With a cap of 16,
	// a texture read by most passes overflows ~12,800 times a second while walking, and its next writer then
	// waits for every unfinished encoder since.
	std::vector<MtlEncRef>	m_readers;

	// A draw that samples this texture while its pass renders to it samples this copy, made when the pass was
	// (re)started for that draw (CMtlDevice::RestartPassForFeedback); m_feedbackPass is that pass's encoder id.
	CMtlTex					*m_feedbackCopy = nullptr;
	uint64					m_feedbackPass = 0;
	bool					m_feedbackCopyFailed = false;	// MtlNewFeedbackCopy failed: sample the texture itself

	// Lazy MSAA resolve (CMtlDevice::ResolveForRead, mtl_msaa_lazy_resolve): m_resolve is older than the samples (a pass
	// stored them without resolving); m_resolveSrgb is that pass's attachment view (an sRGB view resolves in linear
	// space), m_staleKeyPS its first draw's pixel shader; m_resolvedByLearnPS: resolved at a pass's end because that
	// pass was learned to be followed by a read (CMtlDevice::m_resolveLearn), not read since.
	bool					m_resolveStale = false;
	bool					m_resolveSrgb = false;
	const void				*m_staleKeyPS = nullptr;
	const void				*m_resolvedByLearnPS = nullptr;
	bool					m_resolvedByLearn = false;

	uint MipWidth( uint mip ) const { return MAX( 1u, m_width >> mip ); }
	uint MipHeight( uint mip ) const { return MAX( 1u, m_height >> mip ); }
	uint MipDepth( uint mip ) const { return MAX( 1u, m_depth >> mip ); }
	uint D3DPitch( uint mip ) const;
	uint D3DRows( uint mip ) const;			// rows of blocks

	id<MTLTexture> SampleTexture( bool srgb );		// view for sampling
	id<MTLTexture> RenderTexture( bool srgb );		// view for rendering
	id<MTLTexture> ResolveTexture( bool srgb );		// resolve target matching RenderTexture( srgb )

	~CMtlTex();
};

struct CMtlBuffer
{
	CMtlDevice				*m_dev = nullptr;
	id<MTLBuffer>			m_buf = nil;
	uint					m_size = 0;
	bool					m_bDynamic = false;
	bool					m_bIndex = false;
	bool					m_bManaged = false;		// MtlGpuCaps::unifiedMemory false and not dynamic: didModifyRange at unlock
	MTLIndexType			m_indexType = MTLIndexTypeUInt16;
	std::atomic<uint64>		m_lastUseSerial{ 0 };
	uint					m_nRevision = 0;
	// lock state
	uint					m_lockOffset = 0, m_lockSize = 0;
	bool					m_bLocked = false;
	char					m_name[32] = {};

	uint8 *Contents() const { return (uint8 *)[m_buf contents]; }
};

// Shader metadata parsed from the translator's comments.
// A shader is made in two steps: creation (on shaderapi's thread) takes a copy of the D3D9 tokens and queues
// the translation (ToGL's translator, the MSL rewrite, the library lookup or compile start) on tometal's
// translation workers, or finds it in the translation cache. Everything below "translator output" is valid
// once m_xlatState is kMtlXlatDone: the draw path makes sure of that (MtlShaderReady) before it reads any of it.
enum { kMtlXlatQueued = 0, kMtlXlatRunning = 1, kMtlXlatDone = 2, kMtlXlatCancelled = 3 };
// A shader's MSL compiles once something needs it (wanted) and it has the MSL (ready): whichever comes second starts it.
enum { kMtlCompileWanted = 1, kMtlCompileReady = 2, kMtlCompileStarted = 4 };

struct CMtlShader
{
	bool					m_bVertex = false;
	std::atomic<int>		m_xlatState{ kMtlXlatDone };
	std::atomic<int>		m_refs{ 1 };			// the owner's, plus one while the translation queue holds it
	std::vector<uint32>		m_tokens;				// the D3D9 tokens until its compile starts (translated again then)
	bool					m_bXlatFailed = false;	// translation or rewrite failed: its draws are skipped
	std::string				m_name;					// shader name from shaderapi
	std::string				m_label;				// debug label (static/dynamic combo)
	std::string				m_glsl;					// translator output
	std::string				m_msl;					// rewritten (until FinishShader)
	uint64					m_xlatKey = 0, m_xlatCheck = 0;	// its translation cache entry (XlatKey)
	bool					m_bCacheable = false;
	uint64					m_hash = 0;				// hash of m_msl
	uint64					m_serial = 0;			// creation order (from 1): its identity in pipeline keys
	id<MTLLibrary>			m_library = nil;
	bool					m_bFamily = false;		// a shader family's program: every combo of its shader
	const struct MtlFamilyInfo	*m_familyInfo = nullptr;
	id<MTLFunction>			m_fn = nil;
	id<MTLFunction>			m_fnModes[2 + 16];		// PS: opaque, alpha test, blend by the targets it reads (FragmentFunction)
	std::unordered_map<uint64, id<MTLFunction>>	m_fnVariants;	// PS: the same for a family variant (variant << 8 | mode slot) or own
															// specialisation ((0x10000 | own) << 8 | mode slot), and inputs
															// the vertex function does not write (<< 32)
	std::vector<MtlFamilyValues>	m_ownValues;		// PS family program: its members' values by own specialisation (from 1)
	std::unordered_map<uint32, id<MTLFunction>>	m_fnLayouts;	// VS: by vertex input layout, 0 reading it at the draw (VertexFunction)
	bool					m_bCompileFailed = false;
	dispatch_group_t		m_compileGroup = nullptr;	// made with its MSL: left when the asynchronous compile finished
	std::atomic<uint8>		m_compileState{ 0 };		// kMtlCompile* bits

	// translator metadata
	uint					m_highWater = 0;
	uint					m_highWaterBone = 0;
	uint8					m_attribMap[16];		// usage<<4 | index, 0xBB = unused
	uint					m_samplerMask = 0;
	uint					m_samplerTypes = 0;
	uint					m_fragDataMask = 0;
	uint					m_centroidMask = 0;
	int						m_shadowSamplerMask = 0;
	uint					m_attribMask = 0;		// VS: which attribute indices are declared
	uint					m_varyingMask = 0;		// VS: varyings written; PS: varyings read (MSLShaderInfo::varyingMask)
	bool					m_bWritesDepth = false;
	bool					m_bUsesClip = false;
	int						m_staticIndex = -1, m_dynamicIndex = -1;
};

// Shader families (tometal/DESIGN.md): one program for every combo of a shader (tometal/mtlfamilies.h, made by
// devtools/bms_fxc/family.py). Its combos in shaderapi's numbering: value = lo + index % span, the first the fastest.
struct MtlFamilyCombo
{
	const char	*name;
	int			lo, hi;
	int			slot;				// g_FamilyCombo element (c<reg + slot / 4>, component slot % 4), -1 for a single value
	int			intReg;				// FI_<name> (the combo, a loop count): i<n>, or -1
	int			only;				// slot -1: the value the program has (a combo of another value is not a member)
	int			spec;				// FAMILY_SPECIALIZE: its column in MtlFamilyInfo::variants, or -1
};
// A bool register the family program tests: true when its combo expression (the source's #if, postfix (op, argument)
// pairs in MtlFamilyInfo::boolcode, ops as devtools/bms_fxc/family.py's OPS) is not 0.
struct MtlFamilyBool
{
	uint8		reg;
	uint16		first, len;		// boolcode[first], len pairs
};
struct MtlFamilyInfo
{
	const char				*name;		// shaderapi's shader name
	bool					vertex;
	const uint32			*code;		// the family program (D3D9 tokens)
	uint32					count;
	uint8					reg, regs;	// g_FamilyCombo
	const MtlFamilyCombo	*combos;
	uint					numCombos;
	const MtlFamilyBool		*bools;
	uint					numBools;
	const int16				*boolcode;
	const uint8				*variants;	// the FAMILY_SPECIALIZE combos' values of each variant (numVariants rows of specCombos)
	uint					numVariants, specCombos;
};

// A family member's combo values, bool and int registers in a draw's shader state (an int is a loop count: count,
// start 0, step 1).
inline void MtlFamilyFillState( const MtlFamilyValues &f, int bools[16], int ints[16][4], float fc[8][4] )
{
	if ( f.member )
		memcpy( fc, f.consts, f.regs * 16 );
	for ( uint m = f.boolMask; m; m &= m - 1 )
		bools[__builtin_ctz( m )] = ( f.bools >> __builtin_ctz( m ) ) & 1;
	for ( uint m = f.intMask; m; m &= m - 1 )
	{
		int *i = ints[__builtin_ctz( m )];
		i[0] = f.ints[__builtin_ctz( m )];
		i[1] = 0;
		i[2] = 1;
		i[3] = 0;
	}
}

// The samplers a draw's pixel shader reads: a family member's are its combo's (the family program declares them all).
inline uint MtlDrawSamplerMask( const IDirect3DPixelShader9 *ps )
{
	return ( !ps || !ps->m_shader ) ? 0 : ps->m_family.member ? ps->m_family.samplerMask : ps->m_shader->m_samplerMask;
}

// Queries
uint MtlTestLogQueryBegin();
void MtlProbeLog( const char *fmt, ... );
struct CMtlDevice;
void MtlTestLogQueryVariants( CMtlDevice *m, uint id );		// mtl_test_log_queries: an id for a query to log, or 0
static const uint kMtlVisSlots = 4096;		// visibility results per buffer (m_visBuffer: 8 bytes each)

struct CMtlQuery
{
	D3DQUERYTYPE			m_type;
	// occlusion: one visibility slot per render pass the query spans
	std::vector<std::pair<uint64, uint>>	m_slots;	// (generation of the buffer, slot | buffer << 16)
	uint64					m_harvested = 0;		// counts taken from buffers before they were written again
	bool					m_bPending = false;		// in CMtlDevice::m_pendingOcclusion
	uint64					m_issueSerial = 0;		// frame serial at Issue(END)
	bool					m_bActive = false;		// between BEGIN and END
	bool					m_bDone = false;
	bool					m_bOverflow = false;	// ran out of visibility slots: reports D3DERR_NOTAVAILABLE
	uint					m_logId = 0;			// mtl_test_log_queries: this query's draws and result are logged
	uint64					m_result = 0;
	// ToGL's bookkeeping for GetData (IDirect3DQuery9::Issue): an occlusion query whose BEGIN and END saw
	// no draw or clear, spanned a Present, came from different threads or saw occlusion queries created
	// or deleted reports D3DERR_NOTAVAILABLE.
	ThreadId_t				m_startThread = 0, m_endThread = 0;
	uint					m_startDraws = 0, m_endDraws = 0;
	uint64					m_startFrame = 0, m_endFrame = 0;
	uint					m_startCreates = 0, m_endCreates = 0;
	static uint				s_occlusionCreatesOrDeletes;
};

// ------------------------------------------------------------------------------------------------
// The device
// ------------------------------------------------------------------------------------------------

// A shader's identity in pipeline keys (MtlPipelineKey::vs/ps): a serial number, never reused, not the
// pointer (a new shader at a freed shader's address would get the old shader's pipelines).
inline uint64 MtlShaderKeyId( const CMtlShader *sh ) { return sh ? sh->m_serial : 0; }
// A family member's own specialisation in its program (from 1; tometal/DESIGN.md), registered at its first draw.
uint16 MtlFamilyOwnId( CMtlShader *program, const MtlFamilyValues &v );

// A vertex input layout: MtlVSState::attr of the attributes the vertex shader reads, and the strides of their streams.
struct MtlVertexLayout
{
	uint32	attr[16];
	uint32	stride[5];
	bool operator==( const MtlVertexLayout &o ) const { return memcmp( this, &o, sizeof( *this ) ) == 0; }
};

// A render pipeline (tometal/DESIGN.md): the shaders, the attachment formats, the sample count, the output mode and the
// vertex input layout.
// Every other piece of D3D9 state is draw-time data (MtlVSState, MtlPSState).
enum { kMtlModeOpaque = 0, kMtlModeAlphaTest = 1, kMtlModeBlend = 2 };
struct MtlPipelineKey
{
	uint64		vs, ps;			// shader identities (MtlShaderKeyId)
	uint32		colorFormats[4];
	uint32		depthFormat;
	uint32		stencilFormat;
	uint8		samples;
	uint8		mode;			// kMtlMode*
	uint8		writeMask;		// opaque and alpha test: D3DCOLORWRITEENABLE (fixed-function, keeps hidden-surface removal)
	uint8		alphaToCoverage;
	// Blend mode with factors is fixed-function: the D3D9 factors and op, and bit i of rgbOnly for a colour target i
	// without alpha (MtlRgbOnly). Without them (an Apple GPU's general pipeline) it blends in the shader.
	uint8		srcBlend, dstBlend, blendOp, rgbOnly;
	uint32		layout;			// the vertex input the vertex function is specialised to (CMtlDevice::m_layouts), 0: read at the draw
	uint16		variant;		// a family pixel shader's variant (MtlFamilyInfo::variants, from 1), 0: none
	uint16		own;			// a family pixel shader member's own pipeline: every combo its member's (MtlFamilyOwnId), 0: none
	// A family member's draw: 0x10 | the colour targets its combo's own shader writes (MtlFamilyValues::colorOutputs);
	// 0: those its pixel shader writes.
	uint8		outputs;
	uint8		pad;
	uint16		writeMasks123;	// with writeMask: D3DCOLORWRITEENABLE1..3 for colour targets 1..3, four bits each (MtlWriteMasks123)

	bool operator==( const MtlPipelineKey &o ) const { return memcmp( this, &o, sizeof( *this ) ) == 0; }
};

// D3D9 masks colour targets 1..3 with D3DRS_COLORWRITEENABLE1..3 (D3DPMISCCAPS_INDEPENDENTWRITEMASKS), not with
// D3DRS_COLORWRITEENABLE as ToGL's glColorMask does. The shader API keeps them at 0xF.
inline uint16 MtlWriteMasks123( const DWORD *rs )
{
	return (uint16)( ( rs[D3DRS_COLORWRITEENABLE1] & 0xF ) | ( ( rs[D3DRS_COLORWRITEENABLE2] & 0xF ) << 4 ) | ( ( rs[D3DRS_COLORWRITEENABLE3] & 0xF ) << 8 ) );
}
static const uint16 kMtlWriteMasks123All = 0xFFF;

struct MtlKeyHash
{
	template< typename T > size_t operator()( const T &k ) const
	{
		const uint8 *p = (const uint8 *)&k;
		uint64 h = 1469598103934665603ull;
		for ( size_t i = 0; i < sizeof( T ); i++ )
			h = ( h ^ p[i] ) * 1099511628211ull;
		return (size_t)h;
	}
};

struct MtlDepthStencilKey
{
	uint8	depthEnable, depthWrite, depthFunc;
	uint8	stencilEnable, twoSided;
	uint8	sfail, zfail, pass, func;
	uint8	ccwSfail, ccwZfail, ccwPass, ccwFunc;
	uint8	pad;
	uint32	readMask, writeMask;
	bool operator==( const MtlDepthStencilKey &o ) const { return memcmp( this, &o, sizeof( *this ) ) == 0; }
};

struct MtlSamplerKey
{
	uint8	addrU, addrV, addrW;
	uint8	minF, magF, mipF;
	uint8	aniso;
	uint8	compare;
	uint8	maxMip;
	uint8	border;
	uint16	pad;
	bool operator==( const MtlSamplerKey &o ) const { return memcmp( this, &o, sizeof( *this ) ) == 0; }
};

// Per-draw state block for the vertex stage (buffer(1)); must match glsltomsl.cpp's struct.
struct MtlVSState
{
	float	vcscreen[4];
	float	clip[2][4];
	int		vi[16][4];
	int		vb[16];
	uint32	clipMask;
	float	zfix[3];		// precise depth: A, B, tolerance (MtlPreciseDepthParams); A = 0 leaves z as the shader wrote it
	// Vertex input, pulled by the shader (glsltomsl.cpp, togl_fetch): per attribute vN the stream (bits 0-2), the type
	// (bits 3-6, MtlAttrType; 0: not in the declaration), read at vertex 0 (bit 7), the offset (bits 16-31); per stream
	// the stride and the bytes of its buffer from the stream offset.
	uint32	attr[16];
	uint32	stride[8];
	uint32	length[8];
	float	fc[8][4];		// a family member's g_FamilyCombo (MtlFamilyValues::consts)
};
static_assert( offsetof( MtlVSState, fc ) == 512, "MSL togl_VSState: fc is a float4 array, 16-byte aligned" );

enum MtlAttrType { kMtlAttrNone = 0, kMtlAttrFloat1, kMtlAttrFloat2, kMtlAttrFloat3, kMtlAttrFloat4, kMtlAttrUNorm4, kMtlAttrUByte4, kMtlAttrShort2 };

struct MtlPSState
{
	int		pi[16][4];
	int		pb[16];
	float	alphaRef;
	uint32	alphaFunc;		// D3DCMPFUNC
	uint32	alphaSaturate;
	// blend mode (kMtlModeBlend): D3DBLEND factors and D3DBLENDOP, D3DCOLORWRITEENABLE; targetFlags bit i: colour target
	// i is floating point (not clamped), bit 4 + i: it has no alpha (blends with a destination alpha of 1)
	uint32	blendSrc, blendDst, blendOp;
	uint32	writeMask;		// bits 4i..4i+3: colour target i's D3DCOLORWRITEENABLE (MtlWriteMasks123 for 1..3)
	uint32	targetFlags;
	float	fc[8][4];		// a family member's g_FamilyCombo (MtlFamilyValues::consts)
};
static_assert( offsetof( MtlPSState, fc ) == 352, "MSL togl_PSState: fc is a float4 array, 16-byte aligned" );

enum
{
	kMtlBufVSConst = 0,
	kMtlBufVSState = 1,
	kMtlBufStream0 = 2,		// D3D streams 0..4
	kMtlBufPSConst = 0,
	kMtlBufPSState = 1,
};

// Per-frame upload ring
struct MtlRing
{
	id<MTLBuffer>	m_buf = nil;
	uint			m_size = 0;
	uint			m_offset = 0;
	uint64			m_serial = 0;	// frame that last used it
};

// What the command-buffer completion and drawable presented handlers write. Those run on Metal's threads and
// can run after the device is deleted (Shutdown waits for the last frame's command buffer, not for its
// handlers, nor for the display to release the last drawable), so they hold this, never the device.
// The device reads it through the references below.
struct MtlHandlerState
{
	std::atomic<uint64>			completedSerial{ 0 };		// newest finished frame command buffer
	std::atomic<uint64>			uploadCompletedSerial{ 0 };	// frame serial of the newest finished upload command buffer
	std::atomic<uint64>			gpuUs{ 0 };					// mtl_stats: GPU time of the frame command buffers
	std::atomic<uint64>			hitchGpuUs{ 0 };			// the hitch line: GPU time of the frame command buffers finished since the last present
	std::atomic<uint64>			hitchGpuMaxUs{ 0 };			// and the longest of them
	std::atomic<int>			drawablesInFlight{ 0 };		// drawables presented whose presented handler has not run
};

struct CMtlDevice
{
	std::shared_ptr<MtlHandlerState>	m_handlerState = std::make_shared<MtlHandlerState>();
	IDirect3DDevice9			*m_d3d = nullptr;
	id<MTLDevice>				m_device = nil;
	id<MTLCommandQueue>			m_queue = nil;
	id<MTLCommandQueue>			m_uploadQueue = nil;	// UI snapshot copies
	CAMetalLayer				*m_layer = nil;
	void						*m_view = nullptr;		// NSView *

	// frame
	id<MTLCommandBuffer>		m_cmd = nil;
	id<MTLCommandBuffer>		m_uploadCmd = nil;		// blits committed before m_cmd
	id<MTLBlitCommandEncoder>	m_uploadBlit = nil;
	id<MTLRenderCommandEncoder>	m_enc = nil;
	uint64						m_frameSerial = 0;		// serial of m_cmd (0 = none open)
	uint64						m_nextSerial = 1;
	std::atomic<uint64>			&m_completedSerial = m_handlerState->completedSerial;
	dispatch_semaphore_t		m_inflight = nullptr;
	int							m_maxInflight = 3;
	// Occlusion split (mtl_occlusion_commit): after a pass that ended occlusion queries, the open command buffer is
	// committed when the next pass starts, so the GPU runs the queries now rather than after Present. The committed part hands its frames-in-flight
	// slot on to the rest of the frame (m_cmdSlotHandedOn): only the frame's last command buffer gives the slot back.
	std::shared_ptr<std::atomic<bool>>	m_cmdSignals;		// m_cmd's completed handler gives the slot back
	bool						m_cmdSlotHandedOn = false;	// the next BeginCommandBuffer takes no slot
	bool						m_splitAfterPass = false;	// an occlusion query ended in the open pass
	uint64						m_statOcclusionSplits = 0;
	void CommitForOcclusion();
	uint						m_nDrawsInPass = 0;
	// -mtl_pass_labels: why the next pass starts, and the open pass's first pixel shader.
	const char					*m_passStartReason = "other", *m_openPassReason = "other";
	char						m_passFirstShader[48] = {};

	// render pass targets as bound in the open encoder
	id<MTLTexture>				m_passColor[4] = { nil, nil, nil, nil };
	id<MTLTexture>				m_passColorResolve[4] = { nil, nil, nil, nil };
	id<MTLTexture>				m_passDepth = nil;
	bool						m_passHasStencil = false;
	uint						m_passWidth = 0, m_passHeight = 0;
	uint						m_passSamples = 1;
	CMtlTex						*m_passTex[5] = {};		// the open pass's colour attachments (0-3) and depth (4)
	uint						m_statFeedback = 0;		// passes restarted to sample a copy of one of their targets
	uint						m_statFeedbackBypass = 0;	// draws that sampled their own pass's target without the copy
	uint64						m_statFeedbackBypassTotal = 0;
	size_t						m_statMaxReaders = 0;		// mtl_stats: the longest reader list this second, and its texture
	char						m_statMaxReadersName[64] = "-";
	uint8						m_passRgbOnly = 0;	// bit i: m_passColor[i] has no alpha (MtlRgbOnly)
	// pending load-action clear for the next pass
	bool						m_pendingClearColor = false, m_pendingClearDepth = false, m_pendingClearStencil = false;
	MTLClearColor				m_pendingClearColorValue;
	double						m_pendingClearDepthValue = 1.0;
	uint32						m_pendingClearStencilValue = 0;

	// encoder dynamic state cache (reset when a pass begins)
	id<MTLRenderPipelineState>	m_encPipeline = nil;
	id<MTLDepthStencilState>	m_encDepthStencil = nil;
	float						m_vsZFix[3] = { 0.0f, 0.0f, 0.0f };	// precise-depth parameters last sent in MtlVSState
	id<MTLTexture>				m_encTextures[GLM_SAMPLER_COUNT];
	id<MTLSamplerState>			m_encSamplers[GLM_SAMPLER_COUNT];
	bool						m_encFresh = true;

	// Render pipelines (tometal/DESIGN.md). Built ahead, on Metal's compiler threads, for each shader pair of shaderapi's
	// pair list (WarmShaderPair) and the attachment formats its row names: the pair's general pipeline (blend mode on an
	// Apple GPU, vertex input read at the draw) before play. A draw's own pipeline (its output mode and vertex input
	// layout) is built in the background from its first draw, which draws with the general pipeline meanwhile; a draw
	// that finds neither builds at once (counted: m_statPlayBuilds). A destroyed shader's pipelines are dropped at the
	// next command buffer.
	struct PipelineEntry { id<MTLRenderPipelineState> pso = nil; bool building = false; bool failed = false; };
	std::mutex					m_pipelineMutex;
	// Shader families: each family's program, made at its first member, with the device's reference (m_familyMutex).
	std::mutex					m_familyMutex;
	std::unordered_map<const MtlFamilyInfo *, CMtlShader *>	m_families;
	std::atomic<uint>			m_familyMembers{ 0 }, m_familyPrograms{ 0 };	// members (no program of their own); programs made
	CMtlShader *FamilyShader( const MtlFamilyInfo *info );
	std::condition_variable		m_pipelineBuilt;		// an ahead build finished (m_pipelineMutex)
	std::unordered_map<MtlPipelineKey, PipelineEntry, MtlKeyHash>	m_pipelines;	// (m_pipelineMutex)
	std::vector<MtlVertexLayout>	m_layouts;			// MtlPipelineKey::layout - 1 (m_pipelineMutex)
	std::unordered_map<MtlVertexLayout, uint32, MtlKeyHash>	m_layoutIds;	// (the render thread)
	uint32 VertexLayoutId( const MtlVertexLayout &layout );
	bool VertexLayout( uint32 id, MtlVertexLayout *layout );
	std::vector<uint64>			m_deadShaders;		// serials of destroyed shaders, purged from m_pipelines (m_pipelineMutex)
	void ForgetShader( const CMtlShader *sh );
	void PurgeDeadShaderPipelines();
	bool						m_bProgrammableBlend = false;	// Apple GPU: the general pipeline blends in the shader ([[color(n)]], TOGL_FBFETCH)
	struct AheadBuild { MtlPipelineKey key; CMtlShader *vs, *ps; bool later; };	// holds a reference to each shader
	std::deque<AheadBuild>		m_aheadQueue;			// built before play (m_pipelineMutex)
	std::deque<AheadBuild>		m_aheadLater;			// draws' own pipelines, built in the background (m_pipelineMutex)
	int							m_aheadInFlight = 0;	// of m_aheadQueue, handed to the Metal compiler (m_pipelineMutex)
	int							m_laterInFlight = 0;	// of m_aheadLater (m_pipelineMutex)
	dispatch_group_t			m_aheadGroup = nullptr;	// every ahead build; Shutdown waits for it
	bool						m_stopAhead = false;	// (m_pipelineMutex)
	uint						m_backSamples = 1;		// the backbuffer's sample count (m_pipelineMutex)
	std::vector<std::pair<CMtlShader *, CMtlShader *>>	m_backPairs;	// pairs listed for the backbuffer's formats, with a reference
	std::vector<MtlPipelineKey>	m_backKeys;				// and their 1x keys (m_pipelineMutex)
	// Shader families: the format sets the pair list names (keys without shaders) and the pairs of two family programs it
	// names. Such a pair draws every combo of its shaders, at any of those formats: CrossFamilyPairsLocked queues the
	// formats the list does not name for it (m_pipelineMutex).
	std::vector<MtlPipelineKey>	m_listFormats;
	std::vector<std::pair<CMtlShader *, CMtlShader *>>	m_familyPairs;
	void CrossFamilyPairsLocked();
	uint						m_programPairKeys = 0;	// queued by WarmProgramPair (m_pipelineMutex)
	uint						m_variantKeys = 0;		// family variants' general pipelines queued (m_pipelineMutex)
	uint						m_aheadQueued = 0, m_aheadBuilt = 0, m_aheadFailed = 0;	// (m_pipelineMutex)
	uint						m_laterQueued = 0, m_laterBuilt = 0;					// (m_pipelineMutex)
	double						m_aheadMs = 0;			// compile time of the ahead builds, summed (m_pipelineMutex)
	std::atomic<uint>			m_statPlayBuilds{ 0 };	// pipelines a draw had to build: none was there (or still building)
	std::atomic<uint>			m_statPlayWaits{ 0 };	// draws that waited for an ahead build in flight
	std::atomic<uint>			m_statGeneralDraws{ 0 };	// pipeline changes to a general pipeline, the draw's own not built yet
	std::atomic<uint>			m_statVariantFallbacks{ 0 };	// of those, to the family program's without the draw's variant
	void QueueAheadLocked( const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps, bool later, bool first = false );
	void WarmKeyLocked( const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps );
	MtlPipelineKey GeneralKey( const MtlPipelineKey &k ) const;
	id<MTLRenderPipelineState> FindOrBuildLocked( std::unique_lock<std::mutex> &lock, const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps );
	void PumpAheadLocked();
	void WarmPair( CMtlShader *vs, CMtlShader *ps, const char *drawState );
	void WarmProgramPair( CMtlShader *vs, CMtlShader *ps, bool vsOneCombo, bool psOneCombo );
	void SetBackbufferSamples( uint samples );
	void WaitAheadBuilds( const char *why );	// a map's loading screen: every queued pipeline is built before play
	std::unordered_map<MtlDepthStencilKey, id<MTLDepthStencilState>, MtlKeyHash>	m_depthStencils;
	std::unordered_map<MtlSamplerKey, id<MTLSamplerState>, MtlKeyHash>			m_samplers;
	std::unordered_map<uint64, id<MTLRenderPipelineState>>						m_utilPipelines;	// clear / present / blit

	id<MTLLibrary>				m_utilLibrary = nil;
	std::atomic<uint>			m_shadersCompiled{ 0 };
	int							m_preloadLinked = 0;		// pairs collected by StopShaderPreloadWorker, for the next Collect

	// shaderapi's background shader preload (ToGL's preload worker contract): pairs whose libraries
	// are still compiling on the Metal compiler service; collected once both are done.
	struct PreloadPair { IDirect3DVertexShader9 *vs; IDirect3DPixelShader9 *ps; };
	std::vector<PreloadPair>	m_preloadPending;
	bool						m_bPreloadWorker = false;
	uint						m_drawsOrClears = 0;		// ToGL's g_nTotalDrawsOrClears: DrawIndexedPrimitive + Clear calls this frame
	uint64						m_presents = 0;				// ToGL's GLMContext::m_nCurFrame
	uint64						m_shaderCreateUs = 0;		// this frame's shader creation time (shaderapi's thread)
	uint						m_shaderCreates = 0;
	// Ordering between encoders. Render targets are written and read through different texture objects (sRGB
	// views and the base texture), and Metal's hazard tracking between a view and its parent cannot be relied
	// on: without explicit ordering a copy or a pass sometimes started before the last tiles of the pass it
	// read were stored (screenshots with a black or stale bottom-right region).
	// mtl_fence 1 (default): every encoder gets an id and updates its own fence (m_encFences[id % pool]) when
	// it ends; each texture remembers its last writer and its readers since (CMtlTex::m_writer, m_readers),
	// whatever view they used. An encoder that reads a texture waits for its writer; one that writes it waits
	// for its writer and readers. Independent passes overlap.
	// mtl_fence 2: one fence (m_fence) orders every encoder after the one before it.
	id<MTLFence>				m_fence = nil;
	id<MTLFence>				m_encFences[kMtlFencePool];
	uint64						m_encFenceId[kMtlFencePool] = {};		// encoder id that last took the slot
	uint64						m_encFenceSerial[kMtlFencePool] = {};	// and its frame serial
	id<MTLFence>				m_uploadFence = nil;	// the upload blits, chained one after another
	std::atomic<uint64>			&m_uploadCompletedSerial = m_handlerState->uploadCompletedSerial;
	uint64						m_encCount = 0;			// encoder ids handed out
	uint64						m_curEnc = 0;			// the open frame encoder (0: none)
	int							m_curEncMode = 0;		// mtl_fence when it began
	id<MTLRenderCommandEncoder>	m_curRender = nil;		// it, if it is a render pass...
	id<MTLBlitCommandEncoder>	m_curBlit = nil;		// ...or a blit
	// The encoder (m_curEnc) or upload blit (m_uploadBlitSeq) that last waited for each fence slot (the upload
	// fence is slot kMtlFencePool): an encoder waits for a slot once, however many waits it asks for. The 32-entry
	// lists these replace stopped remembering past 32, so the same fence could be waited for again.
	uint64						m_slotWaitedBy[kMtlFencePool + 1] = {};
	uint64						m_slotUploadWaitedBy[kMtlFencePool + 1] = {};
	uint64						m_uploadBlitSeq = 0;
	int							m_uploadMode = 0;		// mtl_fence when m_uploadBlit began
	uint						m_statFenceWaits = 0;
	uint						m_statMidPassWaits = 0;		// waits encoded after a draw of the pass (mtl_fence_midpass 0)
	uint						m_statDepBreaks = 0;		// passes restarted to wait at their start (mtl_fence_midpass 1)
	// Learned start-of-pass waits (mtl_fence_prewait, with mtl_fence 1). A pass restarted for a dependency
	// (DrawNeedsNewPass) records the texture it waited for against the pass's first target and the pixel shader of
	// its first draw; a later pass with the same target and first pixel shader waits for the texture's writer at that
	// first draw, before anything is drawn, as the restarted pass would have, and is not broken. Black Mesa's light
	// buffer samples each light's shadow map and the composite samples the light buffer this way, several times a
	// frame. Waiting earlier only adds ordering (for encoders already encoded or committed, as WaitFor does); a
	// texture not learned yet still restarts the pass. An entry lapses kMtlPreWaitFrames frames after a pass last
	// sampled the texture it waited for. The shader is only a key, never dereferenced.
	struct PassPreWait { CMtlTex *target; const void *ps; CMtlTex *tex; uint64 lastUse; };
	std::vector<PassPreWait>	m_passPreWaits;
	const void					*m_passFirstPS = nullptr;	// the open pass's first draw's pixel shader (once it had one)
	bool						m_passPreWaitDone = false;	// the open pass's learned waits were looked up
	CMtlTex						*m_passPreWaited[8] = {};	// the open pass's learned waits (refreshed when sampled)
	bool						m_passPreWaitedEncoded[8] = {};	// ...and whether a fence wait was encoded for it
	int							m_nPassPreWaited = 0;
	uint						m_statPreWaits = 0;			// learned waits encoded at a pass's start
	uint						m_statPreWaitsSampled = 0;	// of those, for a texture the pass then sampled
	// mtl_stats: attachment bytes the open pass loads, stores and resolves (render area x samples x pixel size, before
	// the GPU's own compression), added to the second's totals when it ends; passes ended with no draw counted apart.
	// See m_passBox for the area.
	// Bytes per pixel of the render area; the area counted is the whole target for a pass that clears by load action,
	// else the box its draws covered (viewport and scissor): Apple GPUs skip the tiles no draw touches.
	uint64						m_passLoadBpp = 0, m_passStoreBpp = 0, m_passResolveBpp = 0;
	bool						m_passClears = false;		// the open pass clears an attachment (load action)
	int							m_passBox[4] = {};			// x0, y0, x1, y1 its draws covered (x1 <= x0: none)
	int							m_encScissor[4] = {};		// the encoder's scissor box (FlushDrawState)
	void AddPassBox( int x0, int y0, int x1, int y1 );
	uint64						m_statLoadBytes = 0, m_statStoreBytes = 0, m_statResolveBytes = 0;
	uint64						m_statEmptyPassBytes = 0;	// load + store of passes ended with no draw and no clear
	uint						m_statEmptyPasses = 0;
	// mtl_stats: why a pass started after another on the same colour textures: only another view of them (the sRGB
	// write state), another depth buffer, or the same attachments (a restart or a clear); the targets of the last pass.
	uint						m_statNewSrgbView = 0, m_statNewDepth = 0, m_statNewSame = 0;
	CMtlTex						*m_lastPassTex[5] = {};
	id<MTLTexture>				m_lastPassView[4] = {};
	// Lazy MSAA resolve (mtl_msaa_lazy_resolve 1): a pass stores multisampled colour without resolving it unless a read
	// of the resolved texture is known to follow (ResolveForRead before StretchRect, readbacks and Present ends the pass
	// with the resolve) or was learned to follow a pass of this target and first pixel shader; a read of a stale
	// resolve first resolves it in a pass of its own (load, store and resolve, nothing drawn) and learns that pass.
	// macOS's OpenGL resolves only when the game blits; resolving at every pass end cost about 4 ms a frame at 8x.
	struct ResolveLearn { CMtlTex *tex; const void *ps; uint64 lastUse; };
	std::vector<ResolveLearn>	m_resolveLearn;
	uint8						m_passLazyResolveMask = 0;	// the open pass's MSAA colour attachments (store action Unknown)
	uint8						m_passResolveHint = 0;		// of those, to resolve when it ends
	bool						m_passSrgb = false;			// the open pass's sRGB write state (its attachment views)
	uint						m_passResolveSampleBytes[4] = {};
	uint						m_statResolvesHint = 0, m_statResolvesLearned = 0, m_statResolvesSkipped = 0, m_statResolvesLate = 0;
	void ResolveForRead( CMtlTex *tex );
	bool ResolveLearned( CMtlTex *tex, const void *ps, bool refresh );
	void LearnPreWait( CMtlTex *tex );
	void PreWaitForPass( const void *ps );	// at the pass's first draw, before it is encoded
	void ForgetTexture( CMtlTex *tex );		// a texture is destroyed: drop it from the learned tables and the pass's targets
	std::atomic<uint64>			&m_statGpuUs = m_handlerState->gpuUs;
	uint64						m_statInflightWaitUs = 0;	// mtl_stats: render thread waiting for a free frame
	// The hitch line (mtl_hitch_ms): what the render thread waited for on the CPU since the last present.
	// Free frame: a frame command buffer to finish (the GPU is behind); readbacks: a command
	// buffer committed and waited for (GetRenderTargetData, texture locks of render targets); serials: occlusion
	// query answers asked for with a flush.
	uint64						m_hitchInflightUs = 0, m_hitchReadbackUs = 0, m_hitchSerialUs = 0;
	uint						m_hitchReadbacks = 0, m_hitchSerialWaits = 0;
	double						m_presentReturnTime = 0;	// IDirect3DDevice9::Present returned (the hitch line: the job's work after it)
	id<MTLBuffer>				m_zeroBuffer = nil;
	uint32						m_vsAttr[16] = {}, m_vsStride[8] = {}, m_vsLength[8] = {};	// vertex input last sent in MtlVSState
	uint32						m_vsLayout = 0;			// its MtlPipelineKey::layout
	uint64						m_vsInputShader = 0;	// and the vertex shader and declaration it was made for (serial; pointer and hash)
	IDirect3DVertexDeclaration9	*m_vsInputDecl = nullptr;
	uint32						m_vsInputDeclHash = 0;
	MtlPSState					m_encPSState;			// the encoder's pixel state block, and its vertex streams (the command
	bool						m_encPSStateSet = false;	// buffer keeps those alive)
	__unsafe_unretained id<MTLBuffer>	m_encStreams[D3D_MAX_STREAMS] = {};
	uint						m_encStreamOffsets[D3D_MAX_STREAMS] = {};
	id<MTLTexture>				m_dummyTex2D = nil, m_dummyTexCube = nil, m_dummyTex3D = nil, m_dummyDepth = nil;

	// per-frame rings for constants and UP data
	std::vector<MtlRing>		m_rings;
	MtlRing						*m_curRing = nullptr;

	// deferred releases (objects referenced by in-flight frames)
	std::vector<std::pair<uint64, id>>	m_graveyard;

	// occlusion queries
	id<MTLBuffer>				m_visBuffer[4] = { nil, nil, nil, nil };
	uint64						m_visBufferSerial[4] = { 0, 0, 0, 0 };
	uint64						m_visBufferGen[4] = { 1, 1, 1, 1 };	// bumped each time a buffer is taken for a new frame
	std::vector<CMtlQuery *>	m_pendingOcclusion;		// ended occlusion queries whose counts are not read yet
	uint64						m_statOcclusionReads = 0, m_statOcclusionHarvested = 0, m_statOcclusionStale = 0;
	void NextVisBuffer();
	void ForgetQuery( CMtlQuery *q );
	int							m_visIndex = 0;
	uint						m_visNext = 0;		// next free slot in m_visBuffer[m_visIndex] (kMtlVisSlots per buffer)
	CMtlQuery					*m_activeOcclusion = nullptr;
	uint						m_activeOcclusionSlot = ~0u;
	// Visibility counting on the open encoder. setVisibilityResultMode:Disabled takes an offset, and Apple GPUs (seen on
	// an M5 Pro) write the pass's count for that offset when the pass ends: "Disabled offset:0" would put a 0 over slot 0,
	// the first occlusion query of the frame, whenever a later pass ended a query, and the occlusion tracker would then
	// hide whatever owned that slot (a prop or an NPC re-queried every frame would stay hidden). Counting is therefore
	// turned off at the offset the encoder last counted into, whose count it does not change.
	uint64						m_statSlotCounts[2][2] = {};	// mtl_queries: counts read from [slot 0, other slots][all, zero]
	void CountSlot( uint slot, uint64 count ) { m_statSlotCounts[slot ? 1 : 0][0]++; if ( !count ) m_statSlotCounts[slot ? 1 : 0][1]++; }
	uint						m_encVisOffset = ~0u;	// byte offset of the encoder's last Counting call; ~0u: none yet
	void SetVisCounting( uint slot );
	void SetVisDisabled();

	// present
	uint						m_backbufferWidth = 0, m_backbufferHeight = 0;
	bool						m_vsync = false;
	std::atomic<int>			&m_drawablesInFlight = m_handlerState->drawablesInFlight;
	uint64						m_presentsDropped = 0;
	uint64						m_statShownLast = 0, m_statOnScreenLast = 0;	// mtl_stats: MtlCountShown totals at the last print
	uint64						m_presentCount = 0;

	// The present thread (vsync off, mtl_present_thread 1), fed through a mailbox (MtlPresentMailbox).
	std::thread					m_presentThread;
	std::shared_ptr<MtlPresentMailbox>	m_mailbox;			// shared with the handlers, which can outlive the device
	id<MTLCommandQueue>			m_presentQueue = nil;		// the thread's own queue: a drawable the display still holds
															// never stalls the frames behind it
	id<MTLRenderPipelineState>	m_presentPipeline = nil;	// drawable blit, made on the render thread
	id<MTLSamplerState>			m_presentNearest = nil, m_presentLinear = nil;
	std::atomic<uint64>			m_presentThreadShown{ 0 }, m_presentThreadNoDrawable{ 0 }, m_presentThreadWaitUs{ 0 };
	std::atomic<uint64>			m_presentThreadStale{ 0 };	// frames whose drain came while the thread waited for a drawable
	uint64						m_statPresentReplacedLast = 0, m_statPresentFailedLast = 0;	// mtl_stats: mailbox totals at the last print

	// statistics
	uint						m_statDraws = 0, m_statPasses = 0, m_statClears = 0, m_statFrames = 0, m_statNoPipeline = 0, m_statNoDrawable = 0;
	double						m_statLastPrint = 0;
	double						m_lastPresentTime = 0, m_lastCacheSave = 0;
	uint						m_hitches = 0;
	double						m_worstHitchMs = 0;
	uint						m_statPipelinesBuilt = 0;
	double						m_statPipelineMs = 0;
	double						m_statWorstPipelineMs = 0;

	// ---- methods (mtldevice.mm) ----
	bool Init( IDirect3DDevice9 *d3d, const D3DPRESENT_PARAMETERS *pp );
	void Shutdown();
	void BeginCommandBuffer();
	void EndPass();
	// bForClear (Clear only): if the bound targets need a new pass, end the open one and note the new pass's targets
	// and size without opening it (m_enc nil, m_passDeferred), so a whole-target clear can open it with clear load
	// actions instead of after an empty pass that loads and stores them.
	void EnsurePass( bool bForClear = false );
	bool						m_passDeferred = false;
	void Commit( bool bWait );
	void Present();
	void EncodeDrawableBlit( id<MTLCommandBuffer> cmd, bool inFrame, CMtlTex *srcTex, id<MTLTexture> src, id<CAMetalDrawable> drawable, id<MTLRenderPipelineState> pso, id<MTLSamplerState> nearest, id<MTLSamplerState> linear );
	void StartPresentThread();
	void StopPresentThread();
	void PresentThreadMain();
	void DrainPresentThread();		// frames copied so far are not shown; waits for the thread's present in flight
	void FlushDrawState();
	bool EncodeDraw( MTLPrimitiveType prim, uint vertexStart, uint vertexCount, id<MTLBuffer> indexBuf, uint indexOffset, MTLIndexType indexType, uint indexCount, int baseVertex );
	void Clear( DWORD Count, const D3DRECT *pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil );
	void *RingAlloc( uint size, uint align, id<MTLBuffer> *pBuf, uint *pOffset );
	void Retire( id obj );
	void ReapGraveyard();
	uint64 CompletedSerial() const { return m_completedSerial.load( std::memory_order_acquire ); }
	void WaitForSerial( uint64 serial );
	id<MTLBlitCommandEncoder> UploadBlit();		// blit encoder in the upload command buffer
	id<MTLBlitCommandEncoder> UploadBlitFor( CMtlTex *tex );	// the same, ordered after what tex depends on (TrackUploadWrite)
	void EndUploadBlit();
	uint						m_uploadBlitOps = 0;	// copies in m_uploadBlit
	id<MTLBlitCommandEncoder> FrameBlit();		// blit encoder in the frame command buffer (ends the pass)
	void EndBlit( id<MTLBlitCommandEncoder> blit );	// ends a FrameBlit encoder (fence update, see m_fence)
	void TouchTexture( CMtlTex *tex );
	// Dependency tracking (see m_encFences)
	void BeginEncoder( id<MTLRenderCommandEncoder> render, id<MTLBlitCommandEncoder> blit );	// after creating a frame encoder
	void EndEncoder();				// before its endEncoding
	void TrackRead( CMtlTex *tex );		// the open frame encoder reads (samples, copies from) tex
	void TrackWrite( CMtlTex *tex );	// the open frame encoder writes (renders into, copies to) tex
	bool UploadNeedsFrame( CMtlTex *tex );	// an upload of tex cannot go into the upload command buffer
	void TrackUploadWrite( CMtlTex *tex );	// the upload blit writes tex
	void WaitFor( const MtlEncRef &ref, bool upload );
	void CountFeedbackBypass( CMtlTex *tex );
	void WaitFence( id<MTLFence> fence, uint32 slot, bool upload );
	void AddReader( CMtlTex *tex );
	bool RefNeedsWait( const MtlEncRef &ref ) const;	// WaitFor would encode a wait in the open render pass
	bool DrawNeedsNewPass();		// the next draw samples a texture whose writer the open pass did not wait for at its start
	bool IsPassTarget( const CMtlTex *tex ) const;
	bool DrawSamplesPassTarget();	// the next draw samples a texture the open pass renders to, without a copy for this pass
	void RestartPassForFeedback();	// copy those textures as they are now and restart the pass, which samples the copies
	id<MTLRenderPipelineState> UtilPipeline( uint64 key, NSString *vs, NSString *fs, MTLRenderPipelineDescriptor *desc );

	// mtlshaders.mm
	void LogSession();
	void InitPipelineCache();
	// The pipeline for a draw: built ahead, waited for if its ahead build is in flight, else built here; nil if it fails.
	id<MTLRenderPipelineState> GetPipeline( const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps );
	id<MTLRenderPipelineState> BuildForDraw( const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps );
	id<MTLDepthStencilState> GetDepthStencil( const MtlDepthStencilKey &key );
	id<MTLSamplerState> GetSampler( const MtlSamplerKey &key );
};

// shader compile helpers (mtlshaders.mm)
bool MtlCompileShader( CMtlDevice *dev, CMtlShader *shader );	// waits for its library (starts its compile if need be)
void MtlWantShader( CMtlShader *shader );						// starts its compile, now or once it is translated
bool MtlShaderCompileDone( CMtlShader *shader );		// no wait: false while its library is still compiling
void MtlShaderWaitReady( CMtlShader *shader );			// translates it here if no worker has started it, else waits
inline void MtlShaderReady( CMtlShader *shader )		// before anything reads the translator's output
{
	if ( shader && shader->m_xlatState.load( std::memory_order_acquire ) != kMtlXlatDone )
		MtlShaderWaitReady( shader );
}
void MtlReleaseShader( CMtlShader *shader );			// the owner's reference (a queued translation is cancelled)
void MtlShaderCacheInit( CMtlDevice *dev );				// the translation cache and workers (InitPipelineCache)
void MtlShaderDropRef( CMtlShader *sh );				// a reference let go of (the last deletes the shader)
void MtlShaderCacheSave( bool wait );					// append this session's new translations to the cache file
void MtlShaderWorkersStop();							// Shutdown: workers finish their shader and exit
void MtlShaderCacheShutdown();							// Shutdown, after the last save: the cache's work is done, its state cleared
void MtlShaderTakeStats( uint64 *waitUs, uint *waits, uint *inline_ );	// this frame's draw-path waits for translations
void MtlShaderStatsLine( char *buf, int len );			// mtl_stats: translations so far
CMtlTex *MtlNewFeedbackCopy( CMtlTex *tex, const char *name = "feedback copy" );	// mtlresources.mm: a sampled-only texture tex can be copied into

// IOSurface / GL interop (mtlinterop.mm)
bool MtlInteropInit();
bool MtlCreateSharedTexture( CMtlDevice *dev, CMtlTex *tex );
void MtlDestroySharedTexture( CMtlTex *tex );
id<MTLTexture> MtlSnapshotSharedTexture( CMtlDevice *dev, CMtlTex *tex, bool srgb );	// the caller waits for the upload fence
bool MtlUISnapshotOnQueue();	// mtl_ui_snapshot: 1 copies in the upload command buffer, 0 on its own queue with a CPU wait
void MtlCountShown( double presentedTime );	// a drawable was presented (its presented handler)
void MtlRendererStarted();		// first frame presented: clears the launcher's Metal start mark
void MtlRendererDeviceReady();	// device and layer up: a normal quit from now on is not a failed start
extern std::atomic<int64> g_mtlLockCopyBytes;		// texture lock copies held (mtl_mem)
extern std::atomic<int64> g_mtlShaderTextBytes;		// shader source text freed after creation (mtl_mem)
extern std::atomic<int64> g_mtlShaderTokensHeld;	// D3D9 tokens of shaders not compiled yet (mtl_mem)
void MtlTestPipelineKey( CMtlDevice *dev, IDirect3DDevice9 *d3d );	// -mtl_test_pipelinekey

// Logging
void MtlLog( const char *fmt, ... ) __attribute__( ( format( printf, 1, 2 ) ) );
void MtlLogQuiet( const char *fmt, ... ) __attribute__( ( format( printf, 1, 2 ) ) );	// stdout only unless mtl_log_console / mtl_debug
extern ConVar mtl_debug;

#endif // TOMETAL_MTLINTERNAL_H
