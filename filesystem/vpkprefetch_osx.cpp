// Warm the selected map and the archive lines it references. All data used
// by the game still goes through the normal search paths and validation.
#include <atomic>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "basefilesystem.h"
#include "../vpklib/packedstore_internal.h"
#include "gamebspfile.h"
#include "tier0/icommandline.h"
#include "tier1/characterset.h"
#include "tier1/lzmaDecoder.h"
#include "tier1/utlbuffer.h"

namespace
{
// Map mounts and shutdown run on the main thread. A newer mount cancels
// outstanding work without making the loader wait for a disk request.
dispatch_queue_t s_MapReads;
std::atomic<unsigned> s_Generation;
constexpr off_t lineSize = 1 << 20; // CPackedStoreReadCache
constexpr off_t maxRun = 4 << 20;

bool HasExtension( const char *path, const char *extension )
{
	const char *ext = *path ? V_GetFileExtension( path ) : nullptr;
	return ext && !V_stricmp( ext, extension );
}

struct Range
{
	int fd;
	off_t offset, size;
};

bool ReadBytes( Range range, std::string &out, bool compressed = false )
{
	// Speculative parsing must never allocate based on an unchecked lump size.
	if ( range.size <= 0 || range.size > ( 16 << 20 ) )
		return false;
	out.resize( range.size );
	if ( pread( range.fd, &out[0], range.size, range.offset ) != range.size )
		return false;
	if ( !compressed )
		return true;

	lzma_header_t header;
	if ( out.size() < sizeof( header ) )
		return false;
	memcpy( &header, out.data(), sizeof( header ) );
	if ( header.id != LZMA_ID || !header.actualSize || header.actualSize > ( 16 << 20 ) ||
		header.lzmaSize > out.size() - sizeof( header ) || header.properties[0] >= 225 )
		return false;
	std::string expanded( header.actualSize, '\0' );
	CLZMA decoder;
	if ( decoder.Uncompress( (unsigned char *)&out[0], (unsigned char *)&expanded[0] ) != header.actualSize )
		return false;
	out.swap( expanded );
	return true;
}

struct MapRead_t
{
	char path[MAX_FILEPATH];
	off_t offset, size;
	unsigned generation;
	std::vector<CPackedStoreRefCount *> stores;
	std::map<std::string, int> archives;
	std::set<std::pair<int, off_t>> lines;
	std::set<std::string> materials;
	std::vector<char> scratch;
	int lookups = 0;
	off_t budget = 192 << 20;

	~MapRead_t()
	{
		for ( auto &file : archives )
			if ( file.second >= 0 )
				close( file.second );
		for ( auto *store : stores )
			store->Release();
	}

	bool Cancelled() const { return generation != s_Generation; }

	// Use independent descriptors. Never seek a game file or contend with
	// the loader for an archive handle or a read-cache slot.
	bool Want( const std::string &name, Range *location = nullptr )
	{
		if ( Cancelled() || lookups >= 32768 || lines.size() >= 1024 || name.empty() ||
			name.size() >= MAX_PATH || name.find( ".." ) != std::string::npos )
			return false;
		++lookups;
		for ( auto *store : stores )
		{
			auto h = store->OpenFile( name.c_str() );
			if ( !h )
				continue;
			if ( h.m_nFileNumber == VPKFILENUMBER_EMBEDDED_IN_DIR_FILE || h.m_nFileSize <= h.m_nMetaDataSize )
				return false;
			char file[MAX_FILEPATH];
			store->GetDataFileName( file, sizeof( file ), h.m_nFileNumber );
			auto entry = archives.emplace( file, -1 );
			int &fd = entry.first->second;
			if ( entry.second && archives.size() <= 128 )
			{
				fd = open( file, O_RDONLY );
				if ( fd >= 0 )
					fcntl( fd, F_RDAHEAD, 0 );
			}
			if ( fd < 0 )
				return false;
			const Range range = { fd, (uint32)h.m_nFileOffset, h.m_nFileSize - h.m_nMetaDataSize };
			for ( off_t pos = range.offset & ~( lineSize - 1 ); pos < range.offset + range.size && lines.size() < 1024; pos += lineSize )
				lines.emplace( fd, pos );
			// A prefix in the directory is part of the VMT syntax. Do not
			// parse just the remainder as a complete file.
			if ( location && h.m_nMetaDataSize )
				return false;
			if ( location )
				*location = range;
			return true;
		}
		return false;
	}

	void Warm( Range range )
	{
		const size_t page = getpagesize();
		std::vector<char> resident( maxRun / page + 1 );
		for ( off_t pos = 0; pos < range.size && !Cancelled() && budget > 0; pos += maxRun )
		{
			const off_t start = range.offset + pos;
			const size_t bytes = Min( maxRun, range.size - pos );
			const size_t delta = start % page;
			void *addr = mmap( NULL, bytes + delta, PROT_READ, MAP_SHARED, range.fd, start - delta );
			if ( addr != MAP_FAILED )
			{
				bool cached = mincore( addr, bytes + delta, resident.data() ) == 0;
				munmap( addr, bytes + delta );
				for ( size_t i = 0; cached && i * page < bytes + delta; ++i )
					cached = ( resident[i] & MINCORE_INCORE ) != 0;
				if ( cached )
					continue;
			}
			scratch.resize( bytes );
			budget -= bytes;
			if ( pread( range.fd, scratch.data(), bytes, start ) != (ssize_t)bytes )
				break;
		}
	}

	void Material( std::string name, int depth = 0 )
	{
		if ( name.compare( 0, 10, "materials/" ) == 0 )
			name.erase( 0, 10 );
		if ( HasExtension( name.c_str(), "vmt" ) )
			name.resize( name.size() - 4 );
		if ( name.empty() || depth >= 8 || materials.size() >= 4096 || !materials.insert( name ).second )
			return;
		Range range;
		if ( !Want( "materials/" + name + ".vmt", &range ) || range.size > ( 64 << 10 ) )
			return;
		std::string text;
		if ( ReadBytes( range, text ) )
			Scan( text, depth + 1 );
	}

	void Model( const std::string &name )
	{
		if ( !Want( name ) )
			return;
		const std::string base = name.substr( 0, name.size() - 4 );
		for ( const char *ext : { ".dx90.vtx", ".vvd", ".phy", ".ani" } )
			Want( base + ext );
	}

	// Tokenize only. Never execute proxies or load a file named by the map
	// directly from disk. All lookups go through mounted VPK directories.
	void Scan( const std::string &text, int depth = 0 )
	{
		CUtlBuffer tokens( text.data(), text.size(), CUtlBuffer::TEXT_BUFFER | CUtlBuffer::READ_ONLY );
		characterset_t breaks;
		CharacterSetBuild( &breaks, "{}" );
		char token[MAX_PATH];
		std::string key;
		while ( !Cancelled() && lookups < 32768 && tokens.ParseToken( &breaks, token, sizeof( token ) ) >= 0 )
		{
			V_FixSlashes( token, '/' );
			V_strlower( token );
			const std::string value = token;
			if ( value.empty() || value == "{" || value == "}" )
			{
				key.clear();
				continue;
			}
			if ( depth )
			{
				if ( key == "include" )
					Material( value, depth );
				else if ( !key.empty() && key[0] == '$' && value.find( '/' ) != std::string::npos )
					Want( "materials/" + value + ( HasExtension( token, "vtf" ) ? "" : ".vtf" ) );
			}
			else if ( HasExtension( token, "mdl" ) )
				Model( value );
			else if ( HasExtension( token, "vcd" ) )
				Want( value );
			else if ( HasExtension( token, "wav" ) || HasExtension( token, "mp3" ) )
				Want( "sound/" + value );
			else if ( key == "texture" || key == "material" || HasExtension( token, "vmt" ) )
				Material( value );
			else if ( key == "skyname" )
				for ( const char *side : { "rt", "bk", "lf", "ft", "up", "dn" } )
				{
					Material( "skybox/" + value + side );
					Material( "skybox/" + value + "_hdr" + side );
				}
			key = value;
		}
	}

	void Dependencies( int fd )
	{
		dheader_t header;
		if ( size < sizeof( header ) || pread( fd, &header, sizeof( header ), offset ) != sizeof( header ) ||
			header.ident != IDBSPHEADER )
			return;
		auto read = [&]( off_t start, off_t len, bool compressed, std::string &data )
		{
			return start >= 0 && len > 0 && start + len <= size &&
				ReadBytes( { fd, offset + start, len }, data, compressed );
		};
		auto lump = [&]( int id, std::string &data )
		{
			auto &l = header.lumps[id];
			return read( l.fileofs, l.filelen, memcmp( l.fourCC, "\0\0\0", 4 ) != 0, data );
		};

		std::string data;
		if ( lump( LUMP_TEXDATA_STRING_DATA, data ) )
		{
			for ( size_t pos = 0; pos < data.size() && !Cancelled() && materials.size() < 4096; )
			{
				const size_t end = data.find( '\0', pos );
				if ( end == std::string::npos )
					break;
				if ( end - pos < MAX_PATH )
					Material( data.substr( pos, end - pos ) );
				pos = end + 1;
			}
		}
		if ( lump( LUMP_ENTITIES, data ) )
			Scan( data );
		if ( lump( LUMP_GAME_LUMP, data ) && data.size() >= sizeof( dgamelumpheader_t ) )
		{
			dgamelumpheader_t game;
			memcpy( &game, data.data(), sizeof( game ) );
			for ( int i = 0; i < game.lumpCount && i < 64 && !Cancelled(); ++i )
			{
				dgamelump_t entry;
				const size_t pos = sizeof( game ) + i * sizeof( entry );
				if ( pos + sizeof( entry ) > data.size() )
					break;
				memcpy( &entry, data.data() + pos, sizeof( entry ) );
				if ( entry.id != GAMELUMP_STATIC_PROPS )
					continue;
				const bool compressed = entry.flags & GAMELUMPFLAG_COMPRESSED;
				off_t bytes = Min( entry.filelen, 4 + STATIC_PROP_NAME_LENGTH * 4096 );
				if ( compressed )
				{
					dgamelump_t next;
					if ( i + 1 >= game.lumpCount || pos + 2 * sizeof( entry ) > data.size() )
						break;
					memcpy( &next, data.data() + pos + sizeof( entry ), sizeof( next ) );
					bytes = (off_t)next.fileofs - entry.fileofs;
				}
				std::string props;
				if ( !read( entry.fileofs, bytes, compressed, props ) || props.size() < 4 )
					break;
				int count;
				memcpy( &count, props.data(), 4 );
				for ( int k = 0; k < count && k < 4096 && !Cancelled(); ++k )
				{
					const size_t start = 4 + k * STATIC_PROP_NAME_LENGTH;
					if ( start + STATIC_PROP_NAME_LENGTH > props.size() )
						break;
					const char *name = props.data() + start;
					const std::string model( name, strnlen( name, STATIC_PROP_NAME_LENGTH ) );
					if ( HasExtension( model.c_str(), "mdl" ) )
						Model( model );
				}
				break;
			}
		}

		// The ordered set merges duplicate lines and adjacent reads. Avoid a
		// new seek for each companion file or mip chain.
		for ( auto it = lines.begin(); it != lines.end() && !Cancelled() && budget > 0; )
		{
			Range run = { it->first, it->second, lineSize };
			++it;
			while ( it != lines.end() && it->first == run.fd && it->second == run.offset + run.size )
			{
				run.size += lineSize;
				++it;
			}
			Warm( run );
		}
	}

	void Run()
	{
		if ( Cancelled() )
			return;
		int fd = open( path, O_RDONLY );
		if ( fd < 0 )
			return;
		struct stat st;
		if ( fstat( fd, &st ) == 0 && S_ISREG( st.st_mode ) && offset < st.st_size )
		{
			const off_t available = st.st_size - offset;
			size = size ? Min( size, available ) : available;
			fcntl( fd, F_RDAHEAD, 0 );
			Warm( { fd, offset, Min( size, (off_t)( 512 << 20 ) ) } );
			if ( !Cancelled() && budget > 0 && !stores.empty() )
				Dependencies( fd );
		}
		close( fd );
	}
};

void ReadMap( void *context )
{
	auto *map = (MapRead_t *)context;
	map->Run();
	delete map;
}
} // namespace

void CBaseFileSystem::PrefetchMap( const char *path, const CPackedStoreFileHandle &handle )
{
	unsigned generation = ++s_Generation;
	if ( CommandLine()->FindParm( "-nopreload" ) || CommandLine()->FindParm( "-nomapprefetch" ) )
		return;
	if ( handle && ( handle.m_nFileNumber == VPKFILENUMBER_EMBEDDED_IN_DIR_FILE || handle.m_nMetaDataSize || handle.m_nFileSize <= 0 ) )
		return;

	auto *map = new MapRead_t();
	map->generation = generation;
	CSearchPathsIterator iter( this, "GAME" );
	for ( CSearchPath *sp = iter.GetFirst(); sp; sp = iter.GetNext() )
	{
		if ( auto *store = sp->GetPackedStore() )
		{
			// On slow volumes trade more read-ahead for fewer foreground seeks.
			if ( store->HasSlowReads() )
				map->budget = 512 << 20;
			store->AddRef();
			map->stores.push_back( store );
		}
	}
	if ( handle )
	{
		handle.m_pOwner->GetDataFileName( map->path, sizeof( map->path ), handle.m_nFileNumber );
		map->offset = (uint32)handle.m_nFileOffset;
		map->size = handle.m_nFileSize;
	}
	else
		V_strcpy_safe( map->path, path );

	if ( !s_MapReads )
		s_MapReads = dispatch_queue_create( "filesystem.map-read", DISPATCH_QUEUE_SERIAL );
	dispatch_async_f( s_MapReads, map, ReadMap );
}

void CBaseFileSystem::StopMapPrefetch()
{
	if ( s_MapReads )
	{
		++s_Generation;
		dispatch_sync_f( s_MapReads, NULL, []( void * ) {} );
		dispatch_release( s_MapReads );
		s_MapReads = NULL;
	}
}
