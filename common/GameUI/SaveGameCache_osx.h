// Both save dialogs scan the same files repeatedly on the UI thread.
// Cache just the raw header fields. Formatting and sorting still run on each scan.
#pragma once

#include <sys/stat.h>
#include "tier1/utldict.h"

static bool ReadCachedSaveHeader( const char *pFileName, const char *pPathID,
	char (&map)[SAVEGAME_MAPNAME_LEN], char (&comment)[SAVEGAME_COMMENT_LEN],
	int (*readHeader)( FileHandle_t, char *, int, char *, int ) )
{
	struct Entry_t
	{
		dev_t device;
		ino_t inode;
		off_t size;
		timespec modified, changed;
		char map[SAVEGAME_MAPNAME_LEN];
		char comment[SAVEGAME_COMMENT_LEN];
	};
	static CUtlDict<Entry_t> entries( k_eDictCompareTypeCaseSensitive );

	// Resolving the path distinguishes different mounted mods. Packed saves
	// and files without a reliable stat go through the original reader.
	char path[MAX_PATH];
	struct stat st;
	bool cacheable = g_pFullFileSystem->RelativePathToFullPath_safe( pFileName, pPathID, path ) &&
		stat( path, &st ) == 0 && S_ISREG( st.st_mode );
	int index = cacheable ? entries.Find( path ) : entries.InvalidIndex();
	if ( index != entries.InvalidIndex() )
	{
		const Entry_t &entry = entries[index];
		if ( entry.device == st.st_dev && entry.inode == st.st_ino && entry.size == st.st_size &&
			entry.modified.tv_sec == st.st_mtimespec.tv_sec && entry.modified.tv_nsec == st.st_mtimespec.tv_nsec &&
			entry.changed.tv_sec == st.st_ctimespec.tv_sec && entry.changed.tv_nsec == st.st_ctimespec.tv_nsec )
		{
			V_strcpy_safe( map, entry.map );
			V_strcpy_safe( comment, entry.comment );
			return true;
		}
	}

	FileHandle_t file = g_pFullFileSystem->Open( pFileName, "rb", pPathID );
	if ( file == FILESYSTEM_INVALID_HANDLE )
		return false;
	bool ok = readHeader( file, map, sizeof( map ), comment, sizeof( comment ) ) != 0;
	g_pFullFileSystem->Close( file );
	if ( ok && cacheable )
	{
		if ( index == entries.InvalidIndex() )
		{
			if ( entries.Count() >= 2048 )
				entries.RemoveAll();
			index = entries.Insert( path );
		}
		Entry_t &entry = entries[index];
		entry.device = st.st_dev;
		entry.inode = st.st_ino;
		entry.size = st.st_size;
		entry.modified = st.st_mtimespec;
		entry.changed = st.st_ctimespec;
		V_strcpy_safe( entry.map, map );
		V_strcpy_safe( entry.comment, comment );
	}
	return ok;
}
