// Warm the selected BSP in disk order during level loading. The loader
// still reads every lump through its normal filesystem and validation path.
#include <atomic>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "basefilesystem.h"
#include "../vpklib/packedstore_internal.h"

namespace
{
// Map mounts and shutdown run on the main thread. A newer mount cancels
// outstanding work without making the loader wait for a disk request.
dispatch_queue_t s_MapReads;
std::atomic<unsigned> s_Generation;

struct MapRead_t
{
	char path[MAX_FILEPATH];
	off_t offset, size;
	unsigned generation;
};

void ReadMap( void *context )
{
	MapRead_t map = *(MapRead_t *)context;
	delete (MapRead_t *)context;
	if ( map.generation != s_Generation )
		return;

	int fd = open( map.path, O_RDONLY );
	if ( fd < 0 )
		return;

	struct stat st;
	if ( fstat( fd, &st ) == 0 && S_ISREG( st.st_mode ) && map.offset < st.st_size )
	{
		const off_t limit = Min( st.st_size - map.offset, (off_t)( 512 << 20 ) );
		const off_t size = map.size ? Min( map.size, limit ) : limit;
		const size_t chunk = 4 << 20;
		const size_t page = getpagesize();
		std::vector<char> resident( chunk / page + 1 );
		std::vector<char> buffer;
		fcntl( fd, F_RDAHEAD, 0 );
		for ( off_t pos = 0; pos < size && map.generation == s_Generation; pos += chunk )
		{
			const off_t offset = map.offset + pos;
			const size_t bytes = Min( chunk, (size_t)( size - pos ) );
			// VPK entries need not start on a page boundary.
			const size_t delta = offset % page;
			void *addr = mmap( NULL, bytes + delta, PROT_READ, MAP_SHARED, fd, offset - delta );
			if ( addr != MAP_FAILED )
			{
				bool cached = mincore( addr, bytes + delta, resident.data() ) == 0;
				munmap( addr, bytes + delta );
				for ( size_t i = 0; cached && i * page < bytes + delta; ++i )
					cached = ( resident[i] & MINCORE_INCORE ) != 0;
				if ( cached )
					continue;
			}

			buffer.resize( bytes );
			if ( pread( fd, buffer.data(), bytes, offset ) != (ssize_t)bytes )
				break;
		}
	}
	close( fd );
}
} // namespace

void CBaseFileSystem::PrefetchMap( const char *path, const CPackedStoreFileHandle &handle )
{
	unsigned generation = ++s_Generation;
	if ( handle && ( handle.m_nFileNumber == VPKFILENUMBER_EMBEDDED_IN_DIR_FILE || handle.m_nFileSize <= handle.m_nMetaDataSize ) )
		return;

	// No work for launches whose mounted archives are already fast.
	CSearchPathsIterator iter( this, "GAME" );
	for ( CSearchPath *sp = iter.GetFirst(); sp; sp = iter.GetNext() )
	{
		CPackedStore *store = sp->GetPackedStore();
		if ( !store || !store->HasSlowReads() )
			continue;

		MapRead_t *map = new MapRead_t();
		map->generation = generation;
		if ( handle )
		{
			handle.m_pOwner->GetDataFileName( map->path, sizeof( map->path ), handle.m_nFileNumber );
			map->offset = (uint32)handle.m_nFileOffset;
			map->size = handle.m_nFileSize - handle.m_nMetaDataSize;
		}
		else
			V_strcpy_safe( map->path, path );

		if ( !s_MapReads )
			s_MapReads = dispatch_queue_create( "filesystem.map-read", DISPATCH_QUEUE_SERIAL );
		dispatch_async_f( s_MapReads, map, ReadMap );
		break;
	}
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
