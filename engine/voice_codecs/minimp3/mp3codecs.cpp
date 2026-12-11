#include "interface.h"

#define MINIMP3_IMPLEMENTATION
#include "minimp3_ex.h"
#include "vaudio/ivaudio.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

// The engine's streamed sources ('*' sounds: CWaveDataStreamAsync) only read forward:
// a request before the current buffer returns data from the current position instead,
// and a request at offset 0 makes the MP3 mixer re-detect its ID3 header from that data.
// minimp3 reads the first frames while opening and then seeks back to the first frame,
// so the decoder keeps a copy of the start of the stream and serves those seeks from it.
// Nothing before the copy's end is ever requested from the engine twice.
static const size_t MP3_PREFIX_SIZE = MINIMP3_IO_SIZE + 64 * 1024;

struct AudioStream_s
{
	IAudioStreamEvent *stream_event;
	uint64_t offset;		// position minimp3 reads from next
	uint64_t stream_pos;	// position the engine stream has delivered up to
	uint8_t *prefix;		// bytes [0, prefix_len) of the stream
	size_t prefix_len;
	bool prefix_open;		// still recording: every byte so far went into the prefix
	bool error;				// minimp3 asked for data before the prefix that the stream cannot give again
};

static inline uint64_t mp3_min( uint64_t a, uint64_t b ) { return a < b ? a : b; }

static size_t mp3dec_read_callback( void *buf, size_t size, void *user_data )
{
	AudioStream_s *stream = static_cast<AudioStream_s *>( user_data );
	uint8_t *out = static_cast<uint8_t *>( buf );
	size_t done = 0;
	// A forward skip (ID3 tag) while the copy is still being made reads the skipped bytes
	// into the copy, so a later seek back into them still works.
	if ( stream->prefix_open && stream->stream_pos == stream->prefix_len && stream->offset > stream->prefix_len &&
		 stream->offset <= MP3_PREFIX_SIZE )
	{
		while ( stream->prefix_len < stream->offset )
		{
			int want = (int)( stream->offset - stream->prefix_len );
			int got = stream->stream_event->StreamRequestData( stream->prefix + stream->prefix_len, want, (int)stream->prefix_len );
			if ( got <= 0 )
				return 0;
			stream->prefix_len += got;
			stream->stream_pos = stream->prefix_len;
		}
	}
	while ( done < size )
	{
		if ( stream->offset < stream->prefix_len )
		{
			size_t n = (size_t)mp3_min( size - done, stream->prefix_len - stream->offset );
			memcpy( out + done, stream->prefix + stream->offset, n );
			stream->offset += n;
			done += n;
			continue;
		}
		if ( stream->offset < stream->stream_pos )
		{
			// Behind the stream and not in the copy: the engine would hand back the wrong bytes.
			stream->error = true;
			break;
		}
		int want = (int)mp3_min( size - done, INT_MAX );
		int got = stream->stream_event->StreamRequestData( out + done, want, (int)stream->offset );
		if ( got <= 0 )
			break;
		if ( stream->prefix_open )
		{
			if ( stream->offset == stream->prefix_len && stream->prefix_len + got <= MP3_PREFIX_SIZE )
			{
				memcpy( stream->prefix + stream->prefix_len, out + done, got );
				stream->prefix_len += got;
			}
			else
			{
				stream->prefix_open = false;
			}
		}
		stream->offset += got;
		stream->stream_pos = stream->offset;
		done += got;
		if ( got < want )
			break;	// end of the stream
	}
	return done;
}

static int mp3dec_seek_callback( uint64_t position, void *user_data )
{
	AudioStream_s *stream = static_cast<AudioStream_s *>( user_data );
	if ( position < stream->stream_pos && position >= stream->prefix_len )
	{
		stream->error = true;
		return MP3D_E_IOERROR;
	}
	stream->offset = position;
	return 0;
}

class CMiniMP3 : public IAudioStream
{
public:
	CMiniMP3();
	virtual ~CMiniMP3();
	bool Init( IAudioStreamEvent *pHandler );

	// IAudioStream functions
	virtual int	Decode( void *pBuffer, unsigned int bufferSize );
	virtual int GetOutputBits();
	virtual int GetOutputRate();
	virtual int GetOutputChannels();
	virtual unsigned int GetPosition();
	virtual void SetPosition( unsigned int position );
private:
	mp3dec_ex_t mp3d;
	mp3dec_io_t mp3io;
	struct AudioStream_s audio_stream;
};

CMiniMP3::CMiniMP3()
{
	memset( &mp3d, 0, sizeof( mp3d ) );
	memset( &audio_stream, 0, sizeof( audio_stream ) );
}

CMiniMP3::~CMiniMP3()
{
	mp3dec_ex_close( &mp3d );
	free( audio_stream.prefix );
}

bool CMiniMP3::Init( IAudioStreamEvent *pHandler )
{
	audio_stream.stream_event = pHandler;
	audio_stream.prefix = (uint8_t *)malloc( MP3_PREFIX_SIZE );
	if ( !audio_stream.prefix )
		return false;
	audio_stream.prefix_open = true;

	mp3io.read = &mp3dec_read_callback;
	mp3io.read_data = &audio_stream;
	mp3io.seek = &mp3dec_seek_callback;
	mp3io.seek_data = &audio_stream;
	// No scan of the whole stream for its length (the engine knows it from the source), so
	// the open reads only the first frames. It leaves the stream at the first audio frame
	// (after any VBR info frame, with the encoder delay set to be skipped). Seeks are byte
	// positions, as GetPosition/SetPosition use them.
	if ( mp3dec_ex_open_cb( &mp3d, &mp3io, MP3D_SEEK_TO_BYTE | MP3D_DO_NOT_SCAN ) || audio_stream.error )
		return false;

	return mp3d.info.hz > 0 && mp3d.info.channels > 0;
}


// IAudioStream functions
int	CMiniMP3::Decode( void *pBuffer, unsigned int bufferSize )
{
	size_t readed = mp3dec_ex_read(&mp3d, (mp3d_sample_t*)pBuffer, bufferSize/2);
	return readed*2;
}


int CMiniMP3::GetOutputBits()
{
	return 16;
}


int CMiniMP3::GetOutputRate()
{
	return mp3d.info.hz;
}


int CMiniMP3::GetOutputChannels()
{
	return mp3d.info.channels;
}


// Byte position in the stream of the next undecoded data (saved with a game's music).
unsigned int CMiniMP3::GetPosition()
{
	uint64_t buffered = mp3d.input_filled - mp3d.input_consumed;
	return (unsigned int)( audio_stream.offset > buffered ? audio_stream.offset - buffered : 0 );
}

// Forward seek to a byte position from GetPosition (the decoder resyncs on the next frame).
void CMiniMP3::SetPosition( unsigned int position )
{
	if ( position <= GetPosition() )
		return;
	mp3dec_ex_seek( &mp3d, position );
}


class CVAudio : public IVAudio
{
public:
	IAudioStream *CreateMP3StreamDecoder( IAudioStreamEvent *pEventHandler )
	{
		CMiniMP3 *pMP3 = new CMiniMP3;
		if ( !pMP3->Init( pEventHandler ) )
		{
			delete pMP3;
			return NULL;
		}
		return pMP3;
	}

	void DestroyMP3StreamDecoder( IAudioStream *pDecoder )
	{
		 delete pDecoder;
	}
};

EXPOSE_INTERFACE( CVAudio, IVAudio, VAUDIO_INTERFACE_VERSION );
