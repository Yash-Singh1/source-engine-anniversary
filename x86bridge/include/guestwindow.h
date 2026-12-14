// The 4 GiB guest window as the bridge's engine-side code sees it: guest address g is host
// address base + g. libx86bridge_host reserves the window when the first mod DLL loads and
// owns an arena in it for the bridge's window copies of engine records (host/guestwindow.cpp).
#pragma once

#include <stddef.h>
#include <stdint.h>

#define GUESTWINDOW_API extern "C" __attribute__((visibility("default")))

// Host address of guest address 0; set before the first window allocation returns.
GUESTWINDOW_API uint8_t *g_pGuestWindowBase;

// Reserve the window if needed and return its base, or NULL if it cannot be reserved.
GUESTWINDOW_API uint8_t *GuestWindow_Base();

// Arena allocations: 16-byte aligned, zero filled. Free and Realloc accept NULL.
GUESTWINDOW_API void *GuestWindow_Alloc(size_t size);
GUESTWINDOW_API void *GuestWindow_Realloc(void *mem, size_t size);
GUESTWINDOW_API void GuestWindow_Free(void *mem);
GUESTWINDOW_API size_t GuestWindow_Size(const void *mem);

// A window copy of a string that lives as long as the process. Equal strings share one
// copy; a string already in the window is returned unchanged.
GUESTWINDOW_API const char *GuestWindow_String(const char *s);

// The arena: kArenaSize bytes of committed window memory the guest's allocator reserved for
// it, below 2 GiB because mod code may treat addresses as signed. Set once before the
// first arena allocation.
GUESTWINDOW_API size_t GuestWindow_ArenaSize(void);
GUESTWINDOW_API void GuestWindow_SetArena(uint32_t start);

// The heap the mod allocates from (its g_pMemAlloc), for converters that grow or free
// containers the mod owns (utl_i386.h). Guest addresses; 0 until the PE loader runs.
GUESTWINDOW_API uint32_t GuestHeap_Alloc(size_t size);
GUESTWINDOW_API uint32_t GuestHeap_Realloc(uint32_t guest, size_t size);
GUESTWINDOW_API void GuestHeap_Free(uint32_t guest);

inline bool GuestWindow_Contains(const void *p) {
    return g_pGuestWindowBase && (uintptr_t)p - (uintptr_t)g_pGuestWindowBase < ((uint64_t)1 << 32);
}

inline uint32_t GuestWindow_ToGuest(const void *p) {
    return p ? (uint32_t)((uintptr_t)p - (uintptr_t)g_pGuestWindowBase) : 0;
}

inline void *GuestWindow_ToHost(uint32_t g) { return g ? g_pGuestWindowBase + g : nullptr; }
