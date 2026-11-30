#include "platform_internal.h"

#include <array>
#include <list>
#include <memory>
#include <mutex>

namespace x86b_platform {
namespace {

struct Event32 {
    uint32_t type, timestamp;
    uint32_t rest[12];
};
static_assert(sizeof(Event32) == 56 && sizeof(SDL_Event) == sizeof(Event32));
static_assert(offsetof(SDL_UserEvent, code) == 12);
static_assert(offsetof(SDL_TouchFingerEvent, fingerId) == 16);

bool dropEvent(uint32_t type) {
    return type >= SDL_DROPFILE && type <= SDL_DROPCOMPLETE;
}

const char *eventText(const SDL_Event &event) {
    if (dropEvent(event.type)) return event.drop.file;
    if (event.type == SDL_TEXTEDITING_EXT) return event.editExt.text;
    return nullptr;
}

Event32 packEvent(const SDL_Event &event, x86b_gptr text) {
    Event32 guest{};
    if (dropEvent(event.type)) {
        guest = {event.type, event.common.timestamp, {text, event.drop.windowID}};
    } else if (event.type == SDL_TEXTEDITING_EXT) {
        guest = {event.type, event.common.timestamp, {event.editExt.windowID, text,
                 uint32_t(event.editExt.start), uint32_t(event.editExt.length)}};
    } else if (event.type >= SDL_USEREVENT) {
        guest = {event.type, event.common.timestamp, {event.user.windowID, uint32_t(event.user.code),
                 x86b_guest(event.user.data1), x86b_guest(event.user.data2)}};
    } else if (event.type == SDL_SYSWMEVENT) {
        // A Cocoa message has no Windows SDL_SysWMmsg representation.
        guest = {event.type, event.common.timestamp, {}};
    } else {
        std::memcpy(&guest, &event, sizeof(guest));
    }
    return guest;
}

SDL_Event unpackEvent(const Event32 &guest, char *text = nullptr) {
    SDL_Event event{};
    if (dropEvent(guest.type)) {
        event.drop = {guest.type, guest.timestamp, text, guest.rest[1]};
    } else if (guest.type == SDL_TEXTEDITING_EXT) {
        event.editExt = {guest.type, guest.timestamp, guest.rest[0], text,
                         int32_t(guest.rest[2]), int32_t(guest.rest[3])};
    } else if (guest.type >= SDL_USEREVENT) {
        event.user = {guest.type, guest.timestamp, guest.rest[0], int32_t(guest.rest[1]),
                      x86b_host(guest.rest[2]), x86b_host(guest.rest[3])};
    } else if (guest.type == SDL_SYSWMEVENT) {
        event.syswm = {guest.type, guest.timestamp, nullptr};
    } else {
        std::memcpy(&event, &guest, sizeof(event));
    }
    return event;
}

int poll(SDL_Event *event, int) { return SDL_PollEvent(event); }

template<int (*Wait)(SDL_Event *, int)>
uint32_t takeEvent(x86b_thread *t, void *) {
    auto *out = arg<Event32 *>(t, 0);
    SDL_Event event{};
    const int timeout = Wait == poll ? 0 : arg<int>(t, 1);
    const int status = pthread_main_np() ? Wait(out ? &event : nullptr, timeout) : 0;
    if (status && out) {
        const char *text = eventText(event);
        const auto address = text ? ownedString(text, std::strlen(text)) : 0;
        *out = packEvent(event, address);
        SDL_free(const_cast<char *>(text));
    }
    result(t, status);
    return 0;
}

uint32_t pumpEvents(x86b_thread *, void *) {
    if (pthread_main_np()) SDL_PumpEvents();
    return 0;
}

uint32_t pushEvent(x86b_thread *t, void *) {
    const auto *event = arg<const Event32 *>(t, 0);
    if (!event || event->type == SDL_SYSWMEVENT || dropEvent(event->type)
        || event->type == SDL_TEXTEDITING_EXT) {
        result(t, SDL_SetError("Cannot push this guest SDL event"));
        return 0;
    }
    auto native = unpackEvent(*event);
    result(t, SDL_PushEvent(&native));
    return 0;
}

uint32_t registerEvents(x86b_thread *t, void *) {
    result(t, SDL_RegisterEvents(arg<int>(t, 0)));
    return 0;
}

struct Callback {
    x86b_gptr fn, userdata;
    bool filter = false;
    bool removed = false;
};
struct HintCallback : Callback {
    const char *name;
};

std::mutex callbackMutex;
std::list<Callback> eventWatches;
std::list<HintCallback> hintWatches;
std::list<Callback> filters;
std::list<Callback> loggers;
Callback *filter = nullptr;
Callback *logger = nullptr;
SDL_LogOutputFunction priorLogger = nullptr;
void *priorLogData = nullptr;

// Reuse scratch pages for synchronous callbacks. Each nested callback gets
// its own page. Oversize payloads get a mapping for just that callback.
std::mutex framesMutex;
std::array<std::unique_ptr<GuestBlock>, 8> idleFrames;

class CallbackFrame {
public:
    explicit CallbackFrame(size_t required) : reusable(required <= page) {
        if (reusable) {
            std::lock_guard lock(framesMutex);
            for (auto &idle : idleFrames) {
                if (!idle) continue;
                block = std::move(idle);
                break;
            }
        }
        if (!block) block = std::make_unique<GuestBlock>(reusable ? page : required);
    }
    ~CallbackFrame() {
        if (!reusable || !block->address) return;
        std::lock_guard lock(framesMutex);
        for (auto &idle : idleFrames) {
            if (idle) continue;
            idle = std::move(block);
            break;
        }
    }
    GuestBlock *operator->() const { return block.get(); }

private:
    static constexpr size_t page = 16384;
    const bool reusable;
    std::unique_ptr<GuestBlock> block;
};

int eventCallback(void *userdata, SDL_Event *event) {
    const auto &registration = *static_cast<Callback *>(userdata);
    const char *text = eventText(*event);
    const size_t bytes = text ? std::strlen(text) + 1 : 0;
    CallbackFrame frame(sizeof(Event32) + bytes);
    if (!frame->address) return 1;
    const auto textAddress = bytes ? frame->address + sizeof(Event32) : 0;
    if (bytes) std::memcpy(x86b_host(textAddress), text, bytes);
    auto *guest = static_cast<Event32 *>(frame->data());
    *guest = packEvent(*event, textAddress);
    const uint32_t args[]{registration.userdata, frame->address};
    const auto keep = callback(registration.fn, args, 2, X86B_RET_U32).u32;
    if (registration.filter && keep && guest->type == event->type && !text &&
        event->type != SDL_SYSWMEVENT)
        *event = unpackEvent(*guest);
    return keep != 0;
}

uint32_t addWatch(x86b_thread *t, void *) {
    const auto fn = x86b_arg(t, 0);
    if (fn) {
        Callback *watch;
        {
            std::lock_guard lock(callbackMutex);
            watch = &eventWatches.emplace_back(Callback{fn, x86b_arg(t, 1)});
        }
        SDL_AddEventWatch(eventCallback, watch);
    }
    return 0;
}

uint32_t delWatch(x86b_thread *t, void *) {
    const auto fn = x86b_arg(t, 0), data = x86b_arg(t, 1);
    // Keep records alive until teardown, including a watch that removes itself.
    Callback *watch = nullptr;
    {
        std::lock_guard lock(callbackMutex);
        for (auto &item : eventWatches) {
            if (item.fn == fn && item.userdata == data && !item.removed) {
                item.removed = true;
                watch = &item;
                break;
            }
        }
    }
    if (watch) SDL_DelEventWatch(eventCallback, watch);
    return 0;
}

uint32_t setEventFilter(x86b_thread *t, void *) {
    const auto fn = x86b_arg(t, 0);
    Callback *next = nullptr;
    {
        std::lock_guard lock(callbackMutex);
        if (fn) next = &filters.emplace_back(Callback{fn, x86b_arg(t, 1), true});
        filter = next;
    }
    SDL_SetEventFilter(next ? eventCallback : nullptr, next);
    return 0;
}

template<Callback **Registration>
uint32_t getCallback(x86b_thread *t, void *) {
    auto *fn = arg<x86b_gptr *>(t, 0);
    auto *userdata = arg<x86b_gptr *>(t, 1);
    std::lock_guard lock(callbackMutex);
    const auto *current = *Registration;
    if (fn) *fn = current ? current->fn : 0;
    if (userdata) *userdata = current ? current->userdata : 0;
    result(t, current ? SDL_TRUE : SDL_FALSE);
    return 0;
}

void hintCallback(void *userdata, const char *name, const char *oldValue, const char *newValue) {
    const auto &registration = *static_cast<HintCallback *>(userdata);
    const uint32_t args[]{registration.userdata, stableString(name), stableString(oldValue), stableString(newValue)};
    callback(registration.fn, args, 4);
}

uint32_t addHintCallback(x86b_thread *t, void *) {
    const auto name = stableString(arg<const char *>(t, 0));
    const auto fn = x86b_arg(t, 1);
    if (name && fn) {
        HintCallback *watch;
        {
            std::lock_guard lock(callbackMutex);
            watch = &hintWatches.emplace_back(HintCallback{
                {fn, x86b_arg(t, 2)}, pointerArg<const char *>(name)});
        }
        SDL_AddHintCallback(watch->name, hintCallback, watch);
    }
    return 0;
}

uint32_t delHintCallback(x86b_thread *t, void *) {
    const char *name = arg<const char *>(t, 0);
    const auto fn = x86b_arg(t, 1), data = x86b_arg(t, 2);
    HintCallback *watch = nullptr;
    {
        std::lock_guard lock(callbackMutex);
        for (auto &item : hintWatches) {
            if (item.fn == fn && item.userdata == data && !item.removed && name &&
                std::strcmp(item.name, name) == 0) {
                item.removed = true;
                watch = &item;
                break;
            }
        }
    }
    if (watch) SDL_DelHintCallback(watch->name, hintCallback, watch);
    return 0;
}

void logCallback(void *userdata, int category, SDL_LogPriority priority, const char *message) {
    const auto &registration = *static_cast<Callback *>(userdata);
    const size_t size = std::strlen(message) + 1;
    CallbackFrame frame(size);
    if (!frame->address) return;
    std::memcpy(frame->data(), message, size);
    const uint32_t args[]{registration.userdata, uint32_t(category), uint32_t(priority), frame->address};
    callback(registration.fn, args, 4);
}

uint32_t setLogCallback(x86b_thread *t, void *) {
    const auto fn = x86b_arg(t, 0);
    Callback *next = nullptr;
    {
        std::lock_guard lock(callbackMutex);
        if (!logger && fn) SDL_LogGetOutputFunction(&priorLogger, &priorLogData);
        if (fn) next = &loggers.emplace_back(Callback{fn, x86b_arg(t, 1)});
        logger = next;
    }
    SDL_LogSetOutputFunction(next ? logCallback : priorLogger, next ? next : priorLogData);
    return 0;
}

} // namespace

void detachCallbacks() {
    if (filter) SDL_SetEventFilter(nullptr, nullptr);
    if (logger) SDL_LogSetOutputFunction(priorLogger, priorLogData);
    for (auto &watch : eventWatches)
        if (!watch.removed) SDL_DelEventWatch(eventCallback, &watch);
    for (auto &watch : hintWatches)
        if (!watch.removed) SDL_DelHintCallback(watch.name, hintCallback, &watch);
    filter = logger = nullptr;
    eventWatches.clear();
    hintWatches.clear();
    filters.clear();
    loggers.clear();
    for (auto &frame : idleFrames) frame.reset();
}

Entry eventEntries[] = {
    {"SDL_PollEvent", takeEvent<poll>},
    {"SDL_WaitEventTimeout", takeEvent<SDL_WaitEventTimeout>},
    {"SDL_PumpEvents", pumpEvents},
    {"SDL_PushEvent", pushEvent},
    {"SDL_RegisterEvents", registerEvents},
    {"SDL_AddEventWatch", addWatch},
    {"SDL_DelEventWatch", delWatch},
    {"SDL_SetEventFilter", setEventFilter},
    {"SDL_GetEventFilter", getCallback<&filter>},
    {"SDL_AddHintCallback", addHintCallback},
    {"SDL_DelHintCallback", delHintCallback},
    {"SDL_LogSetOutputFunction", setLogCallback},
    {"SDL_LogGetOutputFunction", getCallback<&logger>},
    {}
};
} // namespace x86b_platform
