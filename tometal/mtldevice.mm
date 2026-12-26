//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtldevice.mm: IDirect3DDevice9 on Metal: device creation, frames and render passes, the draw-time
// translation of latched D3D9 state into Metal state, draws, Clear and Present.
//
// D3D9 semantics follow ToGL (togl/linuxwin/dxabstract.cpp, glmgr.cpp) wherever ToGL defines what the
// Mac GL path does today, including the states ToGL ignores (separate alpha blend, blend factor,
// two-sided stencil, per-RT colour masks): those are ignored here too, so -metal draws what GL draws.
// GL-only conventions are not reproduced: Metal, like D3D9, has a top-left framebuffer origin and z in
// [0,1], so there is no y flip, no z remap and no flipped present.
//
//==================================================================================================

#include "mtlinternal.h"
#include "SDL.h"
#include <dlfcn.h>
#include <pthread.h>
#include <sys/time.h>

// SDL 2.0.12+ (the game links sdl2-compat); declared here because the tree's SDL headers predate SDL_metal.h.
typedef void *SDL_MetalView;
extern "C" SDL_MetalView SDLCALL SDL_Metal_CreateView( SDL_Window *window );
extern "C" void SDLCALL SDL_Metal_DestroyView( SDL_MetalView view );
extern "C" void *SDLCALL SDL_Metal_GetLayer( SDL_MetalView view );
#include "appframework/ilaunchermgr.h"
#include "tier0/icommandline.h"
#include "tier1/convar.h"
#include "tier1/strtools.h"
#include "tier1/fmtstr.h"
#include "materialsystem/matqueuetimes_osx.h"
#include <algorithm>

#include "tier0/memdbgon.h"

ConVar mtl_debug( "mtl_debug", "0", FCVAR_NONE, "tometal: 1 logs pipeline builds and pass breaks" );
static ConVar mtl_precise_depth( "mtl_precise_depth", "1", FCVAR_NONE, "tometal: 1 recomputes a vertex's clip z from its w for the standard perspective projection (cViewProj), so the depth of near-coplanar surfaces far from the map origin does not carry fp32 rounding noise (z-fighting labels and decals); 0 leaves z as the shader wrote it" );

// Precise depth: A, B and a tolerance for the vertex-shader epilogue in glsltomsl.cpp, from cViewProj (c8..c11, one
// row per register: c10 = z, c11 = w). For a D3D perspective projection the z row is A times the w row plus B in
// the constant column (A = f / ( f - n ), B = -n * A); then z = A * w + B exactly, and the shader's own z differs
// from that only by rounding. Anything else (an orthographic w row, an oblique near plane, the feature off) gives
// A = 0: z stays as written. The tolerance covers the rounding of world coordinates up to ~32k (a few 1e-3 in clip
// space) and stays far below any deliberate difference between projections (a viewmodel's near plane moves B by
// several units).
static void MtlPreciseDepthParams( const float (*c)[4], float out[3] )
{
	out[0] = out[1] = out[2] = 0.0f;
	if ( !mtl_precise_depth.GetBool() )
		return;
	const double z[3] = { c[10][0], c[10][1], c[10][2] }, w[3] = { c[11][0], c[11][1], c[11][2] };
	const double ww = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
	if ( !( ww > 1e-12 ) )
		return;
	const double a = ( z[0] * w[0] + z[1] * w[1] + z[2] * w[2] ) / ww;
	double r = 0.0;
	for ( int i = 0; i < 3; i++ )
		r += ( z[i] - a * w[i] ) * ( z[i] - a * w[i] );
	const double b = c[10][3] - a * c[11][3];
	if ( !( a > 0.5 && a < 2.0 ) || !( b < 0.0 ) || r > 1e-10 * ww )
		return;
	out[0] = (float)a;
	out[1] = (float)b;
	out[2] = (float)( 0.002 + 1e-6 * ( fabs( c[10][3] ) + fabs( c[11][3] ) ) );
}
static ConVar mtl_stats( "mtl_stats", "0", FCVAR_NONE, "tometal: print per-second frame statistics" );
static ConVar mtl_present_queue( "mtl_present_queue", "1", FCVAR_NONE, "tometal: with vsync off and mtl_present_thread 0, frames waiting to be displayed before a new frame is dropped instead of shown", true, 1, true, 2 );
static ConVar mtl_present_thread( "mtl_present_thread", "1", FCVAR_NONE, "tometal: with vsync off, 1 presents from a separate thread (the render thread never waits for a drawable; a frame is dropped while that thread is busy), 0 presents on the render thread", true, 0, true, 1 );
// 0 is diagnostic only: Metal's own tracking alone showed stale tiles (a black rectangle in xen_fog, a foreign
// blob in water_expensive) in 1 of 2 capture runs. 2 never did but serialises every pass (~18 us each).
static ConVar mtl_fence( "mtl_fence", "1", FCVAR_NONE, "tometal: ordering between encoders: 0 = Metal's own hazard tracking only, 1 = per-texture dependency fences (an encoder waits only for those that wrote what it reads, or used what it writes), 2 = one fence ordering every encoder", true, 0, true, 2 );
int MtlFenceMode() { return mtl_fence.GetInt(); }

const MtlGpuCaps &MtlGpu()
{
	static const MtlGpuCaps s_caps = []
	{
		MtlGpuCaps caps = {};
		caps.emulated = CommandLine()->FindParm( "-mtl_emulate_nonapple" ) != 0;
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		caps.apple = device && [device supportsFamily:MTLGPUFamilyApple1] && !caps.emulated;
		caps.unifiedMemory = device && device.hasUnifiedMemory && !caps.emulated;
		return caps;
	}();
	return s_caps;
}

static ConVar mtl_ui_snapshot( "mtl_ui_snapshot", "1", FCVAR_NONE, "tometal: the Qt UI's IOSurface is copied once per frame: 1 = by the GPU in the upload command buffer, ordered by a fence; 0 = on its own queue, the render thread waiting for it", true, 0, true, 1 );
bool MtlUISnapshotOnQueue() { return mtl_ui_snapshot.GetBool(); }
static ConVar mtl_fence_stage( "mtl_fence_stage", "0", FCVAR_NONE, "tometal: render passes wait for the fences they need before 0 = their vertex stage, 1 = their fragment stage (diagnostic: textures and attachments are only touched there, but only 0 has been checked for hazards)", true, 0, true, 1 );
static MTLRenderStages MtlFenceWaitStage() { return mtl_fence_stage.GetBool() ? MTLRenderStageFragment : MTLRenderStageVertex; }
// Metal documents that render-encoder fence waits on Apple GPUs (iOS) take effect at the encoder's start
// (MTLRenderCommandEncoder.h); Apple-silicon Macs share that GPU. So a wait is never left after a draw: a draw
// that needs one the pass did not take at its start gets a new pass on the same targets.
static ConVar mtl_fence_midpass( "mtl_fence_midpass", "1", FCVAR_NONE, "tometal: a draw that samples a texture whose writer the open pass did not wait for: 1 = end the pass and start another that waits at its start, 0 = wait in the middle of the pass (diagnostic)", true, 0, true, 1 );
static bool MtlPassLabels();
static uint MtlPixelBytes( MTLPixelFormat f );
static ConVar mtl_fence_prewait( "mtl_fence_prewait", "1", FCVAR_NONE, "tometal: with mtl_fence 1, a pass waits at its start for the writers of textures that passes into the same target had to be restarted for (1), instead of being restarted again at the draw that samples them (0)", true, 0, true, 1 );
static ConVar mtl_msaa_lazy_resolve( "mtl_msaa_lazy_resolve", "1", FCVAR_NONE, "tometal: multisampled render targets are resolved 1 = when the resolved texture is read (StretchRect, readbacks, Present), 0 = at the end of every pass", true, 0, true, 1 );
static ConVar mtl_diag_msaa( "mtl_diag_msaa", "0", FCVAR_CHEAT | FCVAR_HIDDEN, "tometal timing diagnostic, wrong images: 1 = multisampled colour is stored without its resolve, 2 = depth and stencil are not stored (DontCare), 3 = both" );
static ConVar mtl_log_deps( "mtl_log_deps", "0", FCVAR_NONE, "tometal: log the next this many passes restarted for a dependency wait, with the texture and its writer (diagnostic)" );
static bool MtlLogDep()
{
	if ( mtl_debug.GetInt() > 1 )
		return true;
	if ( mtl_log_deps.GetInt() <= 0 )
		return false;
	mtl_log_deps.SetValue( mtl_log_deps.GetInt() - 1 );
	return true;
}
static ConVar mtl_log_frame( "mtl_log_frame", "0", FCVAR_NONE, "tometal: 1 logs every draw of the next frame (shaders, textures, targets, viewport, blend), then resets to 0" );
static int s_logFrame;		// 1: log draws until the next Present
static uint64 s_drawableWaitUs;	// mtl_stats: time in nextDrawable (render thread)
static uint s_logDraw;
// Test switches (off by default; read once in Init)
static int s_testGpuFail;		// -mtl_test_gpufail <n>: frame n's command buffer fails on the GPU (simulated)
static int s_testGpuFailFrom;	// -mtl_test_gpufail_from <n>: every frame's from n on (a GPU that stopped)
static int s_testStuckPresent;	// -mtl_test_stuckpresent <n>: the present thread's n-th present command buffer never completes
// -mtl_test_stuckdrain (with -mtl_test_stuckpresent): once that present is committed, the render thread drains the
// present thread at its next Present, as a Reset or a vsync change would while the present is stuck; the thread's own
// timeout for a stuck present is 10 s instead of 3, so the drain gives up first.
static bool s_testStuckDrain;
static std::atomic<int> s_testStuckCommitted{ 0 };		// 1: the stuck present is committed; 2: the test drain ran
static bool s_testLateHandler;	// -mtl_test_latehandler: handlers that run after quit began run 200 ms late; report those after the device was deleted
static std::atomic<int> s_testDeviceDeleted{ 0 }, s_testLateWrites{ 0 }, s_testQuitting{ 0 };
static void MtlTestLateHandler( const char *what )
{
	// Only handlers still to run once quit began are delayed (200 ms): the window a slow handler hits at quit.
	if ( !s_testLateHandler || !s_testQuitting.load() )
		return;
	usleep( 200000 );
	if ( s_testDeviceDeleted.load() )
		fprintf( stderr, "[tometal] test (-mtl_test_latehandler): %s handler ran after the device was deleted (%d so far); it writes only MtlHandlerState / the present mailbox, which it holds\n", what, ++s_testLateWrites );
}
static void MtlInitShownCount();

static const char *MtlTexDesc( IDirect3DBaseTexture9 *bt, char *buf, int n )
{
	CMtlTex *t = bt ? bt->m_tex : nullptr;
	if ( !t )
		return "-";
	V_snprintf( buf, n, "%s %ux%u fmt %d%s", t->m_name, t->m_width, t->m_height, (int)t->m_fmt->d3d, t->m_bRenderTarget ? " rt" : "" );
	return buf;
}

static const char *MtlSurfDesc( IDirect3DSurface9 *s, char *buf, int n )
{
	CMtlTex *t = s ? s->m_tex : nullptr;
	if ( !t )
		return "-";
	V_snprintf( buf, n, "%s mip %u %ux%u fmt %d", t->m_name, s->m_mip, t->m_width, t->m_height, (int)t->m_fmt->d3d );
	return buf;
}

static void MtlLogDraw( IDirect3DDevice9 *d, uint count )
{
	CMtlShader *vs = d->m_vertexShader ? d->m_vertexShader->m_shader : nullptr;
	CMtlShader *ps = d->m_pixelShader ? d->m_pixelShader->m_shader : nullptr;
	const DWORD *rs = d->m_renderStates;
	char b0[128], b1[128], b2[128], b3[128];
	MtlLog( "draw %u (%u idx): vs %s [%s] %016llx | ps %s [%s] %016llx\n", s_logDraw++, count,
		vs ? vs->m_name.c_str() : "-", vs ? vs->m_label.c_str() : "", vs ? (unsigned long long)vs->m_hash : 0ull,
		ps ? ps->m_name.c_str() : "-", ps ? ps->m_label.c_str() : "", ps ? (unsigned long long)ps->m_hash : 0ull );
	MtlLog( "   rt0 %s | rt1 %s | rt2 %s | rt3 %s\n", MtlSurfDesc( d->m_pRenderTargets[0], b0, sizeof( b0 ) ),
		MtlSurfDesc( d->m_pRenderTargets[1], b1, sizeof( b1 ) ), MtlSurfDesc( d->m_pRenderTargets[2], b2, sizeof( b2 ) ),
		MtlSurfDesc( d->m_pRenderTargets[3], b3, sizeof( b3 ) ) );
	MtlLog( "   viewport %u %u %u %u z %.3f..%.3f; blend %u %u/%u op %u; write %x; z %u/%u func %u; srgbw %u; alphatest %u\n",
		(uint)d->m_viewport.X, (uint)d->m_viewport.Y, (uint)d->m_viewport.Width, (uint)d->m_viewport.Height, d->m_viewport.MinZ, d->m_viewport.MaxZ,
		(uint)rs[D3DRS_ALPHABLENDENABLE], (uint)rs[D3DRS_SRCBLEND], (uint)rs[D3DRS_DESTBLEND], (uint)rs[D3DRS_BLENDOP], (uint)rs[D3DRS_COLORWRITEENABLE],
		(uint)rs[D3DRS_ZENABLE], (uint)rs[D3DRS_ZWRITEENABLE], (uint)rs[D3DRS_ZFUNC], (uint)rs[D3DRS_SRGBWRITEENABLE], (uint)rs[D3DRS_ALPHATESTENABLE] );
	for ( uint mask = ps ? ps->m_samplerMask : 0; mask; mask &= mask - 1 )
	{
		const int i = __builtin_ctz( mask );
		const DWORD *ss = d->m_samplerStates[i];
		float lodBias;
		memcpy( &lodBias, &ss[D3DSAMP_MIPMAPLODBIAS], 4 );
		MtlLog( "   s%d %s srgb %u addr %u/%u filt %u/%u/%u aniso %u maxmip %u lodbias %.3f\n", i, MtlTexDesc( d->m_textures[i], b1, sizeof( b1 ) ), (uint)ss[D3DSAMP_SRGBTEXTURE],
			(uint)ss[D3DSAMP_ADDRESSU], (uint)ss[D3DSAMP_ADDRESSV], (uint)ss[D3DSAMP_MINFILTER], (uint)ss[D3DSAMP_MAGFILTER], (uint)ss[D3DSAMP_MIPFILTER],
			(uint)ss[D3DSAMP_MAXANISOTROPY], (uint)ss[D3DSAMP_MAXMIPLEVEL], lodBias );
	}
}
// Render targets the game renders once and then reuses: what is drawn into them is all they
// will hold, so no draw into one is skipped for want of a pipeline. Black Mesa's static shadow map: each light's static
// casters are rendered into it once (CNewRenderer, bStatic) and its later shadow updates copy from it.
static bool MtlNameInList( const char *name, const char *list )
{
	if ( !name || !name[0] )
		return false;
	const size_t n = strlen( name );
	for ( const char *p = list; *p; )
	{
		while ( *p == ',' || *p == ' ' )
			p++;
		const char *e = p;
		while ( *e && *e != ',' && *e != ' ' )
			e++;
		if ( e > p && (size_t)( e - p ) == n && !V_strnicmp( p, name, (int)n ) )
			return true;
		p = e;
	}
	return false;
}

static ConVar mtl_hitch_ms( "mtl_hitch_ms", "50", FCVAR_NONE, "tometal: log frames longer than this (ms) with what the device waited for; 0 = off" );

// Test recorder: present-to-present times of every frame while mtl_test_frametimes is 1.
// mtl_test_frametimes_dump <file> <label> appends "<label> <ms> <ms> ..." to <file> and clears the list; without a
// label it only clears it. For mean and worst-1% comparisons of settings toggled in one session.
// A third argument "t" writes "<label> <unix time of Plat_FloatTime 0> <present time>:<ms> ..." instead, so that frames
// can be matched with the console's timestamps (to tell play frames from level loads).
static ConVar mtl_test_frametimes( "mtl_test_frametimes", "0", FCVAR_HIDDEN, "tometal test: record every frame's present-to-present time" );
static std::mutex s_frameTimesMutex;
static CUtlVector<float> s_frameTimes;
static CUtlVector<double> s_frameStamps;

CON_COMMAND_F( mtl_test_frametimes_dump, "tometal test: append the recorded frame times to <file> as <label>, then clear them", FCVAR_HIDDEN )
{
	std::lock_guard<std::mutex> lock( s_frameTimesMutex );
	if ( args.ArgC() > 2 )
	{
		if ( FILE *fp = fopen( args[1], "a" ) )
		{
			fprintf( fp, "%s", args[2] );
			if ( args.ArgC() > 3 && !V_strcmp( args[3], "t" ) )
			{
				struct timeval tv;
				gettimeofday( &tv, nullptr );
				fprintf( fp, " %.3f", tv.tv_sec + tv.tv_usec / 1e6 - Plat_FloatTime() );
				FOR_EACH_VEC( s_frameTimes, i )
					fprintf( fp, " %.3f:%.3f", s_frameStamps[i], s_frameTimes[i] );
			}
			else
			{
				FOR_EACH_VEC( s_frameTimes, i )
					fprintf( fp, " %.3f", s_frameTimes[i] );
			}
			fprintf( fp, "\n" );
			fclose( fp );
			Msg( "mtl_test_frametimes_dump: %d frames as %s\n", s_frameTimes.Count(), args[2] );
		}
	}
	s_frameTimes.RemoveAll();
	s_frameStamps.RemoveAll();
}

uint64 MtlTakeShaderWaitUs();
uint64 MtlTakePipelineBuildUs( uint *pCount );
uint64 MtlTakePipelineWaitUs( uint *pCount );
void MtlCountPipelineWait( uint64 us );

static IDirect3DDevice9 *g_pMtlD3DDevice = NULL;

void MtlLog( const char *fmt, ... )
{
	char buf[2048];
	va_list args;
	va_start( args, fmt );
	V_vsnprintf( buf, sizeof( buf ), fmt, args );
	va_end( args );
	Msg( "[tometal] %s", buf );
}

// Routine background lines: pipelines built in the background, pipelines left out of the archive,
// the pipeline list saved. They come in bursts while new things come into view, and every line of the game's console
// also goes to the Qt UI's console, which the main thread then waits for (BlackMesaUIInstance::polishSyncAndRender):
// about 22 console lines a second raise the main thread's window-event time per frame from 74 to 197 ms (median).
// So by default they go to stdout only (the terminal, and test logs), not to the game's console.
static ConVar mtl_log_console( "mtl_log_console", "0", FCVAR_NONE,
	"tometal: 1 = routine background lines (pipelines built in the background, left out of the archive, list saved) also go to the game's console; 0 = stdout only" );
std::atomic<uint64> g_mtlQuietLines{ 0 };

void MtlLogQuiet( const char *fmt, ... )
{
	char buf[2048];
	va_list args;
	va_start( args, fmt );
	V_vsnprintf( buf, sizeof( buf ), fmt, args );
	va_end( args );
	if ( mtl_log_console.GetBool() || mtl_debug.GetInt() )
	{
		Msg( "[tometal] %s", buf );
		return;
	}
	// One line (Metal's error descriptions end with a newline of their own).
	int len = V_strlen( buf );
	while ( len > 0 && ( buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ' ) )
		buf[--len] = 0;
	g_mtlQuietLines.fetch_add( 1, std::memory_order_relaxed );
	static const bool s_bTerminal = isatty( fileno( stdout ) ) != 0;
	flockfile( stdout );
	fputs( "[tometal] ", stdout );
	fputs( buf, stdout );
	fputc( '\n', stdout );
	if ( s_bTerminal )
		fflush( stdout );		// a redirected stdout is flushed with the engine's console output at the end of each frame
	funlockfile( stdout );
}

// ------------------------------------------------------------------------------------------------
// D3D9 -> Metal enum tables
// ------------------------------------------------------------------------------------------------

static MTLCompareFunction D3DCmpToMtl( DWORD f )
{
	switch ( f )
	{
		case D3DCMP_NEVER:			return MTLCompareFunctionNever;
		case D3DCMP_LESS:			return MTLCompareFunctionLess;
		case D3DCMP_EQUAL:			return MTLCompareFunctionEqual;
		case D3DCMP_LESSEQUAL:		return MTLCompareFunctionLessEqual;
		case D3DCMP_GREATER:		return MTLCompareFunctionGreater;
		case D3DCMP_NOTEQUAL:		return MTLCompareFunctionNotEqual;
		case D3DCMP_GREATEREQUAL:	return MTLCompareFunctionGreaterEqual;
		case D3DCMP_ALWAYS:			return MTLCompareFunctionAlways;
		default:					return MTLCompareFunctionAlways;
	}
}

static MTLStencilOperation D3DStencilOpToMtl( DWORD op )
{
	switch ( op )
	{
		case D3DSTENCILOP_KEEP:		return MTLStencilOperationKeep;
		case D3DSTENCILOP_ZERO:		return MTLStencilOperationZero;
		case D3DSTENCILOP_REPLACE:	return MTLStencilOperationReplace;
		case D3DSTENCILOP_INCRSAT:	return MTLStencilOperationIncrementClamp;
		case D3DSTENCILOP_DECRSAT:	return MTLStencilOperationDecrementClamp;
		case D3DSTENCILOP_INVERT:	return MTLStencilOperationInvert;
		case D3DSTENCILOP_INCR:		return MTLStencilOperationIncrementWrap;
		case D3DSTENCILOP_DECR:		return MTLStencilOperationDecrementWrap;
		default:					return MTLStencilOperationKeep;
	}
}

// rgbOnlyTarget: the target has no alpha, so destination alpha is 1 (GL_RGB8 / D3D9 X8 formats).
MTLBlendFactor MtlBlendFactor( uint8 f, bool rgbOnlyTarget )
{
	if ( rgbOnlyTarget )
	{
		switch ( f )
		{
			case D3DBLEND_DESTALPHA:	return MTLBlendFactorOne;
			case D3DBLEND_INVDESTALPHA:	return MTLBlendFactorZero;
			case D3DBLEND_SRCALPHASAT:	return MTLBlendFactorZero;		// min( As, 1 - Ad )
			default:					break;
		}
	}
	switch ( f )
	{
		case D3DBLEND_ZERO:			return MTLBlendFactorZero;
		case D3DBLEND_ONE:			return MTLBlendFactorOne;
		case D3DBLEND_SRCCOLOR:		return MTLBlendFactorSourceColor;
		case D3DBLEND_INVSRCCOLOR:	return MTLBlendFactorOneMinusSourceColor;
		case D3DBLEND_SRCALPHA:		return MTLBlendFactorSourceAlpha;
		case D3DBLEND_INVSRCALPHA:	return MTLBlendFactorOneMinusSourceAlpha;
		case D3DBLEND_DESTALPHA:	return MTLBlendFactorDestinationAlpha;
		case D3DBLEND_INVDESTALPHA:	return MTLBlendFactorOneMinusDestinationAlpha;
		case D3DBLEND_DESTCOLOR:	return MTLBlendFactorDestinationColor;
		case D3DBLEND_INVDESTCOLOR:	return MTLBlendFactorOneMinusDestinationColor;
		case D3DBLEND_SRCALPHASAT:	return MTLBlendFactorSourceAlphaSaturated;
		default:					return MTLBlendFactorOne;
	}
}

MTLBlendOperation MtlBlendOp( uint8 op )
{
	switch ( op )
	{
		case D3DBLENDOP_ADD:		return MTLBlendOperationAdd;
		case D3DBLENDOP_SUBTRACT:	return MTLBlendOperationSubtract;
		case D3DBLENDOP_REVSUBTRACT:return MTLBlendOperationReverseSubtract;
		case D3DBLENDOP_MIN:		return MTLBlendOperationMin;
		case D3DBLENDOP_MAX:		return MTLBlendOperationMax;
		default:					return MTLBlendOperationAdd;
	}
}

// ------------------------------------------------------------------------------------------------
// Utility shaders (clear, present, blit)
// ------------------------------------------------------------------------------------------------

// Apply the D3D ramp only to the presented image, including in a window. The present
// thread may be reading the previous frame while the game changes the ramp.
static std::mutex s_gammaMutex;
static D3DGAMMARAMP s_gammaRamp;
static bool s_bUseGammaRamp;

static const char *s_utilSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct UtilVOut { float4 pos [[position]]; float2 uv; };

// Fullscreen triangle; uv (0,0) is the top-left texel, as for D3D9 and Metal textures.
vertex UtilVOut util_fullscreen_vs( uint vid [[vertex_id]] )
{
	float2 p = float2( ( vid << 1 ) & 2, vid & 2 );
	UtilVOut o;
	o.pos = float4( p * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 ), 0.0, 1.0 );
	o.uv = p;
	return o;
}

struct ClearParams { float4 color; float depth; };

struct ClearVOut { float4 pos [[position]]; };
vertex ClearVOut util_clear_vs( uint vid [[vertex_id]], constant ClearParams &p [[buffer(0)]] )
{
	float2 q = float2( ( vid << 1 ) & 2, vid & 2 );
	ClearVOut o;
	o.pos = float4( q * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 ), p.depth, 1.0 );
	return o;
}

struct ClearOut { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]]; };
fragment ClearOut util_clear_fs( constant ClearParams &p [[buffer(0)]] )
{
	ClearOut o; o.c0 = p.color; o.c1 = p.color; o.c2 = p.color; o.c3 = p.color;
	return o;
}

fragment float4 util_blit_fs( UtilVOut in [[stage_in]], texture2d<float> src [[texture(0)]], sampler s [[sampler(0)]],
	constant ushort *ramp [[buffer(0)]], constant uint &enabled [[buffer(1)]] )
{
	float4 color = src.sample( s, in.uv );
	if ( enabled )
	{
		uint3 index = uint3( saturate( color.rgb ) * 255.0f + 0.5f );
		color.rgb = float3( ramp[index.r], ramp[256 + index.g], ramp[512 + index.b] ) / 65535.0f;
	}
	return color;
}

// StretchRect with source and destination rects: a quad in destination pixels, uv in source texels.
struct BlitRect { float4 dst; float4 src; float2 dstSize; float2 srcSize; };
vertex UtilVOut util_rect_vs( uint vid [[vertex_id]], constant BlitRect &r [[buffer(0)]] )
{
	float2 q = float2( vid & 1, ( vid >> 1 ) & 1 );
	float2 d = mix( r.dst.xy, r.dst.zw, q ) / r.dstSize;
	UtilVOut o;
	o.pos = float4( d.x * 2.0 - 1.0, 1.0 - d.y * 2.0, 0.0, 1.0 );
	o.uv = mix( r.src.xy, r.src.zw, q ) / r.srcSize;
	return o;
}
)MSL";

id<MTLRenderPipelineState> CMtlDevice::UtilPipeline( uint64 key, NSString *vs, NSString *fs, MTLRenderPipelineDescriptor *desc )
{
	auto it = m_utilPipelines.find( key );
	if ( it != m_utilPipelines.end() )
		return it->second;
	desc.vertexFunction = [m_utilLibrary newFunctionWithName:vs];
	desc.fragmentFunction = fs ? [m_utilLibrary newFunctionWithName:fs] : nil;
	NSError *err = nil;
	id<MTLRenderPipelineState> ps = [m_device newRenderPipelineStateWithDescriptor:desc error:&err];
	if ( !ps )
		MtlLog( "utility pipeline %s/%s failed: %s\n", [vs UTF8String], fs ? [fs UTF8String] : "-", [[err localizedDescription] UTF8String] );
	m_utilPipelines[key] = ps;
	return ps;
}

// ------------------------------------------------------------------------------------------------
// Init / shutdown
// ------------------------------------------------------------------------------------------------

bool CMtlDevice::Init( IDirect3DDevice9 *d3d, const D3DPRESENT_PARAMETERS *pp )
{
	m_d3d = d3d;
	m_device = MTLCreateSystemDefaultDevice();
	if ( !m_device )
	{
		Warning( "tometal: no Metal device\n" );
		return false;
	}
	m_queue = [m_device newCommandQueueWithMaxCommandBufferCount:64];
	m_uploadQueue = [m_device newCommandQueue];
	m_queue.label = @"tometal";
	// -mtl_test_inflight <1..3> (test only): fewer frame command buffers in flight.
	m_maxInflight = MAX( 1, MIN( 3, CommandLine()->ParmValue( "-mtl_test_inflight", 3 ) ) );
	m_inflight = dispatch_semaphore_create( m_maxInflight );

	NSError *err = nil;
	MTLCompileOptions *opts = [MTLCompileOptions new];
	m_utilLibrary = [m_device newLibraryWithSource:[NSString stringWithUTF8String:s_utilSource] options:opts error:&err];
	if ( !m_utilLibrary )
	{
		Warning( "tometal: utility shaders failed: %s\n", [[err localizedDescription] UTF8String] );
		return false;
	}

	m_fence = [m_device newFence];
	m_uploadFence = [m_device newFence];
	for ( uint i = 0; i < kMtlFencePool; i++ )
		m_encFences[i] = [m_device newFence];
	// A zero vertex stream for streams with no buffer.
	m_zeroBuffer = [m_device newBufferWithLength:256 options:MTLResourceStorageModeShared];
	memset( [m_zeroBuffer contents], 0, 256 );

	// 1x1 textures bound for samplers with no texture: GL samples (0,0,0,1) from an unbound unit.
	{
		const uint8 black[4] = { 0, 0, 0, 255 };
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1 height:1 mipmapped:NO];
		m_dummyTex2D = [m_device newTextureWithDescriptor:td];
		[m_dummyTex2D replaceRegion:MTLRegionMake2D( 0, 0, 1, 1 ) mipmapLevel:0 withBytes:black bytesPerRow:4];
		MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm size:1 mipmapped:NO];
		m_dummyTexCube = [m_device newTextureWithDescriptor:cd];
		for ( int f = 0; f < 6; f++ )
			[m_dummyTexCube replaceRegion:MTLRegionMake2D( 0, 0, 1, 1 ) mipmapLevel:0 slice:f withBytes:black bytesPerRow:4 bytesPerImage:4];
		MTLTextureDescriptor *vd = [MTLTextureDescriptor new];
		vd.textureType = MTLTextureType3D;
		vd.pixelFormat = MTLPixelFormatBGRA8Unorm;
		vd.width = vd.height = vd.depth = 1;
		m_dummyTex3D = [m_device newTextureWithDescriptor:vd];
		[m_dummyTex3D replaceRegion:MTLRegionMake3D( 0, 0, 0, 1, 1, 1 ) mipmapLevel:0 slice:0 withBytes:black bytesPerRow:4 bytesPerImage:4];
		MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:1 height:1 mipmapped:NO];
		dd.storageMode = MTLStorageModePrivate;
		dd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
		m_dummyDepth = [m_device newTextureWithDescriptor:dd];
	}

	for ( int i = 0; i < 4; i++ )
		m_visBuffer[i] = [m_device newBufferWithLength:8 * 4096 options:MTLResourceStorageModeShared];

	// The layer: SDL's Metal view on the game window (sdlmgr creates it with SDL_WINDOW_METAL under -metal).
	SDL_Window *window = (SDL_Window *)g_pLauncherMgr->GetWindowRef();
	if ( window )
	{
		// The launcher decides the renderer before sdlmgr makes the window, so this is a Metal window.
		if ( SDL_GetWindowFlags( window ) & SDL_WINDOW_OPENGL )
			Warning( "tometal: the game window was made for OpenGL (it has a GL context); expected a Metal window\n" );
		else
			MtlLog( "game window: Metal (no GL context)\n" );
		SDL_MetalView view = SDL_Metal_CreateView( window );
		if ( view )
		{
			m_view = view;
			m_layer = (__bridge CAMetalLayer *)SDL_Metal_GetLayer( view );
		}
	}
	if ( !m_layer )
	{
		Warning( "tometal: no CAMetalLayer for the game window (%s)\n", SDL_GetError() );
		return false;
	}
	m_layer.device = m_device;
	m_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
	m_layer.framebufferOnly = YES;
	m_layer.maximumDrawableCount = 3;
	m_layer.allowsNextDrawableTimeout = YES;
	m_layer.displaySyncEnabled = NO;

	InitPipelineCache();
	StartPresentThread();
	MtlRendererDeviceReady();
	if ( CommandLine()->FindParm( "-mtl_test_pipelinekey" ) )
		MtlTestPipelineKey( this, d3d );

	MtlInitShownCount();
	s_testGpuFail = CommandLine()->ParmValue( "-mtl_test_gpufail", 0 );
	s_testGpuFailFrom = CommandLine()->ParmValue( "-mtl_test_gpufail_from", 0 );
	s_testStuckPresent = CommandLine()->ParmValue( "-mtl_test_stuckpresent", 0 );
	s_testStuckDrain = CommandLine()->FindParm( "-mtl_test_stuckdrain" ) != 0;
	s_testLateHandler = CommandLine()->FindParm( "-mtl_test_latehandler" ) != 0;
	MtlLog( "device %s (%s%s, %s memory, %s blending), layer drawable %.0fx%.0f, backbuffer %ux%u, %u samples\n", [[m_device name] UTF8String],
		MtlGpu().apple ? "Apple GPU" : "Mac2 GPU", MtlGpu().emulated ? " emulated by -mtl_emulate_nonapple" : "",
		MtlGpu().unifiedMemory ? "unified" : "discrete", m_bProgrammableBlend ? "programmable" : "fixed-function",
		m_layer.drawableSize.width, m_layer.drawableSize.height, pp->BackBufferWidth, pp->BackBufferHeight, pp->MultiSampleType ? pp->MultiSampleType : 1 );
	return true;
}

// The session's shader and pop-in totals (Shutdown, and mtl_mem: a quit can leave through _exit, skipping Shutdown).
void CMtlDevice::LogSession()
{
	char line[512];
	MtlShaderStatsLine( line, sizeof( line ) );
	MtlLog( "session: %llu routine background lines went to stdout only (mtl_log_console 0)\n", (unsigned long long)g_mtlQuietLines.load() );
	MtlLog( "session: %s; shaders %u compiled; %u family members (%u family programs)\n", line,
		m_shadersCompiled.load(), m_familyMembers.load(), m_familyPrograms.load() );
	std::lock_guard<std::mutex> lock( m_pipelineMutex );
	MtlLog( "session: pipelines %u: %u built ahead (%u of them draws' own in the background, %u failed, %.0f ms compiling), "
		"%u built for draws, %u draws waited for an ahead build, %u changes to a general pipeline (%u without the draw's family "
		"variant); %zu vertex input layouts\n",
		(uint)m_pipelines.size(), m_aheadBuilt, m_laterBuilt, m_aheadFailed, m_aheadMs, m_statPlayBuilds.load(), m_statPlayWaits.load(),
		m_statGeneralDraws.load(), m_statVariantFallbacks.load(), m_layouts.size() );
}

void CMtlDevice::Shutdown()
{
	EndPass();
	Commit( true );
	if ( m_cmdSlotHandedOn )
	{
		// A split frame never continued: give its slot back, so the semaphore is released at its starting count.
		m_cmdSlotHandedOn = false;
		dispatch_semaphore_signal( m_inflight );
	}
	StopPresentThread();
	// The ahead builds hold this device in their blocks: stop them and let what is in flight finish.
	{
		std::lock_guard<std::mutex> lock( m_pipelineMutex );
		m_stopAhead = true;
		for ( std::deque<AheadBuild> *q : { &m_aheadQueue, &m_aheadLater } )
		{
			for ( AheadBuild &b : *q )
			{
				MtlShaderDropRef( b.vs );
				MtlShaderDropRef( b.ps );
			}
			q->clear();
		}
	}
	if ( m_aheadGroup )
		dispatch_group_wait( m_aheadGroup, DISPATCH_TIME_FOREVER );
	{
		std::lock_guard<std::mutex> lock( m_familyMutex );
		for ( auto &f : m_families )
			if ( f.second )
				MtlReleaseShader( f.second );
		m_families.clear();
	}
	MtlShaderWorkersStop();		// they finish the shader in hand; the queued ones stay untranslated
	LogSession();
	MtlShaderCacheSave( true );
	MtlShaderCacheShutdown();
	ReapGraveyard();
	if ( m_view )
	{
		SDL_Metal_DestroyView( (SDL_MetalView)m_view );
		m_view = nullptr;
	}
	m_layer = nil;
}

// ------------------------------------------------------------------------------------------------
// Command buffers, passes, uploads
// ------------------------------------------------------------------------------------------------

void CMtlDevice::BeginCommandBuffer()
{
	if ( m_cmd )
		return;
	if ( m_cmdSlotHandedOn )
		m_cmdSlotHandedOn = false;		// the rest of a frame split by CommitForOcclusion: its slot is still held
	else
	{
		const double tWait = Plat_FloatTime();
		dispatch_semaphore_wait( m_inflight, DISPATCH_TIME_FOREVER );
		const uint64 inflightUs = (uint64)( ( Plat_FloatTime() - tWait ) * 1e6 );
		m_statInflightWaitUs += inflightUs;
		m_hitchInflightUs += inflightUs;
	}
	m_cmd = [m_queue commandBuffer];
	m_frameSerial = m_nextSerial++;
	const uint64 serial = m_frameSerial;
	dispatch_semaphore_t sem = m_inflight;
	std::shared_ptr<std::atomic<bool>> signals = std::make_shared<std::atomic<bool>>( true );
	m_cmdSignals = signals;
	std::shared_ptr<MtlHandlerState> hs = m_handlerState;		// never the device: the handler may outlive it
	[m_cmd addCompletedHandler:^( id<MTLCommandBuffer> cb )
	{
		MtlTestLateHandler( "a frame command buffer's completed" );
		if ( cb.GPUEndTime > cb.GPUStartTime )
		{
			const uint64 us = (uint64)( ( cb.GPUEndTime - cb.GPUStartTime ) * 1e6 );
			hs->gpuUs.fetch_add( us, std::memory_order_relaxed );
			hs->hitchGpuUs.fetch_add( us, std::memory_order_relaxed );
			uint64 most = hs->hitchGpuMaxUs.load( std::memory_order_relaxed );
			while ( us > most && !hs->hitchGpuMaxUs.compare_exchange_weak( most, us, std::memory_order_relaxed ) )
				;
		}
		uint64 prev = hs->completedSerial.load( std::memory_order_relaxed );
		while ( prev < serial && !hs->completedSerial.compare_exchange_weak( prev, serial, std::memory_order_release ) )
			;
		if ( cb.status == MTLCommandBufferStatusError )
			Warning( "tometal: command buffer %llu failed: %s\n", serial, [[cb.error localizedDescription] UTF8String] );
		if ( signals->load( std::memory_order_acquire ) )
			dispatch_semaphore_signal( sem );
	}];
	ReapGraveyard();
	PurgeDeadShaderPipelines();
}

void CMtlDevice::WaitForSerial( uint64 serial )
{
	if ( serial == 0 || CompletedSerial() >= serial )
		return;
	if ( serial == m_frameSerial && m_cmd )
		Commit( false );
	const double tWait = Plat_FloatTime();
	while ( CompletedSerial() < serial )
		usleep( 50 );
	m_hitchSerialUs += (uint64)( ( Plat_FloatTime() - tWait ) * 1e6 );
	m_hitchSerialWaits++;
}

void CMtlDevice::Retire( id obj )
{
	if ( obj )
		m_graveyard.push_back( std::make_pair( m_frameSerial ? m_frameSerial : m_nextSerial - 1, obj ) );
}

void CMtlDevice::ReapGraveyard()
{
	const uint64 done = CompletedSerial();
	size_t keep = 0;
	for ( size_t i = 0; i < m_graveyard.size(); i++ )
	{
		if ( m_graveyard[i].first > done )
			m_graveyard[keep++] = m_graveyard[i];
	}
	m_graveyard.resize( keep );
}

id<MTLBlitCommandEncoder> CMtlDevice::UploadBlit()
{
	if ( !m_uploadBlit )
	{
		if ( !m_uploadCmd )
		{
			m_uploadCmd = [m_queue commandBuffer];
			const uint64 serial = m_frameSerial;
			std::shared_ptr<MtlHandlerState> hs = m_handlerState;
			[m_uploadCmd addCompletedHandler:^( id<MTLCommandBuffer> )
			{
				uint64 prev = hs->uploadCompletedSerial.load( std::memory_order_relaxed );
				while ( prev < serial && !hs->uploadCompletedSerial.compare_exchange_weak( prev, serial, std::memory_order_release ) )
					;
			}];
		}
		m_uploadBlit = [m_uploadCmd blitCommandEncoder];
		m_uploadMode = MtlFenceMode();
		m_uploadBlitSeq++;
		m_uploadBlitOps = 0;
		// The upload blits run one after another, so waiting for the newest one covers the earlier ones.
		[m_uploadBlit waitForFence:m_uploadFence];
		if ( m_uploadMode == 2 )
			[m_uploadBlit waitForFence:m_fence];
	}
	return m_uploadBlit;
}

void CMtlDevice::EndUploadBlit()
{
	if ( !m_uploadBlit )
		return;
	[m_uploadBlit updateFence:m_uploadFence];
	if ( m_uploadMode == 2 )
		[m_uploadBlit updateFence:m_fence];
	[m_uploadBlit endEncoding];
	m_uploadBlit = nil;
}

id<MTLBlitCommandEncoder> CMtlDevice::UploadBlitFor( CMtlTex *tex )
{
	UploadBlit();
	if ( m_uploadBlitOps && m_uploadMode == 1 )
	{
		// Fence waits are kept at the start of an encoder (see mtl_fence_midpass): if this upload must wait for
		// something the open upload blit did not, the next copies go into a new one, chained after it.
		bool wait = false;
		auto needs = [&]( const MtlEncRef &r )
		{
			if ( !r.id || r.id == kMtlUploadEnc || r.serial <= CompletedSerial() )
				return false;
			return m_slotUploadWaitedBy[r.id % kMtlFencePool] != m_uploadBlitSeq;
		};
		wait = needs( tex->m_writer );
		for ( size_t i = 0; i < tex->m_readers.size() && !wait; i++ )
			wait = needs( tex->m_readers[i] );
		if ( wait )
		{
			EndUploadBlit();
			UploadBlit();
		}
	}
	TrackUploadWrite( tex );
	m_uploadBlitOps++;
	return m_uploadBlit;
}

id<MTLBlitCommandEncoder> CMtlDevice::FrameBlit()
{
	BeginCommandBuffer();
	if ( m_enc && mtl_debug.GetInt() )
		MtlLog( "pass break for a frame blit after %u draws\n", m_nDrawsInPass );
	EndPass();
	m_passStartReason = "after-blit";
	id<MTLBlitCommandEncoder> blit = [m_cmd blitCommandEncoder];
	BeginEncoder( nil, blit );
	return blit;
}

void CMtlDevice::EndBlit( id<MTLBlitCommandEncoder> blit )
{
	EndEncoder();
	[blit endEncoding];
}

void CMtlDevice::TouchTexture( CMtlTex *tex )
{
	tex->m_lastUseSerial.store( m_frameSerial, std::memory_order_relaxed );
}

// ------------------------------------------------------------------------------------------------
// Dependency tracking between encoders (mtl_fence 1; see CMtlDevice::m_encFences)
//
// Fences only order work in one queue, in submission order: an encoder may wait for encoders of its own
// command buffer encoded before it, and for those of command buffers committed before its own. The upload
// command buffer is committed before the frame's, so the upload blit never waits for an encoder of the open
// frame (UploadNeedsFrame sends such uploads into the frame), and frame encoders may wait for it.
// A fence slot is shared by encoder ids kMtlFencePool apart. Waiting for a slot that a later encoder took
// waits for that later one, which is encoded or committed before the waiter as well: later than needed, never
// a deadlock. Waits for encoders whose command buffer has completed are skipped.
// ------------------------------------------------------------------------------------------------

void CMtlDevice::BeginEncoder( id<MTLRenderCommandEncoder> render, id<MTLBlitCommandEncoder> blit )
{
	Assert( !m_curEnc );
	m_curEnc = ++m_encCount;
	m_curEncMode = MtlFenceMode();
	m_curRender = render;
	m_curBlit = blit;
	const uint slot = (uint)( m_curEnc % kMtlFencePool );
	m_encFenceId[slot] = m_curEnc;
	m_encFenceSerial[slot] = m_frameSerial;
	if ( m_curEncMode == 2 )
	{
		if ( render )
			[render waitForFence:m_fence beforeStages:MtlFenceWaitStage()];
		else
			[blit waitForFence:m_fence];
	}
}

void CMtlDevice::EndEncoder()
{
	if ( !m_curEnc )
		return;
	id<MTLFence> fence = ( m_curEncMode == 2 ) ? m_fence : ( m_curEncMode == 1 ? m_encFences[m_curEnc % kMtlFencePool] : nil );
	if ( fence )
	{
		if ( m_curRender )
			[m_curRender updateFence:fence afterStages:MTLRenderStageFragment];
		else
			[m_curBlit updateFence:fence];
	}
	m_curRender = nil;
	m_curBlit = nil;
	m_curEnc = 0;
}

void CMtlDevice::WaitFence( id<MTLFence> fence, uint32 slot, bool upload )
{
	uint64 &waitedBy = upload ? m_slotUploadWaitedBy[slot] : m_slotWaitedBy[slot];
	const uint64 me = upload ? m_uploadBlitSeq : m_curEnc;
	if ( waitedBy == me )
		return;
	waitedBy = me;
	if ( upload )
		[m_uploadBlit waitForFence:fence];
	else if ( m_curRender )
	{
		if ( m_nDrawsInPass )
			m_statMidPassWaits++;
		[m_curRender waitForFence:fence beforeStages:MtlFenceWaitStage()];
	}
	else
		[m_curBlit waitForFence:fence];
	m_statFenceWaits++;
}

void CMtlDevice::WaitFor( const MtlEncRef &ref, bool upload )
{
	if ( !ref.id || ( upload ? m_uploadMode : m_curEncMode ) != 1 )
		return;
	if ( ref.id == kMtlUploadEnc )
	{
		// The upload blit itself is ordered after every earlier one (UploadBlit).
		if ( !upload && ref.serial > m_uploadCompletedSerial.load( std::memory_order_acquire ) )
			WaitFence( m_uploadFence, kMtlFencePool, false );
		return;
	}
	if ( ref.id == m_curEnc && !upload )
		return;
	if ( ref.serial <= CompletedSerial() )
		return;
	WaitFence( m_encFences[ref.id % kMtlFencePool], (uint32)( ref.id % kMtlFencePool ), upload );
}

bool CMtlDevice::RefNeedsWait( const MtlEncRef &ref ) const
{
	if ( !ref.id || m_curEncMode != 1 || ref.id == m_curEnc )
		return false;
	uint32 slot;
	if ( ref.id == kMtlUploadEnc )
	{
		if ( ref.serial <= m_uploadCompletedSerial.load( std::memory_order_acquire ) )
			return false;
		slot = kMtlFencePool;
	}
	else
	{
		if ( ref.serial <= CompletedSerial() )
			return false;
		slot = (uint32)( ref.id % kMtlFencePool );
	}
	return m_slotWaitedBy[slot] != m_curEnc;
}

bool CMtlDevice::DrawNeedsNewPass()
{
	IDirect3DDevice9 *d = m_d3d;
	CMtlShader *ps = d->m_pixelShader ? d->m_pixelShader->m_shader : nullptr;
	if ( !m_enc || !ps || !m_nDrawsInPass || m_curEncMode != 1 || !mtl_fence_midpass.GetBool() )
		return false;
	bool restart = false;
	for ( uint mask = MtlDrawSamplerMask( d->m_pixelShader ) & ( d->m_nDirtyTextures | d->m_nDirtySamplers ); mask; mask &= mask - 1 )
	{
		IDirect3DBaseTexture9 *bt = d->m_textures[__builtin_ctz( mask )];
		CMtlTex *tex = bt ? bt->m_tex : nullptr;
		if ( !tex )
			continue;
		if ( tex->m_ioSurface )
		{
			// The UI snapshot: copied by this frame's upload blit (perhaps by this very bind).
			if ( MtlUISnapshotOnQueue() && RefNeedsWait( MtlEncRef{ kMtlUploadEnc, m_frameSerial } ) )
			{
				if ( MtlLogDep() )
				{
					CMtlTex *t = m_passTex[0] ? m_passTex[0] : m_passTex[4];
					MtlLog( "dependency: frame %llu pass '%s' (enc %llu) draw %u samples s%d, the UI snapshot '%s'\n",
						(unsigned long long)m_presentCount, t ? t->m_name : "?", (unsigned long long)m_curEnc, m_nDrawsInPass, __builtin_ctz( mask ), tex->m_name );
				}
				return true;
			}
			continue;
		}
		if ( !tex->m_readers.empty() && tex->m_readers.back().id == m_curEnc )
			continue;		// already read (and waited for) in this pass
		if ( RefNeedsWait( tex->m_writer ) )
		{
			if ( MtlLogDep() )
			{
				CMtlTex *t = m_passTex[0] ? m_passTex[0] : m_passTex[4];
				MtlLog( "dependency: frame %llu pass '%s' (enc %llu) draw %u samples s%d '%s', written by enc %llu (%llu encoders back, serial %llu of %llu)\n",
					(unsigned long long)m_presentCount, t ? t->m_name : "?", (unsigned long long)m_curEnc, m_nDrawsInPass, __builtin_ctz( mask ), tex->m_name,
					(unsigned long long)tex->m_writer.id, (unsigned long long)( m_curEnc - tex->m_writer.id ),
					(unsigned long long)tex->m_writer.serial, (unsigned long long)m_frameSerial );
			}
			LearnPreWait( tex );
			restart = true;
		}
	}
	return restart;
}

void CMtlDevice::LearnPreWait( CMtlTex *tex )
{
	CMtlTex *target = m_passTex[0] ? m_passTex[0] : m_passTex[4];
	if ( !target || !m_passPreWaitDone || !mtl_fence_prewait.GetBool() )
		return;
	for ( PassPreWait &p : m_passPreWaits )
	{
		if ( p.target == target && p.ps == m_passFirstPS && p.tex == tex )
		{
			p.lastUse = m_presentCount;
			return;
		}
	}
	if ( m_passPreWaits.size() >= kMtlPreWaitMax )
	{
		// Replace the entry used longest ago.
		size_t oldest = 0;
		for ( size_t i = 1; i < m_passPreWaits.size(); i++ )
			if ( m_passPreWaits[i].lastUse < m_passPreWaits[oldest].lastUse )
				oldest = i;
		m_passPreWaits.erase( m_passPreWaits.begin() + oldest );
	}
	m_passPreWaits.push_back( PassPreWait{ target, m_passFirstPS, tex, m_presentCount } );
}

void CMtlDevice::PreWaitForPass( const void *ps )
{
	// Only before anything is drawn in the pass (a partial clear draws a quad): waits stay at an encoder's start.
	if ( m_passPreWaitDone || m_nDrawsInPass )
		return;
	m_passPreWaitDone = true;
	m_passFirstPS = ps;
	m_nPassPreWaited = 0;
	CMtlTex *target = m_passTex[0] ? m_passTex[0] : m_passTex[4];
	if ( !target || m_curEncMode != 1 || !mtl_fence_prewait.GetBool() || m_passPreWaits.empty() )
		return;
	for ( size_t i = 0; i < m_passPreWaits.size(); )
	{
		PassPreWait &p = m_passPreWaits[i];
		if ( m_presentCount - p.lastUse > kMtlPreWaitFrames )
		{
			m_passPreWaits.erase( m_passPreWaits.begin() + i );
			continue;
		}
		if ( p.target == target && p.ps == ps && !IsPassTarget( p.tex ) )
		{
			const bool wait = RefNeedsWait( p.tex->m_writer );
			if ( wait )
			{
				WaitFor( p.tex->m_writer, false );
				m_statPreWaits++;
			}
			if ( m_nPassPreWaited < (int)ARRAYSIZE( m_passPreWaited ) )
			{
				m_passPreWaitedEncoded[m_nPassPreWaited] = wait;
				m_passPreWaited[m_nPassPreWaited++] = p.tex;
			}
		}
		i++;
	}
}

bool CMtlDevice::ResolveLearned( CMtlTex *tex, const void *ps, bool refresh )
{
	for ( size_t i = 0; i < m_resolveLearn.size(); )
	{
		ResolveLearn &r = m_resolveLearn[i];
		if ( m_presentCount - r.lastUse > kMtlPreWaitFrames )
		{
			m_resolveLearn.erase( m_resolveLearn.begin() + i );
			continue;
		}
		if ( r.tex == tex && r.ps == ps )
		{
			if ( refresh )
				r.lastUse = m_presentCount;
			return true;
		}
		i++;
	}
	return false;
}

void CMtlDevice::ResolveForRead( CMtlTex *tex )
{
	if ( !tex || !tex->m_resolve )
		return;
	if ( m_enc && m_passLazyResolveMask )
	{
		// The open pass renders to it: it resolves when it ends, now.
		bool target = false;
		for ( int i = 0; i < 4; i++ )
		{
			if ( m_passTex[i] == tex && ( m_passLazyResolveMask & ( 1u << i ) ) )
			{
				m_passResolveHint |= (uint8)( 1u << i );
				target = true;
			}
		}
		if ( target )
			EndPass();		// resolves if the pass drew; a pass that drew nothing leaves a stale resolve for below
	}
	if ( !tex->m_resolveStale )
	{
		if ( tex->m_resolvedByLearn )
		{
			ResolveLearned( tex, tex->m_resolvedByLearnPS, true );		// the learned resolve was used: keep it
			tex->m_resolvedByLearn = false;
		}
		return;
	}
	// A pass stored the samples without resolving them: resolve in a pass of its own, through the same views.
	BeginCommandBuffer();
	EndPass();
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	MTLRenderPassColorAttachmentDescriptor *ca = rp.colorAttachments[0];
	ca.texture = tex->RenderTexture( tex->m_resolveSrgb );
	ca.resolveTexture = tex->ResolveTexture( tex->m_resolveSrgb );
	ca.loadAction = MTLLoadActionLoad;
	ca.storeAction = MTLStoreActionStoreAndMultisampleResolve;
	id<MTLRenderCommandEncoder> enc = [m_cmd renderCommandEncoderWithDescriptor:rp];
	if ( MtlPassLabels() )
		enc.label = [NSString stringWithFormat:@"resolve %s", tex->m_name[0] ? tex->m_name : "unnamed"];
	BeginEncoder( enc, nil );
	TrackWrite( tex );
	EndEncoder();
	[enc endEncoding];
	tex->m_resolveStale = false;
	tex->m_resolvedByLearn = false;
	m_statResolvesLate++;
	m_statResolveBytes += (uint64)tex->m_width * tex->m_height * MtlPixelBytes( ca.resolveTexture.pixelFormat );
	m_statLoadBytes += (uint64)tex->m_width * tex->m_height * tex->m_samples * MtlPixelBytes( ca.texture.pixelFormat );
	m_statStoreBytes += (uint64)tex->m_width * tex->m_height * tex->m_samples * MtlPixelBytes( ca.texture.pixelFormat );
	// Next time, resolve at the end of the pass that left it stale.
	if ( !ResolveLearned( tex, tex->m_staleKeyPS, true ) )
	{
		if ( m_resolveLearn.size() >= kMtlPreWaitMax )
			m_resolveLearn.erase( m_resolveLearn.begin() );
		m_resolveLearn.push_back( ResolveLearn{ tex, tex->m_staleKeyPS, m_presentCount } );
	}
}

void CMtlDevice::ForgetTexture( CMtlTex *tex )
{
	for ( size_t i = 0; i < m_resolveLearn.size(); )
	{
		if ( m_resolveLearn[i].tex == tex )
			m_resolveLearn.erase( m_resolveLearn.begin() + i );
		else
			i++;
	}
	for ( int i = 0; i < 5; i++ )
	{
		if ( m_lastPassTex[i] == tex )
			m_lastPassTex[i] = nullptr;
		if ( m_passTex[i] == tex )
			m_passTex[i] = nullptr;		// the pass can still be open: EndPass resolves it, without writing to tex
	}
	for ( size_t i = 0; i < m_passPreWaits.size(); )
	{
		if ( m_passPreWaits[i].target == tex || m_passPreWaits[i].tex == tex )
			m_passPreWaits.erase( m_passPreWaits.begin() + i );
		else
			i++;
	}
	for ( int i = 0; i < m_nPassPreWaited; i++ )
		if ( m_passPreWaited[i] == tex )
			m_passPreWaited[i] = nullptr;
}

// ------------------------------------------------------------------------------------------------
// A draw that samples a texture its own pass renders to (seen every frame: BMS's HDR chain samples
// _rt_small16fb0 while rendering into it). D3D9 leaves it undefined; GL reads what the texture holds. On a
// tile-based GPU the sampler reads memory the pass has not stored yet, and with lossless compression that came
// back as garbage: NaN or foreign values that the bloom and tonemap passes spread into black or coloured
// blocks of the composed frame, intermittently and only under load. So the pass is ended, the texture copied
// as it is now (what GL samples), and the pass restarted on the same targets, sampling the copy.
// ------------------------------------------------------------------------------------------------

bool CMtlDevice::IsPassTarget( const CMtlTex *tex ) const
{
	for ( int i = 0; i < 5; i++ )
		if ( m_passTex[i] == tex )
			return true;
	return false;
}

bool CMtlDevice::DrawSamplesPassTarget()
{
	IDirect3DDevice9 *d = m_d3d;
	CMtlShader *ps = d->m_pixelShader ? d->m_pixelShader->m_shader : nullptr;
	if ( !m_enc || !ps )
		return false;
	for ( uint mask = MtlDrawSamplerMask( d->m_pixelShader ); mask; mask &= mask - 1 )
	{
		IDirect3DBaseTexture9 *bt = d->m_textures[__builtin_ctz( mask )];
		CMtlTex *tex = bt ? bt->m_tex : nullptr;
		if ( tex && !tex->m_ioSurface && !tex->m_feedbackCopyFailed && IsPassTarget( tex ) && !( tex->m_feedbackCopy && tex->m_feedbackPass == m_curEnc ) )
			return true;
	}
	return false;
}

void CMtlDevice::RestartPassForFeedback()
{
	IDirect3DDevice9 *d = m_d3d;
	CMtlShader *ps = d->m_pixelShader ? d->m_pixelShader->m_shader : nullptr;
	CMtlTex *copied[16];
	int n = 0;
	for ( uint mask = ps ? MtlDrawSamplerMask( d->m_pixelShader ) : 0; mask; mask &= mask - 1 )
	{
		IDirect3DBaseTexture9 *bt = d->m_textures[__builtin_ctz( mask )];
		CMtlTex *tex = bt ? bt->m_tex : nullptr;
		if ( !tex || tex->m_ioSurface || !IsPassTarget( tex ) )
			continue;
		bool dup = false;
		for ( int i = 0; i < n; i++ )
			dup = dup || copied[i] == tex;
		if ( !dup )
			copied[n++] = tex;
	}
	if ( mtl_debug.GetInt() )
		MtlLog( "pass restart: a draw samples %d of the pass's own targets ('%s') after %u draws\n", n, n ? copied[0]->m_name : "", m_nDrawsInPass );
	EndPass();		// stores what the pass drew so far
	for ( int i = 0; i < n; i++ )
	{
		CMtlTex *tex = copied[i];
		ResolveForRead( tex );		// (multisampled: the copy reads the resolve)
		if ( !tex->m_feedbackCopy )
			tex->m_feedbackCopy = MtlNewFeedbackCopy( tex );
		if ( !tex->m_feedbackCopy )
		{
			// Out of memory: sample the target itself rather than restart the pass at every draw that samples
			// it. CountFeedbackBypass reports it.
			tex->m_feedbackCopyFailed = true;
			continue;
		}
		id<MTLBlitCommandEncoder> blit = FrameBlit();
		TrackRead( tex );
		TrackWrite( tex->m_feedbackCopy );
		[blit copyFromTexture:( tex->m_resolve ? tex->m_resolve : tex->m_tex ) toTexture:tex->m_feedbackCopy->m_tex];
		EndBlit( blit );
	}
	d->m_bRenderTargetsDirty = true;
	m_passStartReason = "feedback";
	EnsurePass();
	for ( int i = 0; i < n; i++ )
		copied[i]->m_feedbackPass = m_curEnc;
	m_statFeedback++;
}

// A draw sampled a texture its own pass renders to without the copy (RestartPassForFeedback was skipped or
// failed): the stale-tile hazard. Counted for tests and mtl_stats (-mtl_test_feedback builds the case).
void CMtlDevice::CountFeedbackBypass( CMtlTex *tex )
{
	if ( !m_statFeedbackBypassTotal++ )
		Warning( "tometal: a draw sampled '%s', a target of its own pass, without the pass's copy of it\n", tex->m_name );
	m_statFeedbackBypass++;
}

void CMtlDevice::AddReader( CMtlTex *tex )
{
	// Readers are kept oldest first, and frame serials only grow: the completed ones are a prefix.
	std::vector<MtlEncRef> &r = tex->m_readers;
	const uint64 done = CompletedSerial();
	size_t n = 0;
	while ( n < r.size() && r[n].serial <= done )
		n++;
	if ( n )
		r.erase( r.begin(), r.begin() + n );
	r.push_back( MtlEncRef{ m_curEnc, m_frameSerial } );
	if ( r.size() > m_statMaxReaders )
	{
		m_statMaxReaders = r.size();
		V_strncpy( m_statMaxReadersName, tex->m_name, sizeof( m_statMaxReadersName ) );
	}
}

void CMtlDevice::TrackRead( CMtlTex *tex )
{
	if ( !tex )
		return;
	TouchTexture( tex );
	if ( !m_curEnc || ( !tex->m_readers.empty() && tex->m_readers.back().id == m_curEnc ) )
		return;		// already a reader in this encoder
	if ( m_nPassPreWaited && m_curRender )
	{
		// A learned wait of this pass was used: keep it.
		for ( int i = 0; i < m_nPassPreWaited; i++ )
		{
			if ( m_passPreWaited[i] != tex )
				continue;
			if ( m_passPreWaitedEncoded[i] )
			{
				m_statPreWaitsSampled++;
				m_passPreWaitedEncoded[i] = false;
			}
			CMtlTex *target = m_passTex[0] ? m_passTex[0] : m_passTex[4];
			for ( PassPreWait &p : m_passPreWaits )
				if ( p.target == target && p.ps == m_passFirstPS && p.tex == tex )
					p.lastUse = m_presentCount;
			break;
		}
	}
	WaitFor( tex->m_writer, false );
	AddReader( tex );
}

void CMtlDevice::TrackWrite( CMtlTex *tex )
{
	if ( !tex )
		return;
	TouchTexture( tex );
	if ( !m_curEnc )
		return;
	WaitFor( tex->m_writer, false );
	for ( const MtlEncRef &r : tex->m_readers )
		WaitFor( r, false );
	tex->m_writer = MtlEncRef{ m_curEnc, m_frameSerial };
	tex->m_readers.clear();
}

bool CMtlDevice::UploadNeedsFrame( CMtlTex *tex )
{
	// The open frame already used it: the copy must land between those commands and the next ones.
	if ( m_frameSerial && tex->m_lastUseSerial.load( std::memory_order_relaxed ) == m_frameSerial )
		return true;
	// An unfinished dependency whose fence slot a later encoder (perhaps of the open frame) has taken.
	const uint64 done = CompletedSerial();
	auto reused = [&]( const MtlEncRef &r ) { return r.id && r.id != kMtlUploadEnc && r.serial > done && r.id + kMtlFencePool <= m_encCount; };
	if ( reused( tex->m_writer ) )
		return true;
	for ( const MtlEncRef &r : tex->m_readers )
		if ( reused( r ) )
			return true;
	return false;
}

void CMtlDevice::TrackUploadWrite( CMtlTex *tex )
{
	// Earlier frames' encoders only (UploadNeedsFrame); not a use by the open frame (m_lastUseSerial).
	if ( tex->m_writer.id != kMtlUploadEnc )
		WaitFor( tex->m_writer, true );
	for ( const MtlEncRef &r : tex->m_readers )
		WaitFor( r, true );
	tex->m_writer = MtlEncRef{ kMtlUploadEnc, m_frameSerial };
	tex->m_readers.clear();
}

void *CMtlDevice::RingAlloc( uint size, uint align, id<MTLBuffer> *pBuf, uint *pOffset )
{
	if ( !m_curRing || m_curRing->m_serial != m_frameSerial || ( ( m_curRing->m_offset + align - 1 ) & ~( align - 1 ) ) + size > m_curRing->m_size )
	{
		// Find a ring the GPU is done with, or make one.
		const uint64 done = CompletedSerial();
		MtlRing *ring = nullptr;
		for ( MtlRing &r : m_rings )
		{
			if ( &r != m_curRing && r.m_serial <= done && r.m_size >= size )
			{
				ring = &r;
				break;
			}
		}
		if ( !ring )
		{
			m_rings.emplace_back();
			ring = &m_rings.back();
			ring->m_size = MAX( 4u << 20, ( size + 0xFFFF ) & ~0xFFFFu );
			ring->m_buf = [m_device newBufferWithLength:ring->m_size options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
			m_curRing = nullptr;	// emplace_back may have moved the vector
		}
		ring->m_offset = 0;
		ring->m_serial = m_frameSerial;
		m_curRing = ring;
	}
	uint offset = ( m_curRing->m_offset + align - 1 ) & ~( align - 1 );
	m_curRing->m_offset = offset + size;
	*pBuf = m_curRing->m_buf;
	*pOffset = offset;
	return (uint8 *)[m_curRing->m_buf contents] + offset;
}

// -mtl_pass_labels: name each render encoder after its first target, with its size and load actions, its first pixel
// shader, draw count and why it started, so a Metal System Trace shows GPU time per pass.
static bool MtlPassLabels()
{
	static const bool s_bPassLabels = CommandLine()->FindParm( "-mtl_pass_labels" ) != 0;
	return s_bPassLabels;
}

void CMtlDevice::EndPass()
{
	if ( m_enc && MtlPassLabels() )
		m_enc.label = [NSString stringWithFormat:@"%@ | %s x%u | %s", m_enc.label, m_passFirstShader, m_nDrawsInPass, m_openPassReason];
	if ( m_enc && m_passLazyResolveMask )
	{
		// Multisampled colour: resolve now only if a read is known or learned to follow (ResolveForRead).
		const bool changed = m_nDrawsInPass || m_passClears;
		for ( int i = 0; i < 4; i++ )
		{
			if ( !( m_passLazyResolveMask & ( 1u << i ) ) )
				continue;
			CMtlTex *tex = m_passTex[i];
			if ( tex && !changed )
			{
				// Nothing drawn or cleared: the samples, and so the resolve's state, are as they were.
				[m_enc setColorStoreAction:MTLStoreActionStore atIndex:i];
				continue;
			}
			const bool hint = ( m_passResolveHint >> i ) & 1;
			const bool learned = !hint && tex && ResolveLearned( tex, m_passFirstPS, false );
			const bool now = hint || learned || !tex;
			[m_enc setColorStoreAction:( now ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionStore ) atIndex:i];
			if ( !tex )
				continue;
			if ( now )
			{
				tex->m_resolveStale = false;
				tex->m_resolvedByLearn = learned;
				tex->m_resolvedByLearnPS = m_passFirstPS;
				m_statResolveBytes += (uint64)m_passWidth * m_passHeight * m_passResolveSampleBytes[i];
				if ( hint )
					m_statResolvesHint++;
				else if ( learned )
					m_statResolvesLearned++;
			}
			else
			{
				tex->m_resolveStale = true;
				tex->m_resolveSrgb = m_passSrgb;
				tex->m_staleKeyPS = m_passFirstPS;
				tex->m_resolvedByLearn = false;
				m_statResolvesSkipped++;
			}
		}
		m_passLazyResolveMask = 0;
		m_passResolveHint = 0;
	}
	for ( int i = 0; i < 5; i++ )
		m_passTex[i] = nullptr;
	m_nPassPreWaited = 0;
	if ( m_enc )
	{
		const uint64 full = (uint64)m_passWidth * m_passHeight;
		const uint64 box = ( m_passBox[2] > m_passBox[0] && m_passBox[3] > m_passBox[1] ) ? (uint64)( m_passBox[2] - m_passBox[0] ) * ( m_passBox[3] - m_passBox[1] ) : 0;
		const uint64 area = m_passClears ? full : box;
		m_statLoadBytes += area * m_passLoadBpp;
		m_statStoreBytes += area * m_passStoreBpp;
		m_statResolveBytes += area * m_passResolveBpp;
		if ( !m_nDrawsInPass && !m_passClears )
		{
			// The box is empty: what the pass would cost if the GPU did load and store every tile.
			m_statEmptyPasses++;
			m_statEmptyPassBytes += full * ( m_passLoadBpp + m_passStoreBpp );
		}
		if ( m_activeOcclusion )
			SetVisDisabled();
		EndEncoder();
		[m_enc endEncoding];
		m_enc = nil;
	}
	m_activeOcclusionSlot = ~0u;
	m_nDrawsInPass = 0;
}

static ConVar mtl_occlusion_commit( "mtl_occlusion_commit", "1", FCVAR_NONE,
	"tometal: 1 = after a render pass that ended occlusion queries, the frame's command buffer is committed (at the next pass start), so the "
	"counts are ready about a frame sooner (as with GL, whose driver submits work during the frame); 0 = queries run "
	"when the frame is committed at Present" );

// The split, at the start of the render pass after the one that ended the queries (EnsurePass; never inside a pass
// end, whose callers may go on encoding into m_cmd): commit what the frame has encoded so far without giving back
// its frames-in-flight slot; the next BeginCommandBuffer continues the frame in a new command buffer that holds it.
void CMtlDevice::CommitForOcclusion()
{
	m_splitAfterPass = false;
	if ( !m_cmd || !mtl_occlusion_commit.GetBool() )
		return;
	m_cmdSignals->store( false, std::memory_order_release );
	Commit( false );
	m_cmdSlotHandedOn = true;
	m_statOcclusionSplits++;
}

void CMtlDevice::Commit( bool bWait )
{
	m_splitAfterPass = false;
	EndPass();
	EndUploadBlit();
	if ( m_uploadCmd )
	{
		[m_uploadCmd commit];
		m_uploadCmd = nil;
	}
	if ( !m_cmd )
		return;
	id<MTLCommandBuffer> cmd = m_cmd;
	m_cmd = nil;
	[cmd commit];
	if ( bWait )
	{
		const double tWait = Plat_FloatTime();
		[cmd waitUntilCompleted];
		m_hitchReadbackUs += (uint64)( ( Plat_FloatTime() - tWait ) * 1e6 );
		m_hitchReadbacks++;
	}
	m_frameSerial = 0;
}

// Resolve a D3D surface to the texture view a render pass attaches.
static id<MTLTexture> AttachmentFor( IDirect3DSurface9 *surf, bool srgb, uint *pWidth, uint *pHeight, uint *pSamples, id<MTLTexture> __strong *pResolve, bool *pRgbOnly )
{
	if ( !surf || !surf->m_tex )
		return nil;
	CMtlTex *tex = surf->m_tex;
	*pRgbOnly = MtlRgbOnly( tex->m_fmt );
	*pWidth = tex->MipWidth( surf->m_mip );
	*pHeight = tex->MipHeight( surf->m_mip );
	*pSamples = tex->m_samples;
	*pResolve = tex->ResolveTexture( srgb );
	return tex->RenderTexture( srgb );
}

// Bytes per sample of a render-target pixel format (mtl_stats' attachment traffic).
static uint MtlPixelBytes( MTLPixelFormat f )
{
	switch ( f )
	{
		case MTLPixelFormatR8Unorm: case MTLPixelFormatA8Unorm: return 1;
		case MTLPixelFormatR16Float: case MTLPixelFormatRG8Unorm: case MTLPixelFormatDepth16Unorm: case MTLPixelFormatB5G6R5Unorm:
		case MTLPixelFormatA1BGR5Unorm: case MTLPixelFormatABGR4Unorm: case MTLPixelFormatBGR5A1Unorm: return 2;
		case MTLPixelFormatRGBA16Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRG32Float: case MTLPixelFormatDepth32Float_Stencil8: return 8;
		case MTLPixelFormatRGBA32Float: return 16;
		default: return 4;
	}
}

void CMtlDevice::AddPassBox( int x0, int y0, int x1, int y1 )
{
	x0 = MAX( x0, 0 ); y0 = MAX( y0, 0 );
	x1 = MIN( x1, (int)m_passWidth ); y1 = MIN( y1, (int)m_passHeight );
	if ( x1 <= x0 || y1 <= y0 )
		return;
	m_passBox[0] = MIN( m_passBox[0], x0 ); m_passBox[1] = MIN( m_passBox[1], y0 );
	m_passBox[2] = MAX( m_passBox[2], x1 ); m_passBox[3] = MAX( m_passBox[3], y1 );
}

void CMtlDevice::EnsurePass( bool bForClear )
{
	IDirect3DDevice9 *d = m_d3d;
	// The pass that ended occlusion queries is over: commit it before the next one starts (mtl_occlusion_commit).
	if ( m_splitAfterPass && !m_enc )
		CommitForOcclusion();
	BeginCommandBuffer();
	m_passDeferred = false;

	const bool srgbWrite = d->m_renderStates[D3DRS_SRGBWRITEENABLE] != 0;
	id<MTLTexture> color[4] = { nil, nil, nil, nil };
	id<MTLTexture> resolve[4] = { nil, nil, nil, nil };
	CMtlTex *colorTex[4] = { nullptr, nullptr, nullptr, nullptr }, *depthTex = nullptr;
	uint face[4] = { 0, 0, 0, 0 }, mip[4] = { 0, 0, 0, 0 };
	uint width = 0, height = 0, samples = 1;
	uint8 rgbOnly = 0;
	for ( int i = 0; i < 4; i++ )
	{
		IDirect3DSurface9 *rt = d->m_pRenderTargets[i];
		if ( !rt )
			continue;
		uint w, h, s;
		bool noAlpha = false;
		color[i] = AttachmentFor( rt, srgbWrite, &w, &h, &s, &resolve[i], &noAlpha );
		if ( color[i] )
			colorTex[i] = rt->m_tex;
		if ( color[i] && noAlpha )
			rgbOnly |= (uint8)( 1u << i );
		face[i] = rt->m_face;
		mip[i] = rt->m_mip;
		if ( color[i] && !width )
		{
			width = w; height = h; samples = s;
		}
	}
	id<MTLTexture> depth = nil;
	bool stencil = false;
	uint depthMip = 0;
	if ( d->m_pDepthStencil && d->m_pDepthStencil->m_tex )
	{
		CMtlTex *dt = d->m_pDepthStencil->m_tex;
		depth = dt->m_tex;
		stencil = dt->m_fmt->hasStencil;
		depthMip = d->m_pDepthStencil->m_mip;
		if ( !width )
		{
			width = dt->MipWidth( depthMip ); height = dt->MipHeight( depthMip ); samples = dt->m_samples;
		}
		// GL (and D3D9) let a smaller depth buffer go with a larger target; Metal needs the pass inside both.
		if ( dt->m_samples != samples )
			depth = nil, stencil = false;
		else
			depthTex = dt;
		if ( depth )
		{
			width = MIN( width, dt->MipWidth( depthMip ) );
			height = MIN( height, dt->MipHeight( depthMip ) );
		}
	}

	if ( m_enc )
	{
		bool same = ( depth == m_passDepth );
		for ( int i = 0; i < 4 && same; i++ )
			same = ( color[i] == m_passColor[i] );
		if ( same && !d->m_bRenderTargetsDirty )
			return;
		if ( same && !m_pendingClearColor && !m_pendingClearDepth && !m_pendingClearStencil )
		{
			d->m_bRenderTargetsDirty = false;
			return;
		}
		if ( mtl_debug.GetInt() > 1 )
			MtlLog( "pass break: targets changed after %u draws\n", m_nDrawsInPass );
		EndPass();
		m_passStartReason = same ? "clear" : "targets";
	}

	if ( bForClear && ( color[0] || color[1] || color[2] || color[3] || depth ) )
	{
		// What Clear needs to know of the pass it may open with clear load actions (the same as below).
		EndPass();
		for ( int i = 0; i < 4; i++ )
		{
			m_passColor[i] = color[i];
			m_passColorResolve[i] = resolve[i];
		}
		m_passDepth = depth;
		m_passHasStencil = stencil;
		m_passWidth = width;
		m_passHeight = height;
		m_passSamples = samples;
		m_nDrawsInPass = 0;
		m_passDeferred = true;
		d->m_bRenderTargetsDirty = true;
		return;
	}
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	for ( int i = 0; i < 4; i++ )
	{
		if ( !color[i] )
			continue;
		MTLRenderPassColorAttachmentDescriptor *ca = rp.colorAttachments[i];
		ca.texture = color[i];
		ca.level = mip[i];
		ca.slice = ( color[i].textureType == MTLTextureTypeCube ) ? face[i] : 0;
		const bool clear = ( i == 0 || true ) && m_pendingClearColor;
		ca.loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
		ca.clearColor = m_pendingClearColorValue;
		if ( resolve[i] && !( mtl_diag_msaa.GetInt() & 1 ) )
		{
			ca.resolveTexture = resolve[i];
			// Lazy resolve: decided when the pass ends (EndPass).
			ca.storeAction = mtl_msaa_lazy_resolve.GetBool() ? MTLStoreActionUnknown : MTLStoreActionStoreAndMultisampleResolve;
		}
		else
			ca.storeAction = MTLStoreActionStore;
	}
	if ( depth )
	{
		rp.depthAttachment.texture = depth;
		rp.depthAttachment.level = depthMip;
		rp.depthAttachment.loadAction = m_pendingClearDepth ? MTLLoadActionClear : MTLLoadActionLoad;
		rp.depthAttachment.clearDepth = m_pendingClearDepthValue;
		rp.depthAttachment.storeAction = ( mtl_diag_msaa.GetInt() & 2 ) ? MTLStoreActionDontCare : MTLStoreActionStore;
		if ( stencil )
		{
			rp.stencilAttachment.texture = depth;
			rp.stencilAttachment.level = depthMip;
			rp.stencilAttachment.loadAction = m_pendingClearStencil ? MTLLoadActionClear : MTLLoadActionLoad;
			rp.stencilAttachment.clearStencil = m_pendingClearStencilValue;
			rp.stencilAttachment.storeAction = ( mtl_diag_msaa.GetInt() & 2 ) ? MTLStoreActionDontCare : MTLStoreActionStore;
		}
	}
	if ( !color[0] && !color[1] && !color[2] && !color[3] && !depth )
	{
		// Nothing bound: nothing can be drawn.
		m_enc = nil;
		return;
	}
	if ( !color[0] && !color[1] && !color[2] && !color[3] )
	{
		rp.renderTargetWidth = width;
		rp.renderTargetHeight = height;
		rp.defaultRasterSampleCount = samples;
	}
	rp.visibilityResultBuffer = m_visBuffer[m_visIndex];
	m_visBufferSerial[m_visIndex] = m_frameSerial;

	{
		// Attachment traffic (mtl_stats).
		m_passLoadBpp = m_passStoreBpp = m_passResolveBpp = 0;
		m_passClears = false;
		m_passBox[0] = m_passBox[1] = INT_MAX;
		m_passBox[2] = m_passBox[3] = INT_MIN;
		auto account = [&]( MTLRenderPassAttachmentDescriptor *a, uint64 sampleBytes, bool resolveToo )
		{
			const uint64 bytes = sampleBytes * MAX( 1u, samples );
			if ( a.loadAction == MTLLoadActionLoad )
				m_passLoadBpp += bytes;
			else if ( a.loadAction == MTLLoadActionClear )
				m_passClears = true;
			if ( a.storeAction == MTLStoreActionStore || a.storeAction == MTLStoreActionStoreAndMultisampleResolve || a.storeAction == MTLStoreActionUnknown )
				m_passStoreBpp += bytes;
			if ( a.storeAction == MTLStoreActionUnknown )
				resolveToo = false;		// counted when the pass ends and resolves (EndPass)
			if ( resolveToo )
				m_passResolveBpp += sampleBytes;
		};
		for ( int i = 0; i < 4; i++ )
			if ( color[i] )
				account( rp.colorAttachments[i], MtlPixelBytes( color[i].pixelFormat ), resolve[i] != nil );
		if ( depth )
			account( rp.depthAttachment, MtlPixelBytes( depth.pixelFormat ), false );
		m_passLazyResolveMask = 0;
		m_passResolveHint = 0;
		for ( int i = 0; i < 4; i++ )
		{
			if ( color[i] && rp.colorAttachments[i].storeAction == MTLStoreActionUnknown )
			{
				m_passLazyResolveMask |= (uint8)( 1u << i );
				m_passResolveSampleBytes[i] = MtlPixelBytes( color[i].pixelFormat );
			}
		}
		m_passSrgb = srgbWrite;
	}
	m_enc = [m_cmd renderCommandEncoderWithDescriptor:rp];
	if ( MtlPassLabels() )
	{
		m_openPassReason = m_passStartReason;
		m_passStartReason = "other";
		m_passFirstShader[0] = 0;
		CMtlTex *t = colorTex[0] ? colorTex[0] : depthTex;
		const bool isBackBuffer = t && d->m_pDefaultColorSurface && t == d->m_pDefaultColorSurface->m_tex;
		const MTLRenderPassColorAttachmentDescriptor *ca = rp.colorAttachments[0];
		m_enc.label = [NSString stringWithFormat:@"%s %ux%u%s%s %s%s",
			isBackBuffer ? "backbuffer" : ( t && t->m_name[0] ? t->m_name : "unnamed" ), width, height,
			colorTex[1] ? " mrt" : "", color[0] ? ( depth ? " +depth" : "" ) : " depth-only",
			color[0] ? ( ca.loadAction == MTLLoadActionClear ? "clear" : "load" ) : "",
			depth ? ( rp.depthAttachment.loadAction == MTLLoadActionClear ? " zclear" : " zload" ) : ""];
	}
	{
		bool sameTex = true, sameViews = true;
		for ( int i = 0; i < 4; i++ )
		{
			sameTex = sameTex && colorTex[i] == m_lastPassTex[i];
			sameViews = sameViews && color[i] == m_lastPassView[i];
		}
		if ( sameTex && ( colorTex[0] || colorTex[1] ) )
		{
			if ( !sameViews )
				m_statNewSrgbView++;
			else if ( depthTex != m_lastPassTex[4] )
				m_statNewDepth++;
			else
				m_statNewSame++;
		}
		for ( int i = 0; i < 4; i++ )
		{
			m_lastPassTex[i] = colorTex[i];
			m_lastPassView[i] = color[i];
		}
		m_lastPassTex[4] = depthTex;
	}
	BeginEncoder( m_enc, nil );
	for ( int i = 0; i < 4; i++ )
		TrackWrite( colorTex[i] );
	TrackWrite( depthTex );
	m_statPasses++;
	for ( int i = 0; i < 4; i++ )
	{
		m_passColor[i] = color[i];
		m_passColorResolve[i] = resolve[i];
	}
	m_passDepth = depth;
	for ( int i = 0; i < 4; i++ )
		m_passTex[i] = colorTex[i];
	m_passTex[4] = depthTex;
	m_passPreWaitDone = false;		// looked up at the pass's first draw (PreWaitForPass)
	m_passFirstPS = nullptr;
	m_nPassPreWaited = 0;
	m_passHasStencil = stencil;
	m_passWidth = width;
	m_passHeight = height;
	m_passSamples = samples;
	m_passRgbOnly = rgbOnly;
	m_pendingClearColor = m_pendingClearDepth = m_pendingClearStencil = false;
	m_nDrawsInPass = 0;
	d->m_bRenderTargetsDirty = false;

	// Fresh encoder: every piece of dynamic state must be set again.
	m_encPipeline = nil;
	m_encDepthStencil = nil;
	for ( int i = 0; i < GLM_SAMPLER_COUNT; i++ )
	{
		m_encTextures[i] = nil;
		m_encSamplers[i] = nil;
	}
	m_encFresh = true;
	m_encVisOffset = ~0u;
	m_encPSStateSet = false;
	for ( int s = 0; s < D3D_MAX_STREAMS; s++ )
		m_encStreams[s] = nil;
	d->m_nDirty |= kMtlDirtyAll;
	d->m_nDirtyTextures = ~0u;
	d->m_nDirtySamplers = ~0u;

	if ( m_activeOcclusion )
	{
		if ( m_visNext < kMtlVisSlots )
		{
			m_activeOcclusionSlot = m_visNext++;
			m_activeOcclusion->m_slots.push_back( std::make_pair( m_visBufferGen[m_visIndex], m_activeOcclusionSlot | ( m_visIndex << 16 ) ) );
			SetVisCounting( m_activeOcclusionSlot );
		}
		else
			m_activeOcclusion->m_bOverflow = true;
	}
}

// ------------------------------------------------------------------------------------------------
// Draw-time state
// ------------------------------------------------------------------------------------------------

static void SamplerKeyFromStates( const DWORD *s, bool shadow, MtlSamplerKey *k )
{
	memset( k, 0, sizeof( *k ) );
	k->addrU = (uint8)s[D3DSAMP_ADDRESSU];
	k->addrV = (uint8)s[D3DSAMP_ADDRESSV];
	k->addrW = (uint8)s[D3DSAMP_ADDRESSW];
	k->minF = (uint8)s[D3DSAMP_MINFILTER];
	k->magF = (uint8)s[D3DSAMP_MAGFILTER];
	k->mipF = (uint8)s[D3DSAMP_MIPFILTER];
	k->aniso = (uint8)MIN( 16u, MAX( 1u, (uint)s[D3DSAMP_MAXANISOTROPY] ) );
	k->maxMip = (uint8)MIN( 255u, (uint)s[D3DSAMP_MAXMIPLEVEL] );
	k->compare = shadow ? 1 : 0;
	k->border = ( s[D3DSAMP_BORDERCOLOR] & 0xFF000000 ) ? ( ( s[D3DSAMP_BORDERCOLOR] & 0x00FFFFFF ) ? 2 : 1 ) : 0;
}

static std::string s_probeLog;		// mtl_test_log_queries: kept in memory, printed by mtl_test_dump_queries
void MtlProbeLog( const char *fmt, ... )
{
	char buf[1024];
	va_list args;
	va_start( args, fmt );
	vsnprintf( buf, sizeof( buf ), fmt, args );
	va_end( args );
	s_probeLog += buf;
}
CON_COMMAND( mtl_test_dump_queries, "tometal test: print what mtl_test_log_queries recorded" )
{
	size_t start = 0;
	while ( start < s_probeLog.size() )
	{
		size_t end = s_probeLog.find( '\n', start );
		if ( end == std::string::npos )
			end = s_probeLog.size();
		MtlLog( "%s\n", s_probeLog.substr( start, end - start ).c_str() );
		start = end + 1;
	}
	s_probeLog.clear();
}
static ConVar mtl_test_log_queries( "mtl_test_log_queries", "0", FCVAR_HIDDEN, "tometal test: log the draws and the counts of the next this many occlusion queries" );
static uint s_logQueryId;
uint MtlTestLogQueryBegin()
{
	const int n = mtl_test_log_queries.GetInt();
	if ( n <= 0 )
		return 0;
	mtl_test_log_queries.SetValue( n - 1 );
	return ++s_logQueryId;
}

// mtl_test_log_queries: an occlusion query's draw, with the screen box of a 36-index draw taken as the occlusion
// tracker's unit cube through writez_vs20's cModelViewProj (c4..c7).
static void MtlLogQueryDraw( IDirect3DDevice9 *d, CMtlDevice *m, uint count )
{
	const DWORD *rs = d->m_renderStates;
	const float (*c)[4] = d->m_vsFloat;
	float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }, wmin = 1e30f;
	for ( int i = 0; i < 8 && count == 36; i++ )
	{
		const float v[4] = { ( i & 1 ) ? 1.0f : -1.0f, ( i & 2 ) ? 1.0f : -1.0f, ( i & 4 ) ? 1.0f : -1.0f, 1.0f };
		float p[4];
		for ( int r = 0; r < 4; r++ )
			p[r] = v[0] * c[4 + r][0] + v[1] * c[4 + r][1] + v[2] * c[4 + r][2] + v[3] * c[4 + r][3];
		wmin = MIN( wmin, p[3] );
		if ( p[3] <= 0.0f )
			continue;
		const float s[3] = { ( p[0] / p[3] * 0.5f + 0.5f ) * d->m_viewport.Width, ( 0.5f - p[1] / p[3] * 0.5f ) * d->m_viewport.Height, p[2] / p[3] };
		for ( int k = 0; k < 3; k++ )
			lo[k] = MIN( lo[k], s[k] ), hi[k] = MAX( hi[k], s[k] );
	}
	CMtlTex *dt = ( d->m_pDepthStencil ) ? d->m_pDepthStencil->m_tex : nullptr;
	MtlProbeLog( "query %u draw (%u idx): screen x %.0f..%.0f y %.0f..%.0f z %.5f..%.5f wmin %.2f | cull %u clip %u z %u/%u func %u stencil %u write %x | "
		"pass %ux%u x%u depth %s (surface %s x%u) colour0 %s | viewport %u %u %u %u z %.2f..%.2f scissor %u\n",
		m->m_activeOcclusion ? m->m_activeOcclusion->m_logId : 0, count, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], wmin,
		(uint)rs[D3DRS_CULLMODE], (uint)rs[D3DRS_CLIPPLANEENABLE], (uint)rs[D3DRS_ZENABLE], (uint)rs[D3DRS_ZWRITEENABLE], (uint)rs[D3DRS_ZFUNC],
		(uint)rs[D3DRS_STENCILENABLE], (uint)rs[D3DRS_COLORWRITEENABLE],
		m->m_passWidth, m->m_passHeight, m->m_passSamples, m->m_passDepth ? "yes" : "NONE", dt ? dt->m_name : "-", dt ? (uint)dt->m_samples : 0u,
		d->m_pRenderTargets[0] && d->m_pRenderTargets[0]->m_tex ? d->m_pRenderTargets[0]->m_tex->m_name : "-",
		(uint)d->m_viewport.X, (uint)d->m_viewport.Y, (uint)d->m_viewport.Width, (uint)d->m_viewport.Height, d->m_viewport.MinZ, d->m_viewport.MaxZ,
		(uint)rs[D3DRS_SCISSORTESTENABLE] );
}

// mtl_test_log_queries: the same draw again into spare visibility slots, once with the depth test ALWAYS and once
// with culling off, to tell "nothing rasterized" from "everything failed the depth test".
struct MtlProbeSlots { uint id, buf; uint64 gen; uint always, nocull; };
static std::vector<MtlProbeSlots> s_probeSlots;
void MtlTestQueryVariants( CMtlDevice *m, MTLPrimitiveType prim, id<MTLBuffer> ib, uint ibOffset, uint count, int baseVertex )
{
	CMtlQuery *q = m->m_activeOcclusion;
	if ( !m->m_enc || !m->m_encPipeline || m->m_visNext + 2 > kMtlVisSlots )
		return;
	MtlProbeSlots ps = { q->m_logId, (uint)m->m_visIndex, m->m_visBufferGen[m->m_visIndex], m->m_visNext++, m->m_visNext++ };
	MtlDepthStencilKey k;
	memset( &k, 0, sizeof( k ) );
	k.depthEnable = 1;
	k.depthFunc = D3DCMP_ALWAYS;
	m->SetVisCounting( ps.always );
	[m->m_enc setDepthStencilState:m->GetDepthStencil( k )];
	[m->m_enc drawIndexedPrimitives:prim indexCount:count indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:ibOffset instanceCount:1 baseVertex:baseVertex baseInstance:0];
	[m->m_enc setDepthStencilState:m->m_encDepthStencil];
	m->SetVisCounting( ps.nocull );
	[m->m_enc setCullMode:MTLCullModeNone];
	[m->m_enc drawIndexedPrimitives:prim indexCount:count indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:ibOffset instanceCount:1 baseVertex:baseVertex baseInstance:0];
	m->m_d3d->m_nDirty |= kMtlDirtyRaster;
	m->SetVisCounting( m->m_activeOcclusionSlot );
	s_probeSlots.push_back( ps );
}
void MtlTestLogQueryVariants( CMtlDevice *m, uint id )
{
	for ( size_t i = 0; i < s_probeSlots.size(); i++ )
	{
		const MtlProbeSlots &ps = s_probeSlots[i];
		if ( ps.id != id )
			continue;
		const uint64 *c = (const uint64 *)[m->m_visBuffer[ps.buf] contents];
		if ( ps.gen == m->m_visBufferGen[ps.buf] )
			MtlProbeLog( "query %u variants: depth ALWAYS %llu samples, cull none %llu samples\n", id, (unsigned long long)c[ps.always], (unsigned long long)c[ps.nocull] );
		else
			MtlProbeLog( "query %u variants: buffer reused\n", id );
		s_probeSlots.erase( s_probeSlots.begin() + i );
		return;
	}
}

// The vertex input of a draw, pulled by the vertex shader (glsltomsl.cpp, togl_fetch): per attribute the stream, type and
// offset the declaration gives it, per stream the stride and the bytes from the stream offset. ToGL's vertex element
// types: D3DCOLOR is four unsigned bytes in memory order, normalized (not swizzled to RGBA); UBYTE4 unnormalized;
// SHORT2 unnormalized.
static uint32 MtlAttrType( BYTE type )
{
	switch ( type )
	{
		case D3DDECLTYPE_FLOAT1:	return kMtlAttrFloat1;
		case D3DDECLTYPE_FLOAT2:	return kMtlAttrFloat2;
		case D3DDECLTYPE_FLOAT3:	return kMtlAttrFloat3;
		case D3DDECLTYPE_FLOAT4:	return kMtlAttrFloat4;
		case D3DDECLTYPE_D3DCOLOR:
		case D3DDECLTYPE_UBYTE4N:	return kMtlAttrUNorm4;
		case D3DDECLTYPE_UBYTE4:	return kMtlAttrUByte4;
		case D3DDECLTYPE_SHORT2:	return kMtlAttrShort2;
		default:					return kMtlAttrNone;
	}
}

static_assert( D3D_MAX_STREAMS <= 5, "MtlVertexLayout::stride and the prelude's togl_s0..4" );

// The streams' strides and the bytes of their buffers from the stream offsets; false: one is not 4-byte aligned.
static bool MtlStreamInput( IDirect3DDevice9 *d, uint32 *stride, uint32 *length )
{
	bool aligned = true;
	for ( int s = 0; s < D3D_MAX_STREAMS; s++ )
	{
		const D3DStreamDesc &st = d->m_streams[s];
		IDirect3DVertexBuffer9 *vb = st.m_vtxBuffer;
		const uint size = ( vb && vb->m_vtxBuffer && vb->m_vtxBuffer->m_buf ) ? vb->m_vtxBuffer->m_size : 0;
		stride[s] = st.m_stride;
		length[s] = size > st.m_offset ? size - st.m_offset : 0;
		aligned = aligned && !( st.m_offset & 3 ) && !( st.m_stride & 3 );
	}
	return aligned;
}

// The attributes the vertex shader reads, from the declaration and the strides (MtlVSState::attr); false: an element is
// not 4-byte aligned.
static bool MtlVertexAttribs( IDirect3DDevice9 *d, const CMtlShader *vs, const uint32 *stride, uint32 *attr )
{
	IDirect3DVertexDeclaration9 *decl = d->m_pVertDecl;
	bool aligned = true;
	for ( int a = 0; a < 16; a++ )
	{
		if ( !( vs->m_attribMask & ( 1u << a ) ) )
			continue;
		const uint8 usage = vs->m_attribMap[a];
		const uint8 idx = ( decl && usage != 0xBB ) ? decl->m_VertexAttribDescToStreamIndex[usage] : 0xFF;
		const D3DVERTEXELEMENT9 *e = ( idx != 0xFF ) ? &decl->m_elements[idx] : nullptr;
		const uint32 type = e ? MtlAttrType( e->Type ) : kMtlAttrNone;
		if ( e && type != kMtlAttrNone && e->Stream < D3D_MAX_STREAMS && stride[e->Stream] > 0 )
		{
			attr[a] = e->Stream | ( type << 3 ) | ( (uint32)e->Offset << 16 );
			// An element that does not fit in its stream's stride is no per-vertex data: shaderapi binds a 4 KB all-zero
			// buffer at stride 4 to the flex/wrinkle stream (meshdx8.cpp) so the shader reads zeros, and a compressed
			// vertex's declaration keeps a tangent past the vertex's end that only a shader family reads (in the branch
			// for uncompressed vertices). It is read at vertex 0.
			if ( (uint32)e->Offset + ( type <= kMtlAttrFloat4 ? type * 4 : 4 ) > stride[e->Stream] )
				attr[a] |= 128;
			aligned = aligned && !( e->Offset & 3 );
		}
		else
		{
			// -mtl_log_default_attribs: which shaders read an attribute the declaration does not supply.
			static const bool s_bLogDefaults = CommandLine()->FindParm( "-mtl_log_default_attribs" ) != 0;
			if ( s_bLogDefaults )
				MtlLog( "default attribute: %s %s reads attribute %d (usage %d index %d), not in the declaration\n",
					vs->m_name.c_str(), vs->m_label.c_str(), a, usage >> 4, usage & 15 );
			attr[a] = 0;		// ToGL disables the GL attribute array: the shader reads GL's current value (0,0,0,1)
		}
	}
	return aligned;
}

void CMtlDevice::FlushDrawState()
{
	IDirect3DDevice9 *d = m_d3d;
	CMtlShader *vs = d->m_vertexShader ? d->m_vertexShader->m_shader : nullptr;
	CMtlShader *ps = d->m_pixelShader ? d->m_pixelShader->m_shader : nullptr;
	const DWORD *rs = d->m_renderStates;

	// --- the vertex input the shader pulls from the streams (MtlVSState::attr), and its layout in the pipeline key ---
	// (SetVertexDeclaration and SetStreamSource mark the vertex buffers dirty; a shader change does not.)
	if ( vs && ( ( d->m_nDirty & kMtlDirtyVertexBuffers ) || vs->m_serial != m_vsInputShader ) )
	{
		uint32 stride[8] = {}, length[8] = {};
		bool aligned = MtlStreamInput( d, stride, length );
		// The attributes follow the shader, the declaration and the strides: most draws change only buffers or offsets.
		IDirect3DVertexDeclaration9 *decl = d->m_pVertDecl;
		const uint32 declHash = decl ? decl->m_nHash : 0;
		if ( vs->m_serial != m_vsInputShader || decl != m_vsInputDecl || declHash != m_vsInputDeclHash || memcmp( stride, m_vsStride, sizeof( stride ) ) )
		{
			m_vsInputShader = vs->m_serial;
			m_vsInputDecl = decl;
			m_vsInputDeclHash = declHash;
			uint32 attr[16] = {};
			aligned = MtlVertexAttribs( d, vs, stride, attr ) && aligned;
			if ( memcmp( attr, m_vsAttr, sizeof( attr ) ) || memcmp( stride, m_vsStride, sizeof( stride ) ) )
			{
				MtlVertexLayout layout;
				memset( &layout, 0, sizeof( layout ) );
				memcpy( layout.attr, attr, sizeof( layout.attr ) );
				for ( int a = 0; a < 16; a++ )
					if ( attr[a] )
						layout.stride[attr[a] & 7] = stride[attr[a] & 7];
				const uint32 id = VertexLayoutId( layout );
				if ( id != m_vsLayout )
				{
					m_vsLayout = id;
					d->m_nDirty |= kMtlDirtyPipeline;
				}
				memcpy( m_vsAttr, attr, sizeof( attr ) );
				memcpy( m_vsStride, stride, sizeof( stride ) );
				d->m_nDirty |= kMtlDirtyVSState;
			}
		}
		if ( memcmp( length, m_vsLength, sizeof( length ) ) )
		{
			memcpy( m_vsLength, length, sizeof( length ) );
			d->m_nDirty |= kMtlDirtyVSState;
		}
		static bool s_bWarned = false;
		if ( !aligned && !s_bWarned )
		{
			s_bWarned = true;
			Warning( "tometal: a vertex stream or element is not 4-byte aligned (%s); its attributes read wrong\n", vs->m_name.c_str() );
		}
	}

	// --- pipeline (tometal/DESIGN.md): the kind of draw picks the output mode, the values are draw-time data ---
	if ( d->m_nDirty & kMtlDirtyPipeline )
	{
		MtlPipelineKey key;
		memset( &key, 0, sizeof( key ) );
		key.vs = MtlShaderKeyId( vs );
		key.ps = MtlShaderKeyId( ps );
		for ( int i = 0; i < 4; i++ )
			key.colorFormats[i] = m_passColor[i] ? (uint32)m_passColor[i].pixelFormat : 0;
		key.depthFormat = m_passDepth ? (uint32)m_passDepth.pixelFormat : 0;
		key.stencilFormat = m_passHasStencil ? key.depthFormat : 0;
		key.samples = (uint8)m_passSamples;
		const uint8 mask = (uint8)( rs[D3DRS_COLORWRITEENABLE] & 0xF );
		key.writeMasks123 = MtlWriteMasks123( rs );
		if ( rs[D3DRS_ALPHABLENDENABLE] )
		{
			// The draw's own pipeline blends fixed-function; the general one (GeneralKey) blends in the shader.
			// ToGL ignores D3DRS_SEPARATEALPHABLENDENABLE: alpha blends with the colour factors.
			key.mode = kMtlModeBlend;
			key.writeMask = mask;
			key.srcBlend = (uint8)rs[D3DRS_SRCBLEND];
			key.dstBlend = (uint8)rs[D3DRS_DESTBLEND];
			key.blendOp = (uint8)rs[D3DRS_BLENDOP];
			key.rgbOnly = m_passRgbOnly;		// only blending reads the destination alpha
		}
		else
		{
			key.mode = ( rs[D3DRS_ALPHATESTENABLE] && rs[D3DRS_ALPHAFUNC] != D3DCMP_ALWAYS ) ? kMtlModeAlphaTest : kMtlModeOpaque;
			key.writeMask = mask;
		}
		key.alphaToCoverage = ( rs[D3DRS_ADAPTIVETESS_Y] && m_passSamples > 1 ) ? 1 : 0;
		key.layout = m_vsLayout;
		if ( d->m_pixelShader && d->m_pixelShader->m_family.member )
		{
			// The general pipeline runs the family program (of the member's variant); the draw's own is specialised to
			// the member's combo.
			MtlFamilyValues &family = d->m_pixelShader->m_family;
			key.variant = family.variant;
			if ( ps )
			{
				if ( !family.own )
					family.own = MtlFamilyOwnId( ps, family );
				key.own = family.own;
			}
			if ( family.colorOutputs )
				key.outputs = 0x10 | family.colorOutputs;
		}
		id<MTLRenderPipelineState> pso = ( vs && ps ) ? GetPipeline( key, vs, ps ) : nil;
		if ( pso && pso != m_encPipeline )
		{
			[m_enc setRenderPipelineState:pso];
			m_encPipeline = pso;
		}
		else if ( !pso )
			m_encPipeline = nil;
	}

	// --- depth / stencil ---
	if ( d->m_nDirty & kMtlDirtyDepthStencil )
	{
		MtlDepthStencilKey k;
		memset( &k, 0, sizeof( k ) );
		k.depthEnable = ( rs[D3DRS_ZENABLE] && m_passDepth ) ? 1 : 0;
		k.depthWrite = rs[D3DRS_ZWRITEENABLE] ? 1 : 0;
		k.depthFunc = (uint8)rs[D3DRS_ZFUNC];
		k.stencilEnable = ( rs[D3DRS_STENCILENABLE] && m_passHasStencil ) ? 1 : 0;
		if ( k.stencilEnable )
		{
			// ToGL writes the same stencil func and ops to both faces and ignores two-sided mode.
			k.sfail = (uint8)rs[D3DRS_STENCILFAIL];
			k.zfail = (uint8)rs[D3DRS_STENCILZFAIL];
			k.pass = (uint8)rs[D3DRS_STENCILPASS];
			k.func = (uint8)rs[D3DRS_STENCILFUNC];
			k.readMask = rs[D3DRS_STENCILMASK];
			k.writeMask = rs[D3DRS_STENCILWRITEMASK];
		}
		id<MTLDepthStencilState> ds = GetDepthStencil( k );
		if ( ds != m_encDepthStencil )
		{
			[m_enc setDepthStencilState:ds];
			m_encDepthStencil = ds;
		}
	}
	if ( d->m_nDirty & kMtlDirtyStencilRef )
		[m_enc setStencilReferenceValue:rs[D3DRS_STENCILREF] & 0xFF];

	// --- raster ---
	if ( d->m_nDirty & kMtlDirtyRaster )
	{
		switch ( rs[D3DRS_CULLMODE] )
		{
			case D3DCULL_NONE:	[m_enc setCullMode:MTLCullModeNone]; break;
			// D3D9 culls counter-clockwise faces with D3DCULL_CCW. Metal's window space is D3D's (y down), so the
			// winding is the same: front faces are clockwise, cull the back.
			case D3DCULL_CCW:	[m_enc setFrontFacingWinding:MTLWindingClockwise]; [m_enc setCullMode:MTLCullModeBack]; break;
			case D3DCULL_CW:	[m_enc setFrontFacingWinding:MTLWindingClockwise]; [m_enc setCullMode:MTLCullModeFront]; break;
			default:			[m_enc setCullMode:MTLCullModeNone]; break;
		}
		[m_enc setTriangleFillMode:( rs[D3DRS_FILLMODE] == D3DFILL_WIREFRAME ) ? MTLTriangleFillModeLines : MTLTriangleFillModeFill];
		// ToGL hands the D3D9 values to glPolygonOffset( slope, bias ) as they are; do the same.
		const float bias = *(const float *)&rs[D3DRS_DEPTHBIAS];
		const float slope = *(const float *)&rs[D3DRS_SLOPESCALEDEPTHBIAS];
		[m_enc setDepthBias:bias slopeScale:slope clamp:0.0f];
	}

	// --- viewport / scissor ---
	if ( d->m_nDirty & kMtlDirtyViewport )
	{
		const D3DVIEWPORT9 &vp = d->m_viewport;
		MTLViewport v;
		v.originX = vp.X;
		v.originY = vp.Y;
		v.width = vp.Width;
		v.height = vp.Height;
		v.znear = MIN( MAX( vp.MinZ, 0.0f ), 1.0f );		// GL clamps glDepthRange to [0,1]
		v.zfar = MIN( MAX( vp.MaxZ, 0.0f ), 1.0f );
		[m_enc setViewport:v];
	}
	if ( d->m_nDirty & ( kMtlDirtyScissor | kMtlDirtyViewport ) )
	{
		MTLScissorRect sr;
		if ( rs[D3DRS_SCISSORTESTENABLE] )
		{
			const RECT &r = d->m_scissorRect;
			int x0 = MAX( 0, (int)r.left ), y0 = MAX( 0, (int)r.top );
			int x1 = MIN( (int)m_passWidth, (int)r.right ), y1 = MIN( (int)m_passHeight, (int)r.bottom );
			sr.x = MIN( (uint)x0, m_passWidth );
			sr.y = MIN( (uint)y0, m_passHeight );
			sr.width = ( x1 > x0 ) ? x1 - x0 : 0;
			sr.height = ( y1 > y0 ) ? y1 - y0 : 0;
		}
		else
		{
			sr.x = sr.y = 0;
			sr.width = m_passWidth;
			sr.height = m_passHeight;
		}
		[m_enc setScissorRect:sr];
		m_encScissor[0] = (int)sr.x; m_encScissor[1] = (int)sr.y;
		m_encScissor[2] = (int)( sr.x + sr.width ); m_encScissor[3] = (int)( sr.y + sr.height );
	}

	// --- vertex streams (the encoder's binding changed only where it differs: most draws change one stream) ---
	if ( d->m_nDirty & kMtlDirtyVertexBuffers )
	{
		for ( int s = 0; s < D3D_MAX_STREAMS; s++ )
		{
			IDirect3DVertexBuffer9 *vb = d->m_streams[s].m_vtxBuffer;
			__unsafe_unretained id<MTLBuffer> buf = m_zeroBuffer;
			uint offset = 0;
			if ( vb && vb->m_vtxBuffer )
			{
				CMtlBuffer *b = vb->m_vtxBuffer;
				b->m_lastUseSerial.store( m_frameSerial, std::memory_order_relaxed );
				buf = b->m_buf;
				offset = d->m_streams[s].m_offset;
			}
			if ( buf != m_encStreams[s] )
			{
				[m_enc setVertexBuffer:buf offset:offset atIndex:kMtlBufStream0 + s];
				m_encStreams[s] = buf;
				m_encStreamOffsets[s] = offset;
			}
			else if ( offset != m_encStreamOffsets[s] )
			{
				[m_enc setVertexBufferOffset:offset atIndex:kMtlBufStream0 + s];
				m_encStreamOffsets[s] = offset;
			}
		}
	}

	// --- constants ---
	// A family member uploads the constants its combo's own shader reads (its combo's values go in the state buffer).
	if ( vs && ( d->m_nDirty & kMtlDirtyVSConst ) )
	{
		const MtlFamilyValues &f = d->m_vertexShader->m_family;
		const uint n = MAX( 1u, MIN( (uint)kMtlFloat4Limit, f.member ? (uint)f.highWater : vs->m_highWater ) );
		[m_enc setVertexBytes:d->m_vsFloat length:n * 16 atIndex:kMtlBufVSConst];
	}
	if ( d->m_nDirty & kMtlDirtyVSConst )
	{
		float zfix[3];
		MtlPreciseDepthParams( d->m_vsFloat, zfix );
		if ( memcmp( zfix, m_vsZFix, sizeof( zfix ) ) )
		{
			memcpy( m_vsZFix, zfix, sizeof( zfix ) );
			d->m_nDirty |= kMtlDirtyVSState;
		}
	}
	if ( ps && ( d->m_nDirty & kMtlDirtyPSConst ) )
	{
		const MtlFamilyValues &f = d->m_pixelShader->m_family;
		const uint n = MAX( 1u, MIN( (uint)kMtlFloat4Limit, f.member ? (uint)f.highWater : ps->m_highWater ) );
		[m_enc setFragmentBytes:d->m_psFloat length:n * 16 atIndex:kMtlBufPSConst];
	}
	if ( d->m_nDirty & ( kMtlDirtyVSState | kMtlDirtyViewport ) )
	{
		MtlVSState vst;
		memset( &vst, 0, sizeof( vst ) );
		// D3D9's half-pixel rule (ToGL's vcscreen): D3D9 samples pixels at integer coordinates, Metal at
		// half-integers, so move geometry half a pixel right and down. Metal NDC y points up: -1/H.
		const float w = MAX( 1u, (uint)d->m_viewport.Width ), h = MAX( 1u, (uint)d->m_viewport.Height );
		vst.vcscreen[0] = 1.0f / w;
		vst.vcscreen[1] = -1.0f / h;
		vst.vcscreen[2] = w;
		vst.vcscreen[3] = h;
		memcpy( vst.clip, d->m_clipPlanes, sizeof( vst.clip ) );
		vst.clipMask = rs[D3DRS_CLIPPLANEENABLE] & 3;
		memcpy( vst.zfix, m_vsZFix, sizeof( vst.zfix ) );
		memcpy( vst.vi[0], d->m_vsInt[0], sizeof( vst.vi[0] ) );		// ToGL uploads i0
		memcpy( vst.vb, d->m_vsBool, 4 * sizeof( vst.vb[0] ) );		// ToGL uploads b0..b3
		if ( d->m_vertexShader )
			MtlFamilyFillState( d->m_vertexShader->m_family, vst.vb, vst.vi, vst.fc );
		memcpy( vst.attr, m_vsAttr, sizeof( vst.attr ) );
		memcpy( vst.stride, m_vsStride, sizeof( vst.stride ) );
		memcpy( vst.length, m_vsLength, sizeof( vst.length ) );
		[m_enc setVertexBytes:&vst length:sizeof( vst ) atIndex:kMtlBufVSState];
	}
	if ( d->m_nDirty & kMtlDirtyPSState )
	{
		MtlPSState pst;
		memset( &pst, 0, sizeof( pst ) );
		pst.pb[0] = d->m_psBool[0];		// ToGL uploads fb0 and no int
		if ( d->m_pixelShader )
			MtlFamilyFillState( d->m_pixelShader->m_family, pst.pb, pst.pi, pst.fc );
		pst.alphaRef = ( rs[D3DRS_ALPHAREF] & 0xFF ) / 255.0f;		// ToGL: Value / 255.0f
		// The alpha test runs in the alpha test and blend modes: off, it passes everything.
		pst.alphaFunc = rs[D3DRS_ALPHATESTENABLE] ? rs[D3DRS_ALPHAFUNC] : D3DCMP_ALWAYS;
		const MtlFormatInfo *rt0 = ( d->m_pRenderTargets[0] && d->m_pRenderTargets[0]->m_tex ) ? d->m_pRenderTargets[0]->m_tex->m_fmt : nullptr;
		pst.alphaSaturate = ( rt0 && rt0->isFloat ) ? 0 : 1;		// GL clamps fixed-point colour before the alpha test
		// Blend mode (programmable blending): ToGL's blend, the colour factors and op for alpha too, and its colour mask.
		// Blending off (a general pipeline drawing an opaque or alpha-tested draw): ONE, ZERO, ADD writes the colour.
		const bool blend = rs[D3DRS_ALPHABLENDENABLE] != 0;
		pst.blendSrc = blend ? rs[D3DRS_SRCBLEND] : D3DBLEND_ONE;
		pst.blendDst = blend ? rs[D3DRS_DESTBLEND] : D3DBLEND_ZERO;
		pst.blendOp = blend ? rs[D3DRS_BLENDOP] : D3DBLENDOP_ADD;
		pst.writeMask = ( rs[D3DRS_COLORWRITEENABLE] & 0xF ) | ( (uint32)MtlWriteMasks123( rs ) << 4 );
		for ( int i = 0; i < 4; i++ )
		{
			const MtlFormatInfo *rt = ( d->m_pRenderTargets[i] && d->m_pRenderTargets[i]->m_tex ) ? d->m_pRenderTargets[i]->m_tex->m_fmt : nullptr;
			if ( rt && rt->isFloat )
				pst.targetFlags |= 1u << i;
		}
		pst.targetFlags |= (uint32)m_passRgbOnly << 4;
		// Sent when it differs from the encoder's (render state changes that leave it alone are common).
		if ( !m_encPSStateSet || memcmp( &pst, &m_encPSState, sizeof( pst ) ) )
		{
			[m_enc setFragmentBytes:&pst length:sizeof( pst ) atIndex:kMtlBufPSState];
			m_encPSState = pst;
			m_encPSStateSet = true;
		}
	}

	// --- textures and samplers ---
	if ( ps && ( d->m_nDirtyTextures | d->m_nDirtySamplers ) )
	{
		uint mask = MtlDrawSamplerMask( d->m_pixelShader ) & ( d->m_nDirtyTextures | d->m_nDirtySamplers );
		while ( mask )
		{
			const int i = __builtin_ctz( mask );
			mask &= mask - 1;
			const uint type = ( ps->m_samplerTypes >> ( i * 2 ) ) & 3;
			const bool shadow = ( ps->m_shadowSamplerMask >> i ) & 1;
			const DWORD *ss = d->m_samplerStates[i];
			IDirect3DBaseTexture9 *bt = d->m_textures[i];
			id<MTLTexture> t = nil;
			if ( bt && bt->m_tex )
			{
				CMtlTex *tex = bt->m_tex;
				if ( tex->m_ioSurface )
				{
					t = MtlSnapshotSharedTexture( this, tex, ss[D3DSAMP_SRGBTEXTURE] != 0 );
					// Copied by this frame's upload blit: wait for it, with fences 1 and 2 alike (the copy was
					// added after this encoder's own start-of-pass wait).
					if ( MtlUISnapshotOnQueue() && m_curEncMode && m_frameSerial > m_uploadCompletedSerial.load( std::memory_order_acquire ) )
						WaitFence( m_uploadFence, kMtlFencePool, false );
				}
				else
				{
					// This pass renders to the texture: sample the copy made when it started (RestartPassForFeedback).
					if ( tex->m_feedbackCopy && tex->m_feedbackPass == m_curEnc && IsPassTarget( tex ) )
						tex = tex->m_feedbackCopy;
					else if ( IsPassTarget( tex ) )
						CountFeedbackBypass( tex );		// the tile hazard the copy exists to avoid
					t = tex->SampleTexture( ss[D3DSAMP_SRGBTEXTURE] != 0 );
				}
				TrackRead( tex );
			}
			id<MTLTexture> dummy = shadow ? m_dummyDepth : ( type == SAMPLER_TYPE_CUBE ? m_dummyTexCube : ( type == SAMPLER_TYPE_3D ? m_dummyTex3D : m_dummyTex2D ) );
			// A texture of another type than the shader's sampler (a cube map on a 2D sampler: seen with
			// UnlitGeneric) is undefined behaviour in Metal (Metal's validation layer reports it; it can write
			// garbage or black). GL never reads it: ToGL binds by target, so the sampler sees that unit's 2D
			// binding instead. Bind the empty texture of the expected type.
			if ( t && t.textureType != dummy.textureType && !( t.textureType == MTLTextureType2DMultisample && dummy.textureType == MTLTextureType2D ) )
				t = dummy;
			if ( !t )
				t = dummy;
			if ( t != m_encTextures[i] )
			{
				[m_enc setFragmentTexture:t atIndex:i];
				m_encTextures[i] = t;
			}
			MtlSamplerKey sk;
			SamplerKeyFromStates( ss, shadow, &sk );
			id<MTLSamplerState> smp = GetSampler( sk );
			if ( smp != m_encSamplers[i] )
			{
				[m_enc setFragmentSamplerState:smp atIndex:i];
				m_encSamplers[i] = smp;
			}
		}
		d->m_nDirtyTextures = 0;
		d->m_nDirtySamplers = 0;
	}

	d->m_nDirty = 0;
}

bool CMtlDevice::EncodeDraw( MTLPrimitiveType prim, uint vertexStart, uint vertexCount, id<MTLBuffer> indexBuf, uint indexOffset, MTLIndexType indexType, uint indexCount, int baseVertex )
{
	if ( !m_enc || !m_encPipeline )
	{
		m_statNoPipeline++;		// no shaders, or the pipeline failed to build
		return false;
	}
	m_statDraws++;
	{
		const D3DVIEWPORT9 &vp = m_d3d->m_viewport;
		AddPassBox( MAX( (int)vp.X, m_encScissor[0] ), MAX( (int)vp.Y, m_encScissor[1] ),
			MIN( (int)( vp.X + vp.Width ), m_encScissor[2] ), MIN( (int)( vp.Y + vp.Height ), m_encScissor[3] ) );
	}
	if ( !m_nDrawsInPass && MtlPassLabels() && m_d3d->m_pixelShader && m_d3d->m_pixelShader->m_shader )
		V_strncpy( m_passFirstShader, m_d3d->m_pixelShader->m_shader->m_name.c_str(), sizeof( m_passFirstShader ) );
	if ( indexBuf )
		[m_enc drawIndexedPrimitives:prim indexCount:indexCount indexType:indexType indexBuffer:indexBuf indexBufferOffset:indexOffset instanceCount:1 baseVertex:baseVertex baseInstance:0];
	else
		[m_enc drawPrimitives:prim vertexStart:vertexStart vertexCount:vertexCount];
	m_nDrawsInPass++;
	return true;
}

// ------------------------------------------------------------------------------------------------
// Clear
// ------------------------------------------------------------------------------------------------

void CMtlDevice::Clear( DWORD Count, const D3DRECT *pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil )
{
	IDirect3DDevice9 *d = m_d3d;
	const bool bColor = ( Flags & D3DCLEAR_TARGET ) != 0;
	const bool bDepth = ( Flags & D3DCLEAR_ZBUFFER ) != 0;
	const bool bStencil = ( Flags & D3DCLEAR_STENCIL ) != 0;

	MTLClearColor cc = MTLClearColorMake( ( ( Color >> 16 ) & 0xFF ) / 255.0, ( ( Color >> 8 ) & 0xFF ) / 255.0,
		( Color & 0xFF ) / 255.0, ( ( Color >> 24 ) & 0xFF ) / 255.0 );

	// What GL's glClear covers: the scissor box if scissoring (ToGL), else the whole target; ToGL clears
	// each rect with the scissor box set to it. Clears ignore the colour, depth and stencil write masks.
	BeginCommandBuffer();
	EnsurePass( true );
	if ( !m_enc && !m_passDeferred )
		return;
	m_statClears++;

	struct Box { int x, y, w, h; };
	Box boxes[16];
	int nBoxes = 0;
	if ( Count && pRects )
	{
		for ( DWORD i = 0; i < Count && nBoxes < 16; i++ )
			boxes[nBoxes++] = { (int)pRects[i].x1, (int)pRects[i].y1, (int)( pRects[i].x2 - pRects[i].x1 ), (int)( pRects[i].y2 - pRects[i].y1 ) };
	}
	else if ( d->m_renderStates[D3DRS_SCISSORTESTENABLE] )
	{
		const RECT &r = d->m_scissorRect;
		boxes[nBoxes++] = { (int)r.left, (int)r.top, (int)( r.right - r.left ), (int)( r.bottom - r.top ) };
	}
	else
		boxes[nBoxes++] = { 0, 0, (int)m_passWidth, (int)m_passHeight };

	// Whole-target clear before anything is drawn in this pass: use load actions.
	const bool bFull = nBoxes == 1 && boxes[0].x <= 0 && boxes[0].y <= 0 &&
		boxes[0].x + boxes[0].w >= (int)m_passWidth && boxes[0].y + boxes[0].h >= (int)m_passHeight;
	const bool bAllTargets = ( !bColor || m_passColor[0] ) && ( !bDepth || m_passDepth ) && ( !bStencil || m_passHasStencil );
	if ( bFull && bAllTargets && m_nDrawsInPass == 0 )
	{
		if ( bColor ) { m_pendingClearColor = true; m_pendingClearColorValue = cc; }
		if ( bDepth ) { m_pendingClearDepth = true; m_pendingClearDepthValue = Z; }
		if ( bStencil ) { m_pendingClearStencil = true; m_pendingClearStencilValue = Stencil & 0xFF; }
		// Restart the (empty) pass with the clears as load actions, keeping clears already pending.
		// (A pass not opened yet, m_passDeferred, is simply opened with them.)
		const bool c = m_pendingClearColor, dd = m_pendingClearDepth, s = m_pendingClearStencil;
		const MTLClearColor cv = m_pendingClearColorValue;
		const double dv = m_pendingClearDepthValue;
		const uint32 sv = m_pendingClearStencilValue;
		EndPass();
		m_pendingClearColor = c; m_pendingClearDepth = dd; m_pendingClearStencil = s;
		m_pendingClearColorValue = cv; m_pendingClearDepthValue = dv; m_pendingClearStencilValue = sv;
		d->m_bRenderTargetsDirty = true;
		EnsurePass();
		return;
	}

	// A partial clear draws into the pass: open it now (with loads).
	if ( m_passDeferred )
	{
		EnsurePass();
		if ( !m_enc )
			return;
	}

	// -mtl_log_clears: partial colour clears (a black rectangle in a screenshot could be one of these).
	static const bool s_bLogClears = CommandLine()->FindParm( "-mtl_log_clears" ) != 0;
	if ( s_bLogClears && bColor )
	{
		for ( int b = 0; b < nBoxes; b++ )
			MtlLog( "clear frame %llu: colour %08x box %d,%d %dx%d of %ux%u (%s, scissor %s, %u rects) target %p\n",
				(unsigned long long)m_presentCount, (uint)Color, boxes[b].x, boxes[b].y, boxes[b].w, boxes[b].h, m_passWidth, m_passHeight,
				( Count && pRects ) ? "rects" : "box", d->m_renderStates[D3DRS_SCISSORTESTENABLE] ? "on" : "off", (uint)Count,
				(__bridge void *)m_passColor[0] );
	}

	// Otherwise draw the clear: a quad at depth Z with the stencil set to the reference, inside each box.
	MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
	uint64 key = 0x434c5200ull << 32;		// 'CLR'
	for ( int i = 0; i < 4; i++ )
	{
		if ( !m_passColor[i] )
			continue;
		desc.colorAttachments[i].pixelFormat = m_passColor[i].pixelFormat;
		desc.colorAttachments[i].writeMask = bColor ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
		key ^= ( (uint64)m_passColor[i].pixelFormat << ( i * 8 ) );
	}
	if ( m_passDepth )
	{
		desc.depthAttachmentPixelFormat = m_passDepth.pixelFormat;
		if ( m_passHasStencil )
			desc.stencilAttachmentPixelFormat = m_passDepth.pixelFormat;
	}
	desc.rasterSampleCount = m_passSamples;
	key ^= ( (uint64)( m_passDepth ? m_passDepth.pixelFormat : 0 ) << 40 ) ^ ( (uint64)m_passSamples << 52 ) ^ ( bColor ? 1ull << 60 : 0 ) ^ ( m_passHasStencil ? 1ull << 61 : 0 );
	id<MTLRenderPipelineState> pso = UtilPipeline( key, @"util_clear_vs", @"util_clear_fs", desc );

	MtlDepthStencilKey dk;
	memset( &dk, 0, sizeof( dk ) );
	dk.depthEnable = ( bDepth && m_passDepth ) ? 1 : 0;		// no depth attachment: nothing to write
	dk.depthWrite = dk.depthEnable;
	dk.depthFunc = D3DCMP_ALWAYS;
	dk.stencilEnable = ( bStencil && m_passHasStencil ) ? 1 : 0;
	dk.sfail = dk.zfail = dk.pass = D3DSTENCILOP_REPLACE;
	dk.func = D3DCMP_ALWAYS;
	dk.readMask = 0xFF;
	dk.writeMask = 0xFF;

	[m_enc setRenderPipelineState:pso];
	[m_enc setDepthStencilState:GetDepthStencil( dk )];
	[m_enc setStencilReferenceValue:Stencil & 0xFF];
	[m_enc setCullMode:MTLCullModeNone];
	[m_enc setTriangleFillMode:MTLTriangleFillModeFill];
	[m_enc setDepthBias:0 slopeScale:0 clamp:0];
	MTLViewport v = { 0, 0, (double)m_passWidth, (double)m_passHeight, 0, 1 };
	[m_enc setViewport:v];
	struct { float color[4]; float depth; float pad[3]; } params = { { (float)cc.red, (float)cc.green, (float)cc.blue, (float)cc.alpha }, Z, { 0, 0, 0 } };
	[m_enc setVertexBytes:&params length:sizeof( params ) atIndex:0];
	[m_enc setFragmentBytes:&params length:sizeof( params ) atIndex:0];
	for ( int b = 0; b < nBoxes; b++ )
	{
		int x0 = MAX( 0, boxes[b].x ), y0 = MAX( 0, boxes[b].y );
		int x1 = MIN( (int)m_passWidth, boxes[b].x + boxes[b].w ), y1 = MIN( (int)m_passHeight, boxes[b].y + boxes[b].h );
		if ( x1 <= x0 || y1 <= y0 )
			continue;
		MTLScissorRect sr = { (NSUInteger)x0, (NSUInteger)y0, (NSUInteger)( x1 - x0 ), (NSUInteger)( y1 - y0 ) };
		[m_enc setScissorRect:sr];
		AddPassBox( x0, y0, x1, y1 );
		[m_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	}
	m_nDrawsInPass++;

	// The draw state the game set is gone from the encoder: re-send all of it at the next draw.
	m_encPipeline = nil;
	m_encDepthStencil = nil;
	d->m_nDirty |= kMtlDirtyAll;
}

// ------------------------------------------------------------------------------------------------
// Present
// ------------------------------------------------------------------------------------------------

// Frames shown, as opposed to frames rendered (Present calls). Counted from each drawable's presented handler
// (any thread): presentedTime > 0 means the display showed it; an off-screen or invisible window (the test
// launcher's) reports 0 for every frame, so the handler count itself is "handed to the display". mtl_stats
// prints both per second; -gl_trace_frames prints a GL_SHOWN line per drawable next to GL_PRESENT; a test
// harness can define tometal_shown_hook. Plain globals: a handler can run after the device is gone.
static std::atomic<uint64> s_shownPresented{ 0 }, s_shownOnScreen{ 0 };
static void ( *s_shownHook )( double ) = nullptr;
static bool s_shownTrace = false;
static void MtlInitShownCount()
{
	s_shownHook = (void ( * )( double ))dlsym( RTLD_DEFAULT, "tometal_shown_hook" );
	s_shownTrace = CommandLine()->FindParm( "-gl_trace_frames" ) != 0;
}

void MtlCountShown( double presentedTime )
{
	MtlRendererStarted();
	s_shownPresented.fetch_add( 1, std::memory_order_relaxed );
	if ( presentedTime > 0 )
		s_shownOnScreen.fetch_add( 1, std::memory_order_relaxed );
	if ( s_shownHook )
		s_shownHook( presentedTime );
	if ( s_shownTrace )
		printf( "GL_SHOWN %.6f %.6f\n", Plat_FloatTime(), presentedTime );
}

// Draw src into the drawable and present it in cmd. As ShowPixels: NEAREST when the sizes match, LINEAR
// otherwise (a Retina drawable over a points-sized backbuffer, a window being resized); no sRGB conversion.
void CMtlDevice::EncodeDrawableBlit( id<MTLCommandBuffer> cmd, bool inFrame, CMtlTex *srcTex, id<MTLTexture> src, id<CAMetalDrawable> drawable, id<MTLRenderPipelineState> pso, id<MTLSamplerState> nearest, id<MTLSamplerState> linear )
{
	m_drawablesInFlight.fetch_add( 1, std::memory_order_acq_rel );
	std::shared_ptr<MtlHandlerState> hs = m_handlerState;		// the display can release the drawable after the device is gone
	// Frames shown: counted when the drawable is presented, not when Present is called, so a frame the present
	// path drops can never pass for a shown one (see MtlCountShown).
	[drawable addPresentedHandler:^( id<MTLDrawable> dr ) { MtlTestLateHandler( "a drawable's presented" ); hs->drawablesInFlight.fetch_sub( 1, std::memory_order_acq_rel ); MtlCountShown( dr.presentedTime ); }];
	id<MTLTexture> dst = drawable.texture;
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = dst;
	rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
	// In the frame (presenting on the render thread): ordered after the passes that drew the backbuffer. The
	// present thread draws from a staging copy whose frame has completed instead (PresentThreadMain).
	if ( inFrame )
	{
		BeginEncoder( enc, nil );
		TrackRead( srcTex );
	}
	const bool same = dst.width == src.width && dst.height == src.height;
	[enc setRenderPipelineState:pso];
	[enc setFragmentTexture:src atIndex:0];
	[enc setFragmentSamplerState:same ? nearest : linear atIndex:0];
	{
		std::lock_guard<std::mutex> lock( s_gammaMutex );
		uint enabled = s_bUseGammaRamp;
		[enc setFragmentBytes:&s_gammaRamp length:sizeof( s_gammaRamp ) atIndex:0];
		[enc setFragmentBytes:&enabled length:sizeof( enabled ) atIndex:1];
	}
	[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	if ( inFrame )
		EndEncoder();
	[enc endEncoding];
	[cmd presentDrawable:drawable];
}

void MtlPresentMailbox::FrameDone( int slot, uint g, bool failed )
{
	std::lock_guard<std::mutex> lock( mutex );
	if ( state[slot] != kWriting )
		return;
	if ( failed )
		failedFrames++;
	if ( failed || g != generation )
	{
		state[slot] = kFree;		// never shown: the GPU did not finish it, or a drain dropped it
		cv.notify_all();
		return;
	}
	if ( ready >= 0 )
	{
		const int older = frame[ready] < frame[slot] ? ready : slot;
		state[older] = kFree;
		replaced++;
		if ( older == slot )
		{
			cv.notify_all();
			return;
		}
	}
	state[slot] = kReady;
	ready = slot;
	cv.notify_all();
}

void MtlPresentMailbox::PresentDone( int slot, bool failed )
{
	std::lock_guard<std::mutex> lock( mutex );
	if ( failed )
		failedPresents++;
	if ( state[slot] == kReading )
		state[slot] = kFree;
	if ( reading == slot )
		reading = -1;
	cv.notify_all();
}

void CMtlDevice::StartPresentThread()
{
	// The drawable blit's pipeline and samplers come from caches only the render thread may touch.
	MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
	desc.colorAttachments[0].pixelFormat = m_layer.pixelFormat;
	m_presentPipeline = UtilPipeline( 0x50524553ull ^ ( (uint64)m_layer.pixelFormat << 32 ), @"util_fullscreen_vs", @"util_blit_fs", desc );
	MtlSamplerKey sk;
	memset( &sk, 0, sizeof( sk ) );
	sk.addrU = sk.addrV = sk.addrW = D3DTADDRESS_CLAMP;
	sk.aniso = 1;
	sk.minF = sk.magF = D3DTEXF_POINT;
	m_presentNearest = GetSampler( sk );
	sk.minF = sk.magF = D3DTEXF_LINEAR;
	m_presentLinear = GetSampler( sk );
	if ( !m_presentPipeline )
		return;		// presents stay on the render thread (UtilPipeline logged why)
	m_presentQueue = [m_device newCommandQueue];
	m_presentQueue.label = @"tometal present";
	m_mailbox = std::make_shared<MtlPresentMailbox>();
	m_presentThread = std::thread( [this] { PresentThreadMain(); } );
}

void CMtlDevice::StopPresentThread()
{
	if ( !m_presentThread.joinable() )
		return;
	{
		std::lock_guard<std::mutex> lock( m_mailbox->mutex );
		m_mailbox->quit = true;
		m_mailbox->cv.notify_all();
	}
	m_presentThread.join();
	DrainPresentThread();		// its last present command buffer has completed (or timed out)
}

// Frames copied so far are not shown any more, and the thread's present in flight has completed. A failed or
// stuck present command buffer cannot hang the caller (quit, Reset, a vsync change): it waits 3 s at most.
void CMtlDevice::DrainPresentThread()
{
	MtlPresentMailbox *mb = m_mailbox.get();
	if ( !mb )
		return;
	std::unique_lock<std::mutex> lock( mb->mutex );
	mb->generation++;
	if ( mb->ready >= 0 )
	{
		mb->state[mb->ready] = MtlPresentMailbox::kFree;
		mb->ready = -1;
	}
	if ( mb->reading >= 0 && !mb->cv.wait_for( lock, std::chrono::seconds( 3 ), [mb] { return mb->reading < 0; } ) )
	{
		Warning( "tometal: the present thread's last present did not complete in 3 s; going on without it\n" );
		mb->lostPresents++;
		mb->reading = -1;		// its slot stays in use until (if ever) it completes
		mb->replaceQueue = true;	// and nothing more goes onto its queue
	}
}

void CMtlDevice::PresentThreadMain()
{
	pthread_setname_np( "tometal present" );
	MtlPresentMailbox *mb = m_mailbox.get();
	std::shared_ptr<MtlPresentMailbox> shared = m_mailbox;
	id<MTLCommandQueue> queue = m_presentQueue;
	uint64 presents = 0;
	for ( ;; )
	{
		int slot = -1;
		uint claimed = 0;		// the generation of the frame taken
		id<MTLTexture> src = nil;
		{
			std::unique_lock<std::mutex> lock( mb->mutex );
			for ( ;; )
			{
				if ( mb->quit )
					return;
				if ( mb->replaceQueue )
				{
					mb->replaceQueue = false;
					queue = [m_device newCommandQueue];
					queue.label = @"tometal present";
					MtlLog( "present thread: a drain gave up on its last present; presenting on a new queue\n" );
				}
				if ( mb->ready >= 0 && mb->reading < 0 )
					break;
				// (-mtl_test_stuckdrain waits 10 s here, so that the drain, which starts later, gives up first.)
				if ( mb->reading >= 0 && Plat_FloatTime() - mb->readingSince > ( s_testStuckDrain ? 10.0 : 3.0 ) )
				{
					// Its present command buffer never completed (a GPU fault on that queue): everything behind it
					// on that queue would wait too. Give it up and present on a new queue.
					Warning( "tometal: a present command buffer did not complete in 3 s; presenting on a new queue\n" );
					mb->lostPresents++;
					mb->reading = -1;
					queue = [m_device newCommandQueue];
					queue.label = @"tometal present";
					continue;
				}
				mb->cv.wait_for( lock, std::chrono::milliseconds( 100 ) );
			}
			slot = mb->ready;
			mb->ready = -1;
			mb->state[slot] = MtlPresentMailbox::kReading;
			mb->reading = slot;
			mb->readingSince = Plat_FloatTime();
			src = mb->tex[slot];
			claimed = mb->gen[slot];
		}
		bool committed = false;
		@autoreleasepool
		{
			// This thread waits for the drawable so that the render thread does not. The drawable is
			// autoreleased: the pool gives it back before the next one is asked for.
			const double t0 = Plat_FloatTime();
			id<CAMetalDrawable> drawable = [m_layer nextDrawable];
			m_presentThreadWaitUs.fetch_add( (uint64)( ( Plat_FloatTime() - t0 ) * 1e6 ), std::memory_order_relaxed );
			// A drain (Reset, a vsync change, quit) while this thread waited for the drawable: the frame is not shown,
			// and a drain that gave up on this present has asked for a new queue (taken at the next pickup).
			bool stale;
			{
				std::lock_guard<std::mutex> lock( mb->mutex );
				stale = mb->generation != claimed || mb->reading != slot;
			}
			if ( !drawable )
				m_presentThreadNoDrawable.fetch_add( 1, std::memory_order_relaxed );
			else if ( stale )
				m_presentThreadStale.fetch_add( 1, std::memory_order_relaxed );
			else
			{
				// The frame that copied into src has completed, so nothing here waits for the GPU's frame queue;
				// the slot stays in use until this command buffer completes.
				id<MTLCommandBuffer> cmd = [queue commandBuffer];
				cmd.label = @"tometal present";
				EncodeDrawableBlit( cmd, false, nullptr, src, drawable, m_presentPipeline, m_presentNearest, m_presentLinear );
				if ( s_testStuckPresent && ++presents == (uint64)s_testStuckPresent )
				{
					// -mtl_test_stuckpresent: this command buffer waits for an event nobody signals.
					id<MTLEvent> never = [m_device newEvent];
					[cmd encodeWaitForEvent:never value:1];
					MtlLog( "test (-mtl_test_stuckpresent): present %llu never completes\n", (unsigned long long)presents );
					s_testStuckCommitted = 1;
				}
				[cmd addCompletedHandler:^( id<MTLCommandBuffer> cb )
				{
					const bool failed = cb.status == MTLCommandBufferStatusError;
					if ( failed )
						Warning( "tometal: present command buffer failed: %s\n", [[cb.error localizedDescription] UTF8String] );
					shared->PresentDone( slot, failed );
				}];
				[cmd commit];
				committed = true;
				m_presentThreadShown.fetch_add( 1, std::memory_order_relaxed );
			}
		}
		if ( !committed )
			mb->PresentDone( slot, false );
	}
}

// -mtl_test_record <dir> (tests only): `mtl_test_record <n>` records the next n frames as they were rendered, without
// waiting for the GPU. A jpeg or screenshot reads the frame back and so drains the frames in flight, which hides any
// hazard between frames. Here the frame's own command buffer copies the resolved backbuffer into a shared buffer (after
// everything the frame drew, as the copy that is shown), and a background queue writes a 480x300 PPM of it,
// <dir>/f<frame>.ppm. With no free buffer the frame is not recorded (counted).
static ConVar mtl_test_record( "mtl_test_record", "0", FCVAR_HIDDEN, "tometal test (-mtl_test_record <dir>): record the next n frames, as rendered and unsynchronised, as small PPMs" );
struct MtlRecorder
{
	std::mutex mutex;
	std::vector<id<MTLBuffer>> free;
	dispatch_queue_t queue = nil;
	char dir[MAX_PATH];
	uint width = 0, height = 0;
	int remaining = 0;
	std::atomic<int> written{ 0 }, dropped{ 0 };
};
static MtlRecorder *s_recorder;

static void MtlTestRecord( CMtlDevice *dev, CMtlTex *bb, id<MTLTexture> src, uint64 frame )
{
	static const char *s_dir = CommandLine()->ParmValue( "-mtl_test_record", (const char *)nullptr );
	if ( !s_dir || !src || src.textureType != MTLTextureType2D || !dev->m_cmd )
		return;
	if ( !s_recorder )
	{
		s_recorder = new MtlRecorder;
		V_strncpy( s_recorder->dir, s_dir, sizeof( s_recorder->dir ) );
		s_recorder->queue = dispatch_queue_create( "tometal.testrecord", DISPATCH_QUEUE_SERIAL );
	}
	MtlRecorder *rec = s_recorder;
	if ( mtl_test_record.GetInt() > 0 )
	{
		rec->remaining = mtl_test_record.GetInt();
		mtl_test_record.SetValue( 0 );
		MtlLog( "test (-mtl_test_record): recording %d frames from frame %llu into %s\n", rec->remaining, (unsigned long long)frame, rec->dir );
	}
	if ( rec->remaining <= 0 )
		return;
	const uint w = (uint)src.width, h = (uint)src.height;
	id<MTLBuffer> buf = nil;
	{
		std::lock_guard<std::mutex> lock( rec->mutex );
		if ( w != rec->width || h != rec->height )
		{
			rec->free.clear();
			rec->width = w; rec->height = h;
			for ( int i = 0; i < 24; i++ )
				rec->free.push_back( [dev->m_device newBufferWithLength:(NSUInteger)w * h * 4 options:MTLResourceStorageModeShared] );
		}
		if ( !rec->free.empty() )
		{
			buf = rec->free.back();
			rec->free.pop_back();
		}
	}
	const bool last = --rec->remaining == 0;
	if ( buf )
	{
		id<MTLBlitCommandEncoder> blit = dev->FrameBlit();
		dev->TrackRead( bb );
		[blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake( 0, 0, 0 ) sourceSize:MTLSizeMake( w, h, 1 )
			toBuffer:buf destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:(NSUInteger)w * h * 4];
		dev->EndBlit( blit );
		const bool bgra = src.pixelFormat == MTLPixelFormatBGRA8Unorm || src.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB;
		[dev->m_cmd addCompletedHandler:^( id<MTLCommandBuffer> )
		{
			dispatch_async( rec->queue, ^{
				const uint ow = 480, oh = 300;
				std::vector<uint8> out( ow * oh * 3 );
				const uint8 *p = (const uint8 *)buf.contents;
				for ( uint y = 0; y < oh; y++ )
					for ( uint x = 0; x < ow; x++ )
					{
						// Box average of the source pixels that fall in this output pixel.
						const uint x0 = x * w / ow, x1 = MAX( x0 + 1, ( x + 1 ) * w / ow ), y0 = y * h / oh, y1 = MAX( y0 + 1, ( y + 1 ) * h / oh );
						uint s[3] = { 0, 0, 0 }, n = 0;
						for ( uint yy = y0; yy < y1; yy++ )
							for ( uint xx = x0; xx < x1; xx++, n++ )
							{
								const uint8 *q = p + ( (size_t)yy * w + xx ) * 4;
								s[0] += bgra ? q[2] : q[0]; s[1] += q[1]; s[2] += bgra ? q[0] : q[2];
							}
						for ( int c = 0; c < 3; c++ )
							out[( y * ow + x ) * 3 + c] = (uint8)( s[c] / n );
					}
				char path[MAX_PATH];
				V_snprintf( path, sizeof( path ), "%s/f%06llu.ppm", rec->dir, (unsigned long long)frame );
				if ( FILE *f = fopen( path, "wb" ) )
				{
					fprintf( f, "P6\n%u %u\n255\n", ow, oh );
					fwrite( out.data(), 1, out.size(), f );
					fclose( f );
					rec->written++;
				}
				std::lock_guard<std::mutex> lock( rec->mutex );
				if ( buf.length == (NSUInteger)rec->width * rec->height * 4 )
					rec->free.push_back( buf );
			} );
		}];
	}
	else
		rec->dropped++;
	if ( last )		// logged from the writer queue once every recorded frame before it is written
		[dev->m_cmd addCompletedHandler:^( id<MTLCommandBuffer> )
		{
			dispatch_async( rec->queue, ^{ MtlLog( "test (-mtl_test_record): done, %d frames written, %d not recorded (no free buffer)\n", rec->written.load(), rec->dropped.load() ); } );
		}];
}

void CMtlDevice::Present()
{
	const double tPresentStart = Plat_FloatTime();
	IDirect3DDevice9 *d = m_d3d;
	BeginCommandBuffer();
	// The backbuffer is read (shown): its resolve, if multisampled.
	ResolveForRead( d->m_pDefaultColorSurface ? d->m_pDefaultColorSurface->m_tex : nullptr );
	EndPass();
	if ( s_logFrame )
		MtlLog( "---- end of logged frame (%u draws)\n", s_logDraw );
	s_logFrame = 0;
	if ( mtl_log_frame.GetBool() )
	{
		mtl_log_frame.SetValue( 0 );
		s_logFrame = 1;
		s_logDraw = 0;
		MtlLog( "---- logging the draws of the next frame\n" );
	}

	if ( s_testStuckDrain && s_testStuckCommitted == 1 )
	{
		s_testStuckCommitted = 2;
		MtlLog( "test (-mtl_test_stuckdrain): draining the present thread while its present is stuck\n" );
		DrainPresentThread();
		MtlLog( "test (-mtl_test_stuckdrain): drain returned\n" );
	}
	static ConVarRef mat_vsync( "mat_vsync" );
	const bool vsync = mat_vsync.IsValid() ? mat_vsync.GetBool() : false;
	if ( vsync != m_vsync )
	{
		DrainPresentThread();		// the layer changes under no present of the thread
		m_layer.displaySyncEnabled = vsync ? YES : NO;
		m_vsync = vsync;
	}

	CMtlTex *bb = d->m_pDefaultColorSurface ? d->m_pDefaultColorSurface->m_tex : nullptr;
	id<MTLTexture> src = bb ? ( bb->m_resolve ? bb->m_resolve : bb->m_tex ) : nil;
	const bool threaded = !m_vsync && m_presentThread.joinable() && mtl_present_thread.GetBool();
	double drawableMs = 0;		// nextDrawable on this thread (vsync on, or no present thread), for the hitch line
	if ( !threaded )
	{
		// Presenting here: the present thread must have shown what it holds first, so frames stay in order
		// (vsync just turned on, or mtl_present_thread 0).
		DrainPresentThread();
	}
	if ( threaded )
	{
		// A free staging slot always exists (kMtlPresentSlots); without one this frame is not shown (the
		// backbuffer is still complete for readbacks).
		MtlPresentMailbox *mb = m_mailbox.get();
		int slot = -1;
		uint gen = 0;
		if ( src && m_layer )
		{
			std::lock_guard<std::mutex> lock( mb->mutex );
			for ( int i = 0; i < kMtlPresentSlots && slot < 0; i++ )
				if ( mb->state[i] == MtlPresentMailbox::kFree )
					slot = i;
			if ( slot >= 0 )
			{
				mb->state[slot] = MtlPresentMailbox::kWriting;
				mb->frame[slot] = m_presentCount + 1;
				gen = mb->gen[slot] = mb->generation;
			}
		}
		if ( slot < 0 )
			m_presentsDropped++;
		else
		{
			// This thread owns the slot while it writes it: (re)make its texture for this backbuffer.
			id<MTLTexture> staging = mb->tex[slot];
			if ( !staging || staging.width != src.width || staging.height != src.height || staging.pixelFormat != src.pixelFormat )
			{
				MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src.pixelFormat width:src.width height:src.height mipmapped:NO];
				td.storageMode = MTLStorageModePrivate;
				td.usage = MTLTextureUsageShaderRead;
				staging = [m_device newTextureWithDescriptor:td];
				staging.label = @"tometal present staging";
				mb->tex[slot] = staging;
			}
			id<MTLBlitCommandEncoder> blit = FrameBlit();
			TrackRead( bb );
			[blit copyFromTexture:src toTexture:staging];
			EndBlit( blit );
			static bool s_testFailed = false;		// the first frame from n on
			const bool testFail = ( s_testGpuFail && !s_testFailed && m_presentCount + 1 >= (uint64)s_testGpuFail ) ||
				( s_testGpuFailFrom && m_presentCount + 1 >= (uint64)s_testGpuFailFrom );
			if ( testFail && !s_testFailed )
				MtlLog( "test (-mtl_test_gpufail%s): frame %llu's command buffer is treated as failed on the GPU%s\n", s_testGpuFailFrom ? "_from" : "",
					(unsigned long long)( m_presentCount + 1 ), s_testGpuFailFrom ? ", and every one after it" : "" );
			s_testFailed = s_testFailed || testFail;
			// When the frame completes, the copy is the newest finished frame for the thread.
			std::shared_ptr<MtlPresentMailbox> shared = m_mailbox;
			[m_cmd addCompletedHandler:^( id<MTLCommandBuffer> cb )
			{
				shared->FrameDone( slot, gen, testFail || cb.status == MTLCommandBufferStatusError );
			}];
		}
	}
	else
	{
		// With vsync off, GL's swap interval 0 never waits for the display: the compositor shows the newest frame.
		// nextDrawable would block once every drawable is queued for display (the window server takes one per
		// refresh), so then this frame is not shown (the backbuffer is still complete for readbacks).
		// The window server can hold more than the drawable on screen, so even with one drawable left nextDrawable
		// waited for the next refresh (a 120 fps cap on a ProMotion display): by default a frame is shown only when
		// no earlier one is still waiting to be displayed (mtl_present_queue).
		const bool mayBlock = !m_vsync && m_drawablesInFlight.load( std::memory_order_acquire ) >= mtl_present_queue.GetInt();
		if ( mayBlock )
			m_presentsDropped++;
		if ( src && m_layer && !mayBlock )
		{
			const double tDrawable = Plat_FloatTime();
			id<CAMetalDrawable> drawable = [m_layer nextDrawable];
			drawableMs = ( Plat_FloatTime() - tDrawable ) * 1000.0;
			s_drawableWaitUs += (uint64)( drawableMs * 1000.0 );
			if ( !drawable )
				m_statNoDrawable++;
			else
				EncodeDrawableBlit( m_cmd, true, bb, src, drawable, m_presentPipeline, m_presentNearest, m_presentLinear );
		}
	}
	MtlTestRecord( this, bb, src, m_presentCount + 1 );
	TouchTexture( bb );
	Commit( false );
	++m_presentCount;
	// Test harnesses (the parity tool's SDL stand-in) can count presented frames, shown or dropped, as GL's swaps.
	static void ( *s_frameHook )( void ) = (void ( * )( void ))dlsym( RTLD_DEFAULT, "tometal_frame_hook" );
	if ( s_frameHook )
		s_frameHook();
	m_statFrames++;
	const double now = Plat_FloatTime();

	// Frame hitches and what the device itself waited for in them (pipeline builds, shader compiles).
	uint nBuilds = 0;
	const double buildMs = MtlTakePipelineBuildUs( &nBuilds ) / 1000.0;
	uint nWaits = 0;
	const double waitMs = MtlTakePipelineWaitUs( &nWaits ) / 1000.0;
	const double shaderWaitMs = MtlTakeShaderWaitUs() / 1000.0;
	const double createMs = m_shaderCreateUs / 1000.0;
	const uint nCreates = m_shaderCreates;
	m_shaderCreateUs = 0;
	m_shaderCreates = 0;
	uint64 xlatWaitUs;
	uint xlatWaits, xlatInline;
	MtlShaderTakeStats( &xlatWaitUs, &xlatWaits, &xlatInline );
	// Where the rest of a hitch went: the render thread waiting for the main thread's frame
	// (the material system's queue, mat_queue_mode 2) or working on it, the CPU waits counted above, and the GPU time
	// of the frame command buffers that finished since the last present.
	extern uint64 g_mtlUISnapshotHitchUs;
	const uint64 hitchGpuUs = m_handlerState->hitchGpuUs.exchange( 0, std::memory_order_relaxed );
	const uint64 hitchGpuMaxUs = m_handlerState->hitchGpuMaxUs.exchange( 0, std::memory_order_relaxed );
	if ( m_lastPresentTime > 0 && mtl_test_frametimes.GetBool() )
	{
		std::lock_guard<std::mutex> lock( s_frameTimesMutex );
		if ( s_frameTimes.Count() < 1000000 )
		{
			s_frameTimes.AddToTail( (float)( ( now - m_lastPresentTime ) * 1000.0 ) );
			s_frameStamps.AddToTail( now );
		}
	}
	if ( m_lastPresentTime > 0 && mtl_hitch_ms.GetFloat() > 0 )
	{
		const double frameMs = ( now - m_lastPresentTime ) * 1000.0;
		if ( frameMs > mtl_hitch_ms.GetFloat() )
		{
			m_hitches++;
			m_worstHitchMs = MAX( m_worstHitchMs, frameMs );
			static MatQueueFrameTimesFn_t s_queueTimes = (MatQueueFrameTimesFn_t)dlsym( RTLD_DEFAULT, "MatQueueFrameTimes_OSX" );
			const MatQueueFrameTimes_t *q = s_queueTimes ? s_queueTimes() : nullptr;
			// Queued: this frame's job began after the last present. The render thread then waited for it from the end of
			// the job before (idle) and has worked on it since (work); single-threaded, the whole interval is the frame.
			const bool queued = q && q->jobStart > m_lastPresentTime && q->jobPrevEnd > 0 && q->jobPrevEnd <= q->jobStart;
			const double idleMs = queued ? ( q->jobStart - q->jobPrevEnd ) * 1000.0 : 0.0;
			// The job before this one went on after its present returned (the rest of the main thread's frame).
			const double tailMs = queued && m_presentReturnTime > 0 && q->jobPrevEnd > m_presentReturnTime ? ( q->jobPrevEnd - m_presentReturnTime ) * 1000.0 : 0.0;
			const double workMs = queued ? ( now - q->jobStart ) * 1000.0 : frameMs;
			// The engine's gate: focused game only, one hitch per host_hitch_interval (see HostHitchLogAllowed_OSX).
			typedef bool ( *HitchLogAllowedFn_t )( int );
			static HitchLogAllowedFn_t s_hitchAllowed = (HitchLogAllowedFn_t)dlsym( RTLD_DEFAULT, "HostHitchLogAllowed_OSX" );
			if ( !s_hitchAllowed || s_hitchAllowed( 1 ) )
			MtlLog( "hitch %.1f ms: render thread worked %.1f ms after the last present, %s %.1f ms for the main thread's frame, %.1f ms on it (present %.1f); waits: free frame %.1f, "
				"drawable %.1f, %u readbacks %.1f, %u query or serial waits %.1f, UI snapshots %.1f; GPU %.1f ms finished since the last present "
				"(longest command buffer %.1f); %u pipeline builds %.1f ms (shader compile waits %.1f ms), %u pipeline waits %.1f ms, "
				"%u shaders created %.1f ms, draws waited for %u translations %.1f ms (%u translated in the draw)\n",
				frameMs, tailMs, queued ? "waited" : "(not queued) waited", idleMs, workMs, ( now - tPresentStart ) * 1000.0, m_hitchInflightUs / 1000.0,
				drawableMs, m_hitchReadbacks, m_hitchReadbackUs / 1000.0, m_hitchSerialWaits, m_hitchSerialUs / 1000.0, g_mtlUISnapshotHitchUs / 1000.0,
				hitchGpuUs / 1000.0, hitchGpuMaxUs / 1000.0,
				nBuilds, buildMs, shaderWaitMs, nWaits, waitMs, nCreates, createMs, xlatWaits, xlatWaitUs / 1000.0, xlatInline );
		}
	}
	m_hitchInflightUs = m_hitchReadbackUs = m_hitchSerialUs = 0;
	m_hitchReadbacks = m_hitchSerialWaits = 0;
	g_mtlUISnapshotHitchUs = 0;
	m_lastPresentTime = now;

	// Keep the translated shader cache on disk (the game may leave through _exit, skipping Shutdown).
	if ( now - m_lastCacheSave > 20.0 )
	{
		m_lastCacheSave = now;
		MtlShaderCacheSave( false );
	}
	if ( mtl_stats.GetBool() && now - m_statLastPrint >= 1.0 )
	{
		extern uint64 g_mtlUISnapshotWaitUs, g_mtlUISnapshots;
		const uint64 threadShown = m_presentThreadShown.exchange( 0 ), threadNoDrawable = m_presentThreadNoDrawable.exchange( 0 ), threadWaitUs = m_presentThreadWaitUs.exchange( 0 );
		const uint64 shown = s_shownPresented.load( std::memory_order_relaxed ), onScreen = s_shownOnScreen.load( std::memory_order_relaxed );
		const double secs = now - m_statLastPrint;
		MtlLog( "frames: %.1f rendered/s, %.1f shown/s (%.3f of rendered), %.1f on screen/s\n", m_statFrames / secs, ( shown - m_statShownLast ) / secs,
			m_statFrames ? (double)( shown - m_statShownLast ) / m_statFrames : 0.0, ( onScreen - m_statOnScreenLast ) / secs );
		m_statShownLast = shown;
		m_statOnScreenLast = onScreen;
		if ( MtlPresentMailbox *mb = m_mailbox.get() )
		{
			uint64 replaced, failed, lost;
			{
				std::lock_guard<std::mutex> lock( mb->mutex );
				replaced = mb->replaced;
				failed = mb->failedFrames + mb->failedPresents;
				lost = mb->lostPresents;
			}
			MtlLog( "present thread mailbox: %.1f finished frames replaced by a newer one per second, %llu failed command buffers, %llu presents given up, %llu frames without a free slot\n",
				( replaced - m_statPresentReplacedLast ) / secs, (unsigned long long)( failed - m_statPresentFailedLast ), (unsigned long long)lost, (unsigned long long)m_presentsDropped );
			m_statPresentReplacedLast = replaced;
			m_statPresentFailedLast = failed;
		}
		MtlLog( "tracking: 0.0 reader-list overflows per frame (no cap; longest reader list %zu, '%s'), 0.0 fence waits per frame for forgotten readers, "
			"0.0 fence waits per frame not remembered; %u draws sampled their pass's own target without its copy (%llu in all)\n",
			m_statMaxReaders, m_statMaxReadersName, m_statFeedbackBypass, (unsigned long long)m_statFeedbackBypassTotal );
		m_statMaxReaders = 0;
		m_statFeedbackBypass = 0;
		{
			size_t queued, later;
			uint inFlight;
			{
				std::lock_guard<std::mutex> lock( m_pipelineMutex );
				queued = m_aheadQueue.size();
				later = m_aheadLater.size() + m_laterInFlight;
				inFlight = m_aheadInFlight;
			}
			MtlLog( "pipelines: %zu queued ahead, %u building ahead, %zu draws' own left; %u built for a draw, %u draws waited for one ahead, "
				"%u changes to a general pipeline (in all)\n", queued, inFlight, later, m_statPlayBuilds.load(), m_statPlayWaits.load(), m_statGeneralDraws.load() );
		}
		{
			char line[512];
			MtlShaderStatsLine( line, sizeof( line ) );
			MtlLog( "%s\n", line );
		}
		MtlLog( "%.0f fps: %.0f draws, %.0f passes, %.0f clears per frame; %u draws without a pipeline, %u frames without a drawable; %u pipelines; UI snapshots %llu, %.2f ms waiting per frame; nextDrawable %.2f ms per frame; present thread: %llu shown, %llu without a drawable, %.2f ms in nextDrawable per shown frame; %.1f fence waits per frame (%.1f in mid-pass, %.1f pass restarts, %.1f learned at a pass start, %.1f of them sampled); %.1f restarts to sample a copy of a target; GPU %.2f ms per frame; waiting for a free frame %.2f ms per frame; attachments per frame: %.1f MB loaded, %.1f MB stored, %.1f MB resolved, %.1f passes with no draw or clear (%.1f MB of that); passes after one on the same colour targets: %.1f for another view (sRGB write), %.1f for another depth buffer, %.1f on the same attachments; MSAA resolves: %.1f before a read, %.1f learned, %.1f in a pass of their own, %.1f left out\n",
			m_statFrames / ( now - m_statLastPrint ), (double)m_statDraws / MAX( 1u, m_statFrames ), (double)m_statPasses / MAX( 1u, m_statFrames ),
			(double)m_statClears / MAX( 1u, m_statFrames ), m_statNoPipeline, m_statNoDrawable, m_statPipelinesBuilt,
			(unsigned long long)g_mtlUISnapshots, g_mtlUISnapshotWaitUs / 1000.0 / MAX( 1u, m_statFrames ), s_drawableWaitUs / 1000.0 / MAX( 1u, m_statFrames ),
			(unsigned long long)threadShown, (unsigned long long)threadNoDrawable, threadWaitUs / 1000.0 / MAX( (uint64)1, threadShown ),
			(double)m_statFenceWaits / MAX( 1u, m_statFrames ), (double)m_statMidPassWaits / MAX( 1u, m_statFrames ),
			(double)m_statDepBreaks / MAX( 1u, m_statFrames ), (double)m_statPreWaits / MAX( 1u, m_statFrames ), (double)m_statPreWaitsSampled / MAX( 1u, m_statFrames ),
			(double)m_statFeedback / MAX( 1u, m_statFrames ), m_statGpuUs.exchange( 0 ) / 1000.0 / MAX( 1u, m_statFrames ),
			m_statInflightWaitUs / 1000.0 / MAX( 1u, m_statFrames ),
			m_statLoadBytes / 1e6 / MAX( 1u, m_statFrames ), m_statStoreBytes / 1e6 / MAX( 1u, m_statFrames ), m_statResolveBytes / 1e6 / MAX( 1u, m_statFrames ),
			(double)m_statEmptyPasses / MAX( 1u, m_statFrames ), m_statEmptyPassBytes / 1e6 / MAX( 1u, m_statFrames ),
			(double)m_statNewSrgbView / MAX( 1u, m_statFrames ), (double)m_statNewDepth / MAX( 1u, m_statFrames ), (double)m_statNewSame / MAX( 1u, m_statFrames ),
			(double)m_statResolvesHint / MAX( 1u, m_statFrames ), (double)m_statResolvesLearned / MAX( 1u, m_statFrames ),
			(double)m_statResolvesLate / MAX( 1u, m_statFrames ), (double)m_statResolvesSkipped / MAX( 1u, m_statFrames ) );
		m_statNewSrgbView = m_statNewDepth = m_statNewSame = 0;
		m_statResolvesHint = m_statResolvesLearned = m_statResolvesLate = m_statResolvesSkipped = 0;
		m_statLoadBytes = m_statStoreBytes = m_statResolveBytes = m_statEmptyPassBytes = 0;
		m_statEmptyPasses = 0;
		m_statFenceWaits = m_statMidPassWaits = m_statDepBreaks = m_statPreWaits = m_statPreWaitsSampled = m_statFeedback = 0;
		m_statInflightWaitUs = 0;
		g_mtlUISnapshotWaitUs = g_mtlUISnapshots = s_drawableWaitUs = 0;
		m_statDraws = m_statPasses = m_statClears = m_statFrames = m_statNoPipeline = m_statNoDrawable = 0;
		m_statLastPrint = now;
	}
	NextVisBuffer();
}

static ConVar mtl_occlusion_harvest( "mtl_occlusion_harvest", "1", FCVAR_NONE,
	"tometal: take pending occlusion counts out of a visibility buffer before it is written again (0: read it whenever "
	"GetData asks, as before, and count the reads that came after the buffer was reused)" );

// The 4 visibility buffers rotate with Present. A query polled 4 or more frames after it ended found its slot
// already written by a later frame (another frame's count: glows flickered). Before a buffer is used again, the
// counts still waiting in it are added to their queries; each slot carries the buffer's generation.
void CMtlDevice::NextVisBuffer()
{
	m_visIndex = ( m_visIndex + 1 ) & 3;
	m_visNext = 0;
	if ( !m_pendingOcclusion.empty() && mtl_occlusion_harvest.GetBool() )
	{
		WaitForSerial( m_visBufferSerial[m_visIndex] );		// done long ago (3 frames in flight); not a stall
		const uint64 *counts = (const uint64 *)[m_visBuffer[m_visIndex] contents];
		const uint64 gen = m_visBufferGen[m_visIndex];
		size_t keep = 0;
		for ( CMtlQuery *q : m_pendingOcclusion )
		{
			size_t k = 0;
			for ( const auto &slot : q->m_slots )
			{
				if ( ( slot.second >> 16 ) == (uint)m_visIndex && slot.first == gen )
				{
					q->m_harvested += counts[slot.second & 0xFFFF];
					CountSlot( slot.second & 0xFFFF, counts[slot.second & 0xFFFF] );
					m_statOcclusionHarvested++;
				}
				else
					q->m_slots[k++] = slot;
			}
			q->m_slots.resize( k );
			if ( q->m_slots.empty() )
				q->m_bPending = false;
			else
				m_pendingOcclusion[keep++] = q;
		}
		m_pendingOcclusion.resize( keep );
	}
	m_visBufferGen[m_visIndex]++;
}

void CMtlDevice::SetVisCounting( uint slot )
{
	if ( !m_enc )
		return;
	m_encVisOffset = slot * 8;
	[m_enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:m_encVisOffset];
}

void CMtlDevice::SetVisDisabled()
{
	// Never at offset 0 (or any slot this encoder did not count into): see m_encVisOffset.
	if ( m_enc && m_encVisOffset != ~0u )
		[m_enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:m_encVisOffset];
}

void CMtlDevice::ForgetQuery( CMtlQuery *q )
{
	if ( !q->m_bPending )
		return;
	for ( size_t i = 0; i < m_pendingOcclusion.size(); i++ )
	{
		if ( m_pendingOcclusion[i] == q )
		{
			m_pendingOcclusion[i] = m_pendingOcclusion.back();
			m_pendingOcclusion.pop_back();
			break;
		}
	}
	q->m_bPending = false;
}

CON_COMMAND( mtl_queries, "tometal: occlusion query counts read, taken from a buffer before its reuse, and read after it (stale)" )
{
	if ( CMtlDevice *dev = g_pMtlD3DDevice ? g_pMtlD3DDevice->Mtl() : nullptr )
		MtlLog( "occlusion queries: %llu read, %llu slot counts taken before their buffer was reused, %llu slots read after it was reused (stale); "
			"%llu command buffers committed early for them (mtl_occlusion_commit)\n",
			(unsigned long long)dev->m_statOcclusionReads, (unsigned long long)dev->m_statOcclusionHarvested, (unsigned long long)dev->m_statOcclusionStale,
			(unsigned long long)dev->m_statOcclusionSplits );
	if ( CMtlDevice *dev = g_pMtlD3DDevice ? g_pMtlD3DDevice->Mtl() : nullptr )
		MtlLog( "occlusion slot counts: slot 0 %llu read, %llu of them 0; other slots %llu read, %llu of them 0\n",
			(unsigned long long)dev->m_statSlotCounts[0][0], (unsigned long long)dev->m_statSlotCounts[0][1],
			(unsigned long long)dev->m_statSlotCounts[1][0], (unsigned long long)dev->m_statSlotCounts[1][1] );
}

// ================================================================================================
// IDirect3DDevice9 (device-level methods)
// ================================================================================================

// Autorelease pools. Metal and Foundation calls return autoreleased objects (pass descriptors, encoders, the
// drawable, strings), and the threads that render (the main thread, the material system's queue thread) have no
// pool between frames, so those objects were never released (about 0.4 KB a frame). Each thread that presents
// keeps a pool for its frame: drained and opened again at every Present, closed when the thread gives up the
// device. Present itself runs in its own pool, so the drawable goes back to the layer at once.
extern "C" void *objc_autoreleasePoolPush( void );
extern "C" void objc_autoreleasePoolPop( void *pool );
static thread_local void *t_mtlFramePool = nullptr;

static void MtlNextFramePool()
{
	if ( t_mtlFramePool )
		objc_autoreleasePoolPop( t_mtlFramePool );
	t_mtlFramePool = objc_autoreleasePoolPush();
}

static void MtlEndFramePool()
{
	if ( t_mtlFramePool )
	{
		objc_autoreleasePoolPop( t_mtlFramePool );
		t_mtlFramePool = nullptr;
	}
}

IDirect3DDevice9::IDirect3DDevice9()
{
	m_mtl = NULL;
}

IDirect3DDevice9::~IDirect3DDevice9()
{
	MtlEndFramePool();
	s_testQuitting = 1;
	if ( m_mtl )
		m_mtl->Shutdown();
	for ( int i = 0; i < 4; i++ )
		SetRenderTarget( i, NULL );
	SetDepthStencilSurface( NULL );
	if ( m_pDefaultColorSurface )
	{
		m_pDefaultColorSurface->Release( 0 );
		m_pDefaultColorSurface = NULL;
	}
	if ( m_pDefaultDepthStencilSurface )
	{
		m_pDefaultDepthStencilSurface->Release( 0 );
		m_pDefaultDepthStencilSurface = NULL;
	}
	delete m_mtl;
	m_mtl = NULL;
	if ( s_testLateHandler )
	{
		s_testDeviceDeleted = 1;
		usleep( 500000 );		// let late handlers run before the process goes on to exit
		fprintf( stderr, "[tometal] test (-mtl_test_latehandler): %d handlers ran after the device was deleted, 0 of them wrote into it\n", s_testLateWrites.load() );
	}
	if ( g_pMtlD3DDevice == this )
		g_pMtlD3DDevice = NULL;
}

static void InitD3DStates( IDirect3DDevice9 *d )
{
	// ToGL starts from GL's default state (GLContextGetDefault for each state), not D3D9's defaults.
	DWORD *rs = d->m_renderStates;
	memset( rs, 0, sizeof( d->m_renderStates ) );
	rs[D3DRS_ZENABLE] = FALSE;
	rs[D3DRS_ZWRITEENABLE] = TRUE;
	rs[D3DRS_ZFUNC] = D3DCMP_LESS;
	rs[D3DRS_ALPHATESTENABLE] = FALSE;
	rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
	rs[D3DRS_ALPHAREF] = 0;
	rs[D3DRS_ALPHABLENDENABLE] = FALSE;
	rs[D3DRS_SRCBLEND] = D3DBLEND_ONE;
	rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
	rs[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
	rs[D3DRS_CULLMODE] = D3DCULL_CW;			// ToGL Create: cull enabled, GL front face CCW
	rs[D3DRS_FILLMODE] = D3DFILL_SOLID;
	rs[D3DRS_STENCILENABLE] = FALSE;
	rs[D3DRS_STENCILFAIL] = rs[D3DRS_STENCILZFAIL] = rs[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP;
	rs[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
	rs[D3DRS_STENCILREF] = 0;
	rs[D3DRS_STENCILMASK] = 0xFFFFFFFF;
	rs[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFF;
	rs[D3DRS_COLORWRITEENABLE] = rs[D3DRS_COLORWRITEENABLE1] = rs[D3DRS_COLORWRITEENABLE2] = rs[D3DRS_COLORWRITEENABLE3] = 0xF;
	rs[D3DRS_SCISSORTESTENABLE] = TRUE;			// ToGL Create: scissor enabled, full backbuffer box
	rs[D3DRS_SRGBWRITEENABLE] = FALSE;
	rs[D3DRS_CLIPPLANEENABLE] = 0;

	for ( int i = 0; i < GLM_SAMPLER_COUNT; i++ )
	{
		DWORD *s = d->m_samplerStates[i];
		memset( s, 0, sizeof( d->m_samplerStates[i] ) );
		s[D3DSAMP_ADDRESSU] = s[D3DSAMP_ADDRESSV] = s[D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
		s[D3DSAMP_MAGFILTER] = D3DTEXF_POINT;
		s[D3DSAMP_MINFILTER] = D3DTEXF_POINT;
		s[D3DSAMP_MIPFILTER] = D3DTEXF_NONE;
		s[D3DSAMP_MAXANISOTROPY] = 1;
	}
	d->m_nDirty = kMtlDirtyAll;
	d->m_nDirtyTextures = d->m_nDirtySamplers = ~0u;
}

static void ResetViewportAndScissor( IDirect3DDevice9 *d, uint w, uint h )
{
	d->m_viewport.X = d->m_viewport.Y = 0;
	d->m_viewport.Width = w;
	d->m_viewport.Height = h;
	d->m_viewport.MinZ = 0.1f;		// ToGL's default depth range { 0.1, 1000 }, clamped by GL to [0.1, 1]
	d->m_viewport.MaxZ = 1.0f;
	d->m_scissorRect.left = d->m_scissorRect.top = 0;
	d->m_scissorRect.right = w;
	d->m_scissorRect.bottom = h;
	d->m_nDirty |= kMtlDirtyViewport | kMtlDirtyScissor;
}

// -mtl_test_msaasrgb (tests only): an sRGB-writing clear of a 4x MSAA target, read back from its resolve.
// Run it with MTL_DEBUG_LAYER=1: Metal's validation checks that the resolve texture's format matches.
// -mtl_test_lazyresolve (tests only): a multisampled target cleared whole, read; then a corner cleared (a quad drawn,
// samples stored without resolving them), read again through ResolveForRead's own resolve pass.
static void MtlTestLazyResolve( IDirect3DDevice9 *d )
{
	IDirect3DSurface9 *rt = NULL;
	if ( d->CreateRenderTarget( 512, 512, D3DFMT_A8R8G8B8, (D3DMULTISAMPLE_TYPE)4, 0, FALSE, &rt, NULL, (char *)"lazy resolve test" ) != S_OK )
		return;
	auto read = [&]( int x, int y, uint8 *px )
	{
		// End the target's pass with a pass on another target first, so the read resolves in a pass of its own.
		d->SetRenderTarget( 0, d->m_pDefaultColorSurface );
		d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0 );
		D3DLOCKED_RECT lr;
		px[0] = px[1] = px[2] = px[3] = 0;
		if ( rt->LockRect( &lr, NULL, D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK ) == S_OK )
		{
			memcpy( px, (uint8 *)lr.pBits + y * lr.Pitch + x * 4, 4 );
			rt->UnlockRect();
		}
	};
	CMtlDevice *mtl = d->Mtl();
	d->SetRenderTarget( 0, rt );
	d->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE );
	d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF0A141E, 1.0f, 0 );			// whole: BGRA 30 20 10
	const uint lateBefore = mtl->m_statResolvesLate;
	uint8 a[4], b[4], c[4];
	read( 400, 400, a );
	d->SetRenderTarget( 0, rt );
	D3DRECT box = { 0, 0, 16, 16 };
	d->Clear( 1, &box, D3DCLEAR_TARGET, 0xFF285078, 1.0f, 0 );			// corner: BGRA 120 80 40
	read( 8, 8, b );
	read( 400, 400, c );
	MtlLog( "lazy resolve test: whole clear read %u %u %u (want 30 20 10); corner after a partial clear %u %u %u (want 120 80 40), elsewhere %u %u %u (want 30 20 10); %u resolve passes of their own\n",
		a[0], a[1], a[2], b[0], b[1], b[2], c[0], c[1], c[2], mtl->m_statResolvesLate - lateBefore );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, TRUE );
	d->SetRenderTarget( 0, d->m_pDefaultColorSurface );
	rt->Release( 0 );
}

// -mtl_test_rv4_emptypass (test only): a read of a multisampled target whose open pass has no
// encoded draw. P1 draws B into a corner and ends without a resolve (stale); P2 opens on the same target and draws
// nothing: (1) opened directly, as DrawIndexedPrimitive opens it before a draw it then skips; (2) through a real draw
// of a pipeline that is not built yet (skipped). A read then ends P2 through ResolveForRead's hint.
static void MtlTestRv4EmptyPass( IDirect3DDevice9 *d )
{
	const DWORD vsPos[] = { 0xFFFE0200, 0x0200001F, 0x80000000, 0x900F0000, 0x02000001, 0xC00F0000, 0x90E40000,
		0x02000001, 0xE00F0000, 0x90E40000, 0x0000FFFF };
	const DWORD psConst[] = { 0xFFFF0200, 0x02000001, 0x800F0800, 0xA0E40000, 0x0000FFFF };	// mov oC0, c0
	static const D3DVERTEXELEMENT9 elems[] = { { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
	char label[] = "rv4 empty pass probe";
	IDirect3DSurface9 *rt[2] = { NULL, NULL };
	IDirect3DVertexShader9 *vs = NULL;
	IDirect3DPixelShader9 *ps = NULL;
	IDirect3DVertexDeclaration9 *decl = NULL;
	IDirect3DVertexBuffer9 *vb = NULL;
	IDirect3DIndexBuffer9 *ib = NULL;
	if ( d->CreateRenderTarget( 64, 64, D3DFMT_A8R8G8B8, (D3DMULTISAMPLE_TYPE)4, 0, FALSE, &rt[0], NULL, (char *)"rv4 probe 1" ) != S_OK ||
		d->CreateRenderTarget( 64, 64, D3DFMT_A8R8G8B8, (D3DMULTISAMPLE_TYPE)4, 0, FALSE, &rt[1], NULL, (char *)"rv4 probe 2" ) != S_OK ||
		d->CreateVertexShader( vsPos, &vs, "rv4probe_pos_vs", label ) != S_OK || d->CreatePixelShader( psConst, &ps, "rv4probe_const_ps", label ) != S_OK ||
		d->CreateVertexDeclaration( elems, &decl ) != S_OK || d->CreateVertexBuffer( 3 * 16, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, NULL ) != S_OK ||
		d->CreateIndexBuffer( 6, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, NULL ) != S_OK )
	{
		MtlLog( "rv4 empty pass probe: setup failed\n" );
		return;
	}
	float *v;
	vb->Lock( 0, 0, (void **)&v, D3DLOCK_DISCARD );
	const float tri[12] = { -1, -1, 0.5f, 1, -1, 3, 0.5f, 1, 3, -1, 0.5f, 1 };
	memcpy( v, tri, sizeof( tri ) );
	vb->Unlock();
	uint16 *idx;
	ib->Lock( 0, 0, (void **)&idx, D3DLOCK_DISCARD );
	idx[0] = 0; idx[1] = 1; idx[2] = 2;
	ib->Unlock();
	CMtlDevice *mtl = d->Mtl();
	auto read = [&]( IDirect3DSurface9 *s, int x, int y, uint8 *px )
	{
		D3DLOCKED_RECT lr;
		px[0] = px[1] = px[2] = px[3] = 0;
		if ( s->LockRect( &lr, NULL, D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK ) == S_OK )
		{
			memcpy( px, (uint8 *)lr.pBits + y * lr.Pitch + x * 4, 4 );
			s->UnlockRect();
		}
	};
	d->SetDepthStencilSurface( NULL );
	d->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE );
	d->SetRenderState( D3DRS_ZENABLE, FALSE );
	d->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE );
	const D3DVIEWPORT9 vp = { 0, 0, 64, 64, 0.0f, 1.0f };
	D3DRECT box = { 0, 0, 32, 32 };
	uint8 a[2][4], b[2][4], c[2][4];
	bool staleAfter[2];
	uint encoded = 0, skipped = 0;
	for ( int k = 0; k < 2; k++ )
	{
		d->SetRenderTarget( 0, rt[k] );
		d->SetViewport( &vp );
		d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF0A141E, 1.0f, 0 );		// whole: A (BGRA 30 20 10), pass open
		read( rt[k], 40, 40, a[k] );									// resolved through the hint (open pass)
		d->SetRenderTarget( 0, rt[k] );
		d->SetViewport( &vp );
		d->Clear( 1, &box, D3DCLEAR_TARGET, 0xFF285078, 1.0f, 0 );		// P1: corner B (BGRA 120 80 40), a quad
		d->SetRenderTarget( 0, d->m_pDefaultColorSurface );				// P1 ends: stored, resolve left stale
		d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0 );
		d->SetRenderTarget( 0, rt[k] );
		d->SetViewport( &vp );
		if ( k == 0 )
			mtl->EnsurePass();		// P2, nothing drawn (what a draw skipped for want of a pipeline leaves)
		else
		{
			// P2 through a real draw whose pipeline is not built yet; it writes B as well if it is encoded.
			const float bColor[4] = { 40 / 255.0f, 80 / 255.0f, 120 / 255.0f, 1.0f };
			d->SetVertexDeclaration( decl );
			d->SetStreamSource( 0, vb, 0, 16 );
			d->SetIndices( ib );
			d->SetVertexShader( vs );
			d->SetPixelShader( ps );
			d->SetPixelShaderConstantF( 0, bColor, 1 );
			const uint64 draws = mtl->m_statDraws;
			const uint noPipe = mtl->m_statNoPipeline;
			d->DrawIndexedPrimitive( D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1 );
			encoded = (uint)( mtl->m_statDraws - draws );
			skipped = mtl->m_statNoPipeline - noPipe;
		}
		read( rt[k], 8, 8, b[k] );		// want B
		staleAfter[k] = rt[k]->m_tex->m_resolveStale;
		d->SetRenderTarget( 0, d->m_pDefaultColorSurface );
		d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0 );
		read( rt[k], 8, 8, c[k] );		// read again with no pass open on it: through the resolve pass of its own
	}
	MtlLog( "rv4 empty pass probe 1 (pass opened, nothing drawn): whole %u %u %u (want 30 20 10); corner read with P2 open %u %u %u (want 120 80 40), resolve still stale after it %d; corner read again with no pass open %u %u %u\n",
		a[0][0], a[0][1], a[0][2], b[0][0], b[0][1], b[0][2], (int)staleAfter[0], c[0][0], c[0][1], c[0][2] );
	MtlLog( "rv4 empty pass probe 2 (a real draw: %u encoded, %u skipped for want of a pipeline): whole %u %u %u (want 30 20 10); corner read with P2 open %u %u %u (want 120 80 40), resolve still stale after it %d; corner read again with no pass open %u %u %u\n",
		encoded, skipped, a[1][0], a[1][1], a[1][2], b[1][0], b[1][1], b[1][2], (int)staleAfter[1], c[1][0], c[1][1], c[1][2] );
	d->SetVertexShader( NULL );
	d->SetPixelShader( NULL );
	d->SetStreamSource( 0, NULL, 0, 0 );
	d->SetIndices( NULL );
	d->SetVertexDeclaration( NULL );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, TRUE );
	d->SetRenderTarget( 0, d->m_pDefaultColorSurface );
	d->SetDepthStencilSurface( d->m_pDefaultDepthStencilSurface );
	rt[0]->Release( 0 ); rt[1]->Release( 0 );
	ib->Release( 0 ); vb->Release( 0 ); decl->Release( 0 ); ps->Release( 0 ); vs->Release( 0 );
}

static void MtlTestMsaaSrgb( IDirect3DDevice9 *d )
{
	IDirect3DSurface9 *rt = NULL;
	if ( d->CreateRenderTarget( 64, 64, D3DFMT_A8R8G8B8, (D3DMULTISAMPLE_TYPE)4, 0, FALSE, &rt, NULL, (char *)"msaa srgb test" ) != S_OK )
	{
		Warning( "tometal: MSAA sRGB test: no render target\n" );
		return;
	}
	d->SetRenderTarget( 0, rt );
	d->SetRenderState( D3DRS_SRGBWRITEENABLE, TRUE );
	d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF333333, 1.0f, 0 );		// 0.2, encoded to sRGB: 124
	d->Mtl()->Commit( true );
	D3DLOCKED_RECT lr;
	uint8 px[4] = { 0, 0, 0, 0 };
	if ( rt->LockRect( &lr, NULL, D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK ) == S_OK )
	{
		memcpy( px, lr.pBits, 4 );
		rt->UnlockRect();
	}
	MtlLog( "MSAA sRGB test: resolved pixel BGRA %u %u %u %u (0.2 written through sRGB: 124)\n", px[0], px[1], px[2], px[3] );
	d->SetRenderState( D3DRS_SRGBWRITEENABLE, FALSE );
	d->SetRenderTarget( 0, d->m_pDefaultColorSurface );
	rt->Release( 0 );
}

// -mtl_test_vertexinputs (tests only): two draws into a 4x4 target through the real translation and pipeline path.
//  A: the vertex shader reads COLOR, which the declaration lacks; D3D9 and ToGL (a disabled GL array) give (0,0,0,1).
//  B: an SM2 vertex shader writes oD0 = (2, 0.5, -1, 1); D3D9 and GL clamp vertex colours to [0,1].
// The pixel shader halves its colour input, so a clamped 2.0 reads 128 and an unclamped one 255.
static void MtlTestVertexInputs( IDirect3DDevice9 *d )
{
	auto f = []( float v ) { DWORD w; memcpy( &w, &v, 4 ); return w; };
	const DWORD vsMissing[] = { 0xFFFE0200, 0x0200001F, 0x80000000, 0x900F0000, 0x0200001F, 0x8000000A, 0x900F0001,
		0x02000001, 0xC00F0000, 0x90E40000, 0x02000001, 0xD00F0000, 0x90E40001, 0x0000FFFF };
	const DWORD vsBright[] = { 0xFFFE0200, 0x05000051, 0xA00F0000, f( 2.0f ), f( 0.5f ), f( -1.0f ), f( 1.0f ),
		0x0200001F, 0x80000000, 0x900F0000, 0x02000001, 0xC00F0000, 0x90E40000, 0x02000001, 0xD00F0000, 0xA0E40000, 0x0000FFFF };
	const DWORD psHalf[] = { 0xFFFF0200, 0x05000051, 0xA00F0000, f( 0.5f ), f( 0.5f ), f( 0.5f ), f( 0.5f ),
		0x0200001F, 0x80000000, 0x900F0000, 0x03000005, 0x800F0000, 0x90E40000, 0xA0E40000, 0x02000001, 0x800F0800, 0x80E40000, 0x0000FFFF };
	static const D3DVERTEXELEMENT9 elems[] = { { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
	char label[] = "vertex input test";
	IDirect3DVertexShader9 *vs[2] = { NULL, NULL };
	IDirect3DPixelShader9 *ps = NULL;
	IDirect3DVertexDeclaration9 *decl = NULL;
	IDirect3DVertexBuffer9 *vb = NULL;
	IDirect3DIndexBuffer9 *ib = NULL;
	IDirect3DSurface9 *rt = NULL;
	if ( d->CreateVertexShader( vsMissing, &vs[0], "mtltest_missing_vs", label ) != S_OK || d->CreateVertexShader( vsBright, &vs[1], "mtltest_bright_vs", label ) != S_OK ||
		d->CreatePixelShader( psHalf, &ps, "mtltest_half_ps", label ) != S_OK || d->CreateVertexDeclaration( elems, &decl ) != S_OK ||
		d->CreateVertexBuffer( 3 * 16, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, NULL ) != S_OK ||
		d->CreateIndexBuffer( 6, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, NULL ) != S_OK ||
		d->CreateRenderTarget( 4, 4, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, NULL, label ) != S_OK )
	{
		Warning( "tometal: vertex input test: setup failed\n" );
		return;
	}
	float *v;
	vb->Lock( 0, 0, (void **)&v, D3DLOCK_DISCARD );
	const float tri[12] = { -1, -1, 0.5f, 1, -1, 3, 0.5f, 1, 3, -1, 0.5f, 1 };
	memcpy( v, tri, sizeof( tri ) );
	vb->Unlock();
	uint16 *idx;
	ib->Lock( 0, 0, (void **)&idx, D3DLOCK_DISCARD );
	idx[0] = 0; idx[1] = 1; idx[2] = 2;
	ib->Unlock();
	d->SetRenderTarget( 0, rt );
	d->SetDepthStencilSurface( NULL );
	d->SetRenderState( D3DRS_ZENABLE, FALSE );
	d->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE );
	const D3DVIEWPORT9 vp = { 0, 0, 4, 4, 0.0f, 1.0f };
	d->SetViewport( &vp );
	d->SetVertexDeclaration( decl );
	d->SetStreamSource( 0, vb, 0, 16 );
	d->SetIndices( ib );
	d->SetPixelShader( ps );
	const char *what[2] = { "missing COLOR attribute", "SM2 colour (2, 0.5, -1, 1)" };
	const char *want[2] = { "BGRA 0 0 0 128 (reads 0,0,0,1)", "BGRA 0 64 128 128 (clamped to 1, 0.5, 0, 1)" };
	for ( int i = 0; i < 2; i++ )
	{
		d->Clear( 0, NULL, D3DCLEAR_TARGET, 0x00FFFFFF, 1.0f, 0 );
		d->SetVertexShader( vs[i] );
		d->DrawIndexedPrimitive( D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1 );
		d->Mtl()->Commit( true );
		D3DLOCKED_RECT lr;
		uint8 px[4] = { 0, 0, 0, 0 };
		if ( rt->LockRect( &lr, NULL, D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK ) == S_OK )
		{
			memcpy( px, lr.pBits, 4 );
			rt->UnlockRect();
		}
		MtlLog( "vertex input test, %s: pixel BGRA %u %u %u %u; D3D9/ToGL: %s\n", what[i], px[0], px[1], px[2], px[3], want[i] );
	}
	d->SetVertexShader( NULL );
	d->SetPixelShader( NULL );
	d->SetStreamSource( 0, NULL, 0, 0 );
	d->SetIndices( NULL );
	d->SetVertexDeclaration( NULL );
	d->SetRenderState( D3DRS_ZENABLE, FALSE );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, TRUE );
	d->SetRenderTarget( 0, d->m_pDefaultColorSurface );
	d->SetDepthStencilSurface( d->m_pDefaultDepthStencilSurface );
	rt->Release( 0 ); ib->Release( 0 ); vb->Release( 0 ); decl->Release( 0 ); ps->Release( 0 ); vs[1]->Release( 0 ); vs[0]->Release( 0 );
}

// -mtl_test_prewait (tests only): learned start-of-pass waits (CMtlDevice::m_passPreWaits). Twice, in one command
// buffer: a pass writes B; a pass on A draws without textures, then draws sampling B. The first time the pass on A is
// restarted at that draw (B's writer was not waited for at its start) and learns B; the second time it waits for B's
// writer at its start and is not restarted. Releasing B drops what was learned about it.
static void MtlTestPreWait( IDirect3DDevice9 *d )
{
	const DWORD vsPos[] = { 0xFFFE0200, 0x0200001F, 0x80000000, 0x900F0000, 0x02000001, 0xC00F0000, 0x90E40000,
		0x02000001, 0xE00F0000, 0x90E40000, 0x0000FFFF };
	const DWORD psTwo[] = { 0xFFFF0200, 0x0200001F, 0x80000000, 0xB00F0000, 0x0200001F, 0x90000000, 0xA00F0800,
		0x0200001F, 0x90000000, 0xA00F0801, 0x03000042, 0x800F0000, 0xB0E40000, 0xA0E40800, 0x03000042, 0x800F0001,
		0xB0E40000, 0xA0E40801, 0x03000002, 0x800F0000, 0x80E40000, 0x80E40001, 0x02000001, 0x800F0800, 0x80E40000, 0x0000FFFF };
	static const D3DVERTEXELEMENT9 elems[] = { { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
	char label[] = "prewait test";
	IDirect3DVertexShader9 *vs = NULL;
	IDirect3DPixelShader9 *ps = NULL;
	IDirect3DVertexDeclaration9 *decl = NULL;
	IDirect3DVertexBuffer9 *vb = NULL;
	IDirect3DIndexBuffer9 *ib = NULL;
	IDirect3DTexture9 *tex[2] = { NULL, NULL };
	IDirect3DSurface9 *surf[2] = { NULL, NULL };
	if ( d->CreateVertexShader( vsPos, &vs, "mtltest_pos_vs", label ) != S_OK || d->CreatePixelShader( psTwo, &ps, "mtltest_two_ps", label ) != S_OK ||
		d->CreateVertexDeclaration( elems, &decl ) != S_OK || d->CreateVertexBuffer( 3 * 16, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, NULL ) != S_OK ||
		d->CreateIndexBuffer( 6, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, NULL ) != S_OK ||
		d->CreateTexture( 16, 16, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex[0], NULL, label ) != S_OK ||
		d->CreateTexture( 16, 16, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex[1], NULL, label ) != S_OK ||
		tex[0]->GetSurfaceLevel( 0, &surf[0] ) != S_OK || tex[1]->GetSurfaceLevel( 0, &surf[1] ) != S_OK )
	{
		Warning( "tometal: prewait test: setup failed\n" );
		return;
	}
	float *v;
	vb->Lock( 0, 0, (void **)&v, D3DLOCK_DISCARD );
	const float tri[12] = { -1, -1, 0.5f, 1, -1, 3, 0.5f, 1, 3, -1, 0.5f, 1 };
	memcpy( v, tri, sizeof( tri ) );
	vb->Unlock();
	uint16 *idx;
	ib->Lock( 0, 0, (void **)&idx, D3DLOCK_DISCARD );
	idx[0] = 0; idx[1] = 1; idx[2] = 2;
	ib->Unlock();
	CMtlDevice *mtl = d->Mtl();
	d->SetDepthStencilSurface( NULL );
	d->SetRenderState( D3DRS_ZENABLE, FALSE );
	d->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE );
	const D3DVIEWPORT9 vp = { 0, 0, 16, 16, 0.0f, 1.0f };
	d->SetVertexDeclaration( decl );
	d->SetStreamSource( 0, vb, 0, 16 );
	d->SetIndices( ib );
	d->SetVertexShader( vs );
	d->SetPixelShader( ps );
	// Pipelines are built in the background: draw until the draw is encoded (a skipped draw does nothing).
	auto draw = [&]()
	{
		for ( int i = 0; i < 4000; i++ )
		{
			const uint64 n = mtl->m_statDraws;
			d->DrawIndexedPrimitive( D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1 );
			if ( mtl->m_statDraws != n )
				return;
			ThreadSleep( 1 );
		}
		Warning( "tometal: prewait test: a draw was never encoded\n" );
	};
	uint restarts[2], prewaits[2];
	for ( int round = 0; round < 2; round++ )
	{
		const uint depBefore = mtl->m_statDepBreaks, preBefore = mtl->m_statPreWaits;
		d->SetTexture( 0, NULL );
		d->SetTexture( 1, NULL );
		d->SetRenderTarget( 0, surf[1] );		// a pass that writes B
		d->SetViewport( &vp );
		d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF0000FF, 1.0f, 0 );
		draw();
		d->SetRenderTarget( 0, surf[0] );		// the pass on A
		d->SetViewport( &vp );
		d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF00FF00, 1.0f, 0 );
		draw();		// samples nothing
		d->SetTexture( 1, tex[1] );
		draw();		// samples B
		restarts[round] = mtl->m_statDepBreaks - depBefore;
		prewaits[round] = mtl->m_statPreWaits - preBefore;
	}
	mtl->Commit( true );
	d->SetTexture( 0, NULL );
	d->SetTexture( 1, NULL );
	auto learned = [&]() { uint n = 0; for ( const CMtlDevice::PassPreWait &p : mtl->m_passPreWaits ) n += ( p.target == tex[0]->m_tex ); return n; };
	const uint learnedBefore = learned();
	CMtlTex *b = tex[1]->m_tex;
	surf[1]->Release( 0 ); tex[1]->Release( 0 );
	uint stale = 0;
	for ( const CMtlDevice::PassPreWait &p : mtl->m_passPreWaits )
		stale += ( p.tex == b );
	MtlLog( "prewait test: dependency restarts %u then %u (want 1, 0), learned waits %u then %u (want any, at least 1: the restarted pass and the next start waits are counted); entries for A %u (want 1), %u after B was released, %u left for B (want 0)\n",
		restarts[0], restarts[1], prewaits[0], prewaits[1], learnedBefore, learned(), stale );
	d->SetVertexShader( NULL );
	d->SetPixelShader( NULL );
	d->SetStreamSource( 0, NULL, 0, 0 );
	d->SetIndices( NULL );
	d->SetVertexDeclaration( NULL );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, TRUE );
	d->SetRenderTarget( 0, d->m_pDefaultColorSurface );
	d->SetDepthStencilSurface( d->m_pDefaultDepthStencilSurface );
	surf[0]->Release( 0 ); tex[0]->Release( 0 );
	ib->Release( 0 ); vb->Release( 0 ); decl->Release( 0 ); ps->Release( 0 ); vs->Release( 0 );
}

// -mtl_test_feedback (tests only). In one pass on target A:
//  draw 1 samples A: the pass restarts and samples a copy of A (RestartPassForFeedback);
//  draw 2 samples A and B, whose writer (an earlier pass on B) the restarted pass did not wait for: the pass
//  restarts again for that dependency. The new pass must sample a copy of A too, never A itself.
// Counts the draws that sampled their own pass's target without the copy (CountFeedbackBypass); want 0.
static void MtlTestFeedback( IDirect3DDevice9 *d )
{
	const DWORD vsPos[] = { 0xFFFE0200, 0x0200001F, 0x80000000, 0x900F0000, 0x02000001, 0xC00F0000, 0x90E40000,
		0x02000001, 0xE00F0000, 0x90E40000, 0x0000FFFF };
	const DWORD psTwo[] = { 0xFFFF0200, 0x0200001F, 0x80000000, 0xB00F0000, 0x0200001F, 0x90000000, 0xA00F0800,
		0x0200001F, 0x90000000, 0xA00F0801, 0x03000042, 0x800F0000, 0xB0E40000, 0xA0E40800, 0x03000042, 0x800F0001,
		0xB0E40000, 0xA0E40801, 0x03000002, 0x800F0000, 0x80E40000, 0x80E40001, 0x02000001, 0x800F0800, 0x80E40000, 0x0000FFFF };
	static const D3DVERTEXELEMENT9 elems[] = { { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
	char label[] = "feedback test";
	IDirect3DVertexShader9 *vs = NULL;
	IDirect3DPixelShader9 *ps = NULL;
	IDirect3DVertexDeclaration9 *decl = NULL;
	IDirect3DVertexBuffer9 *vb = NULL;
	IDirect3DIndexBuffer9 *ib = NULL;
	IDirect3DTexture9 *tex[2] = { NULL, NULL };
	IDirect3DSurface9 *surf[2] = { NULL, NULL };
	if ( d->CreateVertexShader( vsPos, &vs, "mtltest_pos_vs", label ) != S_OK || d->CreatePixelShader( psTwo, &ps, "mtltest_two_ps", label ) != S_OK ||
		d->CreateVertexDeclaration( elems, &decl ) != S_OK || d->CreateVertexBuffer( 3 * 16, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, NULL ) != S_OK ||
		d->CreateIndexBuffer( 6, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, NULL ) != S_OK ||
		d->CreateTexture( 16, 16, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex[0], NULL, label ) != S_OK ||
		d->CreateTexture( 16, 16, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex[1], NULL, label ) != S_OK ||
		tex[0]->GetSurfaceLevel( 0, &surf[0] ) != S_OK || tex[1]->GetSurfaceLevel( 0, &surf[1] ) != S_OK )
	{
		Warning( "tometal: feedback test: setup failed\n" );
		return;
	}
	float *v;
	vb->Lock( 0, 0, (void **)&v, D3DLOCK_DISCARD );
	const float tri[12] = { -1, -1, 0.5f, 1, -1, 3, 0.5f, 1, 3, -1, 0.5f, 1 };
	memcpy( v, tri, sizeof( tri ) );
	vb->Unlock();
	uint16 *idx;
	ib->Lock( 0, 0, (void **)&idx, D3DLOCK_DISCARD );
	idx[0] = 0; idx[1] = 1; idx[2] = 2;
	ib->Unlock();
	CMtlDevice *mtl = d->Mtl();
	const uint64 before = mtl->m_statFeedbackBypassTotal;
	const uint restartsBefore = mtl->m_statFeedback, depBefore = mtl->m_statDepBreaks;
	d->SetDepthStencilSurface( NULL );
	d->SetRenderState( D3DRS_ZENABLE, FALSE );
	d->SetRenderState( D3DRS_CULLMODE, D3DCULL_NONE );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, FALSE );
	const D3DVIEWPORT9 vp = { 0, 0, 16, 16, 0.0f, 1.0f };
	d->SetVertexDeclaration( decl );
	d->SetStreamSource( 0, vb, 0, 16 );
	d->SetIndices( ib );
	d->SetVertexShader( vs );
	d->SetPixelShader( ps );
	d->SetTexture( 0, NULL );
	d->SetTexture( 1, NULL );
	// A pass that writes B.
	d->SetRenderTarget( 0, surf[1] );
	d->SetViewport( &vp );
	d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF0000FF, 1.0f, 0 );
	d->DrawIndexedPrimitive( D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1 );
	// The pass on A.
	d->SetRenderTarget( 0, surf[0] );
	d->SetViewport( &vp );
	d->Clear( 0, NULL, D3DCLEAR_TARGET, 0xFF00FF00, 1.0f, 0 );
	d->SetTexture( 0, tex[0] );
	d->DrawIndexedPrimitive( D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1 );		// samples A
	d->SetTexture( 1, tex[1] );
	d->DrawIndexedPrimitive( D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1 );		// samples A and B
	mtl->Commit( true );
	MtlLog( "feedback test: %llu draws sampled their own pass's target without its copy (want 0); %u feedback restarts, %u dependency restarts\n",
		(unsigned long long)( mtl->m_statFeedbackBypassTotal - before ), mtl->m_statFeedback - restartsBefore, mtl->m_statDepBreaks - depBefore );
	d->SetTexture( 0, NULL );
	d->SetTexture( 1, NULL );
	d->SetVertexShader( NULL );
	d->SetPixelShader( NULL );
	d->SetStreamSource( 0, NULL, 0, 0 );
	d->SetIndices( NULL );
	d->SetVertexDeclaration( NULL );
	d->SetRenderState( D3DRS_SCISSORTESTENABLE, TRUE );
	d->SetRenderTarget( 0, d->m_pDefaultColorSurface );
	d->SetDepthStencilSurface( d->m_pDefaultDepthStencilSurface );
	surf[1]->Release( 0 ); surf[0]->Release( 0 ); tex[1]->Release( 0 ); tex[0]->Release( 0 );
	ib->Release( 0 ); vb->Release( 0 ); decl->Release( 0 ); ps->Release( 0 ); vs->Release( 0 );
}

HRESULT IDirect3DDevice9::Create( IDirect3DDevice9Params *params )
{
	g_pMtlD3DDevice = this;
	m_params = *params;
	const D3DPRESENT_PARAMETERS &pp = m_params.m_presentationParameters;
	MtlLog( "IDirect3DDevice9::Create: BackBufWidth: %u, BackBufHeight: %u, D3DFMT: %u, BackBufCount: %u, MultisampleType: %u\n",
		pp.BackBufferWidth, pp.BackBufferHeight, pp.BackBufferFormat, pp.BackBufferCount, pp.MultiSampleType );

	m_nCurOwnerThreadId = ThreadGetCurrentId();
	m_nDirty = kMtlDirtyAll;
	m_nDirtyTextures = m_nDirtySamplers = ~0u;
	V_memset( m_pRenderTargets, 0, sizeof( m_pRenderTargets ) );
	m_pDepthStencil = NULL;
	m_pDefaultColorSurface = NULL;
	m_pDefaultDepthStencilSurface = NULL;
	m_bRenderTargetsDirty = true;
	m_pVertDecl = NULL;
	memset( m_streams, 0, sizeof( m_streams ) );
	m_indices.m_idxBuffer = NULL;
	m_vertexShader = NULL;
	m_pixelShader = NULL;
	memset( m_textures, 0, sizeof( m_textures ) );
	memset( m_vsFloat, 0, sizeof( m_vsFloat ) );
	memset( m_vsBool, 0, sizeof( m_vsBool ) );
	memset( m_vsInt, 0, sizeof( m_vsInt ) );
	memset( m_psFloat, 0, sizeof( m_psFloat ) );
	memset( m_psBool, 0, sizeof( m_psBool ) );
	memset( m_psInt, 0, sizeof( m_psInt ) );
	memset( m_clipPlanes, 0, sizeof( m_clipPlanes ) );
	m_nMaxUsedVSConstantsHint = 256;
	InitD3DStates( this );

	MtlInteropInit();

	m_mtl = new CMtlDevice;
	bool bInit;
	@autoreleasepool
	{
		bInit = m_mtl->Init( this, &pp );
	}
	if ( !bInit )
		return (HRESULT)-1;

	HRESULT result = CreateRenderTarget( pp.BackBufferWidth, pp.BackBufferHeight, pp.BackBufferFormat, pp.MultiSampleType,
		pp.MultiSampleQuality, true, &m_pDefaultColorSurface, NULL, (char *)"InternalRT0" );
	if ( result != S_OK )
		return result;
	SetRenderTarget( 0, m_pDefaultColorSurface );

	Assert( pp.EnableAutoDepthStencil );
	result = CreateDepthStencilSurface( pp.BackBufferWidth, pp.BackBufferHeight, pp.AutoDepthStencilFormat, pp.MultiSampleType,
		pp.MultiSampleQuality, TRUE, &m_pDefaultDepthStencilSurface, NULL );
	if ( result != S_OK )
		return result;
	SetDepthStencilSurface( m_pDefaultDepthStencilSurface );

	ResetViewportAndScissor( this, pp.BackBufferWidth, pp.BackBufferHeight );
	m_mtl->m_backbufferWidth = pp.BackBufferWidth;
	m_mtl->m_backbufferHeight = pp.BackBufferHeight;
	m_mtl->SetBackbufferSamples( pp.MultiSampleType );
	if ( CommandLine()->FindParm( "-mtl_test_msaasrgb" ) )
		MtlTestMsaaSrgb( this );
	if ( CommandLine()->FindParm( "-mtl_test_vertexinputs" ) )
	{
		MtlTestVertexInputs( this );
		ResetViewportAndScissor( this, pp.BackBufferWidth, pp.BackBufferHeight );
	}
	if ( CommandLine()->FindParm( "-mtl_test_feedback" ) )
	{
		MtlTestFeedback( this );
		ResetViewportAndScissor( this, pp.BackBufferWidth, pp.BackBufferHeight );
	}
	if ( CommandLine()->FindParm( "-mtl_test_rv4_emptypass" ) )
	{
		MtlTestRv4EmptyPass( this );
		ResetViewportAndScissor( this, pp.BackBufferWidth, pp.BackBufferHeight );
	}
	if ( CommandLine()->FindParm( "-mtl_test_lazyresolve" ) )
	{
		MtlTestLazyResolve( this );
		ResetViewportAndScissor( this, pp.BackBufferWidth, pp.BackBufferHeight );
	}
	if ( CommandLine()->FindParm( "-mtl_test_prewait" ) )
	{
		MtlTestPreWait( this );
		ResetViewportAndScissor( this, pp.BackBufferWidth, pp.BackBufferHeight );
	}

	// so GetClientRect can return sane answers
	uint w = m_params.m_presentationParameters.BackBufferWidth, h = m_params.m_presentationParameters.BackBufferHeight;
	g_pLauncherMgr->RenderedSize( w, h, true );
	return S_OK;
}

HRESULT IDirect3DDevice9::Reset( D3DPRESENT_PARAMETERS* pPresentationParameters )
{
	MtlLog( "IDirect3DDevice9::Reset: BackBufWidth: %u, BackBufHeight: %u, D3DFMT: %u, MultisampleType: %u\n",
		pPresentationParameters->BackBufferWidth, pPresentationParameters->BackBufferHeight,
		pPresentationParameters->BackBufferFormat, pPresentationParameters->MultiSampleType );

	m_mtl->Commit( true );
	m_mtl->DrainPresentThread();		// nothing of the old size is still being shown
	m_params.m_presentationParameters = *pPresentationParameters;
	const D3DPRESENT_PARAMETERS &pp = m_params.m_presentationParameters;

	if ( m_pDefaultColorSurface )
	{
		m_pDefaultColorSurface->Release( 0 );
		m_pDefaultColorSurface = NULL;
	}
	HRESULT result = CreateRenderTarget( pp.BackBufferWidth, pp.BackBufferHeight, pp.BackBufferFormat, pp.MultiSampleType,
		pp.MultiSampleQuality, true, &m_pDefaultColorSurface, NULL, (char *)"InternalRT0" );
	if ( result != S_OK )
		return result;
	SetDepthStencilSurface( NULL );
	SetRenderTarget( 0, m_pDefaultColorSurface );

	if ( m_pDefaultDepthStencilSurface )
	{
		m_pDefaultDepthStencilSurface->Release( 0 );
		m_pDefaultDepthStencilSurface = NULL;
	}
	result = CreateDepthStencilSurface( pp.BackBufferWidth, pp.BackBufferHeight, pp.AutoDepthStencilFormat, pp.MultiSampleType,
		pp.MultiSampleQuality, TRUE, &m_pDefaultDepthStencilSurface, NULL );
	if ( result != S_OK )
		return result;
	SetDepthStencilSurface( m_pDefaultDepthStencilSurface );

	// As ToGL: back to GL's default states, then viewport and scissor at the new size.
	InitD3DStates( this );
	ResetViewportAndScissor( this, pp.BackBufferWidth, pp.BackBufferHeight );
	m_mtl->m_backbufferWidth = pp.BackBufferWidth;
	m_mtl->m_backbufferHeight = pp.BackBufferHeight;
	m_mtl->SetBackbufferSamples( pp.MultiSampleType );
	uint w = pp.BackBufferWidth, h = pp.BackBufferHeight;
	g_pLauncherMgr->RenderedSize( w, h, true );
	return S_OK;
}

HRESULT IDirect3DDevice9::SetViewport( CONST D3DVIEWPORT9* pViewport )
{
	m_viewport = *pViewport;
	m_nDirty |= kMtlDirtyViewport;
	return S_OK;
}

HRESULT IDirect3DDevice9::GetViewport( D3DVIEWPORT9* pViewport )
{
	*pViewport = m_viewport;
	return S_OK;
}

HRESULT IDirect3DDevice9::BeginScene()
{
	m_mtl->BeginCommandBuffer();
	return S_OK;
}

HRESULT IDirect3DDevice9::EndScene()
{
	return S_OK;
}

HRESULT IDirect3DDevice9::Clear( DWORD Count, CONST D3DRECT* pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil )
{
	m_mtl->m_drawsOrClears++;
	m_mtl->Clear( Count, pRects, Flags, Color, Z, Stencil );
	return S_OK;
}

HRESULT IDirect3DDevice9::Present( CONST RECT* pSourceRect, CONST RECT* pDestRect, VD3DHWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion )
{
	@autoreleasepool
	{
		m_mtl->Present();
	}
	MtlNextFramePool();
	m_mtl->m_drawsOrClears = 0;
	m_mtl->m_presents++;
	m_mtl->m_presentReturnTime = Plat_FloatTime();
	static const bool bTraceFrames = CommandLine()->FindParm( "-gl_trace_frames" ) != 0;
	if ( bTraceFrames )
		printf( "GL_PRESENT %.6f\n", Plat_FloatTime() );
	return S_OK;
}

HRESULT IDirect3DDevice9::SetRenderTarget( DWORD RenderTargetIndex, IDirect3DSurface9* pRenderTarget )
{
	Assert( RenderTargetIndex < 4 );
	if ( m_pRenderTargets[RenderTargetIndex] == pRenderTarget )
		return S_OK;
	if ( pRenderTarget )
		pRenderTarget->AddRef( 1 );
	if ( m_pRenderTargets[RenderTargetIndex] )
		m_pRenderTargets[RenderTargetIndex]->Release( 1 );
	m_pRenderTargets[RenderTargetIndex] = pRenderTarget;
	m_bRenderTargetsDirty = true;
	m_nDirty |= kMtlDirtyPipeline | kMtlDirtyPSState;
	return S_OK;
}

HRESULT IDirect3DDevice9::GetRenderTarget( DWORD RenderTargetIndex, IDirect3DSurface9** ppRenderTarget )
{
	*ppRenderTarget = m_pRenderTargets[RenderTargetIndex];
	if ( *ppRenderTarget )
		( *ppRenderTarget )->AddRef();
	return S_OK;
}

HRESULT IDirect3DDevice9::SetDepthStencilSurface( IDirect3DSurface9* pNewZStencil )
{
	if ( m_pDepthStencil == pNewZStencil )
		return S_OK;
	if ( pNewZStencil )
		pNewZStencil->AddRef( 1 );
	if ( m_pDepthStencil )
		m_pDepthStencil->Release( 1 );
	m_pDepthStencil = pNewZStencil;
	m_bRenderTargetsDirty = true;
	m_nDirty |= kMtlDirtyPipeline | kMtlDirtyDepthStencil;
	return S_OK;
}

HRESULT IDirect3DDevice9::GetDepthStencilSurface( IDirect3DSurface9** ppZStencilSurface )
{
	*ppZStencilSurface = m_pDepthStencil;
	if ( *ppZStencilSurface )
		( *ppZStencilSurface )->AddRef();
	return S_OK;
}

HRESULT IDirect3DDevice9::SetRenderState( D3DRENDERSTATETYPE State, DWORD Value )
{
	if ( (uint)State >= kMtlRenderStateCount )
		return S_OK;
	if ( m_renderStates[State] != Value )
	{
		m_renderStates[State] = Value;
		MarkRenderStateDirty( State );
		if ( State == D3DRS_SRGBWRITEENABLE )
			m_bRenderTargetsDirty = true;		// the sRGB view is the attachment
	}
	return S_OK;
}

HRESULT IDirect3DDevice9::SetSamplerStateNonInline( DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value )
{
	if ( Sampler >= GLM_SAMPLER_COUNT || (uint)Type > D3DSAMP_SHADOWFILTER )
		return S_OK;
	return SetSamplerState( Sampler, Type, Value );
}

void IDirect3DDevice9::SetSamplerStatesNonInline( DWORD Sampler, DWORD AddressU, DWORD AddressV, DWORD AddressW, DWORD MinFilter, DWORD MagFilter, DWORD MipFilter, DWORD MinLod, float LodBias )
{
	SetSamplerStates( Sampler, AddressU, AddressV, AddressW, MinFilter, MagFilter, MipFilter, MinLod, LodBias );
}

HRESULT IDirect3DDevice9::SetTextureNonInline( DWORD Stage, IDirect3DBaseTexture9* pTexture )
{
	return SetTexture( Stage, pTexture );
}

HRESULT IDirect3DDevice9::GetTexture( DWORD Stage, IDirect3DBaseTexture9** ppTexture )
{
	*ppTexture = m_textures[Stage];
	return S_OK;
}

HRESULT IDirect3DDevice9::SetPixelShaderNonInline( IDirect3DPixelShader9* pShader ) { return SetPixelShader( pShader ); }
HRESULT IDirect3DDevice9::SetVertexShaderNonInline( IDirect3DVertexShader9* pShader ) { return SetVertexShader( pShader ); }
HRESULT IDirect3DDevice9::SetPixelShaderConstantFNonInline( UINT StartRegister, CONST float* pConstantData, UINT Vector4fCount ) { return SetPixelShaderConstantF( StartRegister, pConstantData, Vector4fCount ); }
HRESULT IDirect3DDevice9::SetVertexShaderConstantFNonInline( UINT StartRegister, CONST float* pConstantData, UINT Vector4fCount ) { return SetVertexShaderConstantF( StartRegister, pConstantData, Vector4fCount ); }
HRESULT IDirect3DDevice9::SetVertexShaderConstantBNonInline( UINT StartRegister, CONST BOOL* pConstantData, UINT BoolCount ) { return SetVertexShaderConstantB( StartRegister, pConstantData, BoolCount ); }
HRESULT IDirect3DDevice9::SetVertexShaderConstantINonInline( UINT StartRegister, CONST int* pConstantData, UINT Vector4iCount ) { return SetVertexShaderConstantI( StartRegister, pConstantData, Vector4iCount ); }
HRESULT IDirect3DDevice9::SetVertexDeclarationNonInline( IDirect3DVertexDeclaration9* pDecl ) { return SetVertexDeclaration( pDecl ); }
HRESULT IDirect3DDevice9::SetIndicesNonInline( IDirect3DIndexBuffer9* pIndexData ) { return SetIndices( pIndexData ); }
HRESULT IDirect3DDevice9::SetStreamSourceNonInline( UINT StreamNumber, IDirect3DVertexBuffer9* pStreamData, UINT OffsetInBytes, UINT Stride ) { return SetStreamSource( StreamNumber, pStreamData, OffsetInBytes, Stride ); }
void IDirect3DDevice9::SetMaxUsedVertexShaderConstantsHintNonInline( uint nMaxReg ) { SetMaxUsedVertexShaderConstantsHint( nMaxReg ); }

HRESULT IDirect3DDevice9::SetPixelShaderConstantB( UINT StartRegister, CONST BOOL* pConstantData, UINT BoolCount )
{
	Assert( StartRegister + BoolCount <= kMtlBoolLimit );
	memcpy( &m_psBool[StartRegister], pConstantData, BoolCount * sizeof( int ) );
	m_nDirty |= kMtlDirtyPSState;
	return S_OK;
}

HRESULT IDirect3DDevice9::SetPixelShaderConstantI( UINT StartRegister, CONST int* pConstantData, UINT Vector4iCount )
{
	Assert( StartRegister + Vector4iCount <= kMtlInt4Limit );
	memcpy( m_psInt[StartRegister], pConstantData, Vector4iCount * 4 * sizeof( int ) );
	m_nDirty |= kMtlDirtyPSState;
	return S_OK;
}

HRESULT IDirect3DDevice9::SetFVF( DWORD FVF ) { return S_OK; }
HRESULT IDirect3DDevice9::GetFVF( DWORD* pFVF ) { *pFVF = 0; return S_OK; }

static bool PrimToMtl( D3DPRIMITIVETYPE type, UINT primCount, MTLPrimitiveType *prim, uint *count )
{
	switch ( type )
	{
		case D3DPT_POINTLIST:		*prim = MTLPrimitiveTypePoint;			*count = primCount; return true;
		case D3DPT_LINELIST:		*prim = MTLPrimitiveTypeLine;			*count = primCount * 2; return true;
		case D3DPT_TRIANGLELIST:	*prim = MTLPrimitiveTypeTriangle;		*count = primCount * 3; return true;
		case D3DPT_TRIANGLESTRIP:	*prim = MTLPrimitiveTypeTriangleStrip;	*count = primCount + 2; return true;
		default:					return false;
	}
}

HRESULT IDirect3DDevice9::DrawPrimitive( D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount )
{
	// As in ToGL, the engine never draws non-indexed on this path.
	DXABSTRACT_BREAK_ON_ERROR();
	return S_OK;
}

HRESULT IDirect3DDevice9::DrawPrimitiveUP( D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount, CONST void *pVertexStreamZeroData, UINT VertexStreamZeroStride )
{
	DXABSTRACT_BREAK_ON_ERROR();
	return S_OK;
}

HRESULT IDirect3DDevice9::DrawIndexedPrimitive( D3DPRIMITIVETYPE Type, INT BaseVertexIndex, UINT MinVertexIndex, UINT NumVertices, UINT startIndex, UINT primCount )
{
	Assert( m_nCurOwnerThreadId == ThreadGetCurrentId() );
	m_mtl->m_drawsOrClears++;
	if ( !m_indices.m_idxBuffer || !m_vertexShader || !m_pixelShader )
		return S_OK;
	// Shaders are translated on tometal's workers: one no worker has finished is translated (or waited for) here.
	MtlShaderReady( m_vertexShader->m_shader );
	MtlShaderReady( m_pixelShader->m_shader );
	MTLPrimitiveType prim;
	uint count;
	// ToGL draws D3DPT_LINELIST, TRIANGLELIST and TRIANGLESTRIP, always with 16-bit indices.
	if ( Type != D3DPT_LINELIST && Type != D3DPT_TRIANGLELIST && Type != D3DPT_TRIANGLESTRIP )
		return S_OK;
	if ( !PrimToMtl( Type, primCount, &prim, &count ) )
		return S_OK;

	// A multisampled texture sampled (through its resolve) whose resolve is stale (mtl_msaa_lazy_resolve): resolve it
	// first. D3D9 cannot sample a multisampled surface, so this is not expected to happen.
	for ( uint mask = MtlDrawSamplerMask( m_pixelShader ); mask; mask &= mask - 1 )
	{
		IDirect3DBaseTexture9 *bt = m_textures[__builtin_ctz( mask )];
		if ( bt && bt->m_tex && bt->m_tex->m_resolve && bt->m_tex->m_resolveStale )
			m_mtl->ResolveForRead( bt->m_tex );
	}
	m_mtl->EnsurePass();
	if ( !m_mtl->m_enc )
		return S_OK;
	// The dependency restart first: the new pass it starts has no copy of its own targets yet, so the feedback
	// check below then copies them for it. In the other order a draw that took the copy in this pass and also
	// needed a dependency wait would sample the live target in the restarted pass.
	if ( m_mtl->DrawNeedsNewPass() )
	{
		// Start a new pass on the same targets, waiting for the texture's writer at its start.
		m_mtl->m_statDepBreaks++;
		if ( mtl_debug.GetInt() > 1 )
			MtlLog( "pass break: a sampled texture's writer after %u draws\n", m_mtl->m_nDrawsInPass );
		m_mtl->EndPass();
		m_mtl->m_passStartReason = "fence-wait";
		m_bRenderTargetsDirty = true;
		m_mtl->EnsurePass();
		if ( !m_mtl->m_enc )
			return S_OK;
	}
	if ( m_mtl->DrawSamplesPassTarget() )
	{
		// The restarted pass begins with no draws, so whatever it must wait for it waits for at its start.
		m_mtl->RestartPassForFeedback();
		if ( !m_mtl->m_enc )
			return S_OK;
	}
	// A pass's first draw (perhaps of a pass just restarted above): its learned waits, before it is encoded.
	m_mtl->PreWaitForPass( m_pixelShader );		// (the draw's shader as shaderapi made it: one per family member)
	m_mtl->FlushDrawState();

	CMtlBuffer *ib = m_indices.m_idxBuffer->m_idxBuffer;
	ib->m_lastUseSerial.store( m_mtl->m_frameSerial, std::memory_order_relaxed );
	if ( s_logFrame )
		MtlLogDraw( this, count );
	m_mtl->EncodeDraw( prim, 0, 0, ib->m_buf, startIndex * sizeof( uint16 ), MTLIndexTypeUInt16, count, BaseVertexIndex );
	if ( m_mtl->m_activeOcclusion && m_mtl->m_activeOcclusion->m_logId )
	{
		MtlLogQueryDraw( this, m_mtl, count );
		MtlTestQueryVariants( m_mtl, prim, ib->m_buf, startIndex * sizeof( uint16 ), count, BaseVertexIndex );
	}
	return S_OK;
}

HRESULT IDirect3DDevice9::DrawIndexedPrimitiveUP( D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices, UINT PrimitiveCount, CONST void* pIndexData, D3DFORMAT IndexDataFormat, CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride )
{
	DXABSTRACT_BREAK_ON_ERROR();
	return S_OK;
}

BOOL IDirect3DDevice9::ShowCursor( BOOL bShow ) { return TRUE; }
HRESULT IDirect3DDevice9::ValidateDevice( DWORD* pNumPasses ) { return S_OK; }
HRESULT IDirect3DDevice9::SetMaterial( CONST D3DMATERIAL9* pMaterial ) { return S_OK; }
HRESULT IDirect3DDevice9::LightEnable( DWORD Index, BOOL Enable ) { return S_OK; }
HRESULT IDirect3DDevice9::SetLight( DWORD Index, CONST D3DLIGHT9* ) { return S_OK; }
HRESULT IDirect3DDevice9::SetTransform( D3DTRANSFORMSTATETYPE State, CONST D3DMATRIX* pMatrix ) { return S_OK; }
HRESULT IDirect3DDevice9::SetTextureStageState( DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value ) { return S_OK; }
HRESULT IDirect3DDevice9::TestCooperativeLevel() { return S_OK; }
HRESULT IDirect3DDevice9::EvictManagedResources() { return S_OK; }
void IDirect3DDevice9::SaveGLState() {}
void IDirect3DDevice9::RestoreGLState()
{
	// ToGL re-sends every GL state here (ForceFlushStates); the equivalent is re-sending all encoder state.
	m_nDirty |= kMtlDirtyAll;
	m_nDirtyTextures = m_nDirtySamplers = ~0u;
	m_bRenderTargetsDirty = true;
}

HRESULT IDirect3DDevice9::SetScissorRect( CONST RECT* pRect )
{
	m_scissorRect = *pRect;
	m_nDirty |= kMtlDirtyScissor;
	return S_OK;
}

HRESULT IDirect3DDevice9::GetDeviceCaps( D3DCAPS9* pCaps )
{
	IDirect3D9 d3d;
	return d3d.GetDeviceCaps( m_params.m_adapter, m_params.m_deviceType, pCaps );
}

HRESULT IDirect3DDevice9::SetClipPlane( DWORD Index, CONST float* pPlane )
{
	if ( Index >= 2 )
		return S_OK;
	// D3D9 clip planes with shaders are in clip space, as ToGL feeds gl_ClipVertex; Metal's
	// [[clip_distance]] is computed from the same clip-space position.
	memcpy( m_clipPlanes[Index], pPlane, 4 * sizeof( float ) );
	m_nDirty |= kMtlDirtyVSState;
	return S_OK;
}

void IDirect3DDevice9::SetGammaRamp( UINT iSwapChain, DWORD Flags, CONST D3DGAMMARAMP* pRamp )
{
	std::lock_guard<std::mutex> lock( s_gammaMutex );
	s_bUseGammaRamp = false;
	if ( !pRamp )
		return;
	s_gammaRamp = *pRamp;
	for ( int i = 0; i < 256; ++i )
	{
		if ( ( pRamp->red[i] + 128 ) / 257 != i || ( pRamp->green[i] + 128 ) / 257 != i || ( pRamp->blue[i] + 128 ) / 257 != i )
		{
			s_bUseGammaRamp = true;
			break;
		}
	}
}

void IDirect3DDevice9::AcquireThreadOwnership()
{
	m_nCurOwnerThreadId = ThreadGetCurrentId();
}

void IDirect3DDevice9::ReleaseThreadOwnership()
{
	MtlEndFramePool();
	m_nCurOwnerThreadId = 0;
}

void IDirect3DDevice9::DumpStatsToConsole( const CCommand *pArgs )
{
	Msg( "tometal: %u pipelines built (%.1f ms total, worst %.1f ms)\n", m_mtl->m_statPipelinesBuilt, m_mtl->m_statPipelineMs, m_mtl->m_statWorstPipelineMs );
}

static void mtl_dump_stats_func( const CCommand &args )
{
	if ( g_pMtlD3DDevice )
		g_pMtlD3DDevice->DumpStatsToConsole( &args );
}
static ConCommand mtl_dump_stats( "mtl_dump_stats", mtl_dump_stats_func );

// What tometal holds: CPU memory beside the GPU's, and the Metal device's own allocations.
CON_COMMAND( mtl_mem, "tometal: memory held (texture lock copies, staging rings, the Metal device's allocations)" )
{
	CMtlDevice *dev = g_pMtlD3DDevice ? g_pMtlD3DDevice->Mtl() : nullptr;
	uint64 ringBytes = 0;
	size_t pipelines = 0;
	if ( dev )
	{
		for ( const MtlRing &r : dev->m_rings )
			ringBytes += r.m_size;
		std::lock_guard<std::mutex> lock( dev->m_pipelineMutex );
		pipelines = dev->m_pipelines.size();
	}
	MtlLog( "texture lock copies held: %.1f MB; shader source text freed after creation: %.1f MB; tokens held for compiles not "
		"started: %.1f MB; staging rings %.1f MB; %u pipeline keys; Metal device allocations %.1f MB\n",
		g_mtlLockCopyBytes.load() / 1048576.0, g_mtlShaderTextBytes.load() / 1048576.0, g_mtlShaderTokensHeld.load() / 1048576.0,
		ringBytes / 1048576.0, (uint)pipelines,
		dev ? [dev->m_device currentAllocatedSize] / 1048576.0 : 0.0 );
	if ( dev )
	{
		dev->LogSession();
		MtlShaderCacheSave( false );
	}
}
