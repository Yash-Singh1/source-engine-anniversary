//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtlxlatcache.cpp: the translation cache's file (see mtlxlatcache.h).
//
//==================================================================================================

#include "mtlxlatcache.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace MtlXlatCache
{

static const size_t kSumOffset = offsetof( Record, sum );

uint64_t RecordSum( const Record &r, const char *msl, size_t len )
{
	uint64_t h = 0xcbf29ce484222325ull;
	const unsigned char *p = (const unsigned char *)&r;
	for ( size_t i = 0; i < kSumOffset; i++ )
		h = ( h ^ p[i] ) * 0x100000001b3ull;
	for ( size_t i = 0; i < len; i++ )
		h = ( h ^ (unsigned char)msl[i] ) * 0x100000001b3ull;
	h ^= h >> 31;
	return h ^ ( (uint64_t)len << 1 ) ^ 0x5851f42d4c957f2dull;
}

void AppendRecord( std::string *out, Record r, const std::string &msl )
{
	r.mslLen = (uint32_t)msl.size();
	r.sum = RecordSum( r, msl.data(), msl.size() );
	out->append( (const char *)&r, sizeof( r ) );
	out->append( msl );
}

size_t ParseRecords( const char *data, size_t size, size_t pos, std::unordered_map<uint64_t, Entry> *out )
{
	while ( pos + sizeof( Record ) <= size )
	{
		Record r;
		memcpy( &r, data + pos, sizeof( r ) );
		if ( r.mslLen > kMaxMsl || pos + sizeof( Record ) + r.mslLen > size || ( r.flags & 0xF8u ) != 0 )
			break;
		const char *msl = data + pos + sizeof( Record );
		if ( RecordSum( r, msl, r.mslLen ) != r.sum )
			break;		// cut short or damaged: nothing after it is trusted
		if ( out )
		{
			Entry &e = ( *out )[r.key];
			e.rec = r;
			e.msl.assign( msl, r.mslLen );
		}
		pos += sizeof( Record ) + r.mslLen;
	}
	return pos;
}

// Reads [from, to) of fd into *out.
static bool ReadRange( int fd, size_t from, size_t to, std::string *out )
{
	out->resize( to - from );
	size_t done = 0;
	while ( done < out->size() )
	{
		const ssize_t n = pread( fd, &( *out )[done], out->size() - done, (off_t)( from + done ) );
		if ( n < 0 && errno == EINTR )
			continue;
		if ( n <= 0 )
			return false;
		done += (size_t)n;
	}
	return true;
}

// Writes data at offset (all of it, or false). testLimit >= 0 stops after that many bytes and fails (tests).
static bool WriteAll( int fd, size_t offset, const std::string &data, long testLimit )
{
	size_t len = data.size();
	const bool cut = testLimit >= 0 && (size_t)testLimit < len;
	if ( cut )
		len = (size_t)testLimit;
	size_t done = 0;
	while ( done < len )
	{
		const ssize_t n = pwrite( fd, data.data() + done, len - done, (off_t)( offset + done ) );
		if ( n < 0 && errno == EINTR )
			continue;
		if ( n <= 0 )
			return false;
		done += (size_t)n;
	}
	return !cut;
}

int File::LockDir( int op )
{
	if ( m_dir.empty() )
		return -1;
	const std::string lockPath = m_dir + "/.lock";
	const int fd = open( lockPath.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW, 0644 );
	if ( fd < 0 )
		return -1;
	while ( flock( fd, op ) != 0 )
	{
		if ( errno != EINTR )
		{
			close( fd );
			return -1;
		}
	}
	return fd;
}

static void Unlock( int fd )
{
	if ( fd >= 0 )
	{
		flock( fd, LOCK_UN );
		close( fd );
	}
}

static std::string BuildName( const uint8_t build[16] )
{
	char name[33];
	for ( int i = 0; i < 16; ++i )
		snprintf( name + i * 2, 3, "%02x", build[i] );
	return name;
}

bool File::Open( const std::string &dir, const uint8_t build[16], int maxAgeDays )
{
	m_dir.clear();
	mkdir( dir.c_str(), 0755 );
	memset( &m_header, 0, sizeof( m_header ) );
	m_header.magic = kMagic;
	m_header.version = kVersion;
	memcpy( m_header.build, build, 16 );
	m_path = dir + "/" + BuildName( build ) + ".bin";
	m_ino = 0;
	m_validEnd = 0;

	// A linked cache directory can point at a different installation.
	struct stat directory;
	if ( lstat( dir.c_str(), &directory ) || !S_ISDIR( directory.st_mode ) || access( dir.c_str(), W_OK ) )
		return false;

	// Prune stale caches and abandoned temporary files only when the header matches the filename.
	m_dir = dir;
	const int lock = LockDir( LOCK_EX );
	if ( lock < 0 )
	{
		m_dir.clear();
		return false;
	}
	const time_t now = time( nullptr );
	const time_t maxAge = (time_t)maxAgeDays * 86400;
	if ( DIR *d = opendir( dir.c_str() ) )
	{
		while ( dirent *de = readdir( d ) )
		{
			const std::string file = de->d_name;
			// Only <UUID>.bin and <UUID>.bin.<pid>.tmp belong to this cache.
			if ( file.size() < 36 || strspn( file.c_str(), "0123456789abcdef" ) != 32 || file.compare( 32, 4, ".bin" ) )
				continue;
			const bool bin = file.size() == 36;
			const bool tmp = file.size() > 41 && file[36] == '.' && file.compare( file.size() - 4, 4, ".tmp" ) == 0 &&
				strspn( file.c_str() + 37, "0123456789" ) == file.size() - 41;
			if ( ( !bin && !tmp ) || dir + "/" + file == m_path )
				continue;
			const std::string path = dir + "/" + file;
			struct stat st;
			if ( lstat( path.c_str(), &st ) || !S_ISREG( st.st_mode ) || now - st.st_mtime <= ( tmp ? 86400 : maxAge ) )
				continue;
			const int fd = open( path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK );
			if ( fd < 0 )
				continue;
			Header h;
			const bool cache = read( fd, &h, sizeof( h ) ) == sizeof( h ) && h.magic == kMagic && h.version == kVersion;
			close( fd );
			if ( cache && file.compare( 0, 32, BuildName( h.build ) ) == 0 )
				unlink( path.c_str() );
		}
		closedir( d );
	}
	Unlock( lock );
	return true;
}

bool File::Load( std::unordered_map<uint64_t, Entry> *out, bool *pTorn )
{
	*pTorn = false;
	const int lock = LockDir( LOCK_SH );
	if ( lock < 0 )
		return false;
	const int fd = open( m_path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK );
	bool ok = true;
	if ( fd >= 0 )
	{
		struct stat st;
		std::string data;
		if ( fstat( fd, &st ) == 0 && S_ISREG( st.st_mode ) && (size_t)st.st_size >= sizeof( Header ) && (size_t)st.st_size <= kMaxFile &&
			ReadRange( fd, 0, (size_t)st.st_size, &data ) && memcmp( data.data(), &m_header, sizeof( Header ) ) == 0 )
		{
			m_ino = (uint64_t)st.st_ino;
			m_validEnd = ParseRecords( data.data(), data.size(), sizeof( Header ), out );
			*pTorn = m_validEnd != data.size();
		}
		else
		{
			m_ino = 0;		// unusable: the next save writes it again
			m_validEnd = 0;
			*pTorn = true;
		}
		close( fd );
	}
	else
		ok = errno == ENOENT;
	Unlock( lock );
	return ok;
}

bool File::Save( const std::string &batch, const std::function<void( std::string * )> &serializeAll,
	std::unordered_map<uint64_t, Entry> *pTheirs, bool *pRewrote )
{
	*pRewrote = false;
	const long testLimit = m_testShortWrite;
	m_testShortWrite = -1;
	const int lock = LockDir( LOCK_EX );
	if ( lock < 0 )
		return false;
	int fd = open( m_path.c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK );
	if ( fd >= 0 )
	{
		struct stat st;
		Header h;
		if ( fstat( fd, &st ) == 0 && S_ISREG( st.st_mode ) && (size_t)st.st_size >= sizeof( Header ) && (size_t)st.st_size <= kMaxFile &&
			pread( fd, &h, sizeof( h ), 0 ) == (ssize_t)sizeof( h ) && memcmp( &h, &m_header, sizeof( h ) ) == 0 )
		{
			// This build's file: read what was added since this process last looked (all of it if another process
			// put a new file in place), cut off a damaged tail, then append.
			const size_t size = (size_t)st.st_size;
			const size_t from = ( (uint64_t)st.st_ino == m_ino && m_validEnd >= sizeof( Header ) && m_validEnd <= size ) ? m_validEnd : sizeof( Header );
			size_t end = size;
			if ( from < size )
			{
				std::string tail;
				if ( !ReadRange( fd, from, size, &tail ) )
				{
					close( fd );
					Unlock( lock );
					return false;
				}
				end = from + ParseRecords( tail.data(), tail.size(), 0, pTheirs );
			}
			bool ok = end == size || ftruncate( fd, (off_t)end ) == 0;
			if ( ok && !batch.empty() )
			{
				ok = end + batch.size() <= kMaxFile && WriteAll( fd, end, batch, testLimit );
				if ( !ok )
					ftruncate( fd, (off_t)end );	// no partial record stays behind
				else
					end += batch.size();
			}
			if ( ok )
			{
				m_ino = (uint64_t)st.st_ino;
				m_validEnd = end;
			}
			close( fd );
			Unlock( lock );
			return ok;
		}
		close( fd );
	}

	// Missing, from another version, or unreadable: a whole new file, moved into place.
	std::string data( (const char *)&m_header, sizeof( m_header ) );
	serializeAll( &data );
	char suffix[32];
	snprintf( suffix, sizeof( suffix ), ".%d.tmp", (int)getpid() );
	const std::string tmp = m_path + suffix;
	fd = open( tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644 );
	bool ok = fd >= 0 && data.size() <= kMaxFile && WriteAll( fd, 0, data, testLimit );
	if ( fd >= 0 && close( fd ) != 0 )
		ok = false;
	struct stat st;
	ok = ok && rename( tmp.c_str(), m_path.c_str() ) == 0 && stat( m_path.c_str(), &st ) == 0;
	if ( ok )
	{
		m_ino = (uint64_t)st.st_ino;
		m_validEnd = data.size();
		*pRewrote = true;
	}
	else if ( fd >= 0 )
		unlink( tmp.c_str() );
	Unlock( lock );
	return ok;
}

} // namespace MtlXlatCache
