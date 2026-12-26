//========= Copyright Valve Corporation, All rights reserved. ============//
//
// The list records general pipelines that were actually drawn. A material supplies
// both static sets. No file name, bytecode or shader handle comes from the list.
//
#include "mtlinternal.h"
#include "tier1/strtools.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
const uint32 kVersion = 2;
const size_t kMaxRows = 8192;
const uint kStartupPairs = 16;
const uint kCommonPairs = 104;
const uint kMaxDefaults = 32;
const uint kMaxPredictions = 64;

struct PairHeader
{
	uint32 magic, version;
	uint64 game;
	uint32 programmable, count;
	uint64 checksum;
};

struct PairRow
{
	uint64 sets;
	int32 vsCombo, psCombo;
	MtlPipelineKey key; // layout zero, shader serials replaced by hashes of the translation inputs
};
static_assert( sizeof( PairHeader ) == 32 && sizeof( PairRow ) == 80, "Metal pair list layout" );

uint64 HashBytes( const void *data, size_t size, uint64 h = 1469598103934665603ull )
{
	const uint8 *bytes = (const uint8 *)data;
	for ( size_t i = 0; i < size; ++i )
		h = ( h ^ bytes[i] ) * 1099511628211ull;
	return h;
}

uint64 StaticPair( const char *vs, int v, const char *ps, int p )
{
	uint64 h = HashBytes( vs, strlen( vs ) + 1 );
	h = HashBytes( &v, sizeof( v ), h );
	if ( !ps )
		return h;
	h = HashBytes( ps, strlen( ps ) + 1, h );
	return HashBytes( &p, sizeof( p ), h );
}

bool ValidKey( const MtlPipelineKey &k )
{
	if ( !k.vs || k.layout || k.pointList > 1 || k.own || k.vertexOwn || k.outputs || k.mode > kMtlModeBlend || k.alphaToCoverage > 1 ||
		( k.alphaToCoverage && k.samples == 1 ) || k.writeMask > 15 || k.writeMasks123 > kMtlWriteMasks123All || k.rgbOnly > 15 ||
		k.srcBlend > D3DBLEND_INVBLENDFACTOR || k.dstBlend > D3DBLEND_INVBLENDFACTOR || k.blendOp > D3DBLENDOP_MAX ||
		k.srcAlpha > D3DBLEND_INVBLENDFACTOR || k.dstAlpha > D3DBLEND_INVBLENDFACTOR || k.opAlpha > D3DBLENDOP_MAX ||
		( k.samples != 1 && k.samples != 2 && k.samples != 4 && k.samples != 8 ) ||
		( k.stencilFormat && ( k.stencilFormat != MTLPixelFormatDepth32Float_Stencil8 || k.stencilFormat != k.depthFormat ) ) ||
		( k.depthFormat && k.depthFormat != MTLPixelFormatDepth32Float_Stencil8 && k.depthFormat != MTLPixelFormatDepth32Float &&
			k.depthFormat != MTLPixelFormatDepth16Unorm ) )
		return false;
	bool attachment = k.depthFormat != 0;
	for ( uint32 format : k.colorFormats )
	{
		switch ( format )
		{
			case MTLPixelFormatInvalid: continue;
			case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB:
			case MTLPixelFormatRGBA8Snorm:
			case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Unorm_sRGB:
			case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Unorm_sRGB: case MTLPixelFormatRG8Snorm:
			case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatBGR10A2Unorm:
			case MTLPixelFormatBGR5A1Unorm: case MTLPixelFormatB5G6R5Unorm:
			case MTLPixelFormatRG16Unorm: case MTLPixelFormatRGBA16Unorm:
			case MTLPixelFormatR16Float: case MTLPixelFormatRG16Float: case MTLPixelFormatRGBA16Float:
			case MTLPixelFormatR32Float: case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA32Float:
				attachment = true;
				break;
			default: return false;
		}
	}
	return attachment;
}

using Rows = std::vector<PairRow>;
using Index = std::unordered_map<uint64, std::vector<int>>;

// A zero map tag holds the cross-map ranking used on an unrecorded map.
struct FactoryRow
{
	uint64 map;
	PairRow pair;
};
static_assert( sizeof( FactoryRow ) == 88, "Metal factory list layout" );

template <typename T = PairRow>
std::vector<T> ReadRows( const std::string &path, const PairHeader &expected )
{
	std::vector<T> rows;
	int fd = open( path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK );
	if ( fd < 0 )
		return rows;
	struct stat st;
	PairHeader h;
	if ( !fstat( fd, &st ) && S_ISREG( st.st_mode ) && read( fd, &h, sizeof( h ) ) == sizeof( h ) &&
		h.magic == expected.magic && h.version == expected.version && h.game == expected.game &&
		h.programmable == expected.programmable && h.count && h.count <= kMaxRows &&
		st.st_size == sizeof( h ) + h.count * sizeof( T ) )
	{
		rows.resize( h.count );
		const size_t size = rows.size() * sizeof( T );
		if ( read( fd, rows.data(), size ) != size || HashBytes( rows.data(), size ) != h.checksum )
			rows.clear();
	}
	close( fd );
	return rows;
}

// The read-only list lives beside this library, independent of the current
// mod, its search paths and the user's ability to write a cache.
std::vector<FactoryRow> ReadFactory( PairHeader header )
{
	Dl_info info;
	if ( !dladdr( (const void *)&ReadFactory, &info ) || !info.dli_fname )
		return {};
	const char *slash = strrchr( info.dli_fname, '/' );
	if ( !slash )
		return {};
	std::string path( info.dli_fname, slash + 1 );
	header.game = 0;
	return ReadRows<FactoryRow>( path + "tometal.pairs", header );
}

// Serialize writers across instances of the same game. The current session's
// first-use order wins, retaining older maps up to the limit.
bool WriteRows( const std::string &path, PairHeader header, Rows &rows )
{
	int fd = open( ( path + ".lock" ).c_str(), O_CREAT | O_RDWR | O_NOFOLLOW, 0600 );
	if ( fd < 0 )
		return false;
	bool ok = false;
	if ( !flock( fd, LOCK_EX | LOCK_NB ) )
	{
		std::unordered_set<MtlPipelineKey, MtlKeyHash> seen;
		for ( const auto &r : rows )
			seen.insert( r.key );
		for ( const auto &r : ReadRows( path, header ) )
			if ( rows.size() < kMaxRows && seen.insert( r.key ).second )
				rows.push_back( r );
		header.count = (uint32)rows.size();
		const size_t size = rows.size() * sizeof( PairRow );
		header.checksum = HashBytes( rows.data(), size );
		NSMutableData *data = [NSMutableData dataWithBytes:&header length:sizeof( header )];
		[data appendBytes:rows.data() length:size];
		ok = [data writeToFile:[NSString stringWithUTF8String:path.c_str()] options:NSDataWritingAtomic error:nil];
	}
	close( fd );
	return ok;
}
}

struct MtlPreload
{
	PairHeader header = {};
	std::string path;
	dispatch_queue_t queue;
	Rows loaded; // immutable once published
	size_t userRows = 0;
	Index bySets;
	std::unordered_map<uint64, Index> factory;
	std::atomic<uint64> map{ 0 };
	std::atomic<bool> ready{ false };
	std::mutex mutex;
	Rows drawn;
	std::unordered_set<MtlPipelineKey, MtlKeyHash> seen;
	size_t saved = 0;
	bool warned = false;
};

NSString *MtlUserCacheDirectory()
{
	NSString *cache = NSSearchPathForDirectoriesInDomains( NSCachesDirectory, NSUserDomainMask, YES ).firstObject;
	NSString *dir = [cache stringByAppendingPathComponent:@"tometal"];
	if ( !dir || ![[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil] )
		return nil;
	return dir;
}

void CMtlDevice::InitPreload( const char *gamePath )
{
	// A list per game under the user's cache directory also covers read-only installs.
	auto list = std::make_shared<MtlPreload>();
	list->header = { 0x50544c4d, kVersion, HashBytes( gamePath, strlen( gamePath ) ), (uint32)m_bProgrammableBlend, 0, 0 };
	list->queue = dispatch_queue_create( "tometal.pairs", dispatch_queue_attr_make_with_qos_class( DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0 ) );
	m_preload = list;
	dispatch_async( list->queue, ^{
		@autoreleasepool
		{
			NSString *dir = MtlUserCacheDirectory();
			if ( dir )
			{
				NSString *file = [NSString stringWithFormat:@"%016llx.pairs", (unsigned long long)list->header.game];
				list->path = [dir stringByAppendingPathComponent:file].fileSystemRepresentation;
				list->loaded = ReadRows( list->path, list->header );
			}
			// The player's most recent draws take precedence. Both lists are
			// matched against live material sets and checked again on bytecode.
			list->userRows = list->loaded.size();
			const auto factory = ReadFactory( list->header );
			for ( const auto &f : factory )
				list->loaded.push_back( f.pair );
			for ( size_t i = 0; i < list->loaded.size(); ++i )
			{
				const PairRow &r = list->loaded[i];
				if ( r.vsCombo >= 0 && ( r.key.ps ? r.psCombo >= 0 : r.psCombo == -1 ) && ValidKey( r.key ) )
				{
					Index &index = i < list->userRows ? list->bySets : list->factory[factory[i - list->userRows].map];
					index[r.sets].push_back( (int)i );
				}
			}
			list->ready.store( true, std::memory_order_release );
			MtlLog( "shader pairs: %zu loaded from %s, %zu factory\n", list->userRows, list->path.c_str(), factory.size() );
		}
	} );
}

void CMtlDevice::RecordPair( const MtlPipelineKey &key, const CMtlShader *vs, const CMtlShader *ps )
{
	// Family pairs are covered by the snapshots. For mixed pairs keep the original
	// combo identities so the same lists work with or without the family.
	if ( !m_preload || ( vs->m_familyInfo && ( !ps || ps->m_familyInfo ) ) )
		return;
	const MtlFamilyValues *v = vs->m_familyInfo ? &m_d3d->m_vertexShader->m_family : nullptr;
	const MtlFamilyValues *p = ps && ps->m_familyInfo ? &m_d3d->m_pixelShader->m_family : nullptr;
	PairRow r = {};
	r.vsCombo = v ? v->dynamicIndex : vs->m_dynamicIndex;
	r.psCombo = p ? p->dynamicIndex : ps ? ps->m_dynamicIndex : -1;
	if ( r.vsCombo < 0 || ( ps && r.psCombo < 0 ) )
		return;
	r.sets = StaticPair( vs->m_name.c_str(), v ? v->staticIndex : vs->m_staticIndex, ps ? ps->m_name.c_str() : nullptr,
		p ? p->staticIndex : ps ? ps->m_staticIndex : 0 );
	r.key = key;
	r.key.vs = v ? v->originalKey : vs->m_xlatKey;
	r.key.ps = p ? p->originalKey : ps ? ps->m_xlatKey : 0;
	std::lock_guard<std::mutex> lock( m_preload->mutex );
	if ( m_preload->drawn.size() < kMaxRows && m_preload->seen.insert( r.key ).second )
		m_preload->drawn.push_back( r );
}

void CMtlDevice::SavePairs( bool wait )
{
	auto list = m_preload;
	if ( !list )
		return;
	dispatch_block_t save = ^{
		@autoreleasepool
		{
			Rows rows;
			{
				std::lock_guard<std::mutex> lock( list->mutex );
				if ( list->path.empty() || list->drawn.size() == list->saved )
					return;
				rows = list->drawn;
			}
			const size_t n = rows.size();
			if ( WriteRows( list->path, list->header, rows ) )
			{
				list->saved = n;
				MtlLog( "shader pairs: saved %zu (%zu used this session)\n", rows.size(), n );
			}
			else if ( !list->warned )
			{
				list->warned = true;
				MtlLog( "shader pairs: could not write %s, will retry\n", list->path.c_str() );
			}
		}
	};
	if ( wait )
		dispatch_sync( list->queue, save );
	else
		dispatch_async( list->queue, save );
}

void IDirect3DDevice9::SelectShaderPairs( const char *map )
{
	if ( !m_mtl->m_preload )
		return;
	char name[MAX_PATH];
	V_FileBase( map, name, sizeof( name ) );
	V_strlower( name );
	m_mtl->m_preload->map.store( HashBytes( name, strlen( name ) ) );
}

bool IDirect3DDevice9::QueryShaderPair( const char *vsName, int vsStatic, const char *psName, int psStatic, CUtlVector<MtlPreloadCombo> &matches )
{
	const auto &list = m_mtl->m_preload;
	if ( list && list->ready.load( std::memory_order_acquire ) )
	{
		const uint64 sets = StaticPair( vsName, vsStatic, psName, psStatic );
		auto append = [&]( const Index &index, size_t end, bool fallback )
		{
			auto it = index.find( sets );
			if ( it == index.end() )
				return;
			for ( int i : it->second )
			{
				const PairRow &r = list->loaded[i];
				// A flashlight can need the shadow pass and all its receivers
				// together, even on maps where the pass was rarely recorded.
				const bool shadow = r.key.depthSamplers || ( r.key.depthFormat && !r.key.stencilFormat );
				if ( (size_t)i >= end && !( fallback && shadow ) )
					continue;
				const bool alternate = fallback && ( r.vsCombo == 1 || r.vsCombo == 3 ) && !r.key.depthSamplers;
				matches.AddToTail( MtlPreloadCombo{ r.vsCombo, r.psCombo, i, alternate } );
			}
		};
		append( list->bySets, list->userRows, false );
		const uint64 map = list->map.load();
		auto group = list->factory.find( map );
		const bool fallback = group == list->factory.end();
		if ( fallback )
			group = list->factory.find( 0 );
		if ( group != list->factory.end() )
		{
			// Before the first map, leave compiler slots for its own passes.
			const size_t end = !map ? list->userRows + kStartupPairs :
				fallback ? list->userRows + kCommonPairs : list->loaded.size();
			append( group->second, end, fallback );
			return false;
		}
	}
	// Reserve room for predictions based on observed dynamic permutations.
	std::lock_guard<std::mutex> lock( m_mtl->m_pipelineMutex );
	return m_mtl->m_bProgrammableBlend && m_mtl->m_predictions < kMaxDefaults;
}

// Stop creating and translating speculative combos once the queue is full.
bool IDirect3DDevice9::CanPredictShaderPair()
{
	std::lock_guard<std::mutex> lock( m_mtl->m_pipelineMutex );
	return m_mtl->m_bProgrammableBlend && m_mtl->m_predictions < kMaxPredictions;
}

// A snapshot fixes the shader programs and sampler states, but can be used
// for the window, a single-sample copy or water view, HDR and shadow maps.
void IDirect3DDevice9::WarmProgramPair( IDirect3DVertexShader9 *vertex, IDirect3DPixelShader9 *pixel, const MtlSnapshotState &state )
{
	CMtlShader *vs = vertex->m_shader;
	CMtlShader *ps = pixel ? pixel->m_shader : nullptr;
	std::lock_guard<std::mutex> lock( m_mtl->m_pipelineMutex );
	const MtlFormatInfo *back = m_mtl->m_backColor, *depth = m_mtl->m_backDepth;
	if ( !back )
		return;
	MtlPipelineKey key = {};
	key.vs = vs->m_serial;
	key.ps = MtlShaderKeyId( ps );
	if ( ps )
	{
		key.mode = state.blend ? kMtlModeBlend : state.alphaTest ? kMtlModeAlphaTest : kMtlModeOpaque;
		key.writeMask = state.writeMask;
		key.writeMasks123 = kMtlWriteMasks123All;
		if ( state.blend )
		{
			key.srcBlend = state.src;
			key.dstBlend = state.dst;
			key.blendOp = state.op;
			key.srcAlpha = state.srcAlpha;
			key.dstAlpha = state.dstAlpha;
			key.opAlpha = state.opAlpha;
		}
	}
	auto queue = [&]( MTLPixelFormat color, const MtlFormatInfo *z, uint samples )
	{
		if ( !z && ps && ps->m_needsDepth )
			return;
		key.colorFormats[0] = color;
		key.depthFormat = z ? z->mtl : 0;
		key.stencilFormat = z && z->hasStencil ? z->mtl : 0;
		key.samples = samples;
		key.alphaToCoverage = ps && samples > 1 && state.alphaToCoverage;
		key.depthSamplers = 0;
		m_mtl->QueueAheadLocked( m_mtl->GeneralKey( key ), vs, ps, false );
		// The same material can be drawn with or without flashlight shadows.
		if ( ps && state.shadowSamplers )
		{
			key.depthSamplers = state.shadowSamplers;
			m_mtl->QueueAheadLocked( m_mtl->GeneralKey( key ), vs, ps, false );
		}
	};
	const MTLPixelFormat color = state.srgb && back->mtlSRGB ? back->mtlSRGB : back->mtl;
	// A depth-only pass can inherit the colour view from the preceding draw.
	if ( !ps && back->mtlSRGB )
	{
		const MTLPixelFormat other = state.srgb ? back->mtl : back->mtlSRGB;
		queue( other, depth, m_mtl->m_backSamples );
		queue( other, depth, 1 );
	}
	queue( color, depth, m_mtl->m_backSamples );
	queue( color, depth, 1 );
	queue( color, nullptr, 1 );
	for ( const auto hdr : { MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA16Unorm } )
	{
		queue( hdr, depth, 1 );
		queue( hdr, nullptr, 1 );
	}
	const MTLPixelFormat shadow = MtlGetFormatInfo( D3DFMT_X1R5G5B5 )->mtl;
	queue( shadow, MtlGetFormatInfo( D3DFMT_D16 ), 1 );
	queue( shadow, MtlGetFormatInfo( D3DFMT_D24X8 ), 1 );
}

bool IDirect3DDevice9::WarmShaderPair( IDirect3DVertexShader9 *vertex, IDirect3DPixelShader9 *pixel, int row, bool srgb, IDirect3DVertexShader9 *uncompressed )
{
	if ( !vertex || !vertex->m_shader || ( pixel && !pixel->m_shader ) )
		return false;
	CMtlShader *vs = vertex->m_shader;
	CMtlShader *ps = pixel ? pixel->m_shader : nullptr;
	MtlPipelineKey k = {};
	bool window = row < 0;
	if ( row >= 0 )
	{
		const auto &list = m_mtl->m_preload;
		if ( !list || !list->ready.load( std::memory_order_acquire ) || (size_t)row >= list->loaded.size() )
			return false;
		k = list->loaded[row].key;
		if ( k.vs != ( vs->m_familyInfo ? vertex->m_family.originalKey : vs->m_xlatKey ) ||
			k.ps != ( ps && ps->m_familyInfo ? pixel->m_family.originalKey : ps ? ps->m_xlatKey : 0 ) )
			return false;
		// Factory captures use MSAA on the window. Reflections, shadow maps
		// and post-processing passes keep their own single-sample formats.
		window = (size_t)row >= list->userRows && k.samples > 1 &&
			( k.colorFormats[0] == MTLPixelFormatBGRA8Unorm || k.colorFormats[0] == MTLPixelFormatBGRA8Unorm_sRGB );
		if ( !window && ![m_mtl->m_device supportsTextureSampleCount:k.samples] )
			return false;
	}
	else
	{
		// A snapshot doesn't specify its render pass. Predict only the usual
		// backbuffer, where programmable blending covers any blend and write state.
		if ( !m_mtl->m_bProgrammableBlend || !ps )
			return false;
		k.colorFormats[0] = srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm;
		k.depthFormat = k.stencilFormat = MTLPixelFormatDepth32Float_Stencil8;
	}
	k.vs = vs->m_serial;
	k.ps = MtlShaderKeyId( ps );
	std::lock_guard<std::mutex> lock( m_mtl->m_pipelineMutex );
	if ( window )
	{
		const MtlFormatInfo *color = m_mtl->m_backColor;
		const MtlFormatInfo *depth = m_mtl->m_backDepth;
		if ( !color )
			return false;
		k.colorFormats[0] = k.colorFormats[0] == MTLPixelFormatBGRA8Unorm_sRGB && color->mtlSRGB ? color->mtlSRGB : color->mtl;
		if ( k.depthFormat && depth )
		{
			k.depthFormat = depth->mtl;
			k.stencilFormat = depth->hasStencil ? depth->mtl : 0;
		}
		k.samples = m_mtl->m_backSamples;
		if ( k.samples == 1 )
			k.alphaToCoverage = 0;
	}
	k = m_mtl->GeneralKey( k );
	if ( row < 0 )
	{
		if ( m_mtl->m_predictions >= kMaxPredictions || m_mtl->m_pipelines.count( k ) )
			return false;
		++m_mtl->m_predictions;
	}
	const int speculative = (int)kMaxRows * 2;
	m_mtl->QueueAheadLocked( k, vs, ps, false, row < 0 ? speculative : row );
	if ( uncompressed && uncompressed->m_shader && m_mtl->m_predictions < kMaxDefaults )
	{
		k.vs = uncompressed->m_shader->m_serial;
		if ( !m_mtl->m_pipelines.count( k ) )
		{
			++m_mtl->m_predictions;
			m_mtl->QueueAheadLocked( k, uncompressed->m_shader, ps, false, speculative );
		}
	}
	return true;
}
