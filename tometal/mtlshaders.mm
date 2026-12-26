//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtlshaders.mm: D3D9 shaders on Metal, and the pipeline / depth-stencil / sampler state caches.
//
// The Metal build of the D3D9 translator emits GLSL for glsltomsl.cpp.
// Shader libraries and render pipelines compile asynchronously.
//
//==================================================================================================

#include "mtlinternal.h"
#include "mtlfamilies.h"
#include "glsltomsl.h"
#include "mtlxlatcache.h"
#include <functional>
#include "mtltranslation.h"
#include "tier0/icommandline.h"
#include "tier0/frame_hitch_osx.h"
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
#include "tier0/memdbgon.h"

MTLBlendFactor MtlBlendFactor( uint8 f, bool rgbOnlyTarget );
MTLBlendOperation MtlBlendOp( uint8 op );

static ConVar mtl_dump_shaders( "mtl_dump_shaders", "0", FCVAR_NONE, "tometal: write each shader's GLSL and MSL to mtlshaders/ under DEFAULT_WRITE_PATH" );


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
	if ( !g_pFullFileSystem )
		return;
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
// Shader translation and compilation (see DESIGN.md).
// - Creation copies the D3D9 tokens and queues the shader. tometal's workers, one translator each, do the rest
//   in parallel, while the map goes on loading.
// - A draw that binds a shader no worker has reached yet translates it right there (that one shader only);
//   one a worker is translating waits for it (MtlShaderReady).
// - Each translation is kept on disk (<game write path>/mtlshadercache/<build>.bin), keyed by a hash of the tokens
//   and of the translation's other inputs (stage, centroid mask, debug label), in a file of the
//   libtometal build (named after and stamped with its LC_UUID: the translator, the rewriter and their options all
//   live in it, so any change to them uses a new file, and games of two builds never write into each other's). A
//   later launch takes the metadata and the MSL from it and skips both translation steps.
// - Family programs compile at startup. Other shaders compile (newLibraryWithSource)
//   only once a pipeline, a pair-list row or shaderapi's preload needs them (MtlWantShader): most combos a material
//   load makes are never drawn. Until then it keeps only its tokens (translated again for the compile, unless the
//   cache has it); the cache holds the shaders compiled.
//
// -mtl_xlat_threads <n>: workers (default: performance cores - 1, 2..8); 0 translates on the creating thread,
// at creation. -mtl_noxlatcache: no translation cache. The shader dumps (-mtl_dump_shaders, mtl_dump_shaders) bypass
// the cache: they need the GLSL.

static CMtlShader *MtlCreateShaderImpl( CMtlDevice *dev, const DWORD *pFunction, bool vertex, const char *pShaderName, const char *pDebugLabel, uint32 centroid, const MtlFamilyInfo *family );
static bool ModCachePath( const char *file, char *out, int len );
static void MtlTranslateShader( CMtlDevice *dev, CMtlShader *sh, const uint32 *tokens, uint32 count, bool drawPath );
static void FinishShader( CMtlShader *sh, bool fromCache );
static void MtlStartCompile( CMtlShader *sh, const std::string &msl, bool fromCache );

// Sets bit (wanted or ready); true when that makes both and this call is the one to start the compile.
static bool MtlTryCompile( CMtlShader *sh, uint8 bit, CMtlDevice *drawDevice = nullptr )
{
	const uint8 previous = sh->m_compileState.fetch_or( bit, std::memory_order_acq_rel );
	if ( drawDevice && !( previous & kMtlCompileWanted ) )
		drawDevice->m_statDrawCompiles++;
	uint8 s = previous | bit;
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
	if ( !sh || sh->m_refs.fetch_sub( 1, std::memory_order_acq_rel ) != 1 )
		return;
	// Each translation and pipeline job owns a reference until it finishes. Only the
	// last reference can abandon a translation that was never requested for compilation.
	if ( sh->m_compileGroup && !( sh->m_compileState.load() & kMtlCompileStarted ) )
	{
		g_mtlShaderTokensHeld -= (int64)( sh->m_tokens.capacity() * sizeof( uint32 ) );
		dispatch_group_leave( sh->m_compileGroup );
	}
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
	pthread_set_qos_class_self_np( QOS_CLASS_UTILITY, 0 );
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
	// Shaders still queued keep their state: a remaining owner can still translate one itself.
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

void MtlShaderWaitReady( CMtlShader *sh, bool draw )
{
	const uint64 t0 = PhaseNowUs();
	int expected = kMtlXlatQueued;
	if ( sh->m_xlatState.compare_exchange_strong( expected, kMtlXlatRunning, std::memory_order_acq_rel ) )
	{
		// No worker has started it: translate it here (the queue drops it when it gets to it).
		@autoreleasepool
		{
			MtlTranslateShader( s_pool.dev, sh, sh->m_tokens.data(), (uint32)sh->m_tokens.size(), draw );
		}
		if ( draw )
		{
			s_xlatInline++;
			s_drawInline++;
		}
		else
		{
			s_xlatBackground++;
			s_xlatWorkerUs += PhaseNowUs() - t0;
		}
		MtlFinishXlat( sh );
	}
	else
	{
		std::unique_lock<std::mutex> lock( s_pool.mutex );
		s_pool.done.wait( lock, [sh] { return sh->m_xlatState.load( std::memory_order_acquire ) == kMtlXlatDone; } );
	}
	if ( !draw )
		return;
	const uint64 us = PhaseNowUs() - t0;
	s_drawWaitUs += us;
	s_drawWaits++;
	s_drawWaitUsTotal += us;
	s_drawWaitsTotal++;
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

static void XlatKey( bool vertex, uint32 centroid, const char *label, const MtlFamilyInfo *family, const uint32 *tokens, uint32 count, uint64 *key, uint64 *check )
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
	mix( vertex ? 1 : 0 );
	mix( centroid );
	if ( family )
	{
		mix( family->reg );
		mix( family->regs );
		mix( family->model );
	}
	const char *p = label;
	while ( *p )
		mix( (unsigned char)*p++ );
	mix( (uint32)( p - label ) );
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
	s_pool.dev = nullptr;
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
	char dir[PATH_MAX];
	struct { uint8 b[16]; } build;		// (blocks copy structs, not arrays)
	const bool dumping = CommandLine()->FindParm( "-mtl_dump_shaders" ) != 0;
	if ( !CommandLine()->FindParm( "-mtl_noxlatcache" ) && !dumping && MtlBuildId( build.b ) &&
		ModCachePath( "mtlshadercache", dir, sizeof( dir ) ) )
	{
		s_cacheOn = true;
		if ( !s_cacheQueue )
			s_cacheQueue = dispatch_queue_create( "tometal.xlatcache", dispatch_queue_attr_make_with_qos_class( DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0 ) );
		// Read in the background: early requests can translate without waiting for disk.
		if ( !s_cacheLoad )
			s_cacheLoad = dispatch_group_create();
		std::string dirPath = dir;
		dispatch_group_async( s_cacheLoad, dispatch_get_global_queue( QOS_CLASS_UTILITY, 0 ), ^
		{
			const double t0 = Plat_FloatTime();
			std::unordered_map<uint64, MtlXlatEntry> loaded;
			bool torn = false;
			bool opened = s_cacheFile.Open( dirPath, build.b );
			if ( !opened )
			{
				@autoreleasepool
				{
					NSString *name = [NSString stringWithFormat:@"%016llx.xlat", (unsigned long long)HashString( dirPath )];
					NSString *fallback = [MtlUserCacheDirectory() stringByAppendingPathComponent:name];
					if ( fallback )
						opened = s_cacheFile.Open( fallback.fileSystemRepresentation, build.b );
				}
			}
			const bool ok = opened && s_cacheFile.Load( &loaded, &torn );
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
	if ( !s_cacheOn || dispatch_group_wait( s_cacheLoad, DISPATCH_TIME_NOW ) != 0 )
		return false;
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
	if ( s_pool.dev )
		s_pool.dev->SavePairs( wait );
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

static uint MtlRegisterType( uint32 param )
{
	return ( ( param >> 28 ) & 7 ) | ( ( param >> 8 ) & 0x18 );
}

// The D3D9 token stream's length in DWORDs, through the end token, from the lengths shader model 2.0 and later
// encode in each instruction token (bits 24-27; a comment's in bits 16-30). 0 for an unterminated stream.
static uint32 MtlShaderTokenCount( const DWORD *p, bool *needsDepth = nullptr )
{
	const bool legacy = ( ( p[0] >> 8 ) & 0xFF ) < 2;
	const uint32 kMaxTokens = 1u << 22;
	for ( uint32 i = 1; i < kMaxTokens; )
	{
		const uint32 tok = p[i];
		if ( tok == 0x0000FFFF )
			return i + 1;
		if ( ( tok & 0xFFFF ) == 0xFFFE )
			i += 1 + ( ( tok >> 16 ) & 0x7FFF );
		else if ( legacy )
		{
			// SM1 parameter tokens have bit 31 set. DEF literals are arbitrary bit patterns.
			if ( ( tok & 0xFFFF ) == D3DSIO_DEF )
				i += 6;
			else
				do { ++i; } while ( i < kMaxTokens && ( p[i] & 0x80000000u ) );
		}
		else
		{
			const uint32 len = ( tok >> 24 ) & 0x0F;
			if ( needsDepth && len && MtlRegisterType( p[i + 1] ) == D3DSPR_DEPTHOUT )
				*needsDepth = true;
			i += 1 + len;
		}
	}
	return 0;
}

static CMtlShader *MtlCreateShader( CMtlDevice *dev, const DWORD *pFunction, bool vertex, const char *pShaderName, const char *pDebugLabel, uint32 centroid = 0, const MtlFamilyInfo *family = nullptr )
{
	const double t0 = Plat_FloatTime();
	CMtlShader *sh = MtlCreateShaderImpl( dev, pFunction, vertex, pShaderName, pDebugLabel, centroid, family );
	dev->m_shaderCreateUs += (uint64)( ( Plat_FloatTime() - t0 ) * 1e6 );
	dev->m_shaderCreates++;
	return sh;
}

static CMtlShader *MtlCreateShaderImpl( CMtlDevice *dev, const DWORD *pFunction, bool vertex, const char *pShaderName, const char *pDebugLabel, uint32 centroid, const MtlFamilyInfo *family )
{
	static std::atomic<uint64> s_shaderSerial{ 0 };
	CMtlShader *sh = new CMtlShader;
	sh->m_serial = ++s_shaderSerial;
	sh->m_bVertex = vertex;
	sh->m_name = pShaderName ? pShaderName : "?";
	sh->m_label = pDebugLabel ? pDebugLabel : "";
	sh->m_centroidMask = centroid;
	sh->m_familyInfo = family;
	memset( sh->m_attribMap, 0xBB, sizeof( sh->m_attribMap ) );
	if ( pDebugLabel )
		sscanf( pDebugLabel, "%*s %*s %*s %d %*s %d", &sh->m_staticIndex, &sh->m_dynamicIndex );

	// Workers need a copy of the tokens because shaderapi frees them after creation.
	const uint32 count = MtlShaderTokenCount( pFunction, vertex ? nullptr : &sh->m_needsDepth );
	if ( !count )
	{
		delete sh;
		return nullptr;
	}
	// Publish an immutable content identity before any worker or material sees the shader.
	XlatKey( vertex, centroid, sh->m_label.c_str(), family, (const uint32 *)pFunction, count, &sh->m_xlatKey, &sh->m_xlatCheck );
	if ( !s_pool.threads.empty() )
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
	const uint options = MtlTranslationOptions( vertex );

	// One translator per thread (it keeps its state in itself), so the workers translate in parallel.
	static thread_local D3DToGL translator;
	CUtlBuffer tempbuf( 3000, 500000, CUtlBuffer::TEXT_BUFFER );
	tempbuf.EnsureCapacity( 500000 );
	bool bVertexShader = false;
	const int result = translator.TranslateShader( (uint32 *)tokens, &tempbuf, &bVertexShader, options,
		0, sh->m_centroidMask, sh->m_label.empty() ? nullptr : (char *)sh->m_label.c_str() );
	if ( result != DISASM_OK || bVertexShader != vertex )
	{
		Warning( "tometal: translation failed for %s %s\n", sh->m_name.c_str(), sh->m_label.c_str() );
		return false;
	}
	sh->m_glsl = (const char *)tempbuf.Base();
	ParseMetadata( sh->m_glsl.c_str(), sh );
	{ const uint64 t = PhaseNowUs(); s_phaseUs[0] += t - *tPhase; *tPhase = t; }

	std::string error;
	MSLShaderInfo info;
	const MtlFamilyInfo *family = sh->m_familyInfo;
	if ( !GLSLToMSL( sh->m_glsl, vertex, &sh->m_msl, &error, &info,
		family ? family->reg : -1, family ? family->regs : 0, family && family->model < 3 ) )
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
	const uint64 key = sh->m_xlatKey, check = sh->m_xlatCheck;
	MtlXlatEntry cached;
	bool fromCache = false;
	if ( s_cacheOn && count && !dumping )
	{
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
	dispatch_async( dispatch_get_global_queue( QOS_CLASS_UTILITY, 0 ), ^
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
				}
				dispatch_group_leave( group );
			}];
		}
	} );
}

static void MtlWantShader( CMtlShader *sh, bool draw = false )
{
	if ( MtlTryCompile( sh, kMtlCompileWanted, draw ? s_pool.dev : nullptr ) )
		MtlStartCompile( sh, std::string(), false );
}

static std::atomic<uint64> s_shaderWaitUs{ 0 };

static bool MtlCompileShader( CMtlShader *shader, bool draw )
{
	if ( shader->m_xlatState.load( std::memory_order_acquire ) != kMtlXlatDone )
		MtlShaderWaitReady( shader, draw );
	if ( shader->m_bXlatFailed )
		return false;
	if ( shader->m_compileGroup && dispatch_group_wait( shader->m_compileGroup, DISPATCH_TIME_NOW ) != 0 )
	{
		const double t0 = Plat_FloatTime();
		dispatch_group_wait( shader->m_compileGroup, DISPATCH_TIME_FOREVER );
		if ( draw )
			s_shaderWaitUs += (uint64)( ( Plat_FloatTime() - t0 ) * 1e6 );
	}
	return shader->m_library != nil;
}

// Submit both stages together, but only when a pipeline has a compiler slot.
// The caller holds the shaders until both completion handlers have run.
static bool CompilePair( CMtlShader *vs, CMtlShader *ps, bool draw )
{
	MtlWantShader( vs, draw );
	if ( ps )
		MtlWantShader( ps, draw );
	const bool vertex = MtlCompileShader( vs, draw );
	const bool pixel = !ps || MtlCompileShader( ps, draw );
	return vertex && pixel;
}

uint64 MtlTakeShaderWaitUs()
{
	return s_shaderWaitUs.exchange( 0 );
}

static std::mutex s_fnMutex;

// Copy values under the lock. Setting constants can run alongside a draw registering another member.
static void MtlFamilyOwnConstants( CMtlShader *program, uint16 own, MTLFunctionConstantValues *cv )
{
	const MtlFamilyInfo *info = program->m_familyInfo;
	MtlFamilyValues v;
	{
		std::lock_guard<std::mutex> lock( s_fnMutex );
		v = program->m_ownValues[own - 1];
	}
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

uint16 MtlFamilyOwnId( CMtlShader *program, const MtlFamilyValues &v )
{
	std::lock_guard<std::mutex> lock( s_fnMutex );
	const uint32 combo = (uint32)v.staticIndex + v.dynamicIndex;
	auto it = program->m_ownIds.find( combo );
	if ( it != program->m_ownIds.end() )
		return it->second;
	if ( program->m_ownValues.size() >= 0x3FFF )
		return 0;
	program->m_ownValues.push_back( v );
	return program->m_ownIds[combo] = (uint16)program->m_ownValues.size();
}

static id<MTLFunction> FragmentFunction( CMtlShader *ps, uint mode, uint dstMask, uint32 absent, uint16 depthSamplers, uint16 own )
{
	const uint slot = mode == kMtlModeBlend ? 2 + dstMask : mode;
	const uint64 fnKey = (uint64)absent << 38 | (uint64)own << 24 | (uint64)depthSamplers << 8 | slot;
	{
		std::lock_guard<std::mutex> lock( s_fnMutex );
		if ( !ps->m_library )
			return nil;
		auto it = ps->m_fragments.find( fnKey );
		if ( it != ps->m_fragments.end() )
			return it->second;
	}
	MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
	if ( own )
		MtlFamilyOwnConstants( ps, own, cv );
	for ( uint32 mask = absent; mask; mask &= mask - 1 )
	{
		const bool reads = false;
		[cv setConstantValue:&reads type:MTLDataTypeBool atIndex:96 + __builtin_ctz( mask )];
	}
	const uint32 depthMask = depthSamplers;
	[cv setConstantValue:&depthMask type:MTLDataTypeUInt atIndex:120];
	const uint32 m = mode;
	[cv setConstantValue:&m type:MTLDataTypeUInt atIndex:0];
	for ( uint i = 0; i < 4; i++ )
	{
		const bool reads = ( dstMask >> i ) & 1;
		[cv setConstantValue:&reads type:MTLDataTypeBool atIndex:1 + i];
	}
	NSError *err = nil;
	id<MTLFunction> fn = [ps->m_library newFunctionWithName:@"togl_main" constantValues:cv error:&err];
	if ( !fn )
		Warning( "tometal: fragment function %s: %s\n", ps->m_name.c_str(), [[err localizedDescription] UTF8String] );
	std::lock_guard<std::mutex> lock( s_fnMutex );
	return ps->m_fragments.emplace( fnKey, fn ).first->second;
}

// The vertex shader's function for a vertex input layout: its attributes and strides as function
// constants, or (layout 0) none, so it reads them from MtlVSState at the draw. Points add a point_size output.
static id<MTLFunction> VertexFunction( CMtlDevice *dev, CMtlShader *vs, uint32 layoutId, bool pointList, uint16 own )
{
	const uint64 fnKey = ( (uint64)own << 33 ) | ( (uint64)layoutId << 1 ) | pointList;
	{
		std::lock_guard<std::mutex> lock( s_fnMutex );
		auto it = vs->m_fnLayouts.find( fnKey );
		if ( it != vs->m_fnLayouts.end() || !vs->m_library )
			return it != vs->m_fnLayouts.end() ? it->second : nil;
	}
	MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
	if ( own )
		MtlFamilyOwnConstants( vs, own, cv );
	[cv setConstantValue:&pointList type:MTLDataTypeBool atIndex:5];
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
	return vs->m_fnLayouts.emplace( fnKey, fn ).first->second;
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
	return ps && ( ps->m_fragDataMask & ( 1u << i ) );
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
	if ( k.pointList )
		desc.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
	desc.vertexFunction = VertexFunction( dev, vs, k.layout, k.pointList, k.vertexOwn );
	if ( ps )
		desc.fragmentFunction = FragmentFunction( ps, fnMode, dstMask, ps->m_varyingMask & ~vs->m_varyingMask, k.depthSamplers, k.own );
	for ( int i = 0; i < 4; i++ )
	{
		if ( !k.colorFormats[i] )
			continue;
		MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
		ca.pixelFormat = (MTLPixelFormat)k.colorFormats[i];
		const uint8 mask = i == 0 ? k.writeMask : (uint8)( ( k.writeMasks123 >> ( 4 * ( i - 1 ) ) ) & 0xF );
		ca.writeMask = !MtlWritesTarget( ps, i ) || ( k.own && !( k.outputs & ( 1u << i ) ) ) ? MTLColorWriteMaskNone : programmable ? MTLColorWriteMaskAll : MtlWriteMask( mask );
		if ( k.mode == kMtlModeBlend && !programmable )
		{
			// A target without alpha in GL (GL_RGB8 for X8R8G8B8 and R8G8B8) blends with a destination alpha of 1,
			// as D3D9 does for its X8 formats; the Metal texture behind it is BGRA8 and keeps whatever was written.
			const bool rgbOnly = ( k.rgbOnly >> i ) & 1;
			ca.blendingEnabled = YES;
			ca.sourceRGBBlendFactor = MtlBlendFactor( k.srcBlend, rgbOnly );
			ca.destinationRGBBlendFactor = MtlBlendFactor( k.dstBlend, rgbOnly );
			ca.rgbBlendOperation = MtlBlendOp( k.blendOp );
			ca.sourceAlphaBlendFactor = MtlBlendFactor( k.srcAlpha ? k.srcAlpha : k.srcBlend, rgbOnly );
			ca.destinationAlphaBlendFactor = MtlBlendFactor( k.dstAlpha ? k.dstAlpha : k.dstBlend, rgbOnly );
			ca.alphaBlendOperation = MtlBlendOp( k.opAlpha ? k.opAlpha : k.blendOp );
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
	return vs->m_name + " " + vs->m_label + " + " + ( ps ? ps->m_name + " " + ps->m_label : "depth/stencil" );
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
	std::lock_guard<std::mutex> lock( m_pipelineMutex );
	if ( m_deadShaders.empty() )
		return;
	std::sort( m_deadShaders.begin(), m_deadShaders.end() );
	auto dead = [this]( uint64 serial ) { return std::binary_search( m_deadShaders.begin(), m_deadShaders.end(), serial ); };
	for ( auto it = m_pipelines.begin(); it != m_pipelines.end(); )
	{
		// In-flight jobs hold their own references and only publish to existing entries.
		if ( dead( it->first.vs ) || dead( it->first.ps ) )
			it = m_pipelines.erase( it );
		else
			++it;
	}
	for ( auto *q : { &m_aheadQueue, &m_aheadLater } )
	{
		q->erase( std::remove_if( q->begin(), q->end(), [&]( const AheadBuild &b ) {
			if ( !dead( b.key.vs ) && !dead( b.key.ps ) )
				return false;
			MtlShaderDropRef( b.vs );
			MtlShaderDropRef( b.ps );
			return true;
		} ), q->end() );
	}
	m_deadShaders.clear();
}

// The pipeline that draws a key until the key's own is built: the pair's general pipeline. It reads the vertex input at
// the draw, and on an Apple GPU it is blend mode without blend factors, which draws any draw of the pair (the blend
// state's values, with ONE/ZERO when blending is off, the write mask and the alpha test are draw-time data: MtlPSState).
MtlPipelineKey CMtlDevice::GeneralKey( const MtlPipelineKey &k ) const
{
	MtlPipelineKey g = k;
	g.layout = 0;
	g.own = g.vertexOwn = g.outputs = 0;
	for ( int i = 1; i < 4; ++i )
		if ( !g.colorFormats[i] )
			g.writeMasks123 &= ~( 15 << ( 4 * ( i - 1 ) ) );
	// Coverage uses the shader alpha before blending and masking.
	if ( k.ps && m_bProgrammableBlend && !k.alphaToCoverage )
	{
		g.srcAlpha = g.dstAlpha = g.opAlpha = 0;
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
	const MtlPipelineKey base = GeneralKey( key );
	if ( it == m_pipelines.end() || !it->second.recorded )
	{
		RecordPair( base, vs, ps );
		if ( it != m_pipelines.end() )
			it->second.recorded = true;
	}
	if ( it != m_pipelines.end() && !it->second.building && ( it->second.pso || key == base ) )
		return it->second.pso;
	if ( key == base )
		return FindOrBuildLocked( lock, key, vs, ps );
	// If neither exists, spend the compiler slot on the general pipeline first.
	// A one-off draw never needs a specialization.
	const bool specialize = it == m_pipelines.end();
	auto g = m_pipelines.find( base );
	if ( g != m_pipelines.end() && !g->second.building && !g->second.pso )
		return FindOrBuildLocked( lock, key, vs, ps );
	if ( specialize && g != m_pipelines.end() && g->second.pso )
	{
		QueueAheadLocked( key, vs, ps, true );
		m_pipelines[key].recorded = true;
	}
	id<MTLRenderPipelineState> general = FindOrBuildLocked( lock, base, vs, ps );
	if ( general )
	{
		m_statGeneralDraws++;
		return general;
	}
	// The general pipeline may have failed while we were waiting for it.
	if ( !lock.owns_lock() )
		lock.lock();
	return FindOrBuildLocked( lock, key, vs, ps );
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
	if ( CompilePair( vs, ps, true ) )
	{
		MTLRenderPipelineDescriptor *desc = PipelineDescriptor( this, key, vs, ps );
		if ( desc.vertexFunction && ( !ps || desc.fragmentFunction ) )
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
	bool firstMiss;
	{
		std::lock_guard<std::mutex> lock( m_pipelineMutex );
		PipelineEntry &e = m_pipelines[key];
		e.pso = pso;
		e.failed = pso == nil;
		e.building = false;
		m_pipelineBuilt.notify_all();
		firstMiss = m_drawMisses.emplace( key.vs, key.ps ).second;
	}
	if ( firstMiss )
	{
		char line[2048];
		V_snprintf( line, sizeof( line ), "pipeline built for a draw: %s, formats %u %u %u %u depth %u stencil %u, %ux, shadow %04x, coverage %u, points %u, mode %u, mask %x, %.1f ms\n",
			MtlPairName( vs, ps ).c_str(), key.colorFormats[0], key.colorFormats[1], key.colorFormats[2], key.colorFormats[3],
			key.depthFormat, key.stencilFormat, key.samples, key.depthSamplers, key.alphaToCoverage, key.pointList, key.mode, key.writeMask, ms );
		MtlLog( "%s", line );
		Plat_RecordHitch( line );
	}
	return pso;
}

// ---- ahead builds ----

static const int kMtlAheadInFlight = 8;		// pipelines handed to the Metal compiler at once

static const int kMtlLaterInFlight = 2;		// background specializations at once (beside play)

void CMtlDevice::QueueAheadLocked( const MtlPipelineKey &key, CMtlShader *vs, CMtlShader *ps, bool later, int priority )
{
	if ( m_stopAhead || m_pipelines.count( key ) )
		return;
	m_pipelines[key].building = true;		// a draw that needs it now waits for this build (or takes it over)
	vs->m_refs.fetch_add( 1, std::memory_order_relaxed );
	if ( ps )
		ps->m_refs.fetch_add( 1, std::memory_order_relaxed );
	std::deque<AheadBuild> &q = later ? m_aheadLater : m_aheadQueue;
	// Earlier draws from the previous session precede speculative snapshots.
	auto pos = std::upper_bound( q.begin(), q.end(), priority,
		[]( int p, const AheadBuild &b ) { return p < b.priority; } );
	q.insert( pos, { key, vs, ps, later, priority } );
	( later ? m_laterQueued : m_aheadQueued )++;
	PumpAheadLocked();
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
		dispatch_async( dispatch_get_global_queue( QOS_CLASS_UTILITY, 0 ), ^{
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
				MTLRenderPipelineDescriptor *desc = !stop && CompilePair( b.vs, b.ps, false ) ?
					PipelineDescriptor( dev, b.key, b.vs, b.ps ) : nil;
				if ( !desc || !desc.vertexFunction || ( b.ps && !desc.fragmentFunction ) )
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
// The game's shader cache path
// ------------------------------------------------------------------------------------------------

// The root mod stays mounted across expansion changes. DEFAULT_WRITE_PATH
// follows the selected expansion and can differ on the next launch.
static bool ModCachePath( const char *file, char *out, int len )
{
	if ( !g_pFullFileSystem )
		return false;
	char paths[MAX_PATH * 8] = {};
	const char *game = CommandLine()->ParmValue( "-game", "" );
	if ( game[0] && V_IsAbsolutePath( game ) )
	{
		// A single absolute path can contain the search path separator.
		if ( strlen( game ) + strlen( file ) + 2 > (size_t)len )
			return false;
		V_strncpy( out, game, len );
		V_AppendSlash( out, len );
		V_strcat( out, file, len );
		return true;
	}
	// GetSearchPath includes the terminator in its length, even for an empty result.
	int bytes = g_pFullFileSystem->GetSearchPath( "ROOT_MOD", false, paths, sizeof( paths ) );
	if ( bytes <= 1 )
		bytes = g_pFullFileSystem->GetSearchPath( "DEFAULT_WRITE_PATH", false, paths, sizeof( paths ) );
	if ( bytes <= 1 || bytes > (int)sizeof( paths ) )
		return false;
	for ( char *p = paths; *p; )
	{
		char *semi = strchr( p, ';' );
		if ( semi )
			*semi = 0;
		const size_t n = strlen( p );
		if ( n && ( p[n - 1] == '/' || p[n - 1] == '\\' ) )		// a directory, not a VPK
		{
			if ( n + strlen( file ) >= (size_t)len )
				return false;
			V_snprintf( out, len, "%s%s", p, file );
			return true;
		}
		if ( !semi )
			break;
		p = semi + 1;
	}
	return false;
}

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

// Count only programs reachable from the static set. A fixed sampler
// choice in a different set must not make preload walk all dynamic combos.
int IDirect3DDevice9::FamilyProgramCount( const char *name, bool vertex, int staticIndex ) const
{
	if ( !name || staticIndex < 0 )
		return 0;
	int count = 0;
	for ( const CMtlShader *program : m_mtl->m_families )
	{
		const MtlFamilyInfo &info = *program->m_familyInfo;
		if ( info.vertex != vertex || V_stricmp( info.name, name ) )
			continue;
		uint64 stride = 1;
		bool matches = true;
		for ( uint i = 0; i < info.numCombos; ++i )
		{
			const MtlFamilyCombo &c = info.combos[i];
			const uint span = c.hi - c.lo + 1;
			if ( c.slot < 0 && stride >= info.dynamicCount && c.lo + int( staticIndex / stride % span ) != c.only )
			{
				matches = false;
				break;
			}
			stride *= span;
		}
		count += matches;
	}
	return count;
}

void CMtlDevice::InitPipelineCache()
{
	if ( @available( macOS 13.3, * ) )
		m_device.shouldMaximizeConcurrentCompilation = YES;
	m_aheadGroup = dispatch_group_create();
	m_bProgrammableBlend = MtlGpu().apple && !CommandLine()->FindParm( "-mtl_noprogrammableblend" );

	// The translation cache and workers.
	MtlShaderCacheInit( this );
	for ( const MtlFamilyInfo &info : s_mtlFamilies )
	{
		if ( !MtlFamilyOn( info.name ) )
			continue;
		CMtlShader *sh = MtlCreateShader( this, (const DWORD *)info.code, info.vertex, info.name, "family", info.centroid, &info );
		if ( !sh )
		{
			Warning( "tometal: could not create shader family %s\n", info.name );
			continue;
		}
		m_families.push_back( sh );
		MtlWantShader( sh );
	}
	char gamePath[PATH_MAX];
	if ( ModCachePath( "", gamePath, sizeof( gamePath ) ) )
		InitPreload( gamePath );
}

void CMtlDevice::SetPreloadBackbuffer( const CMtlTex *color, const CMtlTex *depth )
{
	std::lock_guard<std::mutex> lock( m_pipelineMutex );
	m_backSamples = color->m_samples;
	m_backColor = color->m_fmt;
	m_backDepth = depth ? depth->m_fmt : nullptr;
}

// General pipelines finish before play. Specialisations stay on the background queue.
void CMtlDevice::WaitAheadBuilds( const char *why )
{
	const double t0 = Plat_FloatTime();
	std::unique_lock<std::mutex> lock( m_pipelineMutex );
	m_predictions = 0;
	const uint queued = (uint)m_aheadQueue.size() + m_aheadInFlight;
	m_pipelineBuilt.wait( lock, [this] { return m_aheadQueue.empty() && !m_aheadInFlight; } );
	MtlLog( "pipelines ahead (%s): %u queued before play, %u queued in the background (%zu left), "
		"%u built, %u failed, %u in all (%.0f ms compiling); waited %.0f ms for %u; %u built for draws so far\n",
		why, m_aheadQueued, m_laterQueued, m_aheadLater.size() + m_laterInFlight, m_aheadBuilt, m_aheadFailed,
		(uint)m_pipelines.size(), m_aheadMs,
		( Plat_FloatTime() - t0 ) * 1000.0, queued, m_statPlayBuilds.load() );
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
		if ( k.twoSided )
		{
			s = [s copy];
			s.stencilFailureOperation = ops[MIN( (int)k.ccwSfail, 8 )];
			s.depthFailureOperation = ops[MIN( (int)k.ccwZfail, 8 )];
			s.depthStencilPassOperation = ops[MIN( (int)k.ccwPass, 8 )];
			s.stencilCompareFunction = cmps[MIN( (int)k.ccwFunc, 8 )];
		}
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
			case D3DTADDRESS_MIRROR: return MTLSamplerAddressModeMirrorRepeat;
			case D3DTADDRESS_MIRRORONCE: return MTLSamplerAddressModeMirrorClampToEdge;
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
	d.maxAnisotropy = ( k.minF == D3DTEXF_ANISOTROPIC || k.magF == D3DTEXF_ANISOTROPIC ) ? MAX( 1, MIN( 16, (int)k.aniso ) ) : 1;
	d.lodMinClamp = k.maxMip;
	if ( k.maxMip && k.mipF == D3DTEXF_NONE )
	{
		d.mipFilter = MTLSamplerMipFilterNearest;
		d.lodMaxClamp = k.maxMip;
	}
	d.borderColor = ( k.border == 2 ) ? MTLSamplerBorderColorOpaqueWhite : ( k.border == 1 ? MTLSamplerBorderColorOpaqueBlack : MTLSamplerBorderColorTransparentBlack );
	if ( k.compare )
		d.compareFunction = MTLCompareFunctionLessEqual;	// ToGL: GL_TEXTURE_COMPARE_FUNC GL_LEQUAL
	id<MTLSamplerState> s = [m_device newSamplerStateWithDescriptor:d];
	m_samplers[k] = s;
	return s;
}

// A family bool register's value for combo values (by MtlFamilyInfo::combos index).
static bool MtlFamilyBoolValue( const MtlFamilyInfo *info, const MtlFamilyBool &b, const int *values, bool *value )
{
	int stack[32];
	int n = 0;
	const int16 *p = info->boolcode + b.first;
	for ( uint i = 0; i < b.len; i++, p += 2 )
	{
		const int op = p[0], arg = p[1];
		if ( op == 1 )
		{
			if ( n == ARRAYSIZE( stack ) || (uint)arg >= info->numCombos )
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

// Use the member's declarations and references for uploads and hazards. A
// register defined by DEF is local, and relative VS addressing needs the bank.
static void MtlMemberRegisters( const DWORD *p, uint32 count, bool vertex, MtlFamilyValues &v )
{
	uint8 defined[kMtlFloat4Limit / 8] = {};
	v.highWater = 1;
	for ( uint32 i = 1; i + 1 < count; )
	{
		const uint32 tok = p[i], op = tok & 0xFFFF, len = ( tok >> 24 ) & 15;
		if ( op == 0xFFFE )
		{
			i += 1 + ( ( tok >> 16 ) & 0x7FFF );
			continue;
		}
		if ( op == D3DSIO_DCL )
		{
			if ( len == 2 && MtlRegisterType( p[i + 2] ) == D3DSPR_SAMPLER )
				v.samplerMask |= 1u << ( p[i + 2] & 15 );
		}
		else if ( op == D3DSIO_DEF )
		{
			const uint reg = p[i + 1] & 0x7FF;
			if ( reg < kMtlFloat4Limit )
				defined[reg / 8] |= 1u << ( reg % 8 );
		}
		else if ( op != D3DSIO_DEFI && op != D3DSIO_DEFB )
		{
			if ( vertex && op == D3DSIO_MOVA )
				v.highWater = kMtlFloat4Limit;
			for ( uint k = i + 1; k <= i + len && k < count; ++k )
			{
				const uint32 param = p[k], reg = param & 0x7FF;
				const uint type = MtlRegisterType( param );
				if ( !vertex && type == D3DSPR_COLOROUT && reg < 4 )
					v.colorOutputs |= 1u << reg;
				if ( type == D3DSPR_CONST && reg < kMtlFloat4Limit && !( defined[reg / 8] & ( 1u << ( reg % 8 ) ) ) )
					v.highWater = MAX( v.highWater, reg + 1 );
				if ( param & D3DSHADER_ADDRESSMODE_MASK )
				{
					if ( vertex && type == D3DSPR_CONST )
						v.highWater = kMtlFloat4Limit;
					++k;
				}
			}
		}
		i += 1 + len;
	}
}

// A family member's combo values, from shaderapi's label "<ps|vs>-file <name> <ps|vs>-index <static> <ps|vs>-combo
// <dynamic>" (CShaderManager::MetalCombo; the static index counts combos, so the combo is their sum).
// false when the label has no combo, the combo is past the family's, or it has a value the program does not.
static bool MtlFamilyMember( const MtlFamilyInfo *info, const char *pLabel, const DWORD *pFunction, uint32 centroid, MtlFamilyValues *out )
{
	int nStatic = -1, nDynamic = -1;
	const char *format = info->vertex ? "vs-file %*s vs-index %d vs-combo %d" : "ps-file %*s ps-index %d ps-combo %d";
	if ( !pLabel || sscanf( pLabel, format, &nStatic, &nDynamic ) != 2 || nStatic < 0 || nDynamic < 0 )
		return false;
	if ( ( pFunction[0] >> 16 ) != ( info->vertex ? 0xFFFEu : 0xFFFFu ) || ( ( pFunction[0] >> 8 ) & 0xFF ) != info->model )
		return false;
	if ( (uint)nDynamic >= info->dynamicCount || nStatic % info->dynamicCount || nStatic / info->dynamicCount >= info->staticCount )
		return false;
	uint64 combo = (uint64)nStatic + (uint64)nDynamic;
	MtlFamilyValues v;
	v.member = true;
	v.staticIndex = nStatic;
	v.dynamicIndex = nDynamic;
	int values[64];
	if ( info->numCombos > ARRAYSIZE( values ) || info->regs > ARRAYSIZE( v.consts ) )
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
		if ( c.slot >= 4 * v.regs || c.intReg >= 16 )
			return false;
		if ( c.slot >= 0 )
			v.consts[c.slot / 4][c.slot % 4] = (float)value;
		else if ( value != c.only )
			return false;
		if ( c.intReg >= 0 )
		{
			v.intMask |= 1u << c.intReg;
			v.ints[c.intReg] = (uint8)value;
		}
	}
	if ( combo )
		return false;
	const uint32 count = MtlShaderTokenCount( pFunction );
	// A mod can replace a shader without changing its filename or combo count.
	const uint8 *bytes = (const uint8 *)pFunction;
	const size_t size = count * sizeof( uint32 );
	uint64 hash = 14695981039346656037ull;
	for ( size_t i = 0; i < size; ++i )
		hash = ( hash ^ bytes[i] ) * 1099511628211ull;
	if ( !std::binary_search( info->hashes, info->hashes + info->hashCount, hash ) )
		return false;
	for ( uint i = 0; i < info->numBools; i++ )
	{
		bool b;
		if ( info->bools[i].reg >= 16 || !MtlFamilyBoolValue( info, info->bools[i], values, &b ) )
			return false;
		v.boolMask |= 1u << info->bools[i].reg;
		v.bools |= (uint)b << info->bools[i].reg;
	}
	MtlMemberRegisters( pFunction, count, info->vertex, v );
	uint64 check;
	XlatKey( info->vertex, centroid, pLabel, nullptr, (const uint32 *)pFunction, count, &v.originalKey, &check );
	*out = v;
	return true;
}

// A member of a family takes the family's program (a reference to it) and its combo's values; any other shader is made
// from its own tokens.
static CMtlShader *MtlShaderOrMember( CMtlDevice *dev, const DWORD *pFunction, bool vertex, const char *pShaderName, const char *pDebugLabel, MtlFamilyValues *family, const uint32 *centroidMask = nullptr )
{
	const uint32 centroid = centroidMask ? *centroidMask : 0;
	for ( CMtlShader *program : dev->m_families )
	{
		const MtlFamilyInfo *info = program->m_familyInfo;
		if ( !pShaderName || info->vertex != vertex || V_stricmp( info->name, pShaderName ) )
			continue;
		// The stock mask is part of the startup program. Respect an explicit
		// override by keeping that shader separate.
		if ( centroidMask && *centroidMask != info->centroid )
			continue;
		// Fixed combo values distinguish programs with different sampler types.
		if ( !MtlFamilyMember( info, pDebugLabel, pFunction, centroid, family ) )
			continue;
		program->m_refs.fetch_add( 1, std::memory_order_relaxed );
		return program;
	}
	return MtlCreateShader( dev, pFunction, vertex, pShaderName, pDebugLabel, centroid );
}

static void MtlForgetShader( CMtlDevice *dev, CMtlShader *sh )
{
	// A member releases just its own reference. The device keeps the program and its pipelines.
	if ( !sh->m_familyInfo )
		dev->ForgetShader( sh );
	MtlShaderDropRef( sh );
}

// ================================================================================================
// IDirect3DDevice9 shader methods
// ================================================================================================

HRESULT IDirect3DDevice9::CreatePixelShader( CONST DWORD* pFunction, IDirect3DPixelShader9** ppShader, const char *pShaderName, char *pDebugLabel, const uint32 *pCentroidMask )
{
	*ppShader = NULL;
	MtlFamilyValues family;
	CMtlShader *sh = MtlShaderOrMember( m_mtl, (const DWORD *)pFunction, false, pShaderName, pDebugLabel, &family, pCentroidMask );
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
	if ( family.member )
	{
		ps->m_pixHighWater = family.highWater;
		ps->m_pixSamplerMask = family.samplerMask;
		ps->m_pixFragDataMask = family.colorOutputs;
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
			MtlForgetShader( m_device->Mtl(), m_shader );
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
	if ( family.member )
		vs->m_vtxHighWater = family.highWater;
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
			MtlForgetShader( m_device->Mtl(), m_shader );
			m_shader = NULL;
		}
	}
}

HRESULT IDirect3DDevice9::LinkShaderPair( IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps )
{
	// ToGL links the GLSL pair here. The Metal libraries compile on their own; make sure they did.
	if ( !vs || !ps || !vs->m_shader || !ps->m_shader )
		return D3DERR_INVALIDCALL;
	return CompilePair( vs->m_shader, ps->m_shader, false ) ? S_OK : D3DERR_INVALIDCALL;
}

HRESULT IDirect3DDevice9::ValidateShaderPair( IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps )
{
	return LinkShaderPair( vs, ps );
}
