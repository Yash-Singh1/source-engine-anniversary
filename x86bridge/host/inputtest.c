// Input test library for unattended runs (run_native.py with X86B_EXTRA_INSERT=<this>).
//
// It keeps every cursor change inside the game process: the engine's SDL calls that would
// move, hide, grab or capture the real cursor (SDL_WarpMouseInWindow, SDL_SetRelativeMouseMode,
// SDL_SetWindowGrab, SDL_ShowCursor, SDL_RaiseWindow) and the CoreGraphics cursor calls under
// them are interposed: they only record the state they asked for. SDL_GetMouseState returns a
// virtual cursor that warps and injected motion move.
//
// It injects input as SDL events on the engine's main thread, one step per event pump, when
// the console prints a command (it reads the engine's spew output). A cfg drives it with
// echo, one token per command (commas or underscores separate the words, so echo prints it
// in one piece):
//
//   echo MTCMD=move,<dx>,<dy>,<frames>   motion events (xrel/yrel) for that many frames
//   echo MTCMD=pos,<x>,<y>               virtual cursor to window point x,y (one motion event)
//   echo MTCMD=button,<1-5>,<1|0>        button down/up at the virtual cursor (SDL numbering)
//   echo MTCMD=wheel,<y>                 wheel event
//   echo MTCMD=key,<SDL key name>,<1|0>  key down/up (W, Escape, Left_Shift)
//   echo MTCMD=focus,<1|0>               window focus gained/lost (SDL window events only)
//   echo MTCMD=state                     print what the engine asked of the cursor
//
// Everything it does is logged to stderr with the prefix "inputtest:".
#include <ApplicationServices/ApplicationServices.h>
#include <SDL2/SDL.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <unistd.h>

#define INTERPOSE(r, o) __attribute__((used)) static struct { const void *a, *b; } _i_##o \
    __attribute__((section("__DATA,__interpose"))) = { (const void *)r, (const void *)o };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static SDL_Window *window;
static int cursorX = -1, cursorY = -1;
static int shown = 1, relative = 0, grabbed = 0, warps = 0, raises = 0;
static Uint32 buttons;

#define MAXCMD 256
static char commands[MAXCMD][128];
static int head, tail;
static int moveDx, moveDy, moveFrames;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("inputtest: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static SDL_Window *gameWindow(void) {
    if (!window)
        for (Uint32 id = 1; id < 16 && !window; ++id) window = SDL_GetWindowFromID(id);
    return window;
}

static void windowSize(int *w, int *h) {
    *w = *h = 0;
    if (gameWindow()) SDL_GetWindowSize(window, w, h);
}

static void centerIfUnset(void) {
    if (cursorX >= 0) return;
    int w, h;
    windowSize(&w, &h);
    cursorX = w / 2;
    cursorY = h / 2;
}

// Interposed SDL calls: record only.
static int my_SDL_SetRelativeMouseMode(SDL_bool on) {
    pthread_mutex_lock(&lock);
    if (relative != !!on) say("SDL_SetRelativeMouseMode(%d)", on);
    relative = !!on;
    pthread_mutex_unlock(&lock);
    return 0;
}
static void my_SDL_SetWindowGrab(SDL_Window *w, SDL_bool on) {
    pthread_mutex_lock(&lock);
    if (w) window = w;
    if (grabbed != !!on) say("SDL_SetWindowGrab(%d)", on);
    grabbed = !!on;
    pthread_mutex_unlock(&lock);
}
static int my_SDL_ShowCursor(int toggle) {
    pthread_mutex_lock(&lock);
    int was = shown;
    if (toggle >= 0) {
        if (shown != !!toggle) say("SDL_ShowCursor(%d)", toggle);
        shown = !!toggle;
    }
    pthread_mutex_unlock(&lock);
    return was;
}
static void my_SDL_WarpMouseInWindow(SDL_Window *w, int x, int y) {
    pthread_mutex_lock(&lock);
    if (w) window = w;
    cursorX = x;
    cursorY = y;
    if (warps++ < 20 || warps % 1000 == 0) say("SDL_WarpMouseInWindow(%d, %d) #%d", x, y, warps);
    pthread_mutex_unlock(&lock);
}
static void my_SDL_RaiseWindow(SDL_Window *w) {
    (void)w;
    if (raises++ < 5) say("SDL_RaiseWindow ignored");
}
static Uint32 my_SDL_GetMouseState(int *x, int *y) {
    pthread_mutex_lock(&lock);
    centerIfUnset();
    if (x) *x = cursorX;
    if (y) *y = cursorY;
    Uint32 b = buttons;
    pthread_mutex_unlock(&lock);
    return b;
}
INTERPOSE(my_SDL_SetRelativeMouseMode, SDL_SetRelativeMouseMode)
INTERPOSE(my_SDL_SetWindowGrab, SDL_SetWindowGrab)
INTERPOSE(my_SDL_ShowCursor, SDL_ShowCursor)
INTERPOSE(my_SDL_WarpMouseInWindow, SDL_WarpMouseInWindow)
INTERPOSE(my_SDL_RaiseWindow, SDL_RaiseWindow)
INTERPOSE(my_SDL_GetMouseState, SDL_GetMouseState)

// CoreGraphics underneath, in case anything reaches it directly.
static CGError my_CGWarpMouseCursorPosition(CGPoint p) { say("CGWarpMouseCursorPosition(%g, %g) ignored", p.x, p.y); return kCGErrorSuccess; }
static CGError my_CGAssociateMouseAndMouseCursorPosition(boolean_t c) { say("CGAssociateMouseAndMouseCursorPosition(%d) ignored", c); return kCGErrorSuccess; }
static CGError my_CGDisplayHideCursor(CGDirectDisplayID d) { (void)d; say("CGDisplayHideCursor ignored"); return kCGErrorSuccess; }
static CGError my_CGDisplayShowCursor(CGDirectDisplayID d) { (void)d; say("CGDisplayShowCursor ignored"); return kCGErrorSuccess; }
static CGError my_CGDisplayMoveCursorToPoint(CGDirectDisplayID d, CGPoint p) { (void)d; say("CGDisplayMoveCursorToPoint(%g, %g) ignored", p.x, p.y); return kCGErrorSuccess; }
INTERPOSE(my_CGWarpMouseCursorPosition, CGWarpMouseCursorPosition)
INTERPOSE(my_CGAssociateMouseAndMouseCursorPosition, CGAssociateMouseAndMouseCursorPosition)
INTERPOSE(my_CGDisplayHideCursor, CGDisplayHideCursor)
INTERPOSE(my_CGDisplayShowCursor, CGDisplayShowCursor)
INTERPOSE(my_CGDisplayMoveCursorToPoint, CGDisplayMoveCursorToPoint)

static Uint32 windowId(void) { return gameWindow() ? SDL_GetWindowID(window) : 0; }

static void pushMotion(int dx, int dy) {
    int w, h;
    windowSize(&w, &h);
    centerIfUnset();
    cursorX += dx;
    cursorY += dy;
    if (w > 0) cursorX = cursorX < 0 ? 0 : cursorX >= w ? w - 1 : cursorX;
    if (h > 0) cursorY = cursorY < 0 ? 0 : cursorY >= h ? h - 1 : cursorY;
    SDL_Event e = {0};
    e.motion.type = SDL_MOUSEMOTION;
    e.motion.timestamp = SDL_GetTicks();
    e.motion.windowID = windowId();
    e.motion.state = buttons;
    e.motion.x = cursorX;
    e.motion.y = cursorY;
    e.motion.xrel = dx;
    e.motion.yrel = dy;
    SDL_PushEvent(&e);
}

static void run(const char *line) {
    char verb[32] = "", name[64] = "";
    int a = 0, b = 0, c = 0;
    if (sscanf(line, "%31s", verb) != 1) return;
    const char *rest = line + strlen(verb);
    if (!strcmp(verb, "move") && sscanf(rest, "%d %d %d", &a, &b, &c) == 3) {
        moveDx = a; moveDy = b; moveFrames = c;
        say("move %d %d for %d frames", a, b, c);
    } else if (!strcmp(verb, "pos") && sscanf(rest, "%d %d", &a, &b) == 2) {
        centerIfUnset();
        pushMotion(a - cursorX, b - cursorY);
        say("pos %d %d", cursorX, cursorY);
    } else if (!strcmp(verb, "button") && sscanf(rest, "%d %d", &a, &b) == 2) {
        centerIfUnset();
        SDL_Event e = {0};
        e.button.type = b ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
        e.button.timestamp = SDL_GetTicks();
        e.button.windowID = windowId();
        e.button.button = a;
        e.button.state = b ? SDL_PRESSED : SDL_RELEASED;
        e.button.clicks = 1;
        e.button.x = cursorX;
        e.button.y = cursorY;
        if (b) buttons |= SDL_BUTTON(a); else buttons &= ~SDL_BUTTON(a);
        SDL_PushEvent(&e);
        say("button %d %s at %d,%d", a, b ? "down" : "up", cursorX, cursorY);
    } else if (!strcmp(verb, "wheel") && sscanf(rest, "%d", &a) == 1) {
        SDL_Event e = {0};
        e.wheel.type = SDL_MOUSEWHEEL;
        e.wheel.timestamp = SDL_GetTicks();
        e.wheel.windowID = windowId();
        e.wheel.y = a;
        e.wheel.preciseY = (float)a;
        e.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
        SDL_PushEvent(&e);
        say("wheel %d", a);
    } else if (!strcmp(verb, "key")) {
        // Key names may have spaces: the state is the last word.
        const char *last = strrchr(rest, ' ');
        while (*rest == ' ') ++rest;
        if (!last || last <= rest) return;
        size_t n = (size_t)(last - rest);
        if (n >= sizeof(name)) n = sizeof(name) - 1;
        memcpy(name, rest, n);
        name[n] = 0;
        b = atoi(last + 1);
        SDL_Keycode key = SDL_GetKeyFromName(name);
        if (key == SDLK_UNKNOWN) { say("unknown key \"%s\"", name); return; }
        SDL_Event e = {0};
        e.key.type = b ? SDL_KEYDOWN : SDL_KEYUP;
        e.key.timestamp = SDL_GetTicks();
        e.key.windowID = windowId();
        e.key.state = b ? SDL_PRESSED : SDL_RELEASED;
        e.key.keysym.sym = key;
        e.key.keysym.scancode = SDL_GetScancodeFromKey(key);
        SDL_PushEvent(&e);
        say("key \"%s\" %s", name, b ? "down" : "up");
    } else if (!strcmp(verb, "focus") && sscanf(rest, "%d", &a) == 1) {
        SDL_Event e = {0};
        e.window.type = SDL_WINDOWEVENT;
        e.window.timestamp = SDL_GetTicks();
        e.window.windowID = windowId();
        e.window.event = a ? SDL_WINDOWEVENT_FOCUS_GAINED : SDL_WINDOWEVENT_FOCUS_LOST;
        SDL_PushEvent(&e);
        say("focus %s", a ? "gained" : "lost");
    } else if (!strcmp(verb, "state")) {
        say("state: cursor shown %d relative %d grabbed %d warps %d at %d,%d", shown, relative, grabbed,
            warps, cursorX, cursorY);
    } else {
        say("bad command \"%s\"", line);
    }
}

// The engine's event pump: inject on the first poll of each pump (once a frame).
static int pumpDone = 1;
static void hookSpew(void);
static int my_SDL_PollEvent(SDL_Event *event) {
    if (pumpDone) {
        hookSpew();
        pthread_mutex_lock(&lock);
        // A move runs one step a frame; other commands wait until it is done.
        if (moveFrames > 0) {
            pushMotion(moveDx, moveDy);
            if (--moveFrames == 0) say("move done");
        } else {
            while (head != tail && moveFrames == 0) {
                char line[128];
                memcpy(line, commands[head], sizeof(line));
                head = (head + 1) % MAXCMD;
                run(line);
            }
        }
        pthread_mutex_unlock(&lock);
    }
    int r = SDL_PollEvent(event);
    pumpDone = !r;
    if (r) {
        static int seen;
        if (event->type == SDL_MOUSEMOTION && seen++ < 3)
            say("engine got motion %d,%d rel %d,%d", event->motion.x, event->motion.y, event->motion.xrel, event->motion.yrel);
        else if (event->type == SDL_MOUSEWHEEL && !event->wheel.y && event->wheel.preciseY) {
            // sdl2-compat keeps only preciseY of a pushed SDL2 wheel event; real ones have y.
            event->wheel.y = (Sint32)event->wheel.preciseY;
            say("engine got wheel %d", event->wheel.y);
        }
        else if (event->type == SDL_WINDOWEVENT && (event->window.event == SDL_WINDOWEVENT_FOCUS_GAINED ||
                                                    event->window.event == SDL_WINDOWEVENT_FOCUS_LOST))
            say("engine got focus %s", event->window.event == SDL_WINDOWEVENT_FOCUS_GAINED ? "gained" : "lost");
    }
    return r;
}
INTERPOSE(my_SDL_PollEvent, SDL_PollEvent)

// Commands come from the engine's console output: a tier0 spew function, chained in front
// of the engine's, queues the command after each "MTCMD=" as the line is printed, so the
// cfg's waits line up with the injected input.
typedef int (*SpewFn)(int type, const char *msg);
static SpewFn previousSpew;
static const char *(*spewGroup)(void);
static __thread int inSpew;

static int spew(int type, const char *msg) {
    if (inSpew) return 1; // SPEW_CONTINUE
    ++inSpew;
    const char *group = spewGroup ? spewGroup() : NULL;
    if (msg && strstr(msg, "MTCMD=") && getenv("X86B_INPUTTEST_DEBUG"))
        say("spew type %d group %s: %.60s", type, group ? group : "(none)", msg);
    // Messages only: warnings quote commands back ("Command too long").
    for (const char *cmd = msg && type == 0 ? strstr(msg, "MTCMD=") : NULL; cmd;
         cmd = strstr(cmd, "MTCMD=")) {
        cmd += 6;
        pthread_mutex_lock(&lock);
        if ((tail + 1) % MAXCMD != head) {
            char *out = commands[tail];
            snprintf(out, sizeof(commands[tail]), "%.*s", (int)strcspn(cmd, " \t\r\n"), cmd);
            for (char *c = out; *c; ++c)
                if (*c == ',' || *c == '_') *c = ' ';
            tail = (tail + 1) % MAXCMD;
        }
        pthread_mutex_unlock(&lock);
    }
    int r = previousSpew ? previousSpew(type, msg) : 1;
    --inSpew;
    return r;
}

// The engine installs its own spew function during start-up, and may install another later
// (after the first event pumps): at every event pump, wrap whatever function is in place if it
// is not ours. Functions the engine installs only for the length of a call are never in place
// between frames.
static void hookSpew(void) {
    static int unavailable;
    static SpewFn (*get)(void);
    static void (*set)(SpewFn);
    static void *initial;
    if (unavailable) return;
    if (!get) {
        get = (SpewFn (*)(void))dlsym(RTLD_DEFAULT, "GetSpewOutputFunc");
        set = (void (*)(SpewFn))dlsym(RTLD_DEFAULT, "SpewOutputFunc");
        initial = dlsym(RTLD_DEFAULT, "DefaultSpewFunc");
        spewGroup = (const char *(*)(void))dlsym(RTLD_DEFAULT, "GetSpewOutputGroup");
        if (!get || !set) { unavailable = 1; say("no tier0 spew functions: no commands"); return; }
    }
    // The material system swaps in a buffering spew function for a draw call on its own thread;
    // wrap only a function that has stayed in place for STABLE_PUMPS pumps.
    enum { STABLE_PUMPS = 60 };
    static SpewFn candidate;
    static int stable;
    SpewFn current = get();
    if (!current || current == spew || (void *)current == initial) { candidate = NULL; return; }
    if (current != candidate) { candidate = current; stable = 0; return; }
    if (++stable < STABLE_PUMPS) return;
    candidate = NULL;
    say(previousSpew ? "the engine replaced the spew function: reading commands again"
                     : "reading commands from the console");
    previousSpew = current;
    set(spew);
}
