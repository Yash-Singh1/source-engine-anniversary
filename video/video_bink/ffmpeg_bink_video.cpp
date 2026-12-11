//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: video_bink for native macOS. There is no Bink SDK for arm64 macOS, so
//          Bink 1 (.bik) files are decoded with FFmpeg (libavformat's bink demuxer,
//          libavcodec's binkvideo and binkaudio decoders) and played through the
//          same paths as video_quicktime: a procedural BGRA texture for video
//          materials and full-screen playback, and an AudioQueue for sound.
//
//          A worker thread demuxes and decodes ahead into a small queue of YUV
//          frames and a PCM ring. The main thread picks the frame due on the
//          playback clock, converts it straight into the texture's bits and
//          uploads only the video rectangle. The clock starts with the audio
//          queue; audio is placed on that timeline by its timestamps, so a late
//          buffer is padded with silence and the stale samples are skipped
//          rather than drifting.
//
//          Debug: -bink_dump <dir> writes the back buffer of full-screen playback
//          as PPM files every -bink_dump_interval seconds (default 0.5) of video
//          time, and logs what was shown when.
//
//=============================================================================//

#include <AudioToolbox/AudioToolbox.h>
#include <mach/mach_time.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include <cmath>
#include <cstdio>
#include <cstring>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#define DONT_DEFINE_BOOL 1
#include "tier0/platform.h"
#include "tier0/icommandline.h"
#include "tier1/strtools.h"
#include "tier1/KeyValues.h"
#include "tier2/tier2.h"
#include "filesystem.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/itexture.h"
#include "vtf/vtf.h"
#include "video/ivideoservices.h"
#include "../video_macros.h"
#include "../videosubsystem.h"

static inline int NextPowerOfTwo( int v )
{
	int p = 1;
	while ( p < v && p < 8192 )
		p <<= 1;
	return p;
}

// Host time in seconds on the same clock as x86bridge_mute's log lines.
static double HostSeconds()
{
	static mach_timebase_info_data_t tb;
	if ( !tb.denom )
		mach_timebase_info( &tb );
	return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}

// ===========================================================================
// CBinkPlayer: demux + decode thread, frame queue, PCM ring, AudioQueue, clock
// ===========================================================================
class CBinkPlayer
{
public:
	CBinkPlayer() { memset( m_AudioBuffers, 0, sizeof( m_AudioBuffers ) ); }
	~CBinkPlayer() { Close(); }

	bool Open( const char *pszFilename, bool bEnableAudio, bool bLoop )
	{
		Close();
		m_bLooping = bLoop;

		if ( avformat_open_input( &m_pFormat, pszFilename, NULL, NULL ) < 0 )
		{
			Warning( "video_bink: can't open %s\n", pszFilename );
			return false;
		}
		if ( avformat_find_stream_info( m_pFormat, NULL ) < 0 )
		{
			Close();
			return false;
		}

		m_nVideoStream = av_find_best_stream( m_pFormat, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0 );
		if ( m_nVideoStream < 0 || !OpenCodec( m_nVideoStream, &m_pVideoCodec ) )
		{
			Warning( "video_bink: no decodable video stream in %s\n", pszFilename );
			Close();
			return false;
		}

		AVStream *pVideo = m_pFormat->streams[m_nVideoStream];
		m_nWidth = m_pVideoCodec->width;
		m_nHeight = m_pVideoCodec->height;
		if ( m_nWidth <= 0 || m_nHeight <= 0 || m_nWidth > 8192 || m_nHeight > 8192 )
		{
			Close();
			return false;
		}
		m_VideoTimeBase = av_q2d( pVideo->time_base );

		AVRational rate = pVideo->avg_frame_rate.num ? pVideo->avg_frame_rate : pVideo->r_frame_rate;
		m_flFPS = ( rate.num > 0 && rate.den > 0 ) ? av_q2d( rate ) : 30.0;
		if ( m_flFPS < 1.0 || m_flFPS > 240.0 )
			m_flFPS = 30.0;
		m_FrameRate = rate;
		m_flFrameDuration = 1.0 / m_flFPS;

		m_nFrameCount = (int)pVideo->nb_frames;
		if ( m_nFrameCount > 0 )
			m_flDuration = m_nFrameCount * m_flFrameDuration;
		else if ( pVideo->duration > 0 )
			m_flDuration = pVideo->duration * m_VideoTimeBase;
		else if ( m_pFormat->duration > 0 )
			m_flDuration = m_pFormat->duration / (double)AV_TIME_BASE;
		if ( m_nFrameCount <= 0 )
			m_nFrameCount = (int)( m_flDuration * m_flFPS + 0.5 );

		const AVPixFmtDescriptor *pDesc = av_pix_fmt_desc_get( m_pVideoCodec->pix_fmt );
		m_bHasAlpha = pDesc && ( pDesc->flags & AV_PIX_FMT_FLAG_ALPHA );

		// The first audio track only, as Bink plays by default (a file may carry several, one per language).
		m_nAudioStream = -1;
		for ( unsigned i = 0; i < m_pFormat->nb_streams && m_nAudioStream < 0; ++i )
		{
			if ( m_pFormat->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO )
				m_nAudioStream = (int)i;
		}
		m_bHasAudio = m_nAudioStream >= 0;
		if ( m_bHasAudio && bEnableAudio && OpenCodec( m_nAudioStream, &m_pAudioCodec ) )
		{
			m_AudioTimeBase = av_q2d( m_pFormat->streams[m_nAudioStream]->time_base );
			m_nSampleRate = m_pAudioCodec->sample_rate;
			AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
			if ( m_nSampleRate < 8000 || m_nSampleRate > 192000 ||
				 swr_alloc_set_opts2( &m_pResampler, &stereo, AV_SAMPLE_FMT_S16, m_nSampleRate,
									  &m_pAudioCodec->ch_layout, m_pAudioCodec->sample_fmt, m_nSampleRate, 0, NULL ) < 0 ||
				 swr_init( m_pResampler ) < 0 )
			{
				Warning( "video_bink: can't convert the audio of %s; playing it silent\n", pszFilename );
				CloseAudioDecoder();
			}
			else
			{
				m_Ring.assign( (size_t)kRingSeconds * m_nSampleRate * 2, 0 );
			}
		}
		// Every other stream is skipped by the demuxer.
		for ( unsigned i = 0; i < m_pFormat->nb_streams; ++i )
		{
			if ( (int)i != m_nVideoStream && ( (int)i != m_nAudioStream || !m_pAudioCodec ) )
				m_pFormat->streams[i]->discard = AVDISCARD_ALL;
		}

		m_ClockBase = 0.0;
		StartWorker( 0.0 );
		return true;
	}

	void Close()
	{
		StopAudio();
		StopWorker();
		if ( m_AudioQueue )
		{
			AudioQueueDispose( m_AudioQueue, true );
			m_AudioQueue = NULL;
			memset( m_AudioBuffers, 0, sizeof( m_AudioBuffers ) );
		}
		ClearQueue();
		ReleaseShown();
		CloseAudioDecoder();
		if ( m_pVideoCodec )
			avcodec_free_context( &m_pVideoCodec );
		if ( m_pFormat )
			avformat_close_input( &m_pFormat );
		if ( m_pScaler )
		{
			sws_freeContext( m_pScaler );
			m_pScaler = NULL;
		}
		m_Ring.clear();
		m_nVideoStream = m_nAudioStream = -1;
		m_bHasAudio = false;
		m_bClockRunning = false;
	}

	// Waits until the first frame (and enough audio to fill the output queue) is decoded.
	void Prime( double flTimeout = 3.0 )
	{
		std::unique_lock<std::mutex> lock( m_Mutex );
		m_ConsumerCV.wait_for( lock, std::chrono::duration<double>( flTimeout ), [this]
		{
			bool bVideo = !m_Frames.empty() || m_bDecodeEOF;
			bool bAudio = !m_pAudioCodec || m_bDecodeEOF || m_nRingWrite - m_nRingRead >= kAudioBufferFrames * kNumAudioBuffers;
			return bVideo && bAudio;
		} );
	}

	// Starts (or resumes) the clock and the audio together.
	void Play()
	{
		if ( m_bClockRunning )
			return;
		if ( m_pAudioCodec )
			StartAudio();
		m_ClockStart = Plat_FloatTime();
		m_ClockStartHost = HostSeconds();
		m_bClockRunning = true;
	}

	// Stops the clock; bPauseOnly keeps the queued audio for a resume.
	void Halt( bool bPauseOnly )
	{
		if ( !m_bClockRunning )
			return;
		double clock = Clock();
		m_bClockRunning = false;	// first, so the worker never adds the run time twice
		m_ClockBase = clock;
		if ( bPauseOnly && m_AudioQueue && m_bAudioRunning )
		{
			AudioQueuePause( m_AudioQueue );
			m_bAudioRunning = false;
		}
		else
		{
			StopAudio();
		}
	}

	bool IsClockRunning() const { return m_bClockRunning; }

	double Clock() const
	{
		double base = m_ClockBase;
		return m_bClockRunning ? base + ( Plat_FloatTime() - m_ClockStart ) : base;
	}

	bool Seek( double flTime )
	{
		if ( !m_pFormat )
			return false;
		bool bWasRunning = m_bClockRunning;
		Halt( false );
		StopWorker();
		flTime = clamp( flTime, 0.0, MAX( m_flDuration - m_flFrameDuration, 0.0 ) );
		int64_t ts = (int64_t)( flTime / m_VideoTimeBase );
		if ( av_seek_frame( m_pFormat, m_nVideoStream, ts, AVSEEK_FLAG_BACKWARD ) < 0 )
			av_seek_frame( m_pFormat, m_nVideoStream, 0, AVSEEK_FLAG_BACKWARD );
		FlushDecoders();
		ClearQueue();
		m_ClockBase = flTime;
		StartWorker( flTime );
		Prime();
		Update();
		if ( bWasRunning )
			Play();
		return true;
	}

	// Takes the newest frame that is due. Returns true if the shown frame changed.
	bool Update()
	{
		double clock = Clock() + 0.001;
		AVFrame *pPick = NULL;
		double pickPts = 0.0;
		{
			std::lock_guard<std::mutex> lock( m_Mutex );
			while ( !m_Frames.empty() && ( m_Frames.front().pts <= clock || ( !pPick && !m_pShown ) ) )
			{
				if ( pPick )
				{
					av_frame_free( &pPick );
					++m_nDropped;
				}
				pPick = m_Frames.front().frame;
				pickPts = m_Frames.front().pts;
				m_Frames.pop_front();
			}
		}
		if ( !pPick )
			return false;
		m_WorkerCV.notify_one();
		std::lock_guard<std::mutex> lock( m_ShownMutex );
		if ( m_pShown )
			av_frame_free( &m_pShown );
		m_pShown = pPick;
		m_ShownPts = pickPts;
		++m_nShown;
		return true;
	}

	bool IsFinished()
	{
		if ( m_bLooping )
			return false;
		std::lock_guard<std::mutex> lock( m_Mutex );
		return m_bDecodeEOF && m_Frames.empty() && Clock() >= m_EndPts;
	}

	// Converts the shown frame into BGRA rows (pDst is the frame's top-left pixel, nRows the rows available).
	bool ConvertShown( uint8 *pDst, int nDstStride, int nRows )
	{
		std::lock_guard<std::mutex> lock( m_ShownMutex );
		if ( !m_pShown )
			return false;
		AVFrame *f = m_pShown;
		m_pScaler = sws_getCachedContext( m_pScaler, f->width, f->height, (AVPixelFormat)f->format,
										  f->width, f->height, AV_PIX_FMT_BGRA, SWS_BICUBIC, NULL, NULL, NULL );
		if ( !m_pScaler )
			return false;
		if ( nRows < f->height )
			return false;
		uint8 *dst[4] = { pDst, NULL, NULL, NULL };
		int dstStride[4] = { nDstStride, 0, 0, 0 };
		sws_scale( m_pScaler, f->data, f->linesize, 0, f->height, dst, dstStride );
		return true;
	}

	void SetLooping( bool bLoop )
	{
		{
			std::lock_guard<std::mutex> lock( m_Mutex );
			m_bLooping = bLoop;
		}
		m_WorkerCV.notify_one();
	}
	bool IsLooping() const { return m_bLooping; }

	void SetVolume( float flVolume ) { m_flVolume = clamp( flVolume, 0.0f, 1.0f ); ApplyVolume(); }
	void SetMuted( bool bMuted ) { m_bMuted = bMuted; ApplyVolume(); }

	int Width() const { return m_nWidth; }
	int Height() const { return m_nHeight; }
	bool HasAlpha() const { return m_bHasAlpha; }
	bool HasAudio() const { return m_bHasAudio; }
	float Volume() const { return m_flVolume; }
	bool IsMuted() const { return m_bMuted; }
	double FPS() const { return m_flFPS; }
	AVRational FrameRate() const { return m_FrameRate; }
	double Duration() const { return m_flDuration; }
	int FrameCount() const { return m_nFrameCount; }
	double ShownPts() const { return m_ShownPts; }
	double LoopLength() const { return m_flDuration > 0.0 ? m_flDuration : 0.0; }
	int ShownCount() const { return m_nShown; }
	int DroppedCount() const { return m_nDropped; }
	double SilencePadded() const { return (double)m_nPaddedFrames / m_nSampleRate; }
	double ClockStartHost() const { return m_ClockStartHost; }

private:
	struct QueuedFrame_t
	{
		double pts;
		AVFrame *frame;
	};

	static const int kNumAudioBuffers = 4;
	static const int kAudioBufferFrames = 2048;		// ~43 ms at 48 kHz
	static const int kRingSeconds = 4;
	static const int kVideoTarget = 8;				// frames decoded ahead
	static const int kVideoCap = 48;				// hard cap while audio still needs data
	static constexpr double kAudioTarget = 0.25;	// seconds of PCM decoded ahead
	static constexpr double kLateMargin = 0.1;		// seconds past due before the worker drops a frame

	bool OpenCodec( int nStream, AVCodecContext **ppCtx )
	{
		AVStream *st = m_pFormat->streams[nStream];
		const AVCodec *pCodec = avcodec_find_decoder( st->codecpar->codec_id );
		if ( !pCodec )
			return false;
		AVCodecContext *ctx = avcodec_alloc_context3( pCodec );
		if ( !ctx )
			return false;
		if ( avcodec_parameters_to_context( ctx, st->codecpar ) < 0 || avcodec_open2( ctx, pCodec, NULL ) < 0 )
		{
			avcodec_free_context( &ctx );
			return false;
		}
		ctx->pkt_timebase = st->time_base;
		*ppCtx = ctx;
		return true;
	}

	void CloseAudioDecoder()
	{
		if ( m_pAudioCodec )
			avcodec_free_context( &m_pAudioCodec );
		if ( m_pResampler )
			swr_free( &m_pResampler );
	}

	void FlushDecoders()
	{
		if ( m_pVideoCodec )
			avcodec_flush_buffers( m_pVideoCodec );
		if ( m_pAudioCodec )
			avcodec_flush_buffers( m_pAudioCodec );
		if ( m_pResampler )
		{
			swr_close( m_pResampler );
			swr_init( m_pResampler );
		}
	}

	void ClearQueue()
	{
		std::lock_guard<std::mutex> lock( m_Mutex );
		for ( QueuedFrame_t &q : m_Frames )
			av_frame_free( &q.frame );
		m_Frames.clear();
	}

	void ReleaseShown()
	{
		std::lock_guard<std::mutex> lock( m_ShownMutex );
		if ( m_pShown )
			av_frame_free( &m_pShown );
	}

	// ---- worker -------------------------------------------------------------

	void StartWorker( double flStart )
	{
		int64_t startSample = (int64_t)llround( flStart * m_nSampleRate );
		{
			std::lock_guard<std::mutex> lock( m_Mutex );
			m_bStopWorker = false;
			m_bDecodeEOF = false;
			m_StartPts = flStart;
			m_LoopOffset = 0.0;
			m_LastVideoPts = flStart - m_flFrameDuration;
			m_EndPts = 0.0;
			m_nRingRead = m_nRingWrite = startSample;
			m_nAudioOut = startSample;
		}
		m_Worker = std::thread( &CBinkPlayer::WorkerMain, this );
	}

	void StopWorker()
	{
		if ( !m_Worker.joinable() )
			return;
		{
			std::lock_guard<std::mutex> lock( m_Mutex );
			m_bStopWorker = true;
		}
		m_WorkerCV.notify_all();
		m_Worker.join();
	}

	bool NeedMoreLocked() const
	{
		if ( m_bDecodeEOF )
			return m_bLooping;	// looping switched on after the end: go round again
		int nFrames = (int)m_Frames.size();
		if ( nFrames >= kVideoCap )
			return HasLateFramesLocked();	// the main thread is stalled (a map load): keep the sound going
		if ( nFrames < kVideoTarget )
			return true;
		if ( !m_pAudioCodec )
			return false;
		int64_t fill = m_nRingWrite - MAX( m_nRingRead, m_nAudioOut );
		int64_t space = (int64_t)( m_Ring.size() / 2 ) - ( m_nRingWrite - m_nRingRead );
		return fill < (int64_t)( kAudioTarget * m_nSampleRate ) && space > m_nSampleRate / 4;
	}

	// The frame after the front one is well past due: the front one will never be shown.
	bool HasLateFramesLocked() const
	{
		return m_Frames.size() > 1 && m_Frames[1].pts <= Clock() - kLateMargin;
	}

	void DropLateFramesLocked()
	{
		while ( HasLateFramesLocked() )
		{
			av_frame_free( &m_Frames.front().frame );
			m_Frames.pop_front();
			++m_nDropped;
		}
	}

	void WorkerMain()
	{
		AVPacket *pkt = av_packet_alloc();
		AVFrame *frame = av_frame_alloc();
		while ( true )
		{
			{
				std::unique_lock<std::mutex> lock( m_Mutex );
				m_WorkerCV.wait( lock, [this] { return m_bStopWorker || NeedMoreLocked(); } );
				if ( m_bStopWorker )
					break;
				if ( m_bDecodeEOF )
				{
					// Looping was switched on after the end.
					m_bDecodeEOF = false;
					lock.unlock();
					RestartLoop();
					continue;
				}
			}

			int r = av_read_frame( m_pFormat, pkt );
			if ( r < 0 )
			{
				// End of file: drain both decoders.
				if ( m_pVideoCodec )
				{
					avcodec_send_packet( m_pVideoCodec, NULL );
					ReceiveVideo( frame );
				}
				if ( m_pAudioCodec )
				{
					avcodec_send_packet( m_pAudioCodec, NULL );
					ReceiveAudio( frame );
				}
				bool bLoop;
				{
					std::lock_guard<std::mutex> lock( m_Mutex );
					bLoop = m_bLooping && !m_bStopWorker;
					if ( !bLoop )
					{
						// Ends with the last frame or the end of the sound, whichever is later.
						m_bDecodeEOF = true;
						m_EndPts = m_LastVideoPts + m_flFrameDuration;
						if ( m_pAudioCodec )
							m_EndPts = MAX( m_EndPts, (double)m_nRingWrite / m_nSampleRate );
					}
				}
				m_ConsumerCV.notify_all();
				if ( bLoop )
					RestartLoop();
				continue;
			}

			if ( pkt->stream_index == m_nVideoStream )
			{
				if ( avcodec_send_packet( m_pVideoCodec, pkt ) >= 0 )
					ReceiveVideo( frame );
			}
			else if ( pkt->stream_index == m_nAudioStream && m_pAudioCodec )
			{
				if ( avcodec_send_packet( m_pAudioCodec, pkt ) >= 0 )
					ReceiveAudio( frame );
			}
			av_packet_unref( pkt );
		}
		av_packet_free( &pkt );
		av_frame_free( &frame );
	}

	void RestartLoop()
	{
		// The next pass continues the timeline: frames and audio of loop n are at n * length.
		av_seek_frame( m_pFormat, m_nVideoStream, 0, AVSEEK_FLAG_BACKWARD );
		FlushDecoders();
		std::lock_guard<std::mutex> lock( m_Mutex );
		m_LoopOffset = m_LastVideoPts + m_flFrameDuration;
		m_StartPts = m_LoopOffset;
	}

	void ReceiveVideo( AVFrame *frame )
	{
		while ( avcodec_receive_frame( m_pVideoCodec, frame ) >= 0 )
		{
			double pts;
			{
				std::lock_guard<std::mutex> lock( m_Mutex );
				int64_t ts = frame->best_effort_timestamp;
				pts = ( ts != AV_NOPTS_VALUE ) ? ts * m_VideoTimeBase + m_LoopOffset : m_LastVideoPts + m_flFrameDuration;
				m_LastVideoPts = pts;
				// After a seek, frames that end before the target are not shown.
				if ( pts + m_flFrameDuration <= m_StartPts + 1e-6 )
				{
					av_frame_unref( frame );
					continue;
				}
				AVFrame *pClone = av_frame_clone( frame );
				if ( pClone )
					m_Frames.push_back( { pts, pClone } );
				DropLateFramesLocked();
			}
			av_frame_unref( frame );
			m_ConsumerCV.notify_all();
		}
	}

	void ReceiveAudio( AVFrame *frame )
	{
		while ( avcodec_receive_frame( m_pAudioCodec, frame ) >= 0 )
		{
			int nOut = swr_get_out_samples( m_pResampler, frame->nb_samples );
			if ( nOut > 0 )
			{
				m_Convert.resize( (size_t)nOut * 2 );
				uint8 *out[1] = { (uint8 *)m_Convert.data() };
				int n = swr_convert( m_pResampler, out, nOut, (const uint8 **)frame->extended_data, frame->nb_samples );
				if ( n > 0 )
				{
					int64_t ts = frame->best_effort_timestamp;
					WriteAudio( m_Convert.data(), n, ts != AV_NOPTS_VALUE ? ts * m_AudioTimeBase : -1.0 );
				}
			}
			av_frame_unref( frame );
		}
	}

	// Puts decoded samples on the playback timeline by their timestamp.
	void WriteAudio( const int16 *pSamples, int nFrames, double flPts )
	{
		std::lock_guard<std::mutex> lock( m_Mutex );
		if ( m_Ring.empty() )
			return;
		const int64_t cap = (int64_t)m_Ring.size() / 2;
		if ( flPts >= 0.0 )
		{
			int64_t at = (int64_t)llround( ( flPts + m_LoopOffset ) * m_nSampleRate );
			int64_t tolerance = m_nSampleRate / 100;	// 10 ms: keep continuous audio continuous
			if ( at > m_nRingWrite + tolerance )
			{
				// Gap in the stream (or the first audio after a seek target): silence up to it.
				int64_t pad = MIN( at - m_nRingWrite, cap - ( m_nRingWrite - m_nRingRead ) );
				for ( int64_t i = 0; i < pad; ++i, ++m_nRingWrite )
				{
					int64_t p = ( m_nRingWrite % cap ) * 2;
					m_Ring[p] = m_Ring[p + 1] = 0;
				}
			}
			else if ( at + tolerance < m_nRingWrite )
			{
				// Overlaps what is already written (seek pre-roll, loop seam): drop the overlap.
				int64_t skip = MIN( (int64_t)nFrames, m_nRingWrite - at );
				pSamples += skip * 2;
				nFrames -= (int)skip;
			}
		}
		for ( int i = 0; i < nFrames && m_nRingWrite - m_nRingRead < cap; ++i, ++m_nRingWrite )
		{
			int64_t p = ( m_nRingWrite % cap ) * 2;
			m_Ring[p] = pSamples[i * 2];
			m_Ring[p + 1] = pSamples[i * 2 + 1];
		}
		m_ConsumerCV.notify_all();
	}

	// ---- audio output ---------------------------------------------------------

	void StartAudio()
	{
		if ( !m_AudioQueue )
		{
			AudioStreamBasicDescription fmt;
			memset( &fmt, 0, sizeof( fmt ) );
			fmt.mSampleRate = m_nSampleRate;
			fmt.mFormatID = kAudioFormatLinearPCM;
			fmt.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
			fmt.mFramesPerPacket = 1;
			fmt.mChannelsPerFrame = 2;
			fmt.mBitsPerChannel = 16;
			fmt.mBytesPerFrame = 4;
			fmt.mBytesPerPacket = 4;
			if ( AudioQueueNewOutput( &fmt, AudioCallback, this, NULL, NULL, 0, &m_AudioQueue ) != noErr )
			{
				m_AudioQueue = NULL;
				return;
			}
			for ( int i = 0; i < kNumAudioBuffers; ++i )
			{
				if ( AudioQueueAllocateBuffer( m_AudioQueue, kAudioBufferFrames * 4, &m_AudioBuffers[i] ) != noErr )
					m_AudioBuffers[i] = NULL;
			}
		}
		ApplyVolume();
		if ( !m_bAudioPrimed )
		{
			// After a stop, the queue holds nothing: queue every buffer from the current position.
			{
				std::lock_guard<std::mutex> lock( m_Mutex );
				m_nAudioOut = (int64_t)llround( Clock() * m_nSampleRate );
			}
			m_bAudioRunning = true;
			for ( int i = 0; i < kNumAudioBuffers; ++i )
			{
				if ( m_AudioBuffers[i] )
					FillAndEnqueue( m_AudioBuffers[i] );
			}
			m_bAudioPrimed = true;
		}
		m_bAudioRunning = true;
		AudioQueueStart( m_AudioQueue, NULL );
	}

	void StopAudio()
	{
		m_bAudioRunning = false;
		if ( m_AudioQueue )
			AudioQueueStop( m_AudioQueue, true );
		m_bAudioPrimed = false;
	}

	void ApplyVolume()
	{
		if ( m_AudioQueue )
			AudioQueueSetParameter( m_AudioQueue, kAudioQueueParam_Volume, m_bMuted ? 0.0f : m_flVolume );
	}

	static void AudioCallback( void *pUser, AudioQueueRef, AudioQueueBufferRef pBuffer )
	{
		CBinkPlayer *self = static_cast<CBinkPlayer *>( pUser );
		if ( self->m_bAudioRunning )
			self->FillAndEnqueue( pBuffer );
	}

	void FillAndEnqueue( AudioQueueBufferRef pBuffer )
	{
		int16 *dst = (int16 *)pBuffer->mAudioData;
		bool bEnd;
		{
			std::lock_guard<std::mutex> lock( m_Mutex );
			const int64_t cap = (int64_t)m_Ring.size() / 2;
			// Samples older than the output position were due while the output had nothing: skip them.
			if ( m_nRingRead < m_nAudioOut )
				m_nRingRead = MIN( m_nAudioOut, m_nRingWrite );
			int i = 0;
			// Before the first sample (seek target not reached yet): silence.
			for ( ; i < kAudioBufferFrames && m_nAudioOut + i < m_nRingRead; ++i )
				dst[i * 2] = dst[i * 2 + 1] = 0;
			for ( ; i < kAudioBufferFrames && m_nRingRead < m_nRingWrite; ++i, ++m_nRingRead )
			{
				int64_t p = ( m_nRingRead % cap ) * 2;
				dst[i * 2] = m_Ring[p];
				dst[i * 2 + 1] = m_Ring[p + 1];
			}
			bEnd = m_bDecodeEOF && m_nRingRead >= m_nRingWrite;
			if ( i < kAudioBufferFrames && !bEnd )
				m_nPaddedFrames += kAudioBufferFrames - i;	// underrun
			for ( ; i < kAudioBufferFrames; ++i )
				dst[i * 2] = dst[i * 2 + 1] = 0;
			m_nAudioOut += kAudioBufferFrames;
		}
		m_WorkerCV.notify_one();
		pBuffer->mAudioDataByteSize = kAudioBufferFrames * 4;
		if ( m_AudioQueue )
			AudioQueueEnqueueBuffer( m_AudioQueue, pBuffer, 0, NULL );
	}

	// FFmpeg
	AVFormatContext *m_pFormat = NULL;
	AVCodecContext *m_pVideoCodec = NULL;
	AVCodecContext *m_pAudioCodec = NULL;
	SwrContext *m_pResampler = NULL;
	SwsContext *m_pScaler = NULL;
	int m_nVideoStream = -1;
	int m_nAudioStream = -1;
	double m_VideoTimeBase = 0.0;
	double m_AudioTimeBase = 0.0;

	// Stream facts
	int m_nWidth = 0;
	int m_nHeight = 0;
	bool m_bHasAlpha = false;
	bool m_bHasAudio = false;
	double m_flFPS = 30.0;
	AVRational m_FrameRate = { 30, 1 };
	double m_flFrameDuration = 1.0 / 30.0;
	double m_flDuration = 0.0;
	int m_nFrameCount = 0;
	int m_nSampleRate = 48000;

	// Worker state (m_Mutex)
	std::thread m_Worker;
	std::mutex m_Mutex;
	std::condition_variable m_WorkerCV;
	std::condition_variable m_ConsumerCV;
	bool m_bStopWorker = false;
	bool m_bDecodeEOF = false;
	bool m_bLooping = false;
	double m_StartPts = 0.0;
	double m_LoopOffset = 0.0;
	double m_LastVideoPts = 0.0;
	double m_EndPts = 0.0;
	std::deque<QueuedFrame_t> m_Frames;
	std::vector<int16> m_Ring;			// interleaved stereo, indexed by timeline sample % capacity
	int64_t m_nRingRead = 0;			// timeline sample index of the oldest unplayed sample
	int64_t m_nRingWrite = 0;			// timeline sample index after the newest sample
	int64_t m_nAudioOut = 0;			// timeline sample index of the next sample handed to the queue
	int64_t m_nPaddedFrames = 0;
	std::vector<int16> m_Convert;		// worker only

	// Shown frame (main thread; m_ShownMutex for the texture regenerator)
	std::mutex m_ShownMutex;
	AVFrame *m_pShown = NULL;
	double m_ShownPts = 0.0;
	int m_nShown = 0;
	std::atomic<int> m_nDropped { 0 };

	// Clock
	// Written by the main thread, read by the worker too (to drop frames that are already late).
	std::atomic<bool> m_bClockRunning { false };
	std::atomic<double> m_ClockBase { 0.0 };
	std::atomic<double> m_ClockStart { 0.0 };
	double m_ClockStartHost = 0.0;

	// Audio output
	AudioQueueRef m_AudioQueue = NULL;
	AudioQueueBufferRef m_AudioBuffers[kNumAudioBuffers];
	std::atomic<bool> m_bAudioRunning { false };
	bool m_bAudioPrimed = false;
	bool m_bMuted = false;
	float m_flVolume = 1.0f;
};

// ===========================================================================
// Texture regenerator: converts the player's shown frame into the texture
// ===========================================================================
class CBinkTextureRegenerator : public ITextureRegenerator
{
public:
	void SetPlayer( CBinkPlayer *pPlayer ) { m_pPlayer = pPlayer; }

	virtual void RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect ) OVERRIDE
	{
		if ( !pVTFTexture || pVTFTexture->Format() != IMAGE_FORMAT_BGRA8888 )
			return;
		uint8 *pBits = pVTFTexture->ImageData( 0, 0, 0 );
		int texW = pVTFTexture->Width();
		int texH = pVTFTexture->Height();
		int stride = pVTFTexture->RowSizeInBytes( 0 );
		if ( !pBits || !m_pPlayer || m_pPlayer->Width() > texW )
		{
			if ( pBits )
				memset( pBits, 0, (size_t)stride * texH );
			return;
		}
		int w = m_pPlayer->Width();
		int h = MIN( m_pPlayer->Height(), texH );
		if ( !m_pPlayer->ConvertShown( pBits, stride, h ) )
		{
			for ( int y = 0; y < h; ++y )
				memset( pBits + (size_t)y * stride, 0, (size_t)w * 4 );
		}
		// A full regeneration (creation, device reset) also clears the padding outside the video.
		if ( !pRect || pRect->width > w || pRect->height > h )
		{
			for ( int y = 0; y < h; ++y )
				memset( pBits + (size_t)y * stride + (size_t)w * 4, 0, (size_t)( texW - w ) * 4 );
			for ( int y = h; y < texH; ++y )
				memset( pBits + (size_t)y * stride, 0, (size_t)texW * 4 );
		}
	}

	virtual void Release() OVERRIDE {}

private:
	CBinkPlayer *m_pPlayer = NULL;
};

// Uploads just the video rectangle of the texture.
static void UploadVideoRect( ITexture *pTexture, CBinkPlayer &player )
{
	Rect_t rect = { 0, 0, player.Width(), player.Height() };
	pTexture->Download( &rect );
}

static ITexture *CreateVideoTexture( const char *pName, CBinkPlayer &player, bool bActualSize, CBinkTextureRegenerator *pRegen )
{
	int w = bActualSize ? ALIGN_VALUE( player.Width(), 16 ) : NextPowerOfTwo( player.Width() );
	int h = bActualSize ? ALIGN_VALUE( player.Height(), 16 ) : NextPowerOfTwo( player.Height() );
	ITexture *pTexture = materials->CreateProceduralTexture( pName, TEXTURE_GROUP_OTHER, w, h, IMAGE_FORMAT_BGRA8888,
		TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_NOMIP | TEXTUREFLAGS_PROCEDURAL |
		TEXTUREFLAGS_SINGLECOPY | TEXTUREFLAGS_NOLOD );
	if ( pTexture )
	{
		pTexture->SetTextureRegenerator( pRegen );
		pTexture->Download();
	}
	return pTexture;
}

static void ReleaseVideoTexture( ITexture *&pTexture )
{
	if ( pTexture )
	{
		pTexture->SetTextureRegenerator( NULL );
		pTexture->DecrementReferenceCount();
		pTexture = NULL;
	}
}

// ===========================================================================
// IVideoMaterial
// ===========================================================================
class CBinkVideoMaterial : public IVideoMaterial
{
public:
	virtual ~CBinkVideoMaterial() { Shutdown(); }

	bool Init( const char *pMaterialName, const char *pVideoFileName, VideoPlaybackFlags_t flags, IVideoCommonServices *pCommon )
	{
		V_strncpy( m_szFileName, pVideoFileName, sizeof( m_szFileName ) );
		bool bNoAudio = BITFLAGS_SET( flags, VideoPlaybackFlags::NO_AUDIO );
		if ( !m_Player.Open( m_szFileName, !bNoAudio, BITFLAGS_SET( flags, VideoPlaybackFlags::LOOP_VIDEO ) ) )
		{
			m_LastResult = VideoResult::FILE_ERROR_OCCURED;
			return false;
		}
		if ( pCommon )
			m_Player.SetVolume( pCommon->GetSystemVolume() );
		m_FrameRate.SetRaw( m_Player.FrameRate().num, m_Player.FrameRate().den );
		m_Player.Prime();
		m_Player.Update();

		char szTexture[MAX_PATH];
		V_snprintf( szTexture, sizeof( szTexture ), "%s_bink_tex", pMaterialName );
		m_Regen.SetPlayer( &m_Player );
		m_pTexture = CreateVideoTexture( szTexture, m_Player, BITFLAGS_SET( flags, VideoPlaybackFlags::TEXTURES_ACTUAL_SIZE ), &m_Regen );
		if ( !m_pTexture )
		{
			m_LastResult = VideoResult::MATERIAL_NOT_FOUND;
			return false;
		}
		m_flMaxU = m_pTexture->GetActualWidth() > 0 ? (float)m_Player.Width() / m_pTexture->GetActualWidth() : 1.0f;
		m_flMaxV = m_pTexture->GetActualHeight() > 0 ? (float)m_Player.Height() / m_pTexture->GetActualHeight() : 1.0f;

		// Same material as Valve's video_quicktime and video_bink materials.
		KeyValues *pVMT = new KeyValues( "UnlitGeneric" );
		pVMT->SetString( "$basetexture", m_pTexture->GetName() );
		pVMT->SetInt( "$nobasetexture", 1 );
		pVMT->SetInt( "$nofog", 1 );
		pVMT->SetInt( "$spriteorientation", 3 );
		pVMT->SetInt( "$translucent", 1 );
		pVMT->SetInt( "$nolod", 1 );
		pVMT->SetInt( "$nomip", 1 );
		pVMT->SetInt( "$gammacolorread", 0 );
		m_pMaterial = materials->CreateMaterial( pMaterialName, pVMT );
		if ( !m_pMaterial )
		{
			m_LastResult = VideoResult::MATERIAL_NOT_FOUND;
			return false;
		}
		m_pMaterial->Refresh();

		m_bReady = true;
		if ( !BITFLAGS_SET( flags, VideoPlaybackFlags::DONT_AUTO_START_VIDEO ) )
			StartVideo();
		m_LastResult = VideoResult::SUCCESS;
		return true;
	}

	void Shutdown()
	{
		m_Player.Close();
		ReleaseVideoTexture( m_pTexture );
		if ( m_pMaterial )
		{
			m_pMaterial->DecrementReferenceCount();
			m_pMaterial = NULL;
		}
		m_bReady = false;
	}

	virtual const char *GetVideoFileName() OVERRIDE { return m_szFileName; }
	virtual VideoResult_t GetLastResult() OVERRIDE { return m_LastResult; }
	virtual VideoFrameRate_t &GetVideoFrameRate() OVERRIDE { return m_FrameRate; }

	virtual bool HasAudio() OVERRIDE { return m_Player.HasAudio(); }
	virtual bool SetVolume( float fVolume ) OVERRIDE { m_Player.SetVolume( fVolume ); return true; }
	virtual float GetVolume() OVERRIDE { return m_Player.Volume(); }
	virtual void SetMuted( bool bMuteState ) OVERRIDE { m_Player.SetMuted( bMuteState ); }
	virtual bool IsMuted() OVERRIDE { return m_Player.IsMuted(); }
	virtual VideoResult_t SoundDeviceCommand( VideoSoundDeviceOperation_t, void *, void * ) OVERRIDE { return VideoResult::SUCCESS; }

	virtual bool IsVideoReadyToPlay() OVERRIDE { return m_bReady; }
	virtual bool IsVideoPlaying() OVERRIDE { return m_bPlaying && !m_bFinished; }
	virtual bool IsNewFrameReady() OVERRIDE { return m_bNewFrame; }
	virtual bool IsFinishedPlaying() OVERRIDE { return m_bFinished; }

	virtual bool StartVideo() OVERRIDE
	{
		if ( !m_bReady )
			return false;
		if ( m_bFinished )
		{
			m_bFinished = false;
			SeekAndShow( 0.0 );
		}
		m_bPlaying = true;
		m_bPaused = false;
		m_Player.Play();
		return true;
	}

	virtual bool StopVideo() OVERRIDE
	{
		m_bPlaying = false;
		m_bPaused = false;
		m_Player.Halt( false );
		return true;
	}

	virtual void SetLooping( bool bLoopVideo ) OVERRIDE { m_Player.SetLooping( bLoopVideo ); }
	virtual bool IsLooping() OVERRIDE { return m_Player.IsLooping(); }

	virtual void SetPaused( bool bPauseState ) OVERRIDE
	{
		if ( !m_bPlaying || m_bPaused == bPauseState )
			return;
		m_bPaused = bPauseState;
		if ( bPauseState )
			m_Player.Halt( true );
		else
			m_Player.Play();
	}
	virtual bool IsPaused() OVERRIDE { return m_bPaused; }

	virtual float GetVideoDuration() OVERRIDE { return (float)m_Player.Duration(); }
	virtual int GetFrameCount() OVERRIDE { return m_Player.FrameCount(); }

	virtual bool SetFrame( int FrameNum ) OVERRIDE
	{
		return SetTime( (float)( FrameNum / m_Player.FPS() ) );
	}

	virtual int GetCurrentFrame() OVERRIDE
	{
		int n = (int)( LoopTime( m_Player.ShownPts() ) * m_Player.FPS() + 0.5 );
		return MIN( n, MAX( m_Player.FrameCount() - 1, 0 ) );
	}

	virtual bool SetTime( float flTime ) OVERRIDE
	{
		if ( !m_bReady )
			return false;
		m_bFinished = false;
		SeekAndShow( flTime );
		return true;
	}

	virtual float GetCurrentVideoTime() OVERRIDE { return (float)LoopTime( m_Player.Clock() ); }

	// As Valve's video materials: true while the video plays (paused, or no new frame this time,
	// included), false once it is over or stopped. VideoPanel closes on false; IsNewFrameReady()
	// says whether this call uploaded a new frame.
	virtual bool Update() OVERRIDE
	{
		m_bNewFrame = false;
		if ( !m_bReady || !m_bPlaying || m_bFinished )
			return false;
		if ( m_bPaused )
			return true;
		if ( m_Player.Update() && m_pTexture )
		{
			UploadVideoRect( m_pTexture, m_Player );
			m_bNewFrame = true;
		}
		if ( m_Player.IsFinished() )
		{
			m_bFinished = true;
			m_bPlaying = false;
			m_Player.Halt( false );
			return false;
		}
		return true;
	}

	virtual IMaterial *GetMaterial() OVERRIDE { return m_pMaterial; }
	virtual void GetVideoTexCoordRange( float *pMaxU, float *pMaxV ) OVERRIDE
	{
		if ( pMaxU ) *pMaxU = m_flMaxU;
		if ( pMaxV ) *pMaxV = m_flMaxV;
	}
	virtual void GetVideoImageSize( int *pWidth, int *pHeight ) OVERRIDE
	{
		if ( pWidth ) *pWidth = m_Player.Width();
		if ( pHeight ) *pHeight = m_Player.Height();
	}

private:
	double LoopTime( double t )
	{
		double len = m_Player.LoopLength();
		return ( len > 0.0 && t >= len ) ? fmod( t, len ) : t;
	}

	void SeekAndShow( double t )
	{
		m_Player.Seek( t );
		if ( m_pTexture )
			UploadVideoRect( m_pTexture, m_Player );
	}

	char m_szFileName[MAX_PATH] = {};
	VideoResult_t m_LastResult = VideoResult::SUCCESS;
	VideoFrameRate_t m_FrameRate;
	CBinkPlayer m_Player;
	CBinkTextureRegenerator m_Regen;
	ITexture *m_pTexture = NULL;
	IMaterial *m_pMaterial = NULL;
	float m_flMaxU = 1.0f;
	float m_flMaxV = 1.0f;
	bool m_bReady = false;
	bool m_bPlaying = false;
	bool m_bPaused = false;
	bool m_bFinished = false;
	bool m_bNewFrame = false;
};

// ===========================================================================
// Debug frame dumps (-bink_dump <dir>)
// ===========================================================================
static void DumpBackBuffer( const char *pszDir, const char *pszVideo, int nIndex, double flPts, double flClock, int w, int h )
{
	std::vector<uint8> pixels( (size_t)w * h * 3 );
	{
		CMatRenderContextPtr pRenderContext( materials );
		pRenderContext->ReadPixels( 0, 0, w, h, pixels.data(), IMAGE_FORMAT_RGB888 );
	}
	char szBase[MAX_PATH];
	V_FileBase( pszVideo, szBase, sizeof( szBase ) );
	char szPath[MAX_PATH];
	V_snprintf( szPath, sizeof( szPath ), "%s/%s_%03d_pts%06d.ppm", pszDir, szBase, nIndex, (int)llround( flPts * 1000.0 ) );
	FILE *f = fopen( szPath, "wb" );
	if ( !f )
	{
		Warning( "video_bink: can't write %s\n", szPath );
		return;
	}
	fprintf( f, "P6\n%d %d\n255\n", w, h );
	fwrite( pixels.data(), 1, pixels.size(), f );
	fclose( f );
	Msg( "video_bink: dump %s frame pts %.3f s at clock %.3f s (host %.3f)\n", szPath, flPts, flClock, HostSeconds() );
}

// ===========================================================================
// IVideoSubSystem exposed as video_bink
// ===========================================================================
static VideoFileExtensionInfo_t s_BinkExtensions[] =
{
	{ ".bik", VideoSystem::BINK, VideoSystemFeature::FULL_PLAYBACK },
};

class CBinkVideoSubSystem : public CTier2AppSystem< IVideoSubSystem >
{
	typedef CTier2AppSystem< IVideoSubSystem > BaseClass;

public:
	virtual ~CBinkVideoSubSystem() { ShutdownVideoSystem(); }

	virtual bool Connect( CreateInterfaceFn factory ) OVERRIDE
	{
		if ( !BaseClass::Connect( factory ) )
			return false;
		return g_pFullFileSystem != NULL && materials != NULL;
	}

	virtual void *QueryInterface( const char *pInterfaceName ) OVERRIDE
	{
		if ( pInterfaceName && V_strcmp( pInterfaceName, VIDEO_SUBSYSTEM_INTERFACE_VERSION ) == 0 )
			return (IVideoSubSystem *)this;
		return NULL;
	}

	virtual void Shutdown() OVERRIDE
	{
		ShutdownVideoSystem();
		BaseClass::Shutdown();
	}

	virtual VideoSystem_t GetSystemID() OVERRIDE { return VideoSystem::BINK; }
	virtual VideoSystemStatus_t GetSystemStatus() OVERRIDE { return m_Status; }
	virtual VideoSystemFeature_t GetSupportedFeatures() OVERRIDE { return VideoSystemFeature::FULL_PLAYBACK; }
	virtual const char *GetVideoSystemName() OVERRIDE { return "Bink (FFmpeg)"; }

	virtual bool InitializeVideoSystem( IVideoCommonServices *pCommonServices ) OVERRIDE
	{
		// Only for games that ship only Windows game libraries (-x86bridge, set by the
		// launcher): their videos are Bink, which the native games play otherwise or not at all.
		if ( !CommandLine()->FindParm( "-x86bridge" ) )
		{
			m_Status = VideoSystemStatus::NOT_INITIALIZED;
			return false;
		}
		if ( !avcodec_find_decoder( AV_CODEC_ID_BINKVIDEO ) || !av_find_input_format( "bink" ) )
		{
			Warning( "video_bink: this FFmpeg has no Bink demuxer or decoder\n" );
			m_Status = VideoSystemStatus::NOT_INITIALIZED;
			return false;
		}
		av_log_set_level( AV_LOG_ERROR );
		m_pCommonServices = pCommonServices;
		m_Status = VideoSystemStatus::OK;
		DevMsg( "video_bink: FFmpeg libavcodec %d.%d.%d (%s)\n", LIBAVCODEC_VERSION_MAJOR, LIBAVCODEC_VERSION_MINOR,
				LIBAVCODEC_VERSION_MICRO, avcodec_license() );
		return true;
	}

	virtual bool ShutdownVideoSystem() OVERRIDE
	{
		m_Status = VideoSystemStatus::NOT_INITIALIZED;
		return true;
	}

	virtual VideoResult_t VideoSoundDeviceCMD( VideoSoundDeviceOperation_t, void *, void * ) OVERRIDE
	{
		return SetResult( VideoResult::SUCCESS );
	}

	virtual int GetSupportedFileExtensionCount() OVERRIDE { return ARRAYSIZE( s_BinkExtensions ); }
	virtual const char *GetSupportedFileExtension( int num ) OVERRIDE
	{
		return ( num >= 0 && num < ARRAYSIZE( s_BinkExtensions ) ) ? s_BinkExtensions[num].m_FileExtension : NULL;
	}
	virtual VideoSystemFeature_t GetSupportedFileExtensionFeatures( int num ) OVERRIDE
	{
		return ( num >= 0 && num < ARRAYSIZE( s_BinkExtensions ) ) ? s_BinkExtensions[num].m_VideoFeatures : VideoSystemFeature::NO_FEATURES;
	}

	virtual VideoResult_t PlayVideoFileFullScreen( const char *filename, void *mainWindow, int windowWidth, int windowHeight, int desktopWidth, int desktopHeight, bool windowed, float forcedMinTime, VideoPlaybackFlags_t playbackFlags ) OVERRIDE
	{
		if ( !filename || !filename[0] || !materials || !m_pCommonServices )
			return SetResult( VideoResult::BAD_INPUT_PARAMETERS );

		CBinkPlayer player;
		if ( !player.Open( filename, !BITFLAGS_SET( playbackFlags, VideoPlaybackFlags::NO_AUDIO ), BITFLAGS_SET( playbackFlags, VideoPlaybackFlags::LOOP_VIDEO ) ) )
			return SetResult( VideoResult::FILE_ERROR_OCCURED );
		player.SetVolume( m_pCommonServices->GetSystemVolume() );

		int backW = 0, backH = 0;
		materials->GetBackBufferDimensions( backW, backH );
		if ( backW <= 0 || backH <= 0 )
		{
			backW = windowWidth > 0 ? windowWidth : desktopWidth;
			backH = windowHeight > 0 ? windowHeight : desktopHeight;
		}
		int drawW = player.Width(), drawH = player.Height(), drawX = 0, drawY = 0;
		if ( !m_pCommonServices->CalculateVideoDimensions( player.Width(), player.Height(), backW, backH, playbackFlags, &drawW, &drawH, &drawX, &drawY ) )
			return SetResult( VideoResult::VIDEO_ERROR_OCCURED );

		player.Prime();
		player.Update();

		char texName[64], matName[64];
		int id = ++m_nCounter;
		V_snprintf( texName, sizeof( texName ), "__bink_fullscreen_tex_%d", id );
		V_snprintf( matName, sizeof( matName ), "__bink_fullscreen_mat_%d", id );
		CBinkTextureRegenerator regen;
		regen.SetPlayer( &player );
		ITexture *pTex = CreateVideoTexture( texName, player, false, &regen );
		if ( !pTex )
			return SetResult( VideoResult::SYSTEM_ERROR_OCCURED );
		int texW = pTex->GetActualWidth(), texH = pTex->GetActualHeight();

		KeyValues *pVMT = new KeyValues( "UnlitGeneric" );
		pVMT->SetString( "$basetexture", texName );
		pVMT->SetInt( "$nofog", 1 );
		pVMT->SetInt( "$ignorez", 1 );
		pVMT->SetInt( "$nolod", 1 );
		pVMT->SetInt( "$no_fullbright", 1 );
		pVMT->SetInt( "$nocull", 1 );
		IMaterial *pMat = materials->CreateMaterial( matName, pVMT );
		if ( !pMat )
		{
			ReleaseVideoTexture( pTex );
			return SetResult( VideoResult::SYSTEM_ERROR_OCCURED );
		}
		pMat->Refresh();

		if ( m_pCommonServices->InitFullScreenPlaybackInputHandler( playbackFlags, forcedMinTime, windowed ) != VideoResult::SUCCESS )
		{
			ReleaseVideoTexture( pTex );
			pMat->DecrementReferenceCount();
			return SetResult( VideoResult::SYSTEM_ERROR_OCCURED );
		}

		const char *pszDumpDir = CommandLine()->ParmValue( "-bink_dump", (const char *)NULL );
		double flDumpInterval = MAX( CommandLine()->ParmValue( "-bink_dump_interval", 0.5f ), 0.02f );
		double flNextDump = 0.0;
		int nDumps = 0;

		bool bPaused = false, bAborted = false;
		double flLastDraw = -1.0;
		bool bRedraw = true;
		player.Play();
		double flWallStart = Plat_FloatTime();
		if ( pszDumpDir )
			Msg( "video_bink: %s clock started at host %.3f\n", filename, player.ClockStartHost() );

		while ( true )
		{
			bool bAbort = false, bPauseEvent = false, bQuit = false;
			if ( m_pCommonServices->ProcessFullScreenInput( bAbort, bPauseEvent, bQuit ) )
			{
				if ( bAbort || bQuit )
				{
					bAborted = true;
					break;
				}
				if ( bPauseEvent )
				{
					bPaused = !bPaused;
					if ( bPaused )
						player.Halt( true );
					else
						player.Play();
				}
			}

			if ( !bPaused )
			{
				if ( player.Update() )
				{
					UploadVideoRect( pTex, player );
					bRedraw = true;
				}
				if ( player.IsFinished() )
					break;
			}

			double now = Plat_FloatTime();
			if ( bRedraw || now - flLastDraw > 0.1 )
			{
				{
					CMatRenderContextPtr pRenderContext( materials );
					pRenderContext->Viewport( 0, 0, backW, backH );
					pRenderContext->DepthRange( 0, 1 );
					pRenderContext->ClearColor3ub( 0, 0, 0 );
					pRenderContext->ClearBuffers( true, true, true );
					pRenderContext->SetToneMappingScaleLinear( Vector( 1.0f, 1.0f, 1.0f ) );
					pRenderContext->DrawScreenSpaceRectangle( pMat, drawX, drawY, drawW, drawH,
						0.0f, 0.0f, (float)player.Width() - 1.0f, (float)player.Height() - 1.0f, texW, texH );
				}
				if ( pszDumpDir && bRedraw && player.ShownPts() + 1e-6 >= flNextDump )
				{
					DumpBackBuffer( pszDumpDir, filename, nDumps++, player.ShownPts(), player.Clock(), backW, backH );
					flNextDump += flDumpInterval * ( floor( ( player.ShownPts() - flNextDump ) / flDumpInterval ) + 1.0 );
				}
				materials->SwapBuffers();
				flLastDraw = now;
				bRedraw = false;
			}
			ThreadSleep( 2 );
		}

		double flClock = player.Clock();
		player.Halt( false );
		m_pCommonServices->TerminateFullScreenPlaybackInputHandler();
		Msg( "video_bink: %s %s after %.3f s (video %.3f s, wall %.3f s): %d frames shown, %d dropped, %.0f ms of audio underrun\n",
			 filename, bAborted ? "skipped" : "finished", flClock, player.Duration(), Plat_FloatTime() - flWallStart,
			 player.ShownCount(), player.DroppedCount(), player.SilencePadded() * 1000.0 );

		// Black before the engine takes over again.
		{
			CMatRenderContextPtr pRenderContext( materials );
			pRenderContext->Viewport( 0, 0, backW, backH );
			pRenderContext->ClearColor3ub( 0, 0, 0 );
			pRenderContext->ClearBuffers( true, false, false );
		}
		materials->SwapBuffers();

		ReleaseVideoTexture( pTex );
		pMat->DecrementReferenceCount();
		player.Close();
		return SetResult( VideoResult::SUCCESS );
	}

	virtual IVideoMaterial *CreateVideoMaterial( const char *pMaterialName, const char *pVideoFileName, VideoPlaybackFlags_t flags ) OVERRIDE
	{
		if ( !pMaterialName || !pVideoFileName || m_Status != VideoSystemStatus::OK )
		{
			SetResult( VideoResult::BAD_INPUT_PARAMETERS );
			return NULL;
		}
		CBinkVideoMaterial *pMat = new CBinkVideoMaterial();
		if ( !pMat->Init( pMaterialName, pVideoFileName, flags, m_pCommonServices ) )
		{
			SetResult( pMat->GetLastResult() );
			delete pMat;
			return NULL;
		}
		SetResult( VideoResult::SUCCESS );
		return pMat;
	}

	virtual VideoResult_t DestroyVideoMaterial( IVideoMaterial *pVideoMaterial ) OVERRIDE
	{
		if ( !pVideoMaterial )
			return SetResult( VideoResult::BAD_INPUT_PARAMETERS );
		delete static_cast<CBinkVideoMaterial *>( pVideoMaterial );
		return SetResult( VideoResult::SUCCESS );
	}

	virtual IVideoRecorder *CreateVideoRecorder() OVERRIDE
	{
		SetResult( VideoResult::FEATURE_NOT_AVAILABLE );
		return NULL;
	}
	virtual VideoResult_t DestroyVideoRecorder( IVideoRecorder * ) OVERRIDE { return SetResult( VideoResult::FEATURE_NOT_AVAILABLE ); }
	virtual VideoResult_t CheckCodecAvailability( VideoEncodeCodec_t ) OVERRIDE { return SetResult( VideoResult::FEATURE_NOT_AVAILABLE ); }
	virtual VideoResult_t GetLastResult() OVERRIDE { return m_LastResult; }

private:
	VideoResult_t SetResult( VideoResult_t r ) { m_LastResult = r; return r; }

	VideoResult_t m_LastResult = VideoResult::SUCCESS;
	VideoSystemStatus_t m_Status = VideoSystemStatus::NOT_INITIALIZED;
	IVideoCommonServices *m_pCommonServices = NULL;
	int m_nCounter = 0;
};

static CBinkVideoSubSystem g_BinkVideoSystem;
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CBinkVideoSubSystem, IVideoSubSystem, VIDEO_SUBSYSTEM_INTERFACE_VERSION, g_BinkVideoSystem );
