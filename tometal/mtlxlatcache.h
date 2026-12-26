//========= Copyright Valve Corporation, All rights reserved. ============//
//
// mtlxlatcache.h: the translation cache's file (tometal, macOS only).
//
// One file per libtometal build, <dir>/<LC_UUID>.bin, so a game of another build can never add records to it. Every
// read, append, repair and rewrite of any file in <dir> holds an flock on <dir>/.lock, a file that is never renamed or
// deleted, so the lock is the same object for every process. Each record carries a checksum, and a reader stops at the
// first record that fails it; a writer that finds such a tail truncates it before appending. An append that fails is
// truncated away and reported, so the caller keeps its records and tries again later.
//
// Plain C++ and POSIX, no engine headers, so a test can build it on its own and run several processes against one
// directory.
//
//==================================================================================================

#ifndef TOMETAL_MTLXLATCACHE_H
#define TOMETAL_MTLXLATCACHE_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace MtlXlatCache
{

static const uint32_t kMagic = 0x584c544d;		// 'MTLX'
static const uint32_t kVersion = 2;				// 2: one file per build, records with a checksum
static const size_t kMaxFile = 64u << 20;		// a bigger file is not read (and is started again)
static const uint32_t kMaxMsl = 4u << 20;		// a record claiming more MSL than this is damage

struct Header
{
	uint32_t	magic, version;
	uint8_t		build[16];		// libtometal's LC_UUID
};

struct Record					// followed by mslLen bytes of MSL
{
	uint64_t	key, check;		// two hashes of the tokens and the translation inputs
	uint64_t	mslHash;		// CMtlShader::m_hash
	uint32_t	mslLen;
	uint32_t	flags;			// 1 vertex, 2 writes depth, 4 uses the clip vertex; bits 8..31 the varying mask
	uint32_t	highWater, highWaterBone, samplerMask, samplerTypes, fragDataMask, attribMask;
	uint8_t		attribMap[16];
	uint64_t	sum;			// RecordSum of the fields above and the MSL
};
static_assert( sizeof( Header ) == 24, "on-disk layout" );
static_assert( sizeof( Record ) == 80, "on-disk layout" );

struct Entry
{
	Record		rec;
	std::string	msl;
};

uint64_t RecordSum( const Record &r, const char *msl, size_t len );
void AppendRecord( std::string *out, Record r, const std::string &msl );	// sets r.sum

// Parses records from data[pos, size): every valid one goes to *out (a later one replaces an earlier one with its key).
// Returns the end of the last valid record.
size_t ParseRecords( const char *data, size_t size, size_t pos, std::unordered_map<uint64_t, Entry> *out );

class File
{
public:
	// dir: <game write path>/mtlshadercache (made if missing). Removes other builds' files not written for
	// maxAgeDays, and the single-file cache of earlier builds (legacyPath, if given) once it is that old.
	bool Open( const std::string &dir, const uint8_t build[16], int maxAgeDays = 14, const std::string &legacyPath = std::string() );
	const std::string &Path() const { return m_path; }

	// Reads every valid record (shared lock). *pTorn: the file ends in a record that failed its check.
	bool Load( std::unordered_map<uint64_t, Entry> *out, bool *pTorn );

	// Writes the serialized records in batch (AppendRecord output) under the exclusive lock:
	// - the file holds this build's header: anything after its last valid record is cut off, then batch is
	//   appended; records other processes appended since this one last looked are returned in *pTheirs;
	// - it is missing or has another header: a new file of the header and every record goes in place (rename);
	//   serializeAll appends every record the caller knows, those of batch included (AppendRecord), to its argument.
	// Returns false, leaving the file as it was, if the write fails (a full disk): the caller keeps the batch.
	bool Save( const std::string &batch, const std::function<void( std::string * )> &serializeAll,
		std::unordered_map<uint64_t, Entry> *pTheirs, bool *pRewrote );

	size_t Bytes() const { return m_validEnd; }

	// Tests: the next Save's write stops after this many bytes and fails, as on a full disk (-1: off).
	long m_testShortWrite = -1;

private:
	int LockDir( int op );
	std::string m_dir, m_path;
	Header m_header = {};
	uint64_t m_ino = 0;			// the file's inode when this process last read or wrote it
	size_t m_validEnd = 0;		// and the end of its last valid record then
};

} // namespace MtlXlatCache

#endif // TOMETAL_MTLXLATCACHE_H
