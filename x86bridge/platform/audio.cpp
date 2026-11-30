#include "platform_internal.h"

#include <memory>
#include <mutex>
#include <unordered_map>

namespace x86b_platform {
namespace {
struct AudioSpec32 {
    int32_t freq;
    uint16_t format;
    uint8_t channels, silence;
    uint16_t samples, padding;
    uint32_t size;
    x86b_gptr callback, userdata;
};
static_assert(sizeof(AudioSpec32) == 24 && offsetof(AudioSpec32, callback) == 16);

struct AudioDevice {
    x86b_gptr fn, userdata;
    bool capture;
    uint8_t silence = 0;
    bool connected = true;
    std::unique_ptr<GuestBlock> pcm;
};

std::mutex devicesMutex;
std::mutex watchMutex;
bool watching = false;
std::unordered_map<SDL_AudioDeviceID, std::unique_ptr<AudioDevice>> devices;

int deviceEvent(void *, SDL_Event *event) {
    if (event->type == SDL_AUDIODEVICEREMOVED) {
        std::lock_guard lock(devicesMutex);
        if (auto found = devices.find(event->adevice.which); found != devices.end())
            found->second->connected = false;
    }
    return 1;
}

void watchDevices(bool enabled) {
    std::lock_guard lock(watchMutex);
    if (enabled == watching) return;
    if (enabled) SDL_AddEventWatch(deviceEvent, nullptr);
    else SDL_DelEventWatch(deviceEvent, nullptr);
    watching = enabled;
}

void audioCallback(void *userdata, Uint8 *stream, int length) {
    const auto &device = *static_cast<AudioDevice *>(userdata);
    if (length <= 0) return;
    const auto &pcm = *device.pcm;
    if (size_t(length) > pcm.size) {
        if (!device.capture) std::memset(stream, device.silence, length);
        return;
    }
    if (device.capture) std::memcpy(pcm.data(), stream, length);
    else std::memset(pcm.data(), device.silence, length);

    const uint32_t args[]{device.userdata, pcm.address, uint32_t(length)};
    callback(device.fn, args, 3);
    if (!device.capture) std::memcpy(stream, pcm.data(), length);
}

uint32_t openAudio(x86b_thread *t, void *) {
    const auto *desired = arg<const AudioSpec32 *>(t, 2);
    if (!desired) {
        SDL_SetError("SDL_OpenAudioDevice needs a desired specification");
        result(t, 0);
        return 0;
    }
    // An unattended run must stay silent even if the driver hint was not honoured.
    if (const char *driver = SDL_GetCurrentAudioDriver();
        backgroundMode() && (!driver || std::strcmp(driver, "dummy"))) {
        SDL_Log("refusing audio driver %s in a background run", driver ? driver : "(none)");
        SDL_SetError("No audible audio in a background run");
        result(t, 0);
        return 0;
    }
    const AudioSpec32 spec = *desired;
    const int capture = arg<int>(t, 1);
    auto output = arg<AudioSpec32 *>(t, 3);
    auto device = std::make_unique<AudioDevice>(AudioDevice{
        spec.callback, spec.userdata, capture != 0, 0, true, nullptr});
    SDL_AudioSpec want{};
    want.freq = spec.freq;
    want.format = spec.format;
    want.channels = spec.channels;
    want.samples = spec.samples;
    want.callback = spec.callback ? audioCallback : nullptr;
    want.userdata = spec.callback ? device.get() : nullptr;
    SDL_AudioSpec got{};
    watchDevices(true);
    auto id = SDL_OpenAudioDevice(arg<const char *>(t, 0), capture, &want, &got, arg<int>(t, 4));
    if (id && spec.callback) {
        // SDL opens the device paused. Allocate the callback buffer before publishing the ID.
        device->silence = got.silence;
        device->pcm = std::make_unique<GuestBlock>(got.size);
        if (!device->pcm->address) {
            SDL_CloseAudioDevice(id);
            result(t, 0);
            SDL_OutOfMemory();
            return 0;
        }
    }
    if (id) {
        std::lock_guard lock(devicesMutex);
        devices.emplace(id, std::move(device));
    }
    if (id && output)
        *output = {got.freq, got.format, got.channels, got.silence, got.samples, 0,
                   got.size, spec.callback, spec.userdata};
    result(t, id);
    return 0;
}

void closeAudio(SDL_AudioDeviceID id) {
    // SDL waits for the callback thread to stop. Keep its userdata and PCM live.
    SDL_CloseAudioDevice(id);
    std::lock_guard lock(devicesMutex);
    devices.erase(id);
}

uint32_t closeAudio(x86b_thread *t, void *) {
    closeAudio(x86b_arg(t, 0));
    return 0;
}

uint32_t pauseAudio(x86b_thread *t, void *) {
    SDL_PauseAudioDevice(x86b_arg(t, 0), arg<int>(t, 1));
    return 0;
}

uint32_t audioStatus(x86b_thread *t, void *) {
    result(t, SDL_GetAudioDeviceStatus(x86b_arg(t, 0)));
    return 0;
}

uint32_t audioConnected(x86b_thread *t, void *) {
    // sdl2-compat has no SDL_AudioDeviceConnected export. A removed
    // logical device may still report playing until the guest closes it.
    const auto id = x86b_arg(t, 0);
    std::lock_guard lock(devicesMutex);
    const auto found = devices.find(id);
    result(t, found != devices.end() && found->second->connected);
    return 0;
}

uint32_t audioDriver(x86b_thread *t, void *) {
    result(t, stableString(SDL_GetCurrentAudioDriver()));
    return 0;
}

uint32_t queueAudio(x86b_thread *t, void *) {
    result(t, SDL_QueueAudio(x86b_arg(t, 0), arg<const void *>(t, 1), x86b_arg(t, 2)));
    return 0;
}

uint32_t dequeueAudio(x86b_thread *t, void *) {
    result(t, SDL_DequeueAudio(x86b_arg(t, 0), arg<void *>(t, 1), x86b_arg(t, 2)));
    return 0;
}

uint32_t queuedAudioSize(x86b_thread *t, void *) {
    result(t, SDL_GetQueuedAudioSize(x86b_arg(t, 0)));
    return 0;
}

uint32_t clearQueuedAudio(x86b_thread *t, void *) {
    SDL_ClearQueuedAudio(x86b_arg(t, 0));
    return 0;
}

uint32_t lockAudio(x86b_thread *t, void *) {
    SDL_LockAudioDevice(x86b_arg(t, 0));
    return 0;
}

uint32_t unlockAudio(x86b_thread *t, void *) {
    SDL_UnlockAudioDevice(x86b_arg(t, 0));
    return 0;
}
} // namespace

void closeAudioDevices() {
    watchDevices(false);
    for (;;) {
        SDL_AudioDeviceID id;
        {
            std::lock_guard lock(devicesMutex);
            if (devices.empty()) break;
            id = devices.begin()->first;
        }
        closeAudio(id);
    }
}

void clearAudioDevices() {
    watchDevices(false);
    std::lock_guard lock(devicesMutex);
    devices.clear();
}

Entry audioEntries[] = {
    {"SDL_OpenAudioDevice", openAudio},
    {"SDL_CloseAudioDevice", closeAudio},
    {"SDL_PauseAudioDevice", pauseAudio},
    {"SDL_AudioDeviceConnected", audioConnected},
    {"SDL_GetAudioDeviceStatus", audioStatus},
    {"SDL_GetCurrentAudioDriver", audioDriver},
    {"SDL_QueueAudio", queueAudio},
    {"SDL_DequeueAudio", dequeueAudio},
    {"SDL_GetQueuedAudioSize", queuedAudioSize},
    {"SDL_ClearQueuedAudio", clearQueuedAudio},
    {"SDL_LockAudioDevice", lockAudio},
    {"SDL_UnlockAudioDevice", unlockAudio},
    {}
};
} // namespace x86b_platform
