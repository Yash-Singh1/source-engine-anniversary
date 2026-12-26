//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtlshaders.mm: D3D9 shaders on Metal, and the pipeline / depth-stencil / sampler state caches.
//
// Each D3D9 shader goes through ToGL's own translator (togl/linuxwin/dx9asmtogl2.cpp) with the options
// ToGL uses on this Mac, so every per-shader D3D9 rule ToGL applies is applied here too; the GLSL it
// produces is then rewritten into MSL (glsltomsl.cpp) and compiled asynchronously into its own library.
// Pipelines: shaders x attachment formats x sample count x output mode (tometal/DESIGN.md).
//
//==================================================================================================

#include "mtlinternal.h"
#include "glsltomsl.h"
#include "mtlxlatcache.h"
#include <functional>
#include "../togl/linuxwin/dx9asmtogl2.h"
#include "tier0/icommandline.h"
#include "mtlfamilies.h"
#include "materialsystem/IShader.h"
#include "tier1/utlbuffer.h"
#include "tier1/strtools.h"
#include "tier1/fmtstr.h"
#include "filesystem.h"
#include <dlfcn.h>
#include <deque>
#include <mach-o/loader.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <errno.h>
#include <copyfile.h>
#include <dirent.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/stat.h>

#include "tier0/memdbgon.h"

MTLBlendFactor MtlBlendFactor( uint8 f, bool rgbOnlyTarget );
MTLBlendOperation MtlBlendOp( uint8 op );

static ConVar mtl_dump_shaders( "mtl_dump_shaders", "0", FCVAR_NONE, "tometal: write each shader's GLSL and MSL to <stage>/mtlshaders/" );
static ConVar mtl_pipeline_log_ms( "mtl_pipeline_log_ms", "20", FCVAR_NONE, "tometal: log pipeline builds slower than this many milliseconds" );


// ToGL's name-based shader knowledge (dxabstract.cpp), unchanged.
static uint32 CentroidMaskFromName( const char *pName )
{
	if ( !pName )
		return 0;
	if ( V_stristr( pName, "gbbrush_gbuffer_vs" ) || V_stristr( pName, "gbbrush_gbuffer_ps" ) )
		return (0x01 << 3);
	else if ( V_stristr( pName, "gbbrush_linux_vs" ) || V_stristr( pName, "gbbrush_linux_ps" ) ||
		V_stristr( pName, "gbbrush_vs" ) || V_stristr( pName, "gbbrush_ps" ) ||
		V_stristr( pName, "lightmappedcleaned_vs" ) || V_stristr( pName, "lightmappedcleaned_ps" ) ||
		V_stristr( pName, "lightmappedgeneric_vs" ) || V_stristr( pName, "lightmappedgeneric_ps" ) )
		return (0x01 << 2) | (0x01 << 3);
	else if ( V_stristr( pName, "lightmappedreflective_vs" ) || V_stristr( pName, "lightmappedreflective_ps" ) )
		return (0x01 << 6) | (0x01 << 7);
	else if ( V_stristr( pName, "shadow_vs" ) || V_stristr( pName, "shadow_ps" ) )
		return 0x1F;
	else if ( V_stristr( pName, "shatteredglass_vs" ) || V_stristr( pName, "shatteredglass_ps" ) )
		return (0x01 << 2);
	else if ( V_stristr( pName, "water_vs" ) || V_stristr( pName, "water_ps" ) )
		return 0xC0;
	else if ( V_stristr( pName, "worldvertexalpha_vs" ) || V_stristr( pName, "worldvertexalpha_ps" ) ||
		V_stristr( pName, "worldvertextransition_vs" ) || V_stristr( pName, "worldvertextransition_ps" ) )
		return (0x01 << 1);
	return 0;
}

static int ShadowDepthSamplerMaskFromName( const char *pName )
{
	if ( !pName )
		return 0;
	if ( V_stristr( pName, "csmshadowbuffer_ps" ) )
		return (1<<1);
	else if ( V_stristr( pName, "gblight_ps" ) )
		return (1<<3);
	return 0;
}

static uint64 HashString( const std::string &s )
{
	uint64 h = 1469598103934665603ull;
	for ( unsigned char c : s )
		h = ( h ^ c ) * 1099511628211ull;
	return h;
}

static void ParseMetadata( const char *text, CMtlShader *sh )
{
	const char *p;
	int value = 0;
	if ( ( p = strstr( text, "//HIGHWATER-" ) ) && sscanf( p + 12, "%d", &value ) == 1 )
		sh->m_highWater = value;
	if ( ( p = strstr( text, "//HIGHWATERBONE-" ) ) && sscanf( p + 16, "%d", &value ) == 1 )
		sh->m_highWaterBone = value;
	unsigned u = 0;
	if ( ( p = strstr( text, "//SAMPLERMASK-" ) ) && sscanf( p + 14, "%x", &u ) == 1 )
		sh->m_samplerMask = u;
	if ( ( p = strstr( text, "//SAMPLERTYPES-" ) ) && sscanf( p + 15, "%x", &u ) == 1 )
		sh->m_samplerTypes = u;
	if ( ( p = strstr( text, "//FRAGDATAMASK-" ) ) && sscanf( p + 15, "%x", &u ) == 1 )
		sh->m_fragDataMask = u;
	memset( sh->m_attribMap, 0xBB, sizeof( sh->m_attribMap ) );
	if ( ( p = strstr( text, "//ATTRIBMAP-" ) ) )
	{
		p += 12;
		for ( int i = 0; i < 16; i++ )
		{
			const char *item = p + i * 3;
			int v = -1;
			if ( sscanf( item, "%02x", &v ) == 1 && v >= 0 )
				sh->m_attribMap[i] = (uint8)v;
		}
	}
}

static void DumpShader( CMtlShader *sh )
{
	char dir[MAX_PATH];
	V_snprintf( dir, sizeof( dir ), "mtlshaders" );
	g_pFullFileSystem->CreateDirHierarchy( dir, "DEFAULT_WRITE_PATH" );
	char name[MAX_PATH];
	V_snprintf( name, sizeof( name ), "%s/%016llx_%s", dir, sh->m_hash, sh->m_bVertex ? "vs" : "ps" );
	FileHandle_t f = g_pFullFileSystem->Open( CFmtStr( "%s.glsl", name ), "wb", "DEFAULT_WRITE_PATH" );
	if ( f )
	{
		g_pFullFileSystem->Write( sh->m_glsl.c_str(), sh->m_glsl.size(), f );
		g_pFullFileSystem->Close( f );
	}
	f = g_pFullFileSystem->Open( CFmtStr( "%s.metal", name ), "wb", "DEFAULT_WRITE_PATH" );
	if ( f )
	{
		CFmtStr hdr( "// %s %s\n", sh->m_name.c_str(), sh->m_label.c_str() );
		g_pFullFileSystem->Write( hdr.Access(), hdr.Length(), f );
		g_pFullFileSystem->Write( sh->m_msl.c_str(), sh->m_msl.size(), f );
		g_pFullFileSystem->Close( f );
	}
}

// ================================================================================================
// Shader creation: translation workers and the translation cache
// ================================================================================================
//
// The material system makes every dynamic combo of a static combo set when it loads the set: thousands of
// shaders per map load, on its own thread. Translating each one there (ToGL's translator behind one mutex,
// the MSL rewrite) would take 11-13 s of loading-screen frames at a first save load. So:
// - Creation copies the D3D9 tokens and queues the shader. tometal's workers, one translator each, do the rest
//   in parallel, while the map goes on loading.
// - A draw that binds a shader no worker has reached yet translates it right there (that one shader only);
//   one a worker is translating waits for it (MtlShaderReady).
// - Each translation is kept on disk (<game write path>/mtlshadercache/<build>.bin), keyed by a hash of the tokens
//   and of the translation's other inputs (stage, shadow and centroid masks, debug label), in a file of the
//   libtometal build (named after and stamped with its LC_UUID: the translator, the rewriter and their options all
//   live in it, so any change to them uses a new file, and games of two builds never write into each other's). A
//   later launch takes the metadata and the MSL from it and skips both translation steps.
// - A shader compiles (newLibraryWithSource; the compiled form is in Metal's own per-app cache, keyed by the source)
//   only once a pipeline, a pair-list row or shaderapi's preload needs it (MtlWantShader): most combos a material
//   load makes are never drawn. Until then it keeps only its tokens (translated again for the compile, unless the
//   cache has it); the cache holds the shaders compiled. Family programs compile when made.
//
// -mtl_xlat_threads <n>: workers (default: performance cores - 1, 2..8); 0 translates on the creating thread,
// at creation. -mtl_noxlatcache: no translation cache. The shader dumps (-mtl_dump_shaders, mtl_dump_shaders) bypass
// the cache: they need the GLSL.

static CMtlShader *MtlCreateShaderImpl( CMtlDevice *dev, const DWORD *pFunction, bool vertex, const char *pShaderName, const char *pDebugLabel, const MtlFamilyInfo *family );
static bool ModWritePath( const char *file, char *out, int len );
static void MtlTranslateShader( CMtlDevice *dev, CMtlShader *sh, const uint32 *tokens, uint32 count, bool drawPath );
static void FinishShader( CMtlShader *sh, bool fromCache );
static void MtlStartCompile( CMtlShader *sh, const std::string &msl, bool fromCache );

// Sets bit (wanted or ready); true when that makes both and this call is the one to start the compile.
static bool MtlTryCompile( CMtlShader *sh, uint8 bit )
{
	uint8 s = sh->m_compileState.fetch_or( bit, std::memory_order_acq_rel ) | bit;
	while ( ( s & kMtlCompileWanted ) && ( s & kMtlCompileReady ) && !( s & kMtlCompileStarted ) )
	{
		if ( sh->m_compileState.compare_exchange_weak( s, s | kMtlCompileStarted, std::memory_order_acq_rel ) )
			return true;
	}
	return false;
}

// Where translation time goes (summed over every thread that translates), logged every 1000 shaders.
static std::atomic<uint64> s_phaseUs[4];		// ToGL translation, MSL rewrite, dump, finish (a compile started)
static std::atomic<uint> s_phaseShaders{ 0 };
static inline uint64 PhaseNowUs() { return (uint64)( Plat_FloatTime() * 1e6 ); }

std::atomic<int64> g_mtlShaderTextBytes{ 0 };	// shader source text freed after creation (mtl_stats)
std::atomic<int64> g_mtlShaderTokensHeld{ 0 };

// --- the workers ---

struct MtlXlatPool
{
	std::mutex					mutex;
	std::condition_variable		work;		// workers: a shader was queued, or stop
	std::condition_variable		done;		// MtlShaderWaitReady: a translation finished
	std::deque<CMtlShader *>	queue;		// each holds a reference
	std::vector<std::thread>	threads;
	bool						stop = false;
	CMtlDevice					*dev = nullptr;
};
static MtlXlatPool s_pool;
static std::atomic<uint> s_xlatBackground{ 0 }, s_xlatInline{ 0 }, s_xlatCreator{ 0 };	// translations by workers / draw path / creating thread
static std::atomic<uint64> s_xlatWorkerUs{ 0 };			// worker time spent translating
static std::atomic<uint64> s_drawWaitUs{ 0 };			// draw path: time waiting for or doing translations (this frame)
static std::atomic<uint> s_drawWaits{ 0 }, s_drawInline{ 0 };
static std::atomic<uint64> s_drawWaitUsTotal{ 0 };
static std::atomic<uint> s_drawWaitsTotal{ 0 };
static std::atomic<int> s_queued{ 0 };					// shaders waiting for a worker
static std::atomic<int> s_queuedMax{ 0 };

void MtlShaderDropRef( CMtlShader *sh )
{
	if ( sh->m_refs.fetch_sub( 1, std::memory_order_acq_rel ) == 1 )
		delete sh;
}

static void MtlFinishXlat( CMtlShader *sh )
{
	{
		std::lock_guard<std::mutex> lock( s_pool.mutex );
		sh->m_xlatState.store( kMtlXlatDone, std::memory_order_release );
	}
	s_pool.done.notify_all();
}

static void MtlXlatWorker( int index )
{
	pthread_set_qos_class_self_np( QOS_CLASS_USER_INITIATED, 0 );
	char name[32];
	V_snprintf( name, sizeof( name ), "tometal.xlat.%d", index );
	pthread_setname_np( name );
	for ( ;; )
	{
		CMtlShader *sh;
		{
			std::unique_lock<std::mutex> lock( s_pool.mutex );
			s_pool.work.wait( lock, [] { return s_pool.stop || !s_pool.queue.empty(); } );
			if ( s_pool.stop )
				return;
			sh = s_pool.queue.front();
			s_pool.queue.pop_front();
		}
		s_queued--;
		int expected = kMtlXlatQueued;
		if ( sh->m_xlatState.compare_exchange_strong( expected, kMtlXlatRunning, std::memory_order_acq_rel ) )
		{
			const uint64 t0 = PhaseNowUs();
			@autoreleasepool
			{
				MtlTranslateShader( s_pool.dev, sh, sh->m_tokens.data(), (uint32)sh->m_tokens.size(), false );
			}
			s_xlatWorkerUs += PhaseNowUs() - t0;
			s_xlatBackground++;
			MtlFinishXlat( sh );
		}
		MtlShaderDropRef( sh );		// the queue's reference
	}
}

static int MtlXlatThreadCount()
{
	int n = CommandLine()->ParmValue( "-mtl_xlat_threads", -1 );
	if ( n < 0 )
	{
		int perf = 0;
		size_t len = sizeof( perf );
		if ( sysctlbyname( "hw.perflevel0.physicalcpu", &perf, &len, nullptr, 0 ) != 0 || perf <= 0 )
			perf = (int)std::thread::hardware_concurrency() / 2;
		n = MIN( 8, MAX( 2, perf - 1 ) );
	}
	return MIN( n, 32 );
}

static void MtlXlatStart( CMtlDevice *dev )
{
	s_pool.dev = dev;
	if ( !s_pool.threads.empty() )
		return;		// still running (no Shutdown since)
	const int n = MtlXlatThreadCount();
	for ( int i = 0; i < n; i++ )
		s_pool.threads.emplace_back( MtlXlatWorker, i );
	MtlLog( "shader translation: %d worker threads\n", n );
}

void MtlShaderWorkersStop()
{
	{
		std::lock_guard<std::mutex> lock( s_pool.mutex );
		s_pool.stop = true;
	}
	s_pool.work.notify_all();
	for ( std::thread &t : s_pool.threads )
		t.join();
	s_pool.threads.clear();
	// Shaders still queued keep their state: a draw would translate one itself, its release cancels it.
	std::deque<CMtlShader *> left;
	{
		std::lock_guard<std::mutex> lock( s_pool.mutex );
		left.swap( s_pool.queue );
	}
	for ( CMtlShader *sh : left )
		MtlShaderDropRef( sh );
	s_queued = 0;
	// A device made later in this process starts new workers (a full mode change can make one).
	std::lock_guard<std::mutex> lock( s_pool.mutex );
	s_pool.stop = false;
}

void MtlShaderWaitReady( CMtlShader *sh )
{
	const uint64 t0 = PhaseNowUs();
	int expected = kMtlXlatQueued;
	if ( sh->m_xlatState.compare_exchange_strong( expected, kMtlXlatRunning, std::memory_order_acq_rel ) )
	{
		// No worker has started it: translate it here (the queue drops it when it gets to it).
		@autoreleasepool
		{
			MtlTranslateShader( s_pool.dev, sh, sh->m_tokens.data(), (uint32)sh->m_tokens.size(), true );
		}
		s_xlatInline++;
		s_drawInline++;
		MtlFinishXlat( sh );
	}
	else
	{
		std::unique_lock<std::mutex> lock( s_pool.mutex );
		s_pool.done.wait( lock, [sh] { return sh->m_xlatState.load( std::memory_order_acquire ) == kMtlXlatDone; } );
	}
	const uint64 us = PhaseNowUs() - t0;
	s_drawWaitUs += us;
	s_drawWaits++;
	s_drawWaitUsTotal += us;
	s_drawWaitsTotal++;
}

void MtlReleaseShader( CMtlShader *sh )
{
	int expected = kMtlXlatQueued;
	if ( !sh->m_xlatState.compare_exchange_strong( expected, kMtlXlatCancelled, std::memory_order_acq_rel ) &&
		expected == kMtlXlatRunning )
	{
		std::unique_lock<std::mutex> lock( s_pool.mutex );
		s_pool.done.wait( lock, [sh] { return sh->m_xlatState.load( std::memory_order_acquire ) == kMtlXlatDone; } );
	}
	// A compile never started is not started now; one in flight finishes first.
	uint8 s = sh->m_compileState.load( std::memory_order_acquire );
	while ( !( s & kMtlCompileStarted ) && !sh->m_compileState.compare_exchange_weak( s, s | kMtlCompileStarted, std::memory_order_acq_rel ) )
		;
	if ( !( s & kMtlCompileStarted ) && ( s & kMtlCompileReady ) )
	{
		g_mtlShaderTokensHeld -= (int64)( sh->m_tokens.capacity() * sizeof( uint32 ) );
		std::vector<uint32>().swap( sh->m_tokens );
		dispatch_group_leave( sh->m_compileGroup );
	}
	else if ( sh->m_compileGroup )
		dispatch_group_wait( sh->m_compileGroup, DISPATCH_TIME_FOREVER );
	MtlShaderDropRef( sh );
}

void MtlShaderTakeStats( uint64 *waitUs, uint *waits, uint *inline_ )
{
	*waitUs = s_drawWaitUs.exchange( 0 );
	*waits = s_drawWaits.exchange( 0 );
	*inline_ = s_drawInline.exchange( 0 );
}

// --- the translation cache ---

// The file: one per libtometal build in <write path>/mtlshadercache/, under a lock every process takes (mtlxlatcache.cpp).
typedef MtlXlatCache::Record MtlXlatRecord;
typedef MtlXlatCache::Entry MtlXlatEntry;

static std::mutex s_cacheMutex;
static std::unordered_map<uint64, MtlXlatEntry> s_cache;	// by key (guarded by s_cacheMutex)
static std::string s_cacheAppend;							// records not written yet, kept until a save succeeds (s_cacheMutex)
static size_t s_cacheBytes = 0;							// the file's bytes and s_cacheAppend's: the size cap (s_cacheMutex)
static MtlXlatCache::File s_cacheFile;					// used by the load and then only on s_cacheQueue
static bool s_cacheOn = false;
static dispatch_group_t s_cacheLoad = nullptr;			// left when the file has been read
static dispatch_queue_t s_cacheQueue = nullptr;			// writes
static std::atomic<uint> s_cacheHits{ 0 }, s_cacheMisses{ 0 }, s_cacheStored{ 0 }, s_cacheLoaded{ 0 }, s_cacheSaveFailures{ 0 };
// -mtl_test_savefail <n> (tests): the first n saves of the translation cache and of the recipe list fail part-way, as on a
// full disk; what they held must be written by a later save.
static std::atomic<int> s_testCacheSaveFails{ -1 }, s_testRecipeSaveFails{ -1 };
static bool MtlTestSaveFails( std::atomic<int> &left )
{
	int n = left.load();
	if ( n < 0 )
		left = n = CommandLine()->ParmValue( "-mtl_test_savefail", 0 );
	while ( n > 0 && !left.compare_exchange_weak( n, n - 1 ) ) {}
	return n > 0;
}

static bool MtlBuildId( uint8 out[16] )
{
	Dl_info info;
	if ( !dladdr( (const void *)&MtlShaderWaitReady, &info ) || !info.dli_fbase )
		return false;
	const mach_header_64 *mh = (const mach_header_64 *)info.dli_fbase;
	if ( mh->magic != MH_MAGIC_64 )
		return false;
	const load_command *lc = (const load_command *)( mh + 1 );
	for ( uint32 i = 0; i < mh->ncmds; i++ )
	{
		if ( lc->cmd == LC_UUID )
		{
			memcpy( out, ( (const uuid_command *)lc )->uuid, 16 );
			return true;
		}
		lc = (const load_command *)( (const char *)lc + lc->cmdsize );
	}
	return false;
}

static void XlatKey( const CMtlShader *sh, const uint32 *tokens, uint32 count, uint64 *key, uint64 *check )
{
	uint64 a = 1469598103934665603ull, b = 0x9E3779B97F4A7C15ull;
	auto mix = [&]( uint32 w )
	{
		a = ( a ^ w ) * 1099511628211ull;
		b = ( b ^ w ) * 0xBF58476D1CE4E5B9ull;
		b ^= b >> 29;
	};
	for ( uint32 i = 0; i < count; i++ )
		mix( tokens[i] );
	mix( count );
	mix( sh->m_bVertex ? 1 : 0 );
	mix( (uint32)sh->m_shadowSamplerMask );
	mix( sh->m_centroidMask );
	for ( unsigned char c : sh->m_label )
		mix( c );
	mix( (uint32)sh->m_label.size() );
	*key = a;
	*check = b;
}

// Waits for the device before this one's cache work (a second device in the process) and
// forgets its translations: Shutdown wrote them (MtlShaderCacheSave( true )), and the new device reads the file again.
void MtlShaderCacheShutdown()
{
	if ( s_cacheLoad )
		dispatch_group_wait( s_cacheLoad, DISPATCH_TIME_FOREVER );
	if ( s_cacheQueue )
		dispatch_sync( s_cacheQueue, ^{} );
	std::lock_guard<std::mutex> lock( s_cacheMutex );
	s_cacheOn = false;
	s_cache.clear();
	std::string().swap( s_cacheAppend );
	s_cacheBytes = 0;
}

void MtlShaderCacheInit( CMtlDevice *dev )
{
	MtlShaderCacheShutdown();
	s_pool.dev = dev;
	s_cacheHits = s_cacheMisses = s_cacheStored = s_cacheLoaded = s_cacheSaveFailures = 0;
	char dir[MAX_PATH], legacy[MAX_PATH];
	struct { uint8 b[16]; } build;		// (blocks copy structs, not arrays)
	const bool dumping = CommandLine()->FindParm( "-mtl_dump_shaders" ) != 0;
	if ( !CommandLine()->FindParm( "-mtl_noxlatcache" ) && !dumping && MtlBuildId( build.b ) &&
		ModWritePath( "mtlshadercache", dir, sizeof( dir ) ) && ModWritePath( "mtlshadercache.bin", legacy, sizeof( legacy ) ) )
	{
		s_cacheOn = true;
		if ( !s_cacheQueue )
			s_cacheQueue = dispatch_queue_create( "tometal.xlatcache", dispatch_queue_attr_make_with_qos_class( DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0 ) );
		// Read in the background: the first workers wait for it, shaderapi's thread never does.
		if ( !s_cacheLoad )
			s_cacheLoad = dispatch_group_create();
		std::string dirPath = dir, legacyPath = legacy;
		dispatch_group_async( s_cacheLoad, dispatch_get_global_queue( QOS_CLASS_USER_INITIATED, 0 ), ^
		{
			const double t0 = Plat_FloatTime();
			std::unordered_map<uint64, MtlXlatEntry> loaded;
			bool torn = false;
			const bool ok = s_cacheFile.Open( dirPath, build.b, 14, legacyPath ) && s_cacheFile.Load( &loaded, &torn );
			{
				std::lock_guard<std::mutex> lock( s_cacheMutex );
				for ( auto &it : loaded )
					s_cache.emplace( it.first, std::move( it.second ) );
				s_cacheBytes = s_cacheFile.Bytes() + s_cacheAppend.size();
				s_cacheLoaded = (uint)loaded.size();
			}
			MtlLog( "shader translation cache: %u translations from %s (%.0f ms)%s\n", s_cacheLoaded.load(), s_cacheFile.Path().c_str(),
				( Plat_FloatTime() - t0 ) * 1000.0, !ok ? ", unreadable" : torn ? ", a damaged or cut-short end is not used (rewritten at the next save)" : "" );
		} );
	}
	if ( MtlXlatThreadCount() > 0 )
		MtlXlatStart( dev );
}

static bool MtlShaderCacheFind( uint64 key, uint64 check, MtlXlatEntry *out )
{
	if ( !s_cacheOn )
		return false;
	dispatch_group_wait( s_cacheLoad, DISPATCH_TIME_FOREVER );
	std::lock_guard<std::mutex> lock( s_cacheMutex );
	auto it = s_cache.find( key );
	if ( it == s_cache.end() || it->second.rec.check != check )
		return false;
	*out = it->second;
	return true;
}

static void MtlShaderCacheStore( const MtlXlatRecord &rec, const std::string &msl )
{
	if ( !s_cacheOn )
		return;
	std::lock_guard<std::mutex> lock( s_cacheMutex );
	if ( s_cacheBytes + sizeof( rec ) + msl.size() > MtlXlatCache::kMaxFile )
		return;
	MtlXlatEntry &e = s_cache[rec.key];
	e.rec = rec;
	e.msl = msl;
	const size_t before = s_cacheAppend.size();
	MtlXlatCache::AppendRecord( &s_cacheAppend, rec, msl );
	s_cacheBytes += s_cacheAppend.size() - before;
	s_cacheStored++;
}

void MtlShaderCacheSave( bool wait )
{
	if ( !s_cacheOn )
		return;
	dispatch_block_t block = ^
	{
		dispatch_group_wait( s_cacheLoad, DISPATCH_TIME_FOREVER );
		std::string batch;
		{
			std::lock_guard<std::mutex> lock( s_cacheMutex );
			if ( s_cacheAppend.empty() )
				return;
			batch = s_cacheAppend;
		}
		// Only a missing or unusable file is written whole: then every translation known goes in.
		auto serializeAll = []( std::string *out )
		{
			std::lock_guard<std::mutex> lock( s_cacheMutex );
			for ( const auto &it : s_cache )
				MtlXlatCache::AppendRecord( out, it.second.rec, it.second.msl );
		};
		std::unordered_map<uint64, MtlXlatEntry> theirs;
		bool rewrote = false;
		if ( MtlTestSaveFails( s_testCacheSaveFails ) )
		{
			s_cacheFile.m_testShortWrite = (long)( batch.size() / 2 );
			MtlLog( "test (-mtl_test_savefail): this translation cache save stops after %ld bytes\n", s_cacheFile.m_testShortWrite );
		}
		const bool ok = s_cacheFile.Save( batch, serializeAll, &theirs, &rewrote );
		std::lock_guard<std::mutex> lock( s_cacheMutex );
		if ( !ok )
		{
			// Kept for the next save (the file is as it was before this one).
			if ( s_cacheSaveFailures++ == 0 )
				Warning( "tometal: the shader translation cache %s could not be written; trying again at the next save\n", s_cacheFile.Path().c_str() );
			return;
		}
		if ( rewrote || s_cacheSaveFailures || theirs.size() || mtl_debug.GetInt() )
			MtlLog( "shader translation cache: %zu bytes saved (%s)%s\n", batch.size(), rewrote ? "the file written whole" : "appended",
				theirs.size() ? CFmtStr( "; %u translations other games added taken in", (uint)theirs.size() ).Get() : "" );
		s_cacheAppend.erase( 0, batch.size() );		// records stored meanwhile stay for the next save
		for ( auto &it : theirs )						// other games of this build added these
			s_cache.emplace( it.first, std::move( it.second ) );
		s_cacheBytes = s_cacheFile.Bytes() + s_cacheAppend.size();
	};
	if ( wait )
		dispatch_sync( s_cacheQueue, block );
	else
		dispatch_async( s_cacheQueue, block );
}

void MtlShaderStatsLine( char *buf, int len )
{
	V_snprintf( buf, len, "shader translation: %u by workers (%.0f ms), %u in draws, %u on the creating thread, %d queued (most %d); "
		"draws waited for %u (%.1f ms in all); cache %u hits, %u misses, %u stored, %u failed saves",
		s_xlatBackground.load(), s_xlatWorkerUs.load() / 1000.0, s_xlatInline.load(), s_xlatCreator.load(), s_queued.load(), s_queuedMax.load(),
		s_drawWaitsTotal.load(), s_drawWaitUsTotal.load() / 1000.0, s_cacheHits.load(), s_cacheMisses.load(), s_cacheStored.load(), s_cacheSaveFailures.load() );
}

// --- creation ---

// The D3D9 token stream's length in DWORDs, through the end token, from the lengths shader model 2.0 and later
// encode in each instruction token (bits 24-27; a comment's in bits 16-30). 0 for an older or malformed stream.
static uint32 MtlShaderTokenCount( const DWORD *p )
{
	if ( ( ( p[0] >> 8 ) & 0xFF ) < 2 )
		return 0;
	const uint32 kMaxTokens = 1u << 22;
	for ( uint32 i = 1; i < kMaxTokens; )
	{
		const uint32 tok = p[i];
		if ( tok == 0x0000FFFF )
			return i + 1;
		if ( ( tok & 0xFFFF ) == 0xFFFE )
			i += 1 + ( ( tok >> 16 ) & 0x7FFF );
		else
			i += 1 + ( ( tok >> 24 ) & 0x0F );
	}
	return 0;
}

static CMtlShader *MtlCreateShader( CMtlDevice *dev, const DWORD *pFunction, bool vertex, const char *pShaderName, const char *pDebugLabel, const MtlFamilyInfo *family = nullptr )
{
	const double t0 = Plat_FloatTime();
	CMtlShader *sh = MtlCreateShaderImpl( dev, pFunction, vertex, pShaderName, pDebugLabel, family );
	dev->m_shaderCreateUs += (uint64)( ( Plat_FloatTime() - t0 ) * 1e6 );
	dev->m_shaderCreates++;
	return sh;
}

static CMtlShader *MtlCreateShaderImpl( CMtlDevice *dev, const DWORD *pFunction, bool vertex, const char *pShaderName, const char *pDebugLabel, const MtlFamilyInfo *family )
{
	static std::atomic<uint64> s_shaderSerial{ 0 };
	CMtlShader *sh = new CMtlShader;
	sh->m_serial = ++s_shaderSerial;
	sh->m_bVertex = vertex;
	sh->m_bFamily = family != nullptr;
	sh->m_familyInfo = family;
	sh->m_name = pShaderName ? pShaderName : "?";
	sh->m_label = pDebugLabel ? pDebugLabel : "";
	sh->m_centroidMask = CentroidMaskFromName( pShaderName );
	sh->m_shadowSamplerMask = vertex ? 0 : ShadowDepthSamplerMaskFromName( pShaderName );
	memset( sh->m_attribMap, 0xBB, sizeof( sh->m_attribMap ) );
	if ( pDebugLabel )
		sscanf( pDebugLabel, "%*s %*s %*s %d %*s %d", &sh->m_staticIndex, &sh->m_dynamicIndex );

	// On a worker: the caller's tokens are copied (shaderapi frees them). A stream whose length is not known
	// (before shader model 2.0), or no workers: translated here, at creation.
	const uint32 count = MtlShaderTokenCount( pFunction );
	if ( count && !s_pool.threads.empty() )
	{
		sh->m_tokens.assign( (const uint32 *)pFunction, (const uint32 *)pFunction + count );
		sh->m_xlatState.store( kMtlXlatQueued, std::memory_order_relaxed );
		sh->m_refs.fetch_add( 1, std::memory_order_relaxed );		// the queue's
		{
			std::lock_guard<std::mutex> lock( s_pool.mutex );
			s_pool.queue.push_back( sh );
		}
		const int q = ++s_queued;
		if ( q > s_queuedMax.load( std::memory_order_relaxed ) )
			s_queuedMax = q;
		s_pool.work.notify_one();
		return sh;
	}
	sh->m_tokens.assign( (const uint32 *)pFunction, (const uint32 *)pFunction + count );
	@autoreleasepool		// shaderapi's preload worker makes shaders on a thread with no pool of its own
	{
		MtlTranslateShader( dev, sh, sh->m_tokens.data(), count, false );
	}
	s_xlatCreator++;
	if ( sh->m_bXlatFailed )
	{
		delete sh;
		return nullptr;
	}
	return sh;
}

// ToGL's translator, then the MSL rewrite: the GLSL, MSL, metadata and MSL hash of sh. false if either fails.
static bool MtlTranslateText( CMtlShader *sh, const uint32 *tokens, uint64 *tPhase )
{
	const bool vertex = sh->m_bVertex;
	// ToGL's options on this Mac: env params; for vertex shaders the z/y fixups (whose lines the MSL
	// rewriter removes: they only emit the gl_Position plumbing) and gl_ClipVertex (native clip vertex
	// mode); GL_ARB_shader_texture_lod. No bone UBO (legacy profile) and no sRGB suffix (gamma writes).
	uint options = D3DToGL_OptionUseEnvParams | D3DToGL_OptionLegacyTextureLOD;
	if ( vertex )
		options |= D3DToGL_OptionDoFixupZ | D3DToGL_OptionDoFixupY | D3DToGL_OptionDoUserClipPlanes;

	// One translator per thread (it keeps its state in itself), so the workers translate in parallel.
	static thread_local D3DToGL *t_translator = nullptr;
	if ( !t_translator )
		t_translator = new D3DToGL;
	CUtlBuffer tempbuf( 3000, vertex ? 500000 : 50000, CUtlBuffer::TEXT_BUFFER );
	tempbuf.EnsureCapacity( vertex ? 500000 : 50000 );
	bool bVertexShader = false;
	const int result = t_translator->TranslateShader( (uint32 *)tokens, &tempbuf, &bVertexShader, options,
		vertex ? -1 : sh->m_shadowSamplerMask, sh->m_centroidMask, sh->m_label.empty() ? nullptr : (char *)sh->m_label.c_str() );
	if ( result != DISASM_OK || bVertexShader != vertex )
	{
		Warning( "tometal: translation failed for %s %s\n", sh->m_name.c_str(), sh->m_label.c_str() );
		return false;
	}
	sh->m_glsl = (const char *)tempbuf.Base();
	ParseMetadata( sh->m_glsl.c_str(), sh );
	{ const uint64 t = PhaseNowUs(); s_phaseUs[0] += t - *tPhase; *tPhase = t; }

	// A family program (CMtlDevice::FamilyShader) reads its combo registers from the state buffer.
	const int familyReg = sh->m_familyInfo ? sh->m_familyInfo->reg : -1, familyRegs = sh->m_familyInfo ? sh->m_familyInfo->regs : 0;
	std::string error;
	MSLShaderInfo info;
	if ( !GLSLToMSL( sh->m_glsl, vertex, &sh->m_msl, &error, &info, familyReg, familyRegs ) )
	{
		Warning( "tometal: MSL rewrite failed for %s %s: %s\n", sh->m_name.c_str(), sh->m_label.c_str(), error.c_str() );
		return false;
	}
	sh->m_attribMask = info.attribMask;
	sh->m_bWritesDepth = info.writesDepth;
	sh->m_bUsesClip = info.usesClip;
	sh->m_varyingMask = info.varyingMask;
	if ( !vertex )
		sh->m_fragDataMask = info.fragDataMask;
	sh->m_hash = HashString( sh->m_msl );
	{ const uint64 t = PhaseNowUs(); s_phaseUs[1] += t - *tPhase; *tPhase = t; }
	return true;
}

// Metadata and MSL from the translation cache, or ToGL -> GLSL -> MSL; then ready to compile.
static void MtlTranslateShader( CMtlDevice *dev, CMtlShader *sh, const uint32 *tokens, uint32 count, bool drawPath )
{
	const bool vertex = sh->m_bVertex;
	uint64 tPhase = PhaseNowUs();
	static const bool s_bDumpFromStart = CommandLine()->FindParm( "-mtl_dump_shaders" ) != 0;
	const bool dumping = s_bDumpFromStart || mtl_dump_shaders.GetBool();
	uint64 key = 0, check = 0;
	MtlXlatEntry cached;
	bool fromCache = false;
	if ( s_cacheOn && count && !dumping )
	{
		XlatKey( sh, tokens, count, &key, &check );
		sh->m_xlatKey = key;
		sh->m_xlatCheck = check;
		sh->m_bCacheable = true;
		if ( MtlShaderCacheFind( key, check, &cached ) && ( cached.rec.flags & 1 ) == ( vertex ? 1u : 0u ) && cached.rec.mslLen )
		{
			const MtlXlatRecord &r = cached.rec;
			sh->m_highWater = r.highWater;
			sh->m_highWaterBone = r.highWaterBone;
			sh->m_samplerMask = r.samplerMask;
			sh->m_samplerTypes = r.samplerTypes;
			sh->m_fragDataMask = r.fragDataMask;
			sh->m_attribMask = r.attribMask;
			memcpy( sh->m_attribMap, r.attribMap, sizeof( sh->m_attribMap ) );
			sh->m_bWritesDepth = ( r.flags & 2 ) != 0;
			sh->m_bUsesClip = ( r.flags & 4 ) != 0;
			sh->m_varyingMask = r.flags >> 8;
			sh->m_hash = r.mslHash;
			sh->m_msl.swap( cached.msl );
			fromCache = true;
			s_cacheHits++;
			// -mtl_xlatcache_verify (tests): translate it anyway and compare with what the cache gave.
			static const bool s_bVerify = CommandLine()->FindParm( "-mtl_xlatcache_verify" ) != 0;
			if ( s_bVerify )
			{
				CMtlShader t;
				t.m_bVertex = vertex;
				t.m_name = sh->m_name;
				t.m_label = sh->m_label;
				t.m_centroidMask = sh->m_centroidMask;
				t.m_shadowSamplerMask = sh->m_shadowSamplerMask;
				t.m_familyInfo = sh->m_familyInfo;
				uint64 tv = PhaseNowUs();
				const bool ok = MtlTranslateText( &t, tokens, &tv );
				const bool same = ok && t.m_hash == sh->m_hash && t.m_highWater == sh->m_highWater && t.m_highWaterBone == sh->m_highWaterBone &&
					t.m_samplerMask == sh->m_samplerMask && t.m_samplerTypes == sh->m_samplerTypes && t.m_fragDataMask == sh->m_fragDataMask &&
					t.m_attribMask == sh->m_attribMask && !memcmp( t.m_attribMap, sh->m_attribMap, sizeof( t.m_attribMap ) ) &&
					t.m_bWritesDepth == sh->m_bWritesDepth && t.m_bUsesClip == sh->m_bUsesClip && t.m_varyingMask == sh->m_varyingMask && t.m_msl == sh->m_msl;
				static std::atomic<uint> s_verified{ 0 }, s_mismatches{ 0 };
				if ( !same )
				{
					s_mismatches++;
					Warning( "tometal: translation cache MISMATCH for %s %s\n", sh->m_name.c_str(), sh->m_label.c_str() );
				}
				if ( ++s_verified % 1000 == 0 )
					MtlLog( "translation cache verify: %u hits checked, %u mismatches\n", s_verified.load(), s_mismatches.load() );
			}
		}
		else
			s_cacheMisses++;
	}

	if ( !fromCache )
	{
		if ( !MtlTranslateText( sh, tokens, &tPhase ) )
		{
			sh->m_bXlatFailed = true;
			std::vector<uint32>().swap( sh->m_tokens );
			return;
		}

		// -mtl_dump_shaders records from the first shader on (startup preload runs before cfgs execute).
		if ( dumping )
			DumpShader( sh );
		{ const uint64 t = PhaseNowUs(); s_phaseUs[2] += t - tPhase; tPhase = t; }
	}
	// The GLSL and MSL (about 25 KB a shader, thousands of shaders) are only needed to make the shader: the metadata is
	// parsed, the hash taken, dumps are written; a compile started now takes the MSL.
	g_mtlShaderTextBytes += (int64)sh->m_glsl.capacity();
	std::string().swap( sh->m_glsl );
	FinishShader( sh, fromCache );
	s_phaseUs[3] += PhaseNowUs() - tPhase;

	const uint n = ++s_phaseShaders;
	if ( n % 1000 == 0 )
		MtlLog( "%u shaders translated (%u compiled; %u from the translation cache): translate %.0f ms, rewrite %.0f ms, dump %.0f ms, finish %.0f ms (summed over threads)\n",
			n, dev->m_shadersCompiled.load(), s_cacheHits.load(),
			s_phaseUs[0] / 1000.0, s_phaseUs[1] / 1000.0, s_phaseUs[2] / 1000.0, s_phaseUs[3] / 1000.0 );
}

// The shader ready to compile: now if something wants it already, else once something does.
static void FinishShader( CMtlShader *sh, bool fromCache )
{
	std::string msl;
	msl.swap( sh->m_msl );
	if ( msl.empty() )
	{
		Warning( "tometal: no MSL for %s %s\n", sh->m_name.c_str(), sh->m_label.c_str() );
		sh->m_bXlatFailed = true;
		std::vector<uint32>().swap( sh->m_tokens );
		return;
	}
	g_mtlShaderTokensHeld += (int64)( sh->m_tokens.capacity() * sizeof( uint32 ) );
	sh->m_compileGroup = dispatch_group_create();
	dispatch_group_enter( sh->m_compileGroup );		// left by the compile, or by the release of a shader never compiled
	if ( MtlTryCompile( sh, kMtlCompileReady ) )
		MtlStartCompile( sh, msl, fromCache );
	g_mtlShaderTextBytes += (int64)msl.capacity();
}

static void MtlRememberTranslation( const CMtlShader *sh, const std::string &msl )
{
	MtlXlatRecord r;
	memset( &r, 0, sizeof( r ) );
	r.key = sh->m_xlatKey;
	r.check = sh->m_xlatCheck;
	r.mslHash = sh->m_hash;
	r.mslLen = (uint32)msl.size();
	r.flags = ( sh->m_bVertex ? 1 : 0 ) | ( sh->m_bWritesDepth ? 2 : 0 ) | ( sh->m_bUsesClip ? 4 : 0 ) | sh->m_varyingMask << 8;
	r.highWater = sh->m_highWater;
	r.highWaterBone = sh->m_highWaterBone;
	r.samplerMask = sh->m_samplerMask;
	r.samplerTypes = sh->m_samplerTypes;
	r.fragDataMask = sh->m_fragDataMask;
	r.attribMask = sh->m_attribMask;
	memcpy( r.attribMap, sh->m_attribMap, sizeof( r.attribMap ) );
	MtlShaderCacheStore( r, msl );
}

// The compile on the Metal compiler service (Metal keeps its own on-disk cache of these), from msl, or else from the
// translation cache or the tokens translated again (in the background); pipelines wait for it if they need the
// function first. The translation cache keeps it unless it came from there.
static void MtlStartCompile( CMtlShader *sh, const std::string &msl, bool fromCache )
{
	CMtlDevice *dev = s_pool.dev;
	dev->m_shadersCompiled++;
	CMtlShader *shp = sh;
	dispatch_group_t group = sh->m_compileGroup;
	std::string text = msl;
	dispatch_async( dispatch_get_global_queue( QOS_CLASS_USER_INITIATED, 0 ), ^
	{
		@autoreleasepool
		{
			std::string source = text;
			bool cached = fromCache;
			MtlXlatEntry entry;
			if ( source.empty() && shp->m_bCacheable && MtlShaderCacheFind( shp->m_xlatKey, shp->m_xlatCheck, &entry ) && entry.rec.mslLen )
			{
				source.swap( entry.msl );
				cached = true;
			}
			if ( source.empty() )
			{
				CMtlShader t;
				t.m_bVertex = shp->m_bVertex;
				t.m_name = shp->m_name;
				t.m_label = shp->m_label;
				t.m_centroidMask = shp->m_centroidMask;
				t.m_shadowSamplerMask = shp->m_shadowSamplerMask;
				t.m_familyInfo = shp->m_familyInfo;
				uint64 tPhase = PhaseNowUs();
				if ( MtlTranslateText( &t, shp->m_tokens.data(), &tPhase ) )
					source.swap( t.m_msl );
			}
			g_mtlShaderTokensHeld -= (int64)( shp->m_tokens.capacity() * sizeof( uint32 ) );
			std::vector<uint32>().swap( shp->m_tokens );
			if ( source.empty() )
			{
				shp->m_bCompileFailed = true;
				dispatch_group_leave( group );
				return;
			}
			if ( !cached && shp->m_bCacheable )
				MtlRememberTranslation( shp, source );
			MTLCompileOptions *opts = [MTLCompileOptions new];
			opts.preserveInvariance = YES;
			// -mtl_safe_math: IEEE math instead of Metal's default fast math (for parity experiments).
			static const bool s_bSafeMath = CommandLine()->FindParm( "-mtl_safe_math" ) != 0;
			if ( s_bSafeMath )
				opts.fastMathEnabled = NO;
			if ( !dev->m_bProgrammableBlend )
				opts.preprocessorMacros = @{ @"TOGL_FBFETCH" : @0 };
			[dev->m_device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()] options:opts completionHandler:^( id<MTLLibrary> lib, NSError *err )
			{
				if ( !lib )
				{
					shp->m_bCompileFailed = true;
					Warning( "tometal: MSL compile failed for %s %s:\n%s\n", shp->m_name.c_str(), shp->m_label.c_str(), [[err localizedDescription] UTF8String] );
				}
				else
				{
					shp->m_library = lib;
					if ( shp->m_bVertex )
						shp->m_fn = [lib newFunctionWithName:@"togl_main"];
				}
				dispatch_group_leave( group );
			}];
		}
	} );
}

void MtlWantShader( CMtlShader *sh )
{
	if ( MtlTryCompile( sh, kMtlCompileWanted ) )
		MtlStartCompile( sh, std::string(), false );
}

static std::atomic<uint64> s_shaderWaitUs{ 0 };

bool MtlCompileShader( CMtlDevice *dev, CMtlShader *shader )
{
	MtlShaderReady( shader );
	if ( shader->m_bXlatFailed )
		return false;
	MtlWantShader( shader );
	if ( shader->m_compileGroup && dispatch_group_wait( shader->m_compileGroup, DISPATCH_TIME_NOW ) != 0 )
	{
		const double t0 = Plat_FloatTime();
		dispatch_group_wait( shader->m_compileGroup, DISPATCH_TIME_FOREVER );
		s_shaderWaitUs += (uint64)( ( Plat_FloatTime() - t0 ) * 1e6 );
	}
	return shader->m_library != nil;
}

bool MtlShaderCompileDone( CMtlShader *shader )
{
	if ( shader->m_xlatState.load( std::memory_order_acquire ) != kMtlXlatDone )
		return false;
	if ( !shader->m_compileGroup )
		return true;
	return ( shader->m_compileState.load( std::memory_order_acquire ) & kMtlCompileStarted ) &&
		dispatch_group_wait( shader->m_compileGroup, DISPATCH_TIME_NOW ) == 0;
}

uint64 MtlTakeShaderWaitUs()
{
	return s_shaderWaitUs.exchange( 0 );
}

// A family bool register's value for combo values (by MtlFamilyInfo::combos index); false when it reads a combo known
// is false for (known: nullptr for all).
static bool MtlFamilyBoolValue( const MtlFamilyInfo *info, const MtlFamilyBool &b, const int *values, const bool *known, bool *value )
{
	int stack[32];
	int n = 0;
	const int16 *p = info->boolcode + b.first;
	for ( uint i = 0; i < b.len; i++, p += 2 )
	{
		const int op = p[0], arg = p[1];
		if ( op == 1 )
		{
			if ( ( known && !known[arg] ) || n == ARRAYSIZE( stack ) )
				return false;
			stack[n++] = values[arg];
			continue;
		}
		if ( op == 2 )
		{
			if ( n == ARRAYSIZE( stack ) )
				return false;
			stack[n++] = arg;
			continue;
		}
		if ( op == 3 || op == 16 )
		{
			if ( n < 1 )
				return false;
			stack[n - 1] = op == 3 ? !stack[n - 1] : -stack[n - 1];
			continue;
		}
		if ( op == 12 )
		{
			if ( n < 3 )
				return false;
			stack[n - 3] = stack[n - 3] ? stack[n - 2] : stack[n - 1];
			n -= 2;
			continue;
		}
		if ( n < 2 )
			return false;
		const int l = stack[n - 2], r = stack[n - 1];
		int v;
		switch ( op )
		{
		case 4: v = l && r; break;
		case 5: v = l || r; break;
		case 6: v = l == r; break;
		case 7: v = l != r; break;
		case 8: v = l < r; break;
		case 9: v = l > r; break;
		case 10: v = l <= r; break;
		case 11: v = l >= r; break;
		case 13: v = l + r; break;
		case 14: v = l - r; break;
		case 15: v = l * r; break;
		default: return false;
		}
		stack[n - 2] = v;
		n--;
	}
	if ( n != 1 )
		return false;
	*value = stack[0] != 0;
	return true;
}

// A family program's variant (from 1) as function constants: its FAMILY_SPECIALIZE combos' elements of g_FamilyCombo
// (32 + element), and the bool (64 + n) and int registers (80 + n) the family derives from them (glsltomsl.cpp).
static void MtlFamilyVariantConstants( const MtlFamilyInfo *info, uint variant, MTLFunctionConstantValues *cv )
{
	const uint8 *row = info->variants + ( variant - 1 ) * info->specCombos;
	int values[64] = {};
	bool known[64] = {};
	for ( uint i = 0; i < info->numCombos && i < ARRAYSIZE( values ); i++ )
	{
		const MtlFamilyCombo &c = info->combos[i];
		if ( c.spec < 0 )
			continue;
		const int value = row[c.spec];
		values[i] = value;
		known[i] = true;
		const float f = (float)value;
		[cv setConstantValue:&f type:MTLDataTypeFloat atIndex:32 + c.slot];
		if ( c.intReg >= 0 )
			[cv setConstantValue:&value type:MTLDataTypeInt atIndex:80 + c.intReg];
	}
	for ( uint i = 0; i < info->numBools; i++ )
	{
		bool b;
		if ( info->numCombos <= ARRAYSIZE( values ) && MtlFamilyBoolValue( info, info->bools[i], values, known, &b ) )
			[cv setConstantValue:&b type:MTLDataTypeBool atIndex:64 + info->bools[i].reg];
	}
}

// A family member's combos, bools and ints as function constants: its draws' own pipelines run the program
// specialised to its combo, as its own shader would.
static void MtlFamilyOwnConstants( const MtlFamilyInfo *info, const MtlFamilyValues &v, MTLFunctionConstantValues *cv )
{
	for ( uint i = 0; i < info->numCombos; i++ )
	{
		const int slot = info->combos[i].slot;
		if ( slot >= 0 )
			[cv setConstantValue:&v.consts[slot / 4][slot % 4] type:MTLDataTypeFloat atIndex:32 + slot];
	}
	for ( uint n = 0; n < 16; n++ )
	{
		if ( ( v.boolMask >> n ) & 1 )
		{
			const bool b = ( v.bools >> n ) & 1;
			[cv setConstantValue:&b type:MTLDataTypeBool atIndex:64 + n];
		}
		if ( ( v.intMask >> n ) & 1 )
		{
			const int value = v.ints[n];
			[cv setConstantValue:&value type:MTLDataTypeInt atIndex:80 + n];
		}
	}
}

static std::mutex s_fnMutex;

uint16 MtlFamilyOwnId( CMtlShader *program, const MtlFamilyValues &v )
{
	std::lock_guard<std::mutex> lock( s_fnMutex );
	if ( program->m_ownValues.size() >= 0x7FFF )
		return 0;
	program->m_ownValues.push_back( v );
	return (uint16)program->m_ownValues.size();
}

// The pixel shader's function for an output mode (tometal/DESIGN.md): opaque, alpha test, or blend reading the colour
// targets in dstMask; for a family program, of a variant or a member's own specialisation (0: none), without the
// varyings in absent (the vertex function's outputs lack them). Made from the library once each (on any thread).
static id<MTLFunction> FragmentFunction( CMtlShader *ps, uint mode, uint dstMask, uint variant, uint own, uint32 absent )
{
	const uint slot = mode == kMtlModeBlend ? 2 + dstMask : mode;
	if ( !ps->m_familyInfo || ( !own && variant > ps->m_familyInfo->numVariants ) )
		variant = 0;
	const bool varies = ps->m_familyInfo && ( own || variant || absent );
	const uint64 fnKey = (uint64)absent << 32 | ( own ? ( 0x10000u | own ) : variant ) << 8 | slot;
	MtlFamilyValues ownValues;
	{
		std::lock_guard<std::mutex> lock( s_fnMutex );
		if ( !ps->m_library )
			return nil;
		if ( !varies && ps->m_fnModes[slot] )
			return ps->m_fnModes[slot];
		auto it = varies ? ps->m_fnVariants.find( fnKey ) : ps->m_fnVariants.end();
		if ( it != ps->m_fnVariants.end() )
			return it->second;
		if ( own )
		{
			if ( own > ps->m_ownValues.size() )
				return nil;
			ownValues = ps->m_ownValues[own - 1];
		}
	}
	MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
	const uint32 m = mode;
	[cv setConstantValue:&m type:MTLDataTypeUInt atIndex:0];
	for ( uint i = 0; i < 4; i++ )
	{
		const bool reads = ( dstMask >> i ) & 1;
		[cv setConstantValue:&reads type:MTLDataTypeBool atIndex:1 + i];
	}
	if ( own )
		MtlFamilyOwnConstants( ps->m_familyInfo, ownValues, cv );
	else if ( variant )
		MtlFamilyVariantConstants( ps->m_familyInfo, variant, cv );
	for ( uint32 m = absent; m; m &= m - 1 )
	{
		const bool reads = false;
		[cv setConstantValue:&reads type:MTLDataTypeBool atIndex:96 + __builtin_ctz( m )];
	}
	NSError *err = nil;
	id<MTLFunction> fn = [ps->m_library newFunctionWithName:@"togl_main" constantValues:cv error:&err];
	if ( !fn )
		Warning( "tometal: fragment function %s: %s\n", ps->m_name.c_str(), [[err localizedDescription] UTF8String] );
	std::lock_guard<std::mutex> lock( s_fnMutex );
	if ( varies )
		return ps->m_fnVariants.emplace( fnKey, fn ).first->second;
	if ( !ps->m_fnModes[slot] )
		ps->m_fnModes[slot] = fn;
	return ps->m_fnModes[slot];
}

// The vertex shader's function for a vertex input layout (tometal/DESIGN.md): its attributes and strides as function
// constants, or (layout 0) none, so it reads them from MtlVSState at the draw. Made once per layout (on any thread).
static id<MTLFunction> VertexFunction( CMtlDevice *dev, CMtlShader *vs, uint32 layoutId )
{
	{
		std::lock_guard<std::mutex> lock( s_fnMutex );
		auto it = vs->m_fnLayouts.find( layoutId );
		if ( it != vs->m_fnLayouts.end() || !vs->m_library )
			return it != vs->m_fnLayouts.end() ? it->second : nil;
	}
	MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
	MtlVertexLayout layout;
	if ( layoutId && dev->VertexLayout( layoutId, &layout ) )
	{
		for ( uint i = 0; i < 16; i++ )
			[cv setConstantValue:&layout.attr[i] type:MTLDataTypeUInt atIndex:8 + i];
		for ( uint i = 0; i < 5; i++ )
			[cv setConstantValue:&layout.stride[i] type:MTLDataTypeUInt atIndex:24 + i];
	}
	NSError *err = nil;
	id<MTLFunction> fn = [vs->m_library newFunctionWithName:@"togl_main" constantValues:cv error:&err];
	if ( !fn )
		Warning( "tometal: vertex function %s: %s\n", vs->m_name.c_str(), [[err localizedDescription] UTF8String] );
	std::lock_guard<std::mutex> lock( s_fnMutex );
	return vs->m_fnLayouts.emplace( layoutId, fn ).first->second;
}

// On the render thread: its own map, so a draw takes no lock for a layout it has seen.
uint32 CMtlDevice::VertexLayoutId( const MtlVertexLayout &layout )
{
	auto it = m_layoutIds.find( layout );
	if ( it != m_layoutIds.end() )
		return it->second;
	std::lock_guard<std::mutex> lock( m_pipelineMutex );
	m_layouts.push_back( layout );
	return m_layoutIds[layout] = (uint32)m_layouts.size();
}

bool CMtlDevice::VertexLayout( uint32 id, MtlVertexLayout *layout )
{
	std::lock_guard<std::mutex> lock( m_pipelineMutex );
	if ( !id || id > m_layouts.size() )
		return false;
	*layout = m_layouts[id - 1];
	return true;
}

static MTLColorWriteMask MtlWriteMask( uint8 m )
{
	return ( ( m & D3DCOLORWRITEENABLE_RED ) ? MTLColorWriteMaskRed : 0 ) | ( ( m & D3DCOLORWRITEENABLE_GREEN ) ? MTLColorWriteMaskGreen : 0 ) |
		( ( m & D3DCOLORWRITEENABLE_BLUE ) ? MTLColorWriteMaskBlue : 0 ) | ( ( m & D3DCOLORWRITEENABLE_ALPHA ) ? MTLColorWriteMaskAlpha : 0 );
}

// glDrawBuffers lists only the outputs the pixel shader writes: the other colour targets keep their contents.
static bool MtlWritesTarget( const CMtlShader *ps, int i )
{
	return ( ps->m_fragDataMask & ( 1u << i ) ) || ( !ps->m_fragDataMask && i == 0 );
}

// A draw's colour targets: those its pixel shader writes, and of a family member's draw those its combo's own shader
// writes (the program writes every output any combo has).
static bool MtlDrawWritesTarget( const MtlPipelineKey &k, const CMtlShader *ps, int i )
{
	return MtlWritesTarget( ps, i ) && ( !( k.outputs & 0x10 ) || ( ( k.outputs >> i ) & 1 ) );
}

static MTLRenderPipelineDescriptor *PipelineDescriptor( CMtlDevice *dev, const MtlPipelineKey &k, CMtlShader *vs, CMtlShader *ps )
{
	// Blend mode without blend factors is the general pipeline (GeneralKey): it blends in the shader.
	const bool programmable = k.mode == kMtlModeBlend && !k.srcBlend && dev->m_bProgrammableBlend;
	uint dstMask = 0;
	for ( int i = 0; i < 4; i++ )
		if ( programmable && k.colorFormats[i] && MtlWritesTarget( ps, i ) )
			dstMask |= 1u << i;
	// Without programmable blending a blend draw blends fixed-function and keeps the alpha test of the alpha test mode.
	const uint fnMode = ( k.mode == kMtlModeBlend && !programmable ) ? (uint)kMtlModeAlphaTest : k.mode;
	MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
	desc.vertexFunction = VertexFunction( dev, vs, k.layout );
	desc.fragmentFunction = FragmentFunction( ps, fnMode, dstMask, k.variant, k.own, ps->m_bFamily ? ps->m_varyingMask & ~vs->m_varyingMask : 0 );
	for ( int i = 0; i < 4; i++ )
	{
		if ( !k.colorFormats[i] )
			continue;
		MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
		ca.pixelFormat = (MTLPixelFormat)k.colorFormats[i];
		const uint8 mask = i == 0 ? k.writeMask : (uint8)( ( k.writeMasks123 >> ( 4 * ( i - 1 ) ) ) & 0xF );
		ca.writeMask = !MtlDrawWritesTarget( k, ps, i ) ? MTLColorWriteMaskNone : programmable ? MTLColorWriteMaskAll : MtlWriteMask( mask );
		if ( k.mode == kMtlModeBlend && !programmable )
		{
			// A target without alpha in GL (GL_RGB8 for X8R8G8B8 and R8G8B8) blends with a destination alpha of 1,
			// as D3D9 does for its X8 formats; the Metal texture behind it is BGRA8 and keeps whatever was written.
			const bool rgbOnly = ( k.rgbOnly >> i ) & 1;
			ca.blendingEnabled = YES;
			ca.sourceRGBBlendFactor = ca.sourceAlphaBlendFactor = MtlBlendFactor( k.srcBlend, rgbOnly );
			ca.destinationRGBBlendFactor = ca.destinationAlphaBlendFactor = MtlBlendFactor( k.dstBlend, rgbOnly );
			ca.rgbBlendOperation = ca.alphaBlendOperation = MtlBlendOp( k.blendOp );
		}
	}
	desc.depthAttachmentPixelFormat = (MTLPixelFormat)k.depthFormat;
	desc.stencilAttachmentPixelFormat = (MTLPixelFormat)k.stencilFormat;
	desc.rasterSampleCount = k.samples;
	desc.alphaToCoverageEnabled = k.alphaToCoverage ? YES : NO;
	return desc;
}

static std::atomic<uint64> s_pipelineBuildUs{ 0 };		// pipelines built by draws in the frame (the hitch line)
static std::atomic<uint> s_pipelineBuilds{ 0 };
static std::atomic<uint64> s_pipelineWaitUs{ 0 };		// draws waiting for an ahead build in flight
static std::atomic<uint> s_pipelineWaits{ 0 };

void MtlCountPipelineWait( uint64 us )
{
	s_pipelineWaitUs += us;
	s_pipelineWaits += us > 0;
}

uint64 MtlTakePipelineWaitUs( uint *pCount )
{
	*pCount = s_pipelineWaits.exchange( 0 );
	return s_pipelineWaitUs.exchange( 0 );
}

uint64 MtlTakePipelineBuildUs( uint *pCount )
{
	*pCount = s_pipelineBuilds.exchange( 0 );
	return s_pipelineBuildUs.exchange( 0 );
}

static std::string MtlPairName( const CMtlShader *vs, const CMtlShader *ps )
{
	return vs->m_name + " " + vs->m_label + " + " + ps->m_name + " " + ps->m_label;
}

// A destroyed shader's pipelines can never be looked up again (keys hold serials): drop them at the next
// command buffer, as ToGL drops a destroyed program's linked pairs.
void CMtlDevice::ForgetShader( const CMtlShader *sh )
{
	std::lock_guard<std::mutex> lock( m_pipelineMutex );
	m_deadShaders.push_back( sh->m_serial );
}

void CMtlDevice::PurgeDeadShaderPipelines()
{
	std::vector<CMtlShader *> drop;
	{
		std::lock_guard<std::mutex> lock( m_pipelineMutex );
		if ( m_deadShaders.empty() )
			return;
		std::sort( m_deadShaders.begin(), m_deadShaders.end() );
		auto dead = [this]( uint64 serial ) { return std::binary_search( m_deadShaders.begin(), m_deadShaders.end(), serial ); };
		for ( auto it = m_pipelines.begin(); it != m_pipelines.end(); )
		{
			if ( !it->second.building && ( dead( it->first.vs ) || dead( it->first.ps ) ) )
				it = m_pipelines.erase( it );
			else
				++it;
		}
		for ( auto it = m_backPairs.begin(); it != m_backPairs.end(); )
		{
			if ( dead( it->first->m_serial ) || dead( it->second->m_serial ) )
			{
				drop.push_back( it->first );
				drop.push_back( it->second );
				it = m_backPairs.erase( it );
			}
			else
				++it;
		}
		m_deadShaders.clear();
	}
	for ( CMtlShader *sh : drop )
		MtlShaderDropRef( sh );
}

// The pipeline that draws a key until the key's own is built: the pair's general pipeline. It reads the vertex input at
// the draw, and on an Apple GPU it is blend mode without blend factors, which draws any draw of the pair (the blend
// state's values, with ONE/ZERO when blending is off, the write mask and the alpha test are draw-time data: MtlPSState).
MtlPipelineKey CMtlDevice::GeneralKey( const MtlPipelineKey &k ) const
{
	MtlPipelineKey g = k;
	g.layout = 0;
	g.outputs = 0;
	g.own = 0;
	if ( m_bProgrammableBlend )
	{
		g.mode = kMtlModeBlend;
		g.writeMask = g.srcBlend = g.dstBlend = g.blendOp = g.rgbOnly = 0;
		g.writeMasks123 = 0;
	}
	return g;
}

id<MTLRenderPipelineState> CMtlDevice::GetPipeline( const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps )
{
	std::unique_lock<std::mutex> lock( m_pipelineMutex );
	auto it = m_pipelines.find( key );
	// The pair's general pipeline of the draw's family variant, and the general pipeline of the program (variant 0).
	const MtlPipelineKey gk = GeneralKey( key );
	MtlPipelineKey base = gk;
	base.variant = 0;
	if ( it != m_pipelines.end() && !it->second.building && ( it->second.pso || key == base ) )
		return it->second.pso;
	if ( key == base )
		return FindOrBuildLocked( lock, key, vs, ps );
	// The draw's own pipeline (or its variant's general one) is not built (yet): a general pipeline draws it, the same
	// image, and the missing ones are built in the background.
	if ( it == m_pipelines.end() )
		QueueAheadLocked( key, vs, ps, true );
	if ( !( gk == key ) && !( gk == base ) && !m_pipelines.count( gk ) )
		QueueAheadLocked( gk, vs, ps, true );
	for ( const MtlPipelineKey *k : { &gk, (const MtlPipelineKey *)&base } )
	{
		auto g = *k == key ? m_pipelines.end() : m_pipelines.find( *k );
		if ( g != m_pipelines.end() && !g->second.building && g->second.pso )
		{
			m_statGeneralDraws++;
			m_statVariantFallbacks += key.variant && k == &base;
			return g->second.pso;
		}
	}
	auto g = m_pipelines.find( base );
	if ( g != m_pipelines.end() && !g->second.building )
		return FindOrBuildLocked( lock, key, vs, ps );		// the general pipeline failed
	m_statGeneralDraws++;
	m_statVariantFallbacks += key.variant != 0;
	return FindOrBuildLocked( lock, base, vs, ps );
}

// A pipeline the draw cannot do without: built, or waited for if its ahead build is on the compiler.
id<MTLRenderPipelineState> CMtlDevice::FindOrBuildLocked( std::unique_lock<std::mutex> &lock, const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps )
{
	auto it = m_pipelines.find( key );
	if ( it != m_pipelines.end() && it->second.building )
	{
		// Still queued: built here now rather than after the queue ahead of it.
		for ( std::deque<AheadBuild> *q : { &m_aheadQueue, &m_aheadLater } )
		{
			auto b = std::find_if( q->begin(), q->end(), [&]( const AheadBuild &a ) { return a.key == key; } );
			if ( b == q->end() )
				continue;
			CMtlShader *qvs = b->vs, *qps = b->ps;
			q->erase( b );
			lock.unlock();
			MtlShaderDropRef( qvs );
			MtlShaderDropRef( qps );
			return BuildForDraw( key, vs, ps );
		}
		// Its ahead build is on the compiler: wait for it (counted: a pipeline that was not ready for play).
		const double t0 = Plat_FloatTime();
		m_pipelineBuilt.wait( lock, [&] { auto f = m_pipelines.find( key ); return f == m_pipelines.end() || !f->second.building; } );
		MtlCountPipelineWait( (uint64)( ( Plat_FloatTime() - t0 ) * 1e6 ) + 1 );
		m_statPlayWaits++;
		it = m_pipelines.find( key );
	}
	if ( it != m_pipelines.end() )
		return it->second.pso;
	m_pipelines[key].building = true;
	lock.unlock();
	return BuildForDraw( key, vs, ps );
}

id<MTLRenderPipelineState> CMtlDevice::BuildForDraw( const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps )
{
	// Not built ahead: built here, the frame waits for it (counted and logged: a pair or mode the pair list lacks).
	const double t0 = Plat_FloatTime();
	id<MTLRenderPipelineState> pso = nil;
	NSError *err = nil;
	if ( MtlCompileShader( this, vs ) && MtlCompileShader( this, ps ) )
	{
		MTLRenderPipelineDescriptor *desc = PipelineDescriptor( this, key, vs, ps );
		if ( desc.vertexFunction && desc.fragmentFunction )
			pso = [m_device newRenderPipelineStateWithDescriptor:desc error:&err];
	}
	const double ms = ( Plat_FloatTime() - t0 ) * 1000.0;
	s_pipelineBuildUs += (uint64)( ms * 1000.0 );
	s_pipelineBuilds++;
	m_statPlayBuilds++;
	m_statPipelinesBuilt++;
	m_statPipelineMs += ms;
	m_statWorstPipelineMs = MAX( m_statWorstPipelineMs, ms );
	if ( !pso )
		Warning( "tometal: pipeline %s failed: %s\n", MtlPairName( vs, ps ).c_str(), err ? [[err localizedDescription] UTF8String] : "no function" );
	uint pairKeys = 0;
	{
		std::lock_guard<std::mutex> lock( m_pipelineMutex );
		PipelineEntry &e = m_pipelines[key];
		e.pso = pso;
		e.failed = pso == nil;
		e.building = false;
		m_pipelineBuilt.notify_all();
		for ( const auto &kv : m_pipelines )
			pairKeys += kv.first.vs == key.vs && kv.first.ps == key.ps && !( kv.first == key );
	}
	// pairKeys 0: the pair is not in the pair list; otherwise the list has it for other formats or sample counts.
	MtlLog( "pipeline built for a draw (not built ahead): %s, mode %u mask %x layout %u variant %u own %u, formats %u %u %u %u depth %u, %ux, %.1f ms; %u other keys of the pair\n",
		MtlPairName( vs, ps ).c_str(), key.mode, key.writeMask, key.layout, key.variant, key.own, key.colorFormats[0], key.colorFormats[1], key.colorFormats[2],
		key.colorFormats[3], key.depthFormat, key.samples, ms, pairKeys );
	return pso;
}

// ---- ahead builds ----

static const int kMtlAheadInFlight = 8;		// pipelines handed to the Metal compiler at once

static const int kMtlLaterInFlight = 2;		// background specializations at once (beside play)

void CMtlDevice::QueueAheadLocked( const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps, bool later, bool first )
{
	if ( m_stopAhead || m_pipelines.count( key ) )
		return;
	m_pipelines[key].building = true;		// a draw that needs it now waits for this build (or takes it over)
	MtlWantShader( vs );
	MtlWantShader( ps );
	vs->m_refs.fetch_add( 1, std::memory_order_relaxed );
	ps->m_refs.fetch_add( 1, std::memory_order_relaxed );
	std::deque<AheadBuild> &q = later ? m_aheadLater : m_aheadQueue;
	if ( first )
		q.push_front( { key, vs, ps, later } );
	else
		q.push_back( { key, vs, ps, later } );
	( later ? m_laterQueued : m_aheadQueued )++;
	// A family program's general pipeline that a row of the pair list names (built before play): its variants' general
	// pipelines too (tometal/DESIGN.md). Other format sets build a variant in the background at its first draw.
	if ( !later && !key.variant && ps->m_familyInfo && GeneralKey( key ) == key )
	{
		for ( uint v = 1; v <= ps->m_familyInfo->numVariants; v++ )
		{
			MtlPipelineKey vk = key;
			vk.variant = v;
			if ( m_pipelines.count( vk ) )
				continue;
			QueueAheadLocked( vk, vs, ps, later, false );
			m_variantKeys++;
		}
	}
	PumpAheadLocked();
}

// A key of the pair list: its general pipeline, before play. The draws' own pipelines need the vertex input layout,
// which only the draw gives.
void CMtlDevice::WarmKeyLocked( const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps )
{
	QueueAheadLocked( GeneralKey( key ), vs, ps, false );
}

void CMtlDevice::PumpAheadLocked()
{
	for ( ;; )
	{
		const bool now = m_aheadInFlight < kMtlAheadInFlight && !m_aheadQueue.empty();
		const bool later = !now && m_aheadQueue.empty() && m_laterInFlight < kMtlLaterInFlight && !m_aheadLater.empty();
		if ( !now && !later )
			break;
		std::deque<AheadBuild> &q = now ? m_aheadQueue : m_aheadLater;
		const AheadBuild b = q.front();
		q.pop_front();
		( now ? m_aheadInFlight : m_laterInFlight )++;
		dispatch_group_enter( m_aheadGroup );
		CMtlDevice *dev = this;
		dispatch_async( dispatch_get_global_queue( now ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0 ), ^{
			@autoreleasepool
			{
				const double t0 = Plat_FloatTime();
				auto finish = [dev, b, t0]( id<MTLRenderPipelineState> pso, NSError *err )
				{
					if ( !pso )
						Warning( "tometal: pipeline %s (mode %u, formats %u %u %u %u depth %u, %ux%s) failed: %s\n", MtlPairName( b.vs, b.ps ).c_str(),
							b.key.mode, b.key.colorFormats[0], b.key.colorFormats[1], b.key.colorFormats[2], b.key.colorFormats[3], b.key.depthFormat,
							b.key.samples, b.later ? ", in the background" : "", err ? [[err localizedDescription] UTF8String] : "no function" );
					{
						std::lock_guard<std::mutex> lock( dev->m_pipelineMutex );
						auto it = dev->m_pipelines.find( b.key );
						if ( it != dev->m_pipelines.end() )
						{
							it->second.pso = pso;
							it->second.failed = pso == nil;
							it->second.building = false;
						}
						( pso ? dev->m_aheadBuilt : dev->m_aheadFailed )++;
						dev->m_laterBuilt += b.later && pso;
						dev->m_aheadMs += ( Plat_FloatTime() - t0 ) * 1000.0;
						( b.later ? dev->m_laterInFlight : dev->m_aheadInFlight )--;
						dev->PumpAheadLocked();
						dev->m_pipelineBuilt.notify_all();
					}
					MtlShaderDropRef( b.vs );
					MtlShaderDropRef( b.ps );
					dispatch_group_leave( dev->m_aheadGroup );
				};
				bool stop;
				{
					std::lock_guard<std::mutex> lock( dev->m_pipelineMutex );
					stop = dev->m_stopAhead;
				}
				MTLRenderPipelineDescriptor *desc = !stop && MtlCompileShader( dev, b.vs ) && MtlCompileShader( dev, b.ps ) ?
					PipelineDescriptor( dev, b.key, b.vs, b.ps ) : nil;
				if ( !desc || !desc.vertexFunction || !desc.fragmentFunction )
				{
					finish( nil, nil );
					return;
				}
				[dev->m_device newRenderPipelineStateWithDescriptor:desc completionHandler:^( id<MTLRenderPipelineState> pso, NSError *err ) { finish( pso, err ); }];
			}
		} );
	}
}

// ------------------------------------------------------------------------------------------------
// The game's write path, and the launcher's Metal start mark
// ------------------------------------------------------------------------------------------------

// <game write directory>/<file> (where config.cfg and screenshots go).
static bool ModWritePath( const char *file, char *out, int len )
{
	char paths[MAX_PATH * 8];
	if ( !g_pFullFileSystem || !g_pFullFileSystem->GetSearchPath( "DEFAULT_WRITE_PATH", false, paths, sizeof( paths ) ) )
		return false;
	for ( char *p = paths; *p; )
	{
		char *semi = strchr( p, ';' );
		if ( semi )
			*semi = 0;
		const size_t n = strlen( p );
		if ( n && ( p[n - 1] == '/' || p[n - 1] == '\\' ) )		// a directory, not a VPK
		{
			V_snprintf( out, len, "%s%s", p, file );
			return true;
		}
		if ( !semi )
			break;
		p = semi + 1;
	}
	return false;
}

// The launcher marks a Metal start with cfg/renderer_mac.pending and falls back to OpenGL if the mark is
// still there at the next start (launcher.cpp, MacRendererModule). Its path is the value of the launcher's
// -macrenderer_metal. Once the device is up the mark says so (a normal quit before the first frame then
// clears it: MacRendererCleanExit); it is removed once a frame has been presented.
static const char *MtlRendererMark()
{
	const char *path = CommandLine()->ParmValue( "-macrenderer_metal", "" );
	return path[0] == '/' ? path : nullptr;
}

void MtlRendererDeviceReady()
{
	if ( const char *path = MtlRendererMark() )
	{
		if ( FILE *f = fopen( path, "a" ) )
		{
			fputs( "device\n", f );
			fclose( f );
		}
	}
}

void MtlRendererStarted()
{
	// -mtl_test_keepstartmark: tests only, leaves the mark as a start that has not presented yet would.
	if ( CommandLine()->FindParm( "-mtl_test_keepstartmark" ) )
		return;
	if ( const char *path = MtlRendererMark() )
		unlink( path );
}

void CMtlDevice::InitPipelineCache()
{
	m_aheadGroup = dispatch_group_create();
	m_bProgrammableBlend = MtlGpu().apple && !CommandLine()->FindParm( "-mtl_noprogrammableblend" );

	// The translation cache and workers.
	MtlShaderCacheInit( this );
}

// A row of shaderapi's shader-pair list (glbaseshaders_osx.cfg, glshaders.cfg): its pipelines are built ahead, for the
// attachment formats and the kind of draw of the row's recorded draw state (ToGL's ShaderPreloadDrawState, GL values in
// hex: mode, colour formats 0-3, depth format, samples, attribute mask, colour mask, blend src, dst, equation, depth func,
// depth write, stencil, alpha func, sRGB write, ...). A row without one (older lists) is built for the backbuffer's
// formats, opaque.
static uint32 MtlFormatFromGL( uint gl, bool srgb )
{
	switch ( gl )
	{
		case 0:			return (uint32)MTLPixelFormatInvalid;
		case 0x8058:	// GL_RGBA8
		case 0x8C43:	// GL_SRGB8_ALPHA8
		case 0x8051:	// GL_RGB8
		case 0x8C41:	// GL_SRGB8
			return (uint32)( srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm );
		case 0x881A:	return (uint32)MTLPixelFormatRGBA16Float;
		case 0x822D:	return (uint32)MTLPixelFormatR16Float;
		case 0x822F:	return (uint32)MTLPixelFormatRG16Float;
		case 0x822E:	return (uint32)MTLPixelFormatR32Float;
		case 0x8230:	return (uint32)MTLPixelFormatRG32Float;
		case 0x8814:	return (uint32)MTLPixelFormatRGBA32Float;
		case 0x8059:	return (uint32)MTLPixelFormatRGB10A2Unorm;
		case 0x88F0:	return (uint32)MTLPixelFormatDepth32Float_Stencil8;		// GL_DEPTH24_STENCIL8
		case 0x81A5:	return (uint32)MTLPixelFormatDepth16Unorm;				// GL_DEPTH_COMPONENT16
		default:		return ~0u;
	}
}

// ToGL's D3D9 -> GL blend factor and equation (D3DBlendFactorToGL, D3DBlendOperationToGL) backwards; 0: none.
static uint8 MtlD3DBlendFromGL( uint gl )
{
	switch ( gl )
	{
		case 0:			return D3DBLEND_ZERO;
		case 1:			return D3DBLEND_ONE;
		case 0x300:		return D3DBLEND_SRCCOLOR;
		case 0x301:		return D3DBLEND_INVSRCCOLOR;
		case 0x302:		return D3DBLEND_SRCALPHA;
		case 0x303:		return D3DBLEND_INVSRCALPHA;
		case 0x304:		return D3DBLEND_DESTALPHA;
		case 0x305:		return D3DBLEND_INVDESTALPHA;
		case 0x306:		return D3DBLEND_DESTCOLOR;
		case 0x307:		return D3DBLEND_INVDESTCOLOR;
		case 0x308:		return D3DBLEND_SRCALPHASAT;
		default:		return 0;
	}
}

static uint8 MtlD3DBlendOpFromGL( uint gl )
{
	switch ( gl )
	{
		case 0x8006:	return D3DBLENDOP_ADD;
		case 0x800A:	return D3DBLENDOP_SUBTRACT;
		case 0x800B:	return D3DBLENDOP_REVSUBTRACT;
		case 0x8007:	return D3DBLENDOP_MIN;
		case 0x8008:	return D3DBLENDOP_MAX;
		default:		return 0;
	}
}

static bool MtlBackbufferFormats( const MtlPipelineKey &k )
{
	return ( k.colorFormats[0] == MTLPixelFormatBGRA8Unorm_sRGB || k.colorFormats[0] == MTLPixelFormatBGRA8Unorm ) &&
		!k.colorFormats[1] && k.depthFormat == MTLPixelFormatDepth32Float_Stencil8;
}

void CMtlDevice::WarmPair( CMtlShader *vs, CMtlShader *ps, const char *drawState )
{
	MtlPipelineKey key;
	memset( &key, 0, sizeof( key ) );
	key.vs = MtlShaderKeyId( vs );
	key.ps = MtlShaderKeyId( ps );
	key.samples = 1;
	uint f[18] = {};
	int n = 0;
	for ( const char *p = drawState ? drawState : ""; n < 18 && *p; )
	{
		char *end;
		const unsigned long v = strtoul( p, &end, 16 );
		if ( end == p )
			break;
		f[n++] = (uint)v;
		p = end;
	}
	if ( n == 18 )
	{
		const bool srgb = f[16] != 0;
		for ( int i = 0; i < 4; i++ )
			key.colorFormats[i] = MtlFormatFromGL( f[1 + i], srgb );
		key.depthFormat = MtlFormatFromGL( f[5], false );
		for ( uint32 fmt : key.colorFormats )
			if ( fmt == ~0u )
				return;
		if ( key.depthFormat == ~0u )
			return;
		key.stencilFormat = key.depthFormat == MTLPixelFormatDepth32Float_Stencil8 ? key.depthFormat : 0;
		const bool blend = f[9] != 0;
		const bool alphaTest = f[15] != 0 && f[15] != 0x207;		// GL_ALWAYS
		key.mode = blend ? kMtlModeBlend : alphaTest ? kMtlModeAlphaTest : kMtlModeOpaque;
		key.writeMask = blend && m_bProgrammableBlend ? 0 : (uint8)( f[8] & 0xF );
		key.writeMasks123 = blend && m_bProgrammableBlend ? 0 : kMtlWriteMasks123All;
		if ( blend && !m_bProgrammableBlend )
		{
			// Fixed-function blending: the row's GL factors and equation as the draw's D3D9 ones (ToGL's mapping back).
			key.srcBlend = MtlD3DBlendFromGL( f[9] );
			key.dstBlend = MtlD3DBlendFromGL( f[10] );
			key.blendOp = MtlD3DBlendOpFromGL( f[11] );
			if ( !key.srcBlend || !key.dstBlend || !key.blendOp )
				return;
			for ( int i = 0; i < 4; i++ )
				if ( f[1 + i] == 0x8051 || f[1 + i] == 0x8C41 )		// GL_RGB8, GL_SRGB8: X8R8G8B8 targets (MtlRgbOnly)
					key.rgbOnly |= (uint8)( 1u << i );
		}
	}
	else
	{
		key.colorFormats[0] = (uint32)MTLPixelFormatBGRA8Unorm_sRGB;
		key.depthFormat = key.stencilFormat = (uint32)MTLPixelFormatDepth32Float_Stencil8;
		key.writeMask = 0xF;
		key.writeMasks123 = kMtlWriteMasks123All;
	}
	std::lock_guard<std::mutex> lock( m_pipelineMutex );
	WarmKeyLocked( key, vs, ps );
	MtlPipelineKey formats = GeneralKey( key );
	formats.vs = formats.ps = 0;
	// A fixed-function blend state is one draw's, not a format set to cross the family pairs with.
	if ( !formats.srcBlend && std::find( m_listFormats.begin(), m_listFormats.end(), formats ) == m_listFormats.end() )
		m_listFormats.push_back( formats );
	if ( vs->m_bFamily && ps->m_bFamily &&
		std::find( m_familyPairs.begin(), m_familyPairs.end(), std::make_pair( vs, ps ) ) == m_familyPairs.end() )
		m_familyPairs.push_back( { vs, ps } );
	if ( MtlBackbufferFormats( key ) )
	{
		// The backbuffer's formats: also at its sample count (and again at a new count, SetBackbufferSamples).
		if ( m_backSamples > 1 )
		{
			MtlPipelineKey msaa = key;
			msaa.samples = (uint8)m_backSamples;
			WarmKeyLocked( msaa, vs, ps );
		}
		vs->m_refs.fetch_add( 1, std::memory_order_relaxed );
		ps->m_refs.fetch_add( 1, std::memory_order_relaxed );
		m_backPairs.push_back( { vs, ps } );
		m_backKeys.push_back( key );
	}
}

// The backbuffer's sample count (device creation, Reset): the pairs listed for its formats are built at that count.
void CMtlDevice::SetBackbufferSamples( uint samples )
{
	std::lock_guard<std::mutex> lock( m_pipelineMutex );
	samples = MAX( 1u, samples );
	if ( samples == m_backSamples )
		return;
	m_backSamples = samples;
	if ( samples == 1 )
		return;
	for ( size_t i = 0; i < m_backPairs.size(); i++ )
	{
		MtlPipelineKey k = m_backKeys[i];
		k.samples = (uint8)samples;
		WarmKeyLocked( k, m_backPairs[i].first, m_backPairs[i].second );
	}
}

// A pair of family programs draws every combo of its two shaders, and the pair list names a family's combos at the
// formats its rows happened to record: the pair's general pipeline for each other format set of the list (and the
// backbuffer's at its sample count) is queued in the background, so a draw at formats no row of the pair names finds it
// built. The family programs are the device's (m_families), so the pairs hold no reference.
void CMtlDevice::CrossFamilyPairsLocked()
{
	for ( const auto &pair : m_familyPairs )
	{
		for ( const MtlPipelineKey &formats : m_listFormats )
		{
			MtlPipelineKey k = formats;
			k.vs = MtlShaderKeyId( pair.first );
			k.ps = MtlShaderKeyId( pair.second );
			for ( uint samples : { 1u, MtlBackbufferFormats( k ) ? m_backSamples : 1u } )
			{
				k.samples = (uint8)samples;
				if ( !m_pipelines.count( GeneralKey( k ) ) )
					QueueAheadLocked( GeneralKey( k ), pair.first, pair.second, true );
			}
		}
	}
}

// A pair a loaded material's state snapshot names (shaderapi, at the end of a map's loading), whose shaders are one
// program each: a family program, or a static combo of one combo, at least one a family. No row of the lists may name it
// (the intro effect's), and it draws every combo at any of the list's format sets: its general pipeline for each is
// queued first in the background (a draw without its own pipeline takes the general one; without the general one it
// builds).
void CMtlDevice::WarmProgramPair( CMtlShader *vs, CMtlShader *ps, bool vsOneCombo, bool psOneCombo )
{
	if ( !( vs->m_bFamily || ps->m_bFamily ) || !( vs->m_bFamily || vsOneCombo ) || !( ps->m_bFamily || psOneCombo ) )
		return;
	std::lock_guard<std::mutex> lock( m_pipelineMutex );
	if ( std::find( m_familyPairs.begin(), m_familyPairs.end(), std::make_pair( vs, ps ) ) != m_familyPairs.end() )
		return;		// a listed family pair: CrossFamilyPairsLocked
	for ( const MtlPipelineKey &formats : m_listFormats )
	{
		MtlPipelineKey k = formats;
		k.vs = MtlShaderKeyId( vs );
		k.ps = MtlShaderKeyId( ps );
		for ( uint samples : { 1u, MtlBackbufferFormats( k ) ? m_backSamples : 1u } )
		{
			k.samples = (uint8)samples;
			if ( !m_pipelines.count( GeneralKey( k ) ) )
			{
				QueueAheadLocked( GeneralKey( k ), vs, ps, true, true );
				m_programPairKeys++;
			}
		}
	}
}

// Before play (the end of a map's loading screen, through shaderapi): every pipeline queued for before play is built
// (the specializations go on in the background).
void CMtlDevice::WaitAheadBuilds( const char *why )
{
	const double t0 = Plat_FloatTime();
	std::unique_lock<std::mutex> lock( m_pipelineMutex );
	CrossFamilyPairsLocked();
	const uint queued = (uint)m_aheadQueue.size() + m_aheadInFlight;
	m_pipelineBuilt.wait( lock, [this] { return m_aheadQueue.empty() && !m_aheadInFlight; } );
	MtlLog( "pipelines ahead (%s): %u queued before play, %u queued in the background, %u for snapshot pairs (%zu left), %u family variants, "
		"%u built, %u failed, %u in all (%.0f ms compiling); waited %.0f ms for %u; %u built for draws so far\n",
		why, m_aheadQueued, m_laterQueued, m_programPairKeys, m_aheadLater.size() + m_laterInFlight, m_variantKeys, m_aheadBuilt, m_aheadFailed,
		(uint)m_pipelines.size(), m_aheadMs,
		( Plat_FloatTime() - t0 ) * 1000.0, queued, m_statPlayBuilds.load() );
}

void IDirect3DDevice9::WarmPipelines( IDirect3DVertexShader9 *vs, IDirect3DPixelShader9 *ps, const char *drawState )
{
	if ( m_mtl && vs && ps && vs->m_shader && ps->m_shader )
		m_mtl->WarmPair( vs->m_shader, ps->m_shader, drawState );
}

void IDirect3DDevice9::WarmProgramPair( IDirect3DVertexShader9 *vs, IDirect3DPixelShader9 *ps, bool vsOneCombo, bool psOneCombo )
{
	if ( m_mtl && vs && ps && vs->m_shader && ps->m_shader )
		m_mtl->WarmProgramPair( vs->m_shader, ps->m_shader, vsOneCombo, psOneCombo );
}

void IDirect3DDevice9::WaitPipelinesAhead( const char *pWhy )
{
	if ( m_mtl )
		m_mtl->WaitAheadBuilds( pWhy ? pWhy : "" );
}

id<MTLDepthStencilState> CMtlDevice::GetDepthStencil( const MtlDepthStencilKey &k )
{
	auto it = m_depthStencils.find( k );
	if ( it != m_depthStencils.end() )
		return it->second;
	MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
	d.depthCompareFunction = k.depthEnable ? ( (MTLCompareFunction[]){ MTLCompareFunctionAlways, MTLCompareFunctionNever, MTLCompareFunctionLess,
		MTLCompareFunctionEqual, MTLCompareFunctionLessEqual, MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual,
		MTLCompareFunctionAlways } )[MIN( (int)k.depthFunc, 8 )] : MTLCompareFunctionAlways;
	// GL: depth writes happen only with the depth test enabled.
	d.depthWriteEnabled = ( k.depthEnable && k.depthWrite ) ? YES : NO;
	if ( k.stencilEnable )
	{
		MTLStencilDescriptor *s = [MTLStencilDescriptor new];
		static const MTLStencilOperation ops[] = { MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationZero, MTLStencilOperationReplace,
			MTLStencilOperationIncrementClamp, MTLStencilOperationDecrementClamp, MTLStencilOperationInvert, MTLStencilOperationIncrementWrap, MTLStencilOperationDecrementWrap };
		static const MTLCompareFunction cmps[] = { MTLCompareFunctionAlways, MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual,
			MTLCompareFunctionLessEqual, MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways };
		s.stencilFailureOperation = ops[MIN( (int)k.sfail, 8 )];
		s.depthFailureOperation = ops[MIN( (int)k.zfail, 8 )];
		s.depthStencilPassOperation = ops[MIN( (int)k.pass, 8 )];
		s.stencilCompareFunction = cmps[MIN( (int)k.func, 8 )];
		s.readMask = k.readMask & 0xFF;
		s.writeMask = k.writeMask & 0xFF;
		d.frontFaceStencil = s;
		d.backFaceStencil = s;
	}
	id<MTLDepthStencilState> ds = [m_device newDepthStencilStateWithDescriptor:d];
	m_depthStencils[k] = ds;
	return ds;
}

id<MTLSamplerState> CMtlDevice::GetSampler( const MtlSamplerKey &k )
{
	auto it = m_samplers.find( k );
	if ( it != m_samplers.end() )
		return it->second;
	MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
	// ToGL's D3DTEXTUREADDRESS values (dxabstract_types.h): WRAP 0, CLAMP 1, BORDER 2.
	auto addr = []( uint8 a ) -> MTLSamplerAddressMode
	{
		switch ( a )
		{
			case D3DTADDRESS_WRAP:		return MTLSamplerAddressModeRepeat;
			case D3DTADDRESS_CLAMP:		return MTLSamplerAddressModeClampToEdge;
			case D3DTADDRESS_BORDER:	return MTLSamplerAddressModeClampToBorderColor;
			default:					return MTLSamplerAddressModeRepeat;
		}
	};
	d.sAddressMode = addr( k.addrU );
	d.tAddressMode = addr( k.addrV );
	d.rAddressMode = addr( k.addrW );
	// ToGL's dxtogl_minFilter / dxtogl_magFilter tables: NONE and POINT are nearest, LINEAR and ANISOTROPIC linear.
	d.minFilter = ( k.minF >= D3DTEXF_LINEAR ) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
	d.magFilter = ( k.magF >= D3DTEXF_LINEAR ) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
	d.mipFilter = ( k.mipF == D3DTEXF_NONE ) ? MTLSamplerMipFilterNotMipmapped : ( k.mipF == D3DTEXF_POINT ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear );
	// GL_TEXTURE_MAX_ANISOTROPY_EXT is set from D3DSAMP_MAXANISOTROPY whatever the filter (Metal needs linear for it).
	d.maxAnisotropy = ( d.minFilter == MTLSamplerMinMagFilterLinear ) ? MAX( 1, (int)k.aniso ) : 1;
	d.lodMinClamp = k.maxMip;		// D3DSAMP_MAXMIPLEVEL -> GL_TEXTURE_MIN_LOD
	d.borderColor = ( k.border == 2 ) ? MTLSamplerBorderColorOpaqueWhite : ( k.border == 1 ? MTLSamplerBorderColorOpaqueBlack : MTLSamplerBorderColorTransparentBlack );
	if ( k.compare )
		d.compareFunction = MTLCompareFunctionLessEqual;	// ToGL: GL_TEXTURE_COMPARE_FUNC GL_LEQUAL
	id<MTLSamplerState> s = [m_device newSamplerStateWithDescriptor:d];
	m_samplers[k] = s;
	return s;
}

// ================================================================================================
// Shader families (tometal/DESIGN.md)
// ================================================================================================

// Whether a shader's families are on: -mtl_nofamily turns them all off (every combo its own program), -mtl_nofamily
// <name>[,<name>...] the named shaders' (an A/B of one family's GPU cost).
static bool MtlFamilyOn( const char *pShaderName )
{
	if ( !CommandLine()->FindParm( "-mtl_nofamily" ) )
		return true;
	const char *pList = CommandLine()->ParmValue( "-mtl_nofamily", "" );
	if ( !*pList )
		return false;
	const size_t len = V_strlen( pShaderName );
	for ( const char *p = V_strstr( pList, pShaderName ); p; p = V_strstr( p + 1, pShaderName ) )
		if ( ( p == pList || p[-1] == ',' ) && ( p[len] == ',' || !p[len] ) )
			return false;
	return true;
}

bool IDirect3DDevice9::IsFamilyShader( const char *pShaderName, bool vertex ) const
{
	for ( const MtlFamilyInfo &info : s_mtlFamilies )
		if ( info.vertex == vertex && !V_strcmp( info.name, pShaderName ) )
			return MtlFamilyOn( pShaderName );
	return false;
}

CMtlShader *CMtlDevice::FamilyShader( const MtlFamilyInfo *info )
{
	std::lock_guard<std::mutex> lock( m_familyMutex );
	auto it = m_families.find( info );
	if ( it != m_families.end() )
		return it->second;
	CMtlShader *sh = MtlCreateShader( this, (const DWORD *)info->code, info->vertex, info->name, "family", info );
	if ( !sh )
		Warning( "tometal: shader family %s failed: its combos are translated one by one\n", info->name );
	else
	{
		MtlWantShader( sh );		// every member's draws need it
		m_familyPrograms++;
	}
	m_families[info] = sh;
	return sh;
}

// The float constants ToGL's translation of a D3D9 shader of model 2.0 or later uploads (its HIGHWATER): past the
// highest constant read that no def defines, and in a vertex shader every slot once it addresses constants relatively.
static uint MtlConstantHighWater( const DWORD *p, bool vertex )
{
	const uint32 count = MtlShaderTokenCount( p );
	uint highest = 0;
	uint8 defined[256 / 8] = {};
	for ( uint32 i = 1; i + 1 < count; )
	{
		const uint32 tok = p[i];
		if ( ( tok & 0xFFFF ) == 0xFFFE )
		{
			i += 1 + ( ( tok >> 16 ) & 0x7FFF );
			continue;
		}
		const uint32 op = tok & 0xFFFF, len = ( tok >> 24 ) & 0x0F;
		if ( op == D3DSIO_DEF && i + 1 < count )
		{
			const uint32 reg = p[i + 1] & 0x7FF;
			if ( reg < 256 )
				defined[reg / 8] |= 1u << ( reg % 8 );
		}
		else if ( vertex && op == D3DSIO_MOVA )
			return DXABSTRACT_VS_PARAM_SLOTS;
		else if ( op != D3DSIO_DCL && op != D3DSIO_DEFI && op != D3DSIO_DEFB )
		{
			for ( uint32 k = i + 1; k <= i + len && k < count; k++ )
			{
				const uint32 param = p[k];
				if ( ( ( ( param >> 28 ) & 7 ) | ( ( param >> 8 ) & 0x18 ) ) != D3DSPR_CONST )
					continue;
				if ( vertex && ( param & D3DSHADER_ADDRESSMODE_MASK ) )
					return DXABSTRACT_VS_PARAM_SLOTS;
				const uint reg = param & 0x7FF;
				if ( reg < 256 && !( defined[reg / 8] & ( 1u << ( reg % 8 ) ) ) )
					highest = MAX( highest, reg + 1 );
				if ( param & D3DSHADER_ADDRESSMODE_MASK )
					k++;		// its relative address token
			}
		}
		i += 1 + len;
	}
	return MAX( highest, 1u );
}

// The colour outputs a D3D9 pixel shader of model 2.0 or later writes (oC<n>; ToGL's glDrawBuffers lists those).
static uint MtlWrittenColors( const DWORD *p )
{
	const uint32 count = MtlShaderTokenCount( p );
	uint mask = 0;
	for ( uint32 i = 1; i + 1 < count; )
	{
		const uint32 tok = p[i];
		if ( ( tok & 0xFFFF ) == 0xFFFE )
		{
			i += 1 + ( ( tok >> 16 ) & 0x7FFF );
			continue;
		}
		const uint32 op = tok & 0xFFFF, len = ( tok >> 24 ) & 0x0F;
		if ( op != D3DSIO_DCL && op != D3DSIO_DEF && op != D3DSIO_DEFI && op != D3DSIO_DEFB )
		{
			for ( uint32 k = i + 1; k <= i + len && k < count; k++ )
			{
				const uint32 param = p[k];
				if ( ( ( ( param >> 28 ) & 7 ) | ( ( param >> 8 ) & 0x18 ) ) == D3DSPR_COLOROUT )
					mask |= 1u << ( param & 3 );
				if ( param & D3DSHADER_ADDRESSMODE_MASK )
					k++;		// its relative address token
			}
		}
		i += 1 + len;
	}
	return mask;
}

// The samplers a D3D9 shader of model 2.0 or later declares (dcl_* s<n>).
static uint MtlDeclaredSamplers( const DWORD *p )
{
	const uint32 count = MtlShaderTokenCount( p );
	uint mask = 0;
	for ( uint32 i = 1; i + 1 < count; )
	{
		const uint32 tok = p[i];
		if ( ( tok & 0xFFFF ) == 0xFFFE )
		{
			i += 1 + ( ( tok >> 16 ) & 0x7FFF );
			continue;
		}
		const uint32 len = ( tok >> 24 ) & 0x0F;
		if ( ( tok & 0xFFFF ) == D3DSIO_DCL && len == 2 && i + 2 < count )
		{
			const uint32 reg = p[i + 2];
			if ( ( ( ( reg >> 28 ) & 7 ) | ( ( reg >> 8 ) & 0x18 ) ) == D3DSPR_SAMPLER )
				mask |= 1u << ( reg & 0xF );
		}
		i += 1 + len;
	}
	return mask;
}

// A family member's combo values, from shaderapi's label "<ps|vs>-file <name> <ps|vs>-index <static> <ps|vs>-combo
// <dynamic>" (CShaderManager::GetOrCreateDynamicShader; the static index counts combos, so the combo is their sum).
// false when the label has no combo, the combo is past the family's, or it has a value the program does not.
static bool MtlFamilyMember( const MtlFamilyInfo *info, const char *pLabel, const DWORD *pFunction, MtlFamilyValues *out )
{
	int nStatic = -1, nDynamic = -1;
	if ( !pLabel || sscanf( pLabel, "%*s %*s %*s %d %*s %d", &nStatic, &nDynamic ) != 2 || nStatic < 0 || nDynamic < 0 )
		return false;
	uint64 combo = (uint64)nStatic + (uint64)nDynamic;
	MtlFamilyValues v;
	v.member = true;
	uint8 specValues[16] = {};
	int values[64];
	if ( info->numCombos > ARRAYSIZE( values ) )
		return false;
	v.reg = info->reg;
	v.regs = info->regs;
	for ( uint i = 0; i < info->numCombos; i++ )
	{
		const MtlFamilyCombo &c = info->combos[i];
		const uint64 span = (uint64)( c.hi - c.lo + 1 );
		const int value = c.lo + (int)( combo % span );
		combo /= span;
		values[i] = value;
		if ( c.slot >= 0 )
			v.consts[c.slot / 4][c.slot % 4] = (float)value;
		else if ( value != c.only )
			return false;
		if ( c.spec >= 0 && c.spec < (int)ARRAYSIZE( specValues ) )
			specValues[c.spec] = (uint8)value;
		if ( c.intReg >= 0 )
		{
			v.intMask |= 1u << c.intReg;
			v.ints[c.intReg] = (uint8)value;
		}
	}
	if ( combo || info->regs > ARRAYSIZE( v.consts ) )
		return false;
	for ( uint i = 0; i < info->numBools; i++ )
	{
		bool b;
		if ( !MtlFamilyBoolValue( info, info->bools[i], values, nullptr, &b ) )
			return false;
		v.boolMask |= 1u << info->bools[i].reg;
		v.bools |= (uint)b << info->bools[i].reg;
	}
	for ( uint i = 0; i < info->numVariants && info->specCombos <= ARRAYSIZE( specValues ); i++ )
	{
		if ( !memcmp( info->variants + i * info->specCombos, specValues, info->specCombos ) )
		{
			v.variant = (uint16)( i + 1 );
			break;
		}
	}
	v.samplerMask = info->vertex ? 0 : MtlDeclaredSamplers( pFunction );
	v.colorOutputs = info->vertex ? 0 : (uint8)MtlWrittenColors( pFunction );
	v.highWater = (uint16)MtlConstantHighWater( pFunction, info->vertex );
	*out = v;
	return true;
}

// A member of a family takes the family's program (a reference to it) and its combo's values; any other shader is made
// from its own tokens.
static CMtlShader *MtlShaderOrMember( CMtlDevice *dev, const DWORD *pFunction, bool vertex, const char *pShaderName, const char *pDebugLabel, MtlFamilyValues *family )
{
	*family = MtlFamilyValues();
	for ( const MtlFamilyInfo &info : s_mtlFamilies )
	{
		// A shader can have more than one program (one per value of a combo that changes a sampler's type): the first
		// its combo is a member of.
		if ( !pShaderName || info.vertex != vertex || V_strcmp( info.name, pShaderName ) || !MtlFamilyOn( pShaderName ) )
			continue;
		if ( !MtlFamilyMember( &info, pDebugLabel, pFunction, family ) )
			continue;
		if ( CMtlShader *sh = dev->FamilyShader( &info ) )
		{
			sh->m_refs.fetch_add( 1, std::memory_order_relaxed );
			dev->m_familyMembers.fetch_add( 1, std::memory_order_relaxed );
			return sh;
		}
		*family = MtlFamilyValues();
		break;
	}
	return MtlCreateShader( dev, pFunction, vertex, pShaderName, pDebugLabel );
}

// A shader's reference let go: a member's to its family's program, which the device keeps (and its pipelines).
static void MtlReleaseShaderOrMember( CMtlDevice *dev, CMtlShader *sh, const MtlFamilyValues &family )
{
	if ( family.member )
	{
		MtlShaderDropRef( sh );
		return;
	}
	dev->ForgetShader( sh );
	MtlReleaseShader( sh );		// cancels a queued translation, lets one in flight and a compile finish
}

// ================================================================================================
// IDirect3DDevice9 shader methods
// ================================================================================================

HRESULT IDirect3DDevice9::CreatePixelShader( CONST DWORD* pFunction, IDirect3DPixelShader9** ppShader, const char *pShaderName, char *pDebugLabel, const uint32 *pCentroidMask )
{
	*ppShader = NULL;
	MtlFamilyValues family;
	CMtlShader *sh = MtlShaderOrMember( m_mtl, (const DWORD *)pFunction, false, pShaderName, pDebugLabel, &family );
	if ( !sh )
		return D3DERR_INVALIDCALL;
	IDirect3DPixelShader9 *ps = new IDirect3DPixelShader9;
	ps->m_restype = (D3DRESOURCETYPE)0;
	ps->m_device = this;
	ps->m_shader = sh;
	ps->m_family = family;
	// (Copies for ToGL's interface, which nothing reads: the device reads the CMtlShader once it is translated.)
	if ( sh->m_xlatState.load( std::memory_order_acquire ) == kMtlXlatDone )
	{
		ps->m_pixHighWater = sh->m_highWater;
		ps->m_pixSamplerMask = sh->m_samplerMask;
		ps->m_pixSamplerTypes = sh->m_samplerTypes;
		ps->m_pixFragDataMask = sh->m_fragDataMask;
	}
	*ppShader = ps;
	return S_OK;
}

IDirect3DPixelShader9::~IDirect3DPixelShader9()
{
	if ( m_device )
	{
		m_device->ReleasedPixelShader( this );
		if ( m_shader )
		{
			MtlReleaseShaderOrMember( m_device->Mtl(), m_shader, m_family );
			m_shader = NULL;
		}
	}
}

HRESULT IDirect3DDevice9::CreateVertexShader( CONST DWORD* pFunction, IDirect3DVertexShader9** ppShader, const char *pShaderName, char *pDebugLabel )
{
	*ppShader = NULL;
	MtlFamilyValues family;
	CMtlShader *sh = MtlShaderOrMember( m_mtl, (const DWORD *)pFunction, true, pShaderName, pDebugLabel, &family );
	if ( !sh )
		return D3DERR_INVALIDCALL;
	IDirect3DVertexShader9 *vs = new IDirect3DVertexShader9;
	vs->m_restype = (D3DRESOURCETYPE)0;
	vs->m_device = this;
	vs->m_shader = sh;
	vs->m_family = family;
	// (Copies for ToGL's interface, which nothing reads: the device reads the CMtlShader once it is translated.)
	if ( sh->m_xlatState.load( std::memory_order_acquire ) == kMtlXlatDone )
	{
		vs->m_vtxHighWater = sh->m_highWater;
		vs->m_vtxHighWaterBone = sh->m_highWaterBone;
		memcpy( vs->m_vtxAttribMap, sh->m_attribMap, sizeof( vs->m_vtxAttribMap ) );
		uint maxAttr = 0;
		for ( int i = 0; i < 16; i++ )
			if ( sh->m_attribMap[i] != 0xBB )
				maxAttr = i;
		vs->m_maxVertexAttrs = maxAttr + 1;
	}
	*ppShader = vs;
	return S_OK;
}

IDirect3DVertexShader9::~IDirect3DVertexShader9()
{
	if ( m_device )
	{
		m_device->ReleasedVertexShader( this );
		if ( m_shader )
		{
			MtlReleaseShaderOrMember( m_device->Mtl(), m_shader, m_family );
			m_shader = NULL;
		}
	}
}

HRESULT IDirect3DDevice9::LinkShaderPair( IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps )
{
	// ToGL links the GLSL pair here. The Metal libraries compile on their own; make sure they did.
	if ( !vs || !ps || !vs->m_shader || !ps->m_shader )
		return D3DERR_INVALIDCALL;
	return ( MtlCompileShader( m_mtl, vs->m_shader ) && MtlCompileShader( m_mtl, ps->m_shader ) ) ? S_OK : D3DERR_INVALIDCALL;
}

HRESULT IDirect3DDevice9::WarmShaderPair( IDirect3DVertexShader9 *vs, IDirect3DPixelShader9 *ps, const char *drawState, bool background )
{
	if ( !vs || !ps || !vs->m_shader || !ps->m_shader )
		return D3DERR_INVALIDCALL;
	// The pair's pipelines are built ahead, on Metal's compiler threads, once its shaders are compiled.
	MtlWantShader( vs->m_shader );
	MtlWantShader( ps->m_shader );
	m_mtl->WarmPair( vs->m_shader, ps->m_shader, drawState );
	if ( !background )
		return LinkShaderPair( vs, ps );
	if ( !ShaderPreloadWorkerHasCapacity() )
		return D3DERR_INVALIDCALL;
	vs->AddRef();
	ps->AddRef();
	m_mtl->m_preloadPending.push_back( { vs, ps } );
	return S_FALSE;
}

// ToGL's worker contract: shaderapi translates only the combos the cache rows name (instead of every
// combo of each static set) while a worker exists, and stops queuing when it has no capacity.
bool IDirect3DDevice9::CanStartShaderPreloadWorker() const { return !CommandLine()->FindParm( "-mtl_nobgcompile" ); }
bool IDirect3DDevice9::StartShaderPreloadWorker()
{
	if ( !CanStartShaderPreloadWorker() )
		return false;
	m_mtl->m_bPreloadWorker = true;
	return true;
}
bool IDirect3DDevice9::ShaderPreloadWorkerHasCapacity() { return m_mtl->m_bPreloadWorker && m_mtl->m_preloadPending.size() < 16; }
bool IDirect3DDevice9::ShaderPreloadWorkerHasWork() const { return !m_mtl->m_preloadPending.empty(); }

static bool CompileDone( CMtlShader *sh )
{
	return MtlShaderCompileDone( sh );		// translated, and its library compiled
}

int IDirect3DDevice9::CollectShaderPreloadWorker()
{
	// As ToGL (m_shaderPreloadWorkerLinked): pairs counted when the worker stopped are reported here.
	int warmed = m_mtl->m_preloadLinked;
	m_mtl->m_preloadLinked = 0;
	auto &pending = m_mtl->m_preloadPending;
	for ( size_t i = 0; i < pending.size(); )
	{
		CMtlDevice::PreloadPair &p = pending[i];
		if ( !CompileDone( p.vs->m_shader ) || !CompileDone( p.ps->m_shader ) )
		{
			i++;
			continue;
		}
		if ( p.vs->m_shader->m_library && p.ps->m_shader->m_library )
			warmed++;
		p.vs->Release();
		p.ps->Release();
		pending[i] = pending.back();
		pending.pop_back();
	}
	return warmed;
}

void IDirect3DDevice9::StopShaderPreloadWorker()
{
	// Nothing to stop (the compiles finish on their own); let go of the pairs.
	m_mtl->m_preloadLinked += CollectShaderPreloadWorker();
	for ( CMtlDevice::PreloadPair &p : m_mtl->m_preloadPending )
	{
		p.vs->Release();
		p.ps->Release();
	}
	m_mtl->m_preloadPending.clear();
	m_mtl->m_bPreloadWorker = false;
}

HRESULT IDirect3DDevice9::ValidateShaderPair( IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps )
{
	return LinkShaderPair( vs, ps );
}

HRESULT IDirect3DDevice9::QueryShaderPair( int index, GLMShaderPairInfo *infoOut )
{
	// The GL program cache has no Metal equivalent to report; shaderapi's glshaders.cfg autosave is
	// switched off under -metal (mtlinterop.mm) so the GL path's cache file is left as it is.
	memset( infoOut, 0, sizeof( *infoOut ) );
	infoOut->m_status = -1;
	return S_OK;
}

// -mtl_test_pipelinekey (tests only): a pixel shader is destroyed and another one made, which the allocator
// usually places at the same address; the pipeline cache must not hand the new shader the old one's pipeline.
void MtlTestPipelineKey( CMtlDevice *dev, IDirect3DDevice9 *d3d )
{
	// vs_2_0: dcl_position v0; mov oPos, v0.   ps_2_0: def c0, r, g, 0, 1; mov oC0, c0.
	static const DWORD vsCode[] = { 0xFFFE0200, 0x0200001F, 0x80000000, 0x900F0000, 0x02000001, 0xC00F0000, 0x90E40000, 0x0000FFFF };
	const float one = 1.0f, zero = 0.0f;
	DWORD psRed[] = { 0xFFFF0200, 0x05000051, 0xA00F0000, 0, 0, 0, 0, 0x02000001, 0x800F0800, 0xA0E40000, 0x0000FFFF };
	DWORD psGreen[ARRAYSIZE( psRed )];
	memcpy( &psRed[3], &one, 4 ); memcpy( &psRed[4], &zero, 4 ); memcpy( &psRed[5], &zero, 4 ); memcpy( &psRed[6], &one, 4 );
	memcpy( psGreen, psRed, sizeof( psRed ) );
	memcpy( &psGreen[3], &zero, 4 ); memcpy( &psGreen[4], &one, 4 );

	IDirect3DVertexShader9 *vs = nullptr;
	IDirect3DPixelShader9 *psA = nullptr, *psB = nullptr;
	char label[] = "pipelinekey test";
	if ( d3d->CreateVertexShader( vsCode, &vs, "mtltest_vs", label ) != S_OK || d3d->CreatePixelShader( psRed, &psA, "mtltest_red_ps", label ) != S_OK )
	{
		Warning( "tometal: pipeline key test: shaders failed\n" );
		return;
	}
	MtlPipelineKey key;
	memset( &key, 0, sizeof( key ) );
	key.colorFormats[0] = (uint32)MTLPixelFormatBGRA8Unorm;
	key.samples = 1;
	key.writeMask = 0xF;
	key.writeMasks123 = kMtlWriteMasks123All;
	MtlShaderReady( vs->m_shader );
	MtlShaderReady( psA->m_shader );
	key.vs = MtlShaderKeyId( vs->m_shader );
	key.ps = MtlShaderKeyId( psA->m_shader );
	id<MTLRenderPipelineState> red = dev->GetPipeline( key, vs->m_shader, psA->m_shader );
	const void *addrA = psA->m_shader;
	const uint64 hashA = psA->m_shader->m_hash;
	psA->Release( 0 );
	d3d->CreatePixelShader( psGreen, &psB, "mtltest_green_ps", label );
	size_t before;
	{
		std::lock_guard<std::mutex> lock( dev->m_pipelineMutex );
		before = dev->m_pipelines.size();
	}
	dev->BeginCommandBuffer();		// where the cache drops the pipelines of destroyed shaders
	size_t after;
	{
		std::lock_guard<std::mutex> lock( dev->m_pipelineMutex );
		after = dev->m_pipelines.size();
	}
	MtlLog( "pipeline key test: pipeline keys %u before the purge, %u after\n", (uint)before, (uint)after );
	MtlShaderReady( psB->m_shader );
	key.ps = MtlShaderKeyId( psB->m_shader );
	id<MTLRenderPipelineState> green = dev->GetPipeline( key, vs->m_shader, psB->m_shader );
	MtlLog( "pipeline key test: red shader %p (msl %016llx), green shader %p (msl %016llx), same address %s; pipelines %s\n",
		addrA, (unsigned long long)hashA, (void *)psB->m_shader, (unsigned long long)psB->m_shader->m_hash,
		addrA == (const void *)psB->m_shader ? "yes" : "no",
		( red && green && red == green ) ? "SAME: the green shader would draw with the red shader's pipeline" : ( red && green ) ? "different (correct)" : "missing" );
	psB->Release( 0 );
	vs->Release( 0 );
}
