#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "tier0/frame_hitch_osx.h"

FrameHitchTimes *Plat_FrameHitchTimes()
{
	static FrameHitchTimes times;
	return &times;
}

namespace
{
std::atomic<unsigned> pending{0};

// Keep one previous generation so rotation never loses the whole history.
// Only formatted frame timings enter this queue, never the console stream.
void AppendHitch( void *context )
{
	const char *line = (const char *)context;
	const char *home = getenv( "HOME" );
	char dir[PATH_MAX], path[PATH_MAX], previous[PATH_MAX];
	if ( home && *home && snprintf( dir, sizeof( dir ), "%s/Library/Caches/tometal", home ) < (int)sizeof( dir ) &&
		snprintf( path, sizeof( path ), "%s/hitches.log", dir ) < (int)sizeof( path ) &&
		snprintf( previous, sizeof( previous ), "%s.1", path ) < (int)sizeof( previous ) )
	{
		mkdir( dir, 0700 );
		const size_t length = strlen( line );
		struct stat st;
		if ( !lstat( path, &st ) && st.st_size + length > 128 * 1024 )
			rename( path, previous );
		int fd = open( path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600 );
		if ( fd >= 0 )
		{
			if ( !fstat( fd, &st ) && S_ISREG( st.st_mode ) && st.st_size + length <= 128 * 1024 )
				write( fd, line, length );
			close( fd );
		}
	}
	free( context );
	--pending;
}
}

void Plat_RecordHitch( const char *line )
{
	static dispatch_queue_t queue = dispatch_queue_create( "engine.hitches", DISPATCH_QUEUE_SERIAL );
	if ( pending.fetch_add( 1 ) < 64 )
	{
		if ( char *copy = strdup( line ) )
		{
			dispatch_async_f( queue, copy, AppendHitch );
			return;
		}
	}
	--pending;
}
