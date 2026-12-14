// Silences the engine's audio output for unattended runs: every AudioQueue buffer is
// zeroed as it is queued and plays at volume 0, and the OpenAL listener gain stays 0.
// AudioUnit outputs (Wine's winecoreaudio, under a mod's fmod) play at volume 0 and every
// render callback's output is zeroed; how much each rendered is logged when it stops.
// The engine still mixes as normal.
//
// With X86B_AUDIO_CAPTURE=<file.wav> it also records the linear PCM the engine hands
// each AudioQueue (AudioQueueEnqueueBuffer) into that WAV file, in the queue's own
// format, so a test can check what would have played. Other queues open at the same
// time (video_bink's) go to <file>-2.wav and up. Output stays at volume 0. It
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

// Capture: one WAV per linear PCM output queue. The first queue (the engine's) writes
// <file.wav>; a queue made while another is capturing (a video's own audio, say) writes
// <file>-2.wav, -3.wav and so on. A new queue in the format of a slot whose queue is gone
// (a sound restart) appends to that slot's file.
#define CAP_SLOTS 8
struct cap_slot {
    FILE *file;
    AudioQueueRef queue;
    AudioStreamBasicDescription format;
    uint32_t bytes;
    // Underrun detector: the queue plays its buffers back to back from AudioQueueStart, so a
    // buffer queued after the ones before it have finished is a gap. Gaps are logged.
    double play_end;  // running: when the queued audio finishes (s); stopped: seconds queued
    int running;
    unsigned gap_count;
    double gap_total;
};
static pthread_mutex_t cap_lock = PTHREAD_MUTEX_INITIALIZER;
static struct cap_slot slots[CAP_SLOTS];
static double now_s(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}
static struct cap_slot *slot_of(AudioQueueRef q) {
    for (int i = 0; i < CAP_SLOTS; i++)
        if (q && slots[i].queue == q && slots[i].file) return &slots[i];
    return NULL;
}
// "" for the first slot (the engine's queue), " (queue n)" for the others.
static const char *slot_tag(struct cap_slot *s) {
    static char tag[CAP_SLOTS][16];
    int i = (int)(s - slots);
    if (!i) return "";
    snprintf(tag[i], sizeof tag[i], " (queue %d)", i + 1);
    return tag[i];
}

static OSStatus my_start(AudioQueueRef q, const AudioTimeStamp *t) {
    AudioQueueSetParameter(q, kAudioQueueParam_Volume, 0.0f);
    OSStatus r = AudioQueueStart(q, t);
    pthread_mutex_lock(&cap_lock);
    struct cap_slot *s = slot_of(q);
    if (s && !s->running) {
        s->running = 1;
        // Audio queued while stopped (or left when paused) starts playing now.
        double n = now_s();
        s->play_end += n;
        if (s != slots) fprintf(stderr, "x86bridge_mute: %.3f queue started%s\n", n, slot_tag(s));
    }
    pthread_mutex_unlock(&cap_lock);
    return r;
}
static OSStatus my_stop(AudioQueueRef q, Boolean immediate) {
    pthread_mutex_lock(&cap_lock);
    struct cap_slot *s = slot_of(q);
    if (s) {
        double n = now_s();
        if (!s->running)
            fprintf(stderr, "x86bridge_mute: %.3f queue stopped while not running%s\n", n, slot_tag(s));
        else if (s->play_end < n)
            fprintf(stderr, "x86bridge_mute: %.3f queue stopped (%s) after running dry %.1f ms before%s\n", n,
                    immediate ? "immediate" : "deferred", (n - s->play_end) * 1000, slot_tag(s));
        else
            fprintf(stderr, "x86bridge_mute: %.3f queue stopped (%s), %.1f ms of queued audio %s%s\n", n,
                    immediate ? "immediate" : "deferred", (s->play_end - n) * 1000, immediate ? "discarded" : "left",
                    slot_tag(s));
        s->running = 0;
        s->play_end = 0;
    }
    pthread_mutex_unlock(&cap_lock);
    return AudioQueueStop(q, immediate);
}
static OSStatus my_pause(AudioQueueRef q) {
    pthread_mutex_lock(&cap_lock);
    struct cap_slot *s = slot_of(q);
    if (s) {
        // Paused audio resumes where it was: keep what is still queued.
        double n = now_s();
        s->play_end = s->play_end > n ? s->play_end - n : 0;
        s->running = 0;
    }
    pthread_mutex_unlock(&cap_lock);
    return AudioQueuePause(q);
}
static void put16(FILE *f, uint16_t v) { fputc(v & 0xff, f); fputc(v >> 8, f); }
static void put32(FILE *f, uint32_t v) { put16(f, v & 0xffff); put16(f, v >> 16); }
static void cap_header(struct cap_slot *s) {
    // RIFF sizes are rewritten after every write so a killed run still leaves a valid file.
    int is_float = (s->format.mFormatFlags & kAudioFormatFlagIsFloat) != 0;
    FILE *f = s->file;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); put32(f, 36 + s->bytes);
    fwrite("WAVEfmt ", 1, 8, f); put32(f, 16);
    put16(f, is_float ? 3 : 1); put16(f, s->format.mChannelsPerFrame);
    put32(f, (uint32_t)s->format.mSampleRate);
    put32(f, (uint32_t)s->format.mSampleRate * s->format.mBytesPerFrame);
    put16(f, s->format.mBytesPerFrame); put16(f, s->format.mBitsPerChannel);
    fwrite("data", 1, 4, f); put32(f, s->bytes);
    fseek(f, 0, SEEK_END);
}
static OSStatus my_newoutput(const AudioStreamBasicDescription *fmt, AudioQueueOutputCallback cb, void *user,
                             CFRunLoopRef rl, CFStringRef mode, UInt32 flags, AudioQueueRef *out) {
    OSStatus r = AudioQueueNewOutput(fmt, cb, user, rl, mode, flags, out);
    const char *path = getenv("X86B_AUDIO_CAPTURE");
    if (r != noErr || !path || !*path || fmt->mFormatID != kAudioFormatLinearPCM) return r;
    pthread_mutex_lock(&cap_lock);
    struct cap_slot *s = NULL;
    for (int i = 0; i < CAP_SLOTS && !s; i++)  // sound restart in the same format: keep appending
        if (slots[i].file && !slots[i].queue && !memcmp(&slots[i].format, fmt, sizeof *fmt)) s = &slots[i];
    for (int i = 0; i < CAP_SLOTS && !s; i++)
        if (!slots[i].file) {
            char name[1024];
            size_t len = strlen(path);
            if (i == 0)
                snprintf(name, sizeof name, "%s", path);
            else if (len > 4 && !strcmp(path + len - 4, ".wav"))
                snprintf(name, sizeof name, "%.*s-%d.wav", (int)(len - 4), path, i + 1);
            else
                snprintf(name, sizeof name, "%s-%d", path, i + 1);
            slots[i].file = fopen(name, "wb");
            if (!slots[i].file) break;
            s = &slots[i];
            s->format = *fmt;
            s->bytes = 0;
            cap_header(s);
            fprintf(stderr, "x86bridge_mute: capturing %.0f Hz, %u ch, %u bit, flags 0x%x to %s\n", fmt->mSampleRate,
                    (unsigned)fmt->mChannelsPerFrame, (unsigned)fmt->mBitsPerChannel, (unsigned)fmt->mFormatFlags, name);
        }
    if (s) {
        s->queue = *out;
        s->running = 0;
        s->play_end = 0;
    }
    pthread_mutex_unlock(&cap_lock);
    return r;
}
static OSStatus my_enqueue(AudioQueueRef q, AudioQueueBufferRef b, UInt32 n, const AudioStreamPacketDescription *d) {
    pthread_mutex_lock(&cap_lock);
    struct cap_slot *s = slot_of(q);
    if (s && b->mAudioDataByteSize) {
        double t = now_s(), dur = (double)b->mAudioDataByteSize / s->format.mBytesPerFrame / s->format.mSampleRate;
        if (s->running) {
            if (t > s->play_end + 0.0005) {
                s->gap_count++;
                s->gap_total += t - s->play_end;
                fprintf(stderr, "x86bridge_mute: %.3f underrun: %.1f ms gap (%u gaps, %.0f ms total)%s\n", t,
                        (t - s->play_end) * 1000, s->gap_count, s->gap_total * 1000, slot_tag(s));
                s->play_end = t;
            }
            s->play_end += dur;
        } else {
            s->play_end += dur;  // queued while stopped: plays from the next start
        }
        fwrite(b->mAudioData, 1, b->mAudioDataByteSize, s->file);
        s->bytes += b->mAudioDataByteSize;
        cap_header(s);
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
    struct cap_slot *s = slot_of(q);
    // A later queue in the same format (sound restart) appends to the same file.
    if (s) s->queue = NULL;
    pthread_mutex_unlock(&cap_lock);
    return AudioQueueDispose(q, immediate);
}

// AudioUnits: the render callback an output pulls from is wrapped so what it renders is
// zeroed, and output units start at volume 0.
#define UNIT_SLOTS 16
static struct unit_slot {
    AudioUnit unit;
    AURenderCallbackStruct callback;
    uint64_t frames;
    int logged;
} units[UNIT_SLOTS];
static OSStatus my_render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time,
                          UInt32 bus, UInt32 frames, AudioBufferList *data) {
    struct unit_slot *u = ref;
    OSStatus r = u->callback.inputProc(u->callback.inputProcRefCon, flags, time, bus, frames, data);
    for (UInt32 i = 0; data && i < data->mNumberBuffers; i++)
        if (data->mBuffers[i].mData) memset(data->mBuffers[i].mData, 0, data->mBuffers[i].mDataByteSize);
    if (!u->logged) {
        u->logged = 1;
        fprintf(stderr, "x86bridge_mute: AudioUnit %p output running (%u frames per render)\n", (void *)u->unit,
                (unsigned)frames);
    }
    u->frames += frames;
    return r;
}
static OSStatus my_unitsetproperty(AudioUnit unit, AudioUnitPropertyID id, AudioUnitScope scope,
                                   AudioUnitElement element, const void *data, UInt32 size) {
    if (id == kAudioUnitProperty_SetRenderCallback && data && size >= sizeof(AURenderCallbackStruct) &&
        ((const AURenderCallbackStruct *)data)->inputProc) {
        pthread_mutex_lock(&cap_lock);
        struct unit_slot *free_slot = NULL, *u = NULL;
        for (int i = 0; i < UNIT_SLOTS && !u; i++) {
            if (units[i].unit == unit) u = &units[i];
            else if (!units[i].unit && !free_slot) free_slot = &units[i];
        }
        if (!u) u = free_slot;
        if (u) {
            u->unit = unit;
            u->callback = *(const AURenderCallbackStruct *)data;
            u->frames = 0;
            u->logged = 0;
        }
        pthread_mutex_unlock(&cap_lock);
        if (!u) {
            fprintf(stderr, "x86bridge_mute: too many AudioUnits, refusing a render callback\n");
            return kAudio_ParamError;
        }
        AURenderCallbackStruct wrapped = {my_render, u};
        return AudioUnitSetProperty(unit, id, scope, element, &wrapped, sizeof(wrapped));
    }
    return AudioUnitSetProperty(unit, id, scope, element, data, size);
}
static OSStatus my_unitstart(AudioUnit unit) {
    AudioUnitSetParameter(unit, kHALOutputParam_Volume, kAudioUnitScope_Global, 0, 0.0f, 0);
    return AudioOutputUnitStart(unit);
}
static OSStatus my_unitstop(AudioUnit unit) {
    OSStatus r = AudioOutputUnitStop(unit);
    pthread_mutex_lock(&cap_lock);
    for (int i = 0; i < UNIT_SLOTS; i++)
        if (units[i].unit == unit && units[i].logged)
            fprintf(stderr, "x86bridge_mute: AudioUnit %p stopped after %llu frames\n", (void *)unit,
                    (unsigned long long)units[i].frames);
    pthread_mutex_unlock(&cap_lock);
    return r;
}
static OSStatus my_unitdispose(AudioComponentInstance unit) {
    pthread_mutex_lock(&cap_lock);
    for (int i = 0; i < UNIT_SLOTS; i++)
        if (units[i].unit == unit) memset(&units[i], 0, sizeof(units[i]));
    pthread_mutex_unlock(&cap_lock);
    return AudioComponentInstanceDispose(unit);
}
INTERPOSE(my_unitsetproperty, AudioUnitSetProperty)
INTERPOSE(my_unitstart, AudioOutputUnitStart)
INTERPOSE(my_unitstop, AudioOutputUnitStop)
INTERPOSE(my_unitdispose, AudioComponentInstanceDispose)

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
