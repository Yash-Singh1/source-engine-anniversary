#pragma once
#define SDL_MAIN_HANDLED
#include <SDL.h>

#include "x86bridge_platform.h"
#include <bit>
#include <cstdint>
#include <cstring>
#include <pthread.h>
#include <type_traits>

namespace x86b_platform {

struct GuestBlock {
    x86b_gptr address = 0;
    size_t size = 0;
    explicit GuestBlock(size_t bytes = 0);
    ~GuestBlock();
    GuestBlock(const GuestBlock &) = delete;
    GuestBlock &operator=(const GuestBlock &) = delete;
    void *data() const { return x86b_host(address); }
};

// Set by x86b_platform_set_background.
bool backgroundMode();

x86b_gptr stableString(const char *text);
x86b_gptr ownedString(const char *text, size_t length);
void freeOwned(x86b_gptr address);
void clearGuestStorage();

template<class T> constexpr char handleKind = 0;
template<> inline constexpr char handleKind<SDL_Window *> = 'w';
template<> inline constexpr char handleKind<SDL_Cursor *> = 'c';
template<> inline constexpr char handleKind<SDL_GameController *> = 'g';
template<> inline constexpr char handleKind<SDL_Joystick *> = 'j';
template<> inline constexpr char handleKind<SDL_Haptic *> = 'h';
template<> inline constexpr char handleKind<SDL_RWops *> = 'r';
template<> inline constexpr char handleKind<SDL_Surface *> = 's';

x86b_gptr saveHandle(char kind, const void *handle);
void *getHandle(char kind, x86b_gptr token);
void forgetHandle(char kind, x86b_gptr token);
void clearHandles(const char *kinds);

template<class T> T pointerArg(uint32_t word) {
    if constexpr (handleKind<T>)
        return static_cast<T>(getHandle(handleKind<T>, word));
    else
        return static_cast<T>(x86b_host(word));
}

template<class T> constexpr unsigned words = sizeof(T) == 8 && std::is_arithmetic_v<T> &&
    !std::is_same_v<T, intptr_t> && !std::is_same_v<T, uintptr_t> ? 2 : 1;

template<class T> T arg(x86b_thread *t, unsigned index) {
    uint32_t low = x86b_arg(t, index);
    if constexpr (std::is_pointer_v<T>)
        return pointerArg<T>(low);
    else if constexpr (std::is_same_v<T, float>)
        return std::bit_cast<float>(low);
    else if constexpr (words<T> == 2) {
        uint64_t wide = low | (uint64_t(x86b_arg(t, index + 1)) << 32);
        return std::bit_cast<T>(wide);
    } else if constexpr (std::is_signed_v<T>)
        return static_cast<T>(int32_t(low));
    else
        return static_cast<T>(low);
}

inline void result(x86b_thread *t, uint32_t word) { x86b_set_reg(t, X86B_EAX, word); }

template<class R> void scalarResult(x86b_thread *t, R value) {
    if constexpr (std::is_floating_point_v<R>)
        x86b_set_st0(t, value);
    else {
        result(t, uint32_t(value));
        if constexpr (words<R> == 2)
            x86b_set_reg(t, X86B_EDX, uint64_t(value) >> 32);
    }
}

inline x86b_value callback(x86b_gptr fn, const uint32_t *args, uint32_t count,
                           x86b_ret ret = X86B_RET_NONE) {
    const x86b_call_desc call{X86B_CDECL, ret, 0, 0, 0, args, count};
    return x86b_call(fn, &call);
}

struct Entry {
    const char *name;
    x86b_host_fn call;
    x86b_gptr guest = 0;
};

x86b_gptr glProc(const char *name);
x86b_gptr glCreate(SDL_Window *window);
int glMakeCurrent(SDL_Window *window, x86b_gptr context);
void glDelete(x86b_gptr context);
bool glOffscreen();
void glRecordAttribute(SDL_GLattr attr, int value);
void glShutdown();

extern Entry eventEntries[];
extern Entry audioEntries[];
void detachCallbacks();
void closeAudioDevices();
void clearAudioDevices();
} // namespace x86b_platform
