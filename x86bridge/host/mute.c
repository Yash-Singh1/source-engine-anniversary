// Silences the engine's audio output for unattended runs: every AudioQueue buffer is
// zeroed as it is queued and plays at volume 0, and the OpenAL listener gain stays 0.
// The engine still mixes as normal.
//
// With X86B_AUDIO_CAPTURE=<file.wav> it also records the linear PCM the engine hands
// each AudioQueue (AudioQueueEnqueueBuffer) into that WAV file, in the queue's own
// format, so a test can check what would have played. Output stays at volume 0. It
// also logs every underrun (a buffer queued after the audio before it finished playing,
// heard as a gap) and every stop of the queue.
#include <AudioToolbox/AudioToolbox.h>
#include <OpenAL/al.h>
#include <OpenAL/alc.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define INTERPOSE(r, o) __attribute__((used)) static struct { const void *a, *b; } _i_##o \
    __attribute__((section("__DATA,__interpose"))) = { (const void *)r, (const void *)o };
static OSStatus my_setparam(AudioQueueRef q, AudioQueueParameterID id, AudioQueueParameterValue v) {
    return AudioQueueSetParameter(q, id, id == kAudioQueueParam_Volume ? 0.0f : v);
}
static void my_listenerf(ALenum p, ALfloat v) { alListenerf(p, p == AL_GAIN ? 0.0f : v); }
static ALCboolean my_makecurrent(ALCcontext *c) {
    ALCboolean r = alcMakeContextCurrent(c);
    if (c) alListenerf(AL_GAIN, 0.0f);
    return r;
}

// Capture: one WAV for the first linear PCM output queue (the engine has one).
static pthread_mutex_t cap_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *cap_file;
static AudioQueueRef cap_queue;
static AudioStreamBasicDescription cap_format;
static uint32_t cap_bytes;
// Underrun detector: the queue plays its buffers back to back from AudioQueueStart, so a
// buffer queued after the ones before it have finished is a gap. Gaps are logged.
static double play_end;     // running: when the queued audio finishes (s); stopped: seconds queued
static int queue_running;
static unsigned gap_count;
static double gap_total;
static double now_s(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}

static OSStatus my_start(AudioQueueRef q, const AudioTimeStamp *t) {
    AudioQueueSetParameter(q, kAudioQueueParam_Volume, 0.0f);
    OSStatus r = AudioQueueStart(q, t);
    pthread_mutex_lock(&cap_lock);
    if (q == cap_queue && !queue_running) {
        queue_running = 1;
        // Audio queued while stopped (or left when paused) starts playing now.
        play_end += now_s();
    }
    pthread_mutex_unlock(&cap_lock);
    return r;
}
static OSStatus my_stop(AudioQueueRef q, Boolean immediate) {
    pthread_mutex_lock(&cap_lock);
    if (q == cap_queue && cap_file) {
        double n = now_s();
        if (!queue_running)
            fprintf(stderr, "x86bridge_mute: %.3f queue stopped while not running\n", n);
        else if (play_end < n)
            fprintf(stderr, "x86bridge_mute: %.3f queue stopped (%s) after running dry %.1f ms before\n", n,
                    immediate ? "immediate" : "deferred", (n - play_end) * 1000);
        else
            fprintf(stderr, "x86bridge_mute: %.3f queue stopped (%s), %.1f ms of queued audio %s\n", n,
                    immediate ? "immediate" : "deferred", (play_end - n) * 1000, immediate ? "discarded" : "left");
        queue_running = 0;
        play_end = 0;
    }
    pthread_mutex_unlock(&cap_lock);
    return AudioQueueStop(q, immediate);
}
static OSStatus my_pause(AudioQueueRef q) {
    pthread_mutex_lock(&cap_lock);
    if (q == cap_queue) {
        // Paused audio resumes where it was: keep what is still queued.
        double n = now_s();
        play_end = play_end > n ? play_end - n : 0;
        queue_running = 0;
    }
    pthread_mutex_unlock(&cap_lock);
    return AudioQueuePause(q);
}
static void put16(FILE *f, uint16_t v) { fputc(v & 0xff, f); fputc(v >> 8, f); }
static void put32(FILE *f, uint32_t v) { put16(f, v & 0xffff); put16(f, v >> 16); }
static void cap_header(void) {
    // RIFF sizes are rewritten after every write so a killed run still leaves a valid file.
    int is_float = (cap_format.mFormatFlags & kAudioFormatFlagIsFloat) != 0;
    fseek(cap_file, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, cap_file); put32(cap_file, 36 + cap_bytes);
    fwrite("WAVEfmt ", 1, 8, cap_file); put32(cap_file, 16);
    put16(cap_file, is_float ? 3 : 1); put16(cap_file, cap_format.mChannelsPerFrame);
    put32(cap_file, (uint32_t)cap_format.mSampleRate);
    put32(cap_file, (uint32_t)cap_format.mSampleRate * cap_format.mBytesPerFrame);
    put16(cap_file, cap_format.mBytesPerFrame); put16(cap_file, cap_format.mBitsPerChannel);
    fwrite("data", 1, 4, cap_file); put32(cap_file, cap_bytes);
    fseek(cap_file, 0, SEEK_END);
}
static OSStatus my_newoutput(const AudioStreamBasicDescription *fmt, AudioQueueOutputCallback cb, void *user,
                             CFRunLoopRef rl, CFStringRef mode, UInt32 flags, AudioQueueRef *out) {
    OSStatus r = AudioQueueNewOutput(fmt, cb, user, rl, mode, flags, out);
    const char *path = getenv("X86B_AUDIO_CAPTURE");
    pthread_mutex_lock(&cap_lock);
    if (r == noErr && path && *path && fmt->mFormatID == kAudioFormatLinearPCM && !cap_queue) {
        if (cap_file && !memcmp(&cap_format, fmt, sizeof *fmt)) {
            cap_queue = *out;  // sound restart in the same format: keep appending
        } else {
            if (cap_file) fclose(cap_file);
            cap_file = fopen(path, "wb");
        }
        if (cap_file && !cap_queue) {
            cap_queue = *out;
            cap_format = *fmt;
            cap_bytes = 0;
            cap_header();
            fprintf(stderr, "x86bridge_mute: capturing %.0f Hz, %u ch, %u bit, flags 0x%x to %s\n", fmt->mSampleRate,
                    (unsigned)fmt->mChannelsPerFrame, (unsigned)fmt->mBitsPerChannel, (unsigned)fmt->mFormatFlags, path);
        }
    }
    pthread_mutex_unlock(&cap_lock);
    return r;
}
static OSStatus my_enqueue(AudioQueueRef q, AudioQueueBufferRef b, UInt32 n, const AudioStreamPacketDescription *d) {
    pthread_mutex_lock(&cap_lock);
    if (cap_file && q == cap_queue && b->mAudioDataByteSize) {
        double t = now_s(), dur = (double)b->mAudioDataByteSize / cap_format.mBytesPerFrame / cap_format.mSampleRate;
        if (queue_running) {
            if (t > play_end + 0.0005) {
                gap_count++;
                gap_total += t - play_end;
                fprintf(stderr, "x86bridge_mute: %.3f underrun: %.1f ms gap (%u gaps, %.0f ms total)\n", t,
                        (t - play_end) * 1000, gap_count, gap_total * 1000);
                play_end = t;
            }
            play_end += dur;
        } else {
            play_end += dur;  // queued while stopped: plays from the next start
        }
        fwrite(b->mAudioData, 1, b->mAudioDataByteSize, cap_file);
        cap_bytes += b->mAudioDataByteSize;
        cap_header();
    }
    pthread_mutex_unlock(&cap_lock);
    // The queue only ever gets silence, whatever its volume.
    memset(b->mAudioData, 0, b->mAudioDataByteSize);
    // Volume 0 again in case anything reset it on the queue.
    AudioQueueSetParameter(q, kAudioQueueParam_Volume, 0.0f);
    return AudioQueueEnqueueBuffer(q, b, n, d);
}
static OSStatus my_dispose(AudioQueueRef q, Boolean immediate) {
    pthread_mutex_lock(&cap_lock);
    if (q == cap_queue) {
        // A later queue (sound restart) appends to the same file only if it has the same format.
        cap_queue = NULL;
    }
    pthread_mutex_unlock(&cap_lock);
    return AudioQueueDispose(q, immediate);
}

INTERPOSE(my_start, AudioQueueStart)
INTERPOSE(my_setparam, AudioQueueSetParameter)
INTERPOSE(my_listenerf, alListenerf)
INTERPOSE(my_makecurrent, alcMakeContextCurrent)
INTERPOSE(my_newoutput, AudioQueueNewOutput)
INTERPOSE(my_enqueue, AudioQueueEnqueueBuffer)
INTERPOSE(my_dispose, AudioQueueDispose)
INTERPOSE(my_stop, AudioQueueStop)
INTERPOSE(my_pause, AudioQueuePause)

__attribute__((constructor)) static void mute_report(void) {
    const char *path = getenv("X86B_AUDIO_CAPTURE");
    fprintf(stderr, "x86bridge_mute: loaded%s%s\n", path && *path ? ", capture to " : "", path && *path ? path : "");
}
