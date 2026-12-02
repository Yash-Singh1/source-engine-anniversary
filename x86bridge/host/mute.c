// Silences the engine's audio output for unattended runs: every AudioQueue plays at
// volume 0 and the OpenAL listener gain stays 0. The engine still mixes as normal.
#include <AudioToolbox/AudioToolbox.h>
#include <OpenAL/al.h>
#include <OpenAL/alc.h>
#define INTERPOSE(r, o) __attribute__((used)) static struct { const void *a, *b; } _i_##o \
    __attribute__((section("__DATA,__interpose"))) = { (const void *)r, (const void *)o };
static OSStatus my_start(AudioQueueRef q, const AudioTimeStamp *t) {
    AudioQueueSetParameter(q, kAudioQueueParam_Volume, 0.0f);
    return AudioQueueStart(q, t);
}
static OSStatus my_setparam(AudioQueueRef q, AudioQueueParameterID id, AudioQueueParameterValue v) {
    return AudioQueueSetParameter(q, id, id == kAudioQueueParam_Volume ? 0.0f : v);
}
static void my_listenerf(ALenum p, ALfloat v) { alListenerf(p, p == AL_GAIN ? 0.0f : v); }
static ALCboolean my_makecurrent(ALCcontext *c) {
    ALCboolean r = alcMakeContextCurrent(c);
    if (c) alListenerf(AL_GAIN, 0.0f);
    return r;
}
INTERPOSE(my_start, AudioQueueStart)
INTERPOSE(my_setparam, AudioQueueSetParameter)
INTERPOSE(my_listenerf, alListenerf)
INTERPOSE(my_makecurrent, alcMakeContextCurrent)
