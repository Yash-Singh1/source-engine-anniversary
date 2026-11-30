// SDL2 has no producer API for native drag and drop in sdl2-compat.
// Use the underlying SDL3 queue to inject the event a video driver emits.
#include <SDL3/SDL_events.h>
#include <cstdlib>
#include <dlfcn.h>

bool pushNativeDrop() {
    const auto library = dlopen(std::getenv("X86B_TEST_SDL3"), RTLD_LOCAL | RTLD_FIRST | RTLD_LAZY);
    if (!library) return false;
    const auto push = reinterpret_cast<decltype(&SDL_PushEvent)>(dlsym(library, "SDL_PushEvent"));
    SDL_Event event{};
    event.type = SDL_EVENT_DROP_FILE;
    event.drop.data = "event.txt";
    const bool result = push && push(&event);
    dlclose(library);
    return result;
}
