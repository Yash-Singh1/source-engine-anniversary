int _fltused;
typedef unsigned char U8;
typedef unsigned short U16;
typedef unsigned U32;
typedef unsigned long long U64;

typedef struct AudioSpec {
    int freq;
    U16 format;
    U8 channels, silence;
    U16 samples, padding;
    U32 size;
    void (*callback)(void *, U8 *, int);
    void *userdata;
} AudioSpec;

typedef union Event {
    U32 type;
    struct { U32 type, time, window; int code; void *data1, *data2; } user;
    struct { U32 type, time; char *file; U32 window; } drop;
    struct { U32 type, time, window; char text[32]; } text;
    char padding[56];
} Event;

typedef struct { U32 format; int w, h, refresh; void *driverdata; } DisplayMode;
typedef struct { U8 data[16]; } JoystickGUID;
_Static_assert(sizeof(AudioSpec) == 24 && sizeof(Event) == 56 && sizeof(DisplayMode) == 20, "SDL2 PE32 layout");

#define SDL_IMPORT(ret, name, args) __declspec(dllimport) ret __cdecl name args;
SDL_IMPORT(int, SDL_Init, (U32))
SDL_IMPORT(void, SDL_Quit, (void))
SDL_IMPORT(void *, SDL_CreateWindow, (const char *, int, int, int, int, U32))
SDL_IMPORT(void, SDL_DestroyWindow, (void *))
SDL_IMPORT(int, SDL_GL_SetAttribute, (int, int))
SDL_IMPORT(void *, SDL_GL_CreateContext, (void *))
SDL_IMPORT(void, SDL_GL_DeleteContext, (void *))
SDL_IMPORT(void *, SDL_GL_GetProcAddress, (const char *))
SDL_IMPORT(const char *, SDL_GetCurrentVideoDriver, (void))
SDL_IMPORT(const char *, SDL_GetCurrentAudioDriver, (void))
SDL_IMPORT(int, SDL_GetDesktopDisplayMode, (int, DisplayMode *))
SDL_IMPORT(JoystickGUID, SDL_JoystickGetDeviceGUID, (int))
SDL_IMPORT(void, SDL_JoystickGetGUIDString, (JoystickGUID, char *, int))
SDL_IMPORT(U32, SDL_RegisterEvents, (int))
SDL_IMPORT(int, SDL_PushEvent, (Event *))
SDL_IMPORT(int, SDL_PollEvent, (Event *))
SDL_IMPORT(int, SDL_WaitEventTimeout, (Event *, int))
SDL_IMPORT(void, SDL_AddEventWatch, (int (*)(void *, Event *), void *))
SDL_IMPORT(void, SDL_DelEventWatch, (int (*)(void *, Event *), void *))
SDL_IMPORT(void, SDL_SetEventFilter, (int (*)(void *, Event *), void *))
SDL_IMPORT(void, SDL_AddHintCallback, (const char *, void (*)(void *, const char *, const char *, const char *), void *))
SDL_IMPORT(void, SDL_DelHintCallback, (const char *, void (*)(void *, const char *, const char *, const char *), void *))
SDL_IMPORT(int, SDL_SetHint, (const char *, const char *))
SDL_IMPORT(void, SDL_LogSetOutputFunction, (void (*)(void *, int, int, const char *), void *))
SDL_IMPORT(void, SDL_free, (void *))
SDL_IMPORT(void *, SDL_memset, (void *, int, U32))
SDL_IMPORT(U32, SDL_OpenAudioDevice, (const char *, int, const AudioSpec *, AudioSpec *, int))
SDL_IMPORT(void, SDL_CloseAudioDevice, (U32))
SDL_IMPORT(int, SDL_AudioDeviceConnected, (U32))
SDL_IMPORT(void, SDL_PauseAudioDevice, (U32, int))
SDL_IMPORT(void, SDL_Delay, (U32))
SDL_IMPORT(U64, SDL_GetPerformanceCounter, (void))
#undef SDL_IMPORT

#define EXPORT __declspec(dllexport)
#define GL(name, ret, args) ret (__stdcall *name) args = (void *)SDL_GL_GetProcAddress(#name); if (!name) return __LINE__
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)

static int equal(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

enum {
    COLOR_BUFFER_BIT = 0x4000, TEXTURE_2D = 0x0de1, RGBA = 0x1908, RGBA8 = 0x8058,
    UBYTE = 0x1401, FLOAT = 0x1406, TEX_MIN = 0x2801, TEX_MAG = 0x2800, NEAREST = 0x2600,
    FB = 0x8d40, COLOR_ATTACHMENT = 0x8ce0, FB_COMPLETE = 0x8cd5, ARRAY_BUFFER = 0x8892,
    STREAM_DRAW = 0x88e0, READ_ONLY = 0x88b8, WRITE_ONLY = 0x88b9,
    MAP_WRITE = 2, INVALIDATE_RANGE = 4, FLUSH_EXPLICIT = 0x10, UNSYNCHRONIZED = 0x20,
    TRIANGLE_STRIP = 5, VERTEX_ARRAY = 0x8074, TEXTURE_COORD_ARRAY = 0x8078,
    VERSION = 0x1f02, VERTEX_SHADER = 0x8b31, COMPILE_STATUS = 0x8b81
};

static unsigned (__stdcall *benchGL)(void);

EXPORT int platform_graphics(void) {
    CHECK(SDL_Init(0x20) == 0);
    CHECK(equal(SDL_GetCurrentVideoDriver(), "offscreen"));
    DisplayMode display;
    CHECK(SDL_GetDesktopDisplayMode(0, &display) == 0 && display.w > 0 && display.h > 0);
    void *window = SDL_CreateWindow("offscreen fixture", 0, 0, 8, 8, 0x0a);
    CHECK(window);
    void *context = SDL_GL_CreateContext(window);
    CHECK(context);

    GL(glGetError, U32, (void));
    GL(glGetString, const char *, (U32));
    GL(glViewport, void, (int, int, int, int));
    GL(glClearColor, void, (float, float, float, float));
    GL(glClearDepth, void, (double));
    GL(glClear, void, (U32));
    GL(glGenTextures, void, (int, U32 *));
    GL(glBindTexture, void, (U32, U32));
    GL(glTexParameteri, void, (U32, U32, int));
    GL(glTexImage2D, void, (U32, int, int, int, int, int, U32, U32, const void *));
    GL(glGenFramebuffersEXT, void, (int, U32 *));
    GL(glBindFramebufferEXT, void, (U32, U32));
    GL(glCheckFramebufferStatusEXT, U32, (U32));
    GL(glFramebufferTexture2DEXT, void, (U32, U32, U32, U32, int));
    GL(glGenBuffersARB, void, (int, U32 *));
    GL(glBindBufferARB, void, (U32, U32));
    GL(glBufferDataARB, void, (U32, int, const void *, U32));
    GL(glMapBufferARB, void *, (U32, U32));
    GL(glUnmapBuffer, U8, (U32));
    GL(glEnable, void, (U32));
    GL(glEnableClientState, void, (U32));
    GL(glVertexPointer, void, (int, U32, int, const void *));
    GL(glTexCoordPointer, void, (int, U32, int, const void *));
    GL(glDrawArrays, void, (U32, int, int));
    GL(glReadPixels, void, (int, int, int, int, U32, U32, void *));
    GL(glCreateShaderObjectARB, U32, (U32));
    GL(glShaderSourceARB, void, (U32, int, const char **, const int *));
    GL(glCompileShaderARB, void, (U32));
    GL(glGetObjectParameterivARB, void, (U32, U32, int *));
    GL(glDeleteObjectARB, void, (U32));

    const char *version = glGetString(VERSION);
    CHECK(version && version[0] >= '2' && version == glGetString(VERSION));
    CHECK(!SDL_GL_GetProcAddress("glBufferStorage"));
    CHECK(glGetError() == 0);
    U32 shader = glCreateShaderObjectARB(VERTEX_SHADER);
    CHECK(shader);
    const char *source[] = {"#version 120\n", "void main() { gl_Position = gl_Vertex; }"};
    glShaderSourceARB(shader, 2, source, 0);
    glCompileShaderARB(shader);
    int compiled = 0;
    glGetObjectParameterivARB(shader, COMPILE_STATUS, &compiled);
    CHECK(compiled);
    glDeleteObjectARB(shader);

    U32 framebuffer, textures[2], buffer;
    glGenTextures(2, textures);
    glBindTexture(TEXTURE_2D, textures[0]);
    glTexImage2D(TEXTURE_2D, 0, RGBA8, 8, 8, 0, RGBA, UBYTE, 0);
    glGenFramebuffersEXT(1, &framebuffer);
    glBindFramebufferEXT(FB, framebuffer);
    glFramebufferTexture2DEXT(FB, COLOR_ATTACHMENT, TEXTURE_2D, textures[0], 0);
    CHECK(glCheckFramebufferStatusEXT(FB) == FB_COMPLETE);

    const U8 green[4] = {0, 255, 0, 255};
    glBindTexture(TEXTURE_2D, textures[1]);
    glTexParameteri(TEXTURE_2D, TEX_MIN, NEAREST);
    glTexParameteri(TEXTURE_2D, TEX_MAG, NEAREST);
    glTexImage2D(TEXTURE_2D, 0, RGBA8, 1, 1, 0, RGBA, UBYTE, green);
    glGenBuffersARB(1, &buffer);
    glBindBufferARB(ARRAY_BUFFER, buffer);
    const float vertices[] = {-1, -1, 0, 0,  1, -1, 1, 0,  -1, 1, 0, 1,  1, 1, 1, 1};
    glBufferDataARB(ARRAY_BUFFER, sizeof(vertices), 0, STREAM_DRAW);
    float *mapped = glMapBufferARB(ARRAY_BUFFER, WRITE_ONLY);
    CHECK(mapped);
    for (unsigned i = 0; i < sizeof(vertices) / sizeof(*vertices); ++i) mapped[i] = vertices[i];
    CHECK(glUnmapBuffer(ARRAY_BUFFER));
    mapped = glMapBufferARB(ARRAY_BUFFER, READ_ONLY);
    CHECK(mapped && mapped[0] == -1 && mapped[14] == 1);
    CHECK(glUnmapBuffer(ARRAY_BUFFER));

    glViewport(0, 0, 8, 8);
    glClearDepth(1.0);
    glClearColor(1, 0, 0, 1);
    glClear(COLOR_BUFFER_BIT);
    glEnable(TEXTURE_2D);
    glEnableClientState(VERTEX_ARRAY);
    glEnableClientState(TEXTURE_COORD_ARRAY);
    glVertexPointer(2, FLOAT, 4 * sizeof(float), 0);
    glTexCoordPointer(2, FLOAT, 4 * sizeof(float), (const void *)(2 * sizeof(float)));
    glDrawArrays(TRIANGLE_STRIP, 0, 4);
    U8 pixel[4];
    glReadPixels(4, 4, 1, 1, RGBA, UBYTE, pixel);
    CHECK(pixel[0] == 0 && pixel[1] == 255 && pixel[2] == 0 && pixel[3] == 255);
    CHECK(glGetError() == 0);

    enum { PIXEL_PACK_BUFFER = 0x88eb, BUFFER_MAP_POINTER = 0x88bd };
    GL(glGetBufferPointerv, void, (U32, U32, void **));
    U32 packBuffer;
    glGenBuffersARB(1, &packBuffer);
    glBindBufferARB(PIXEL_PACK_BUFFER, packBuffer);
    glBufferDataARB(PIXEL_PACK_BUFFER, 8, 0, STREAM_DRAW);
    glReadPixels(4, 4, 1, 1, RGBA, UBYTE, (void *)4);
    const U8 *packed = glMapBufferARB(PIXEL_PACK_BUFFER, READ_ONLY);
    CHECK(packed && packed[4] == 0 && packed[5] == 255 && packed[6] == 0 && packed[7] == 255);
    struct { void *pointer; U32 sentinel; } query = {0, 0x11223344};
    glGetBufferPointerv(PIXEL_PACK_BUFFER, BUFFER_MAP_POINTER, &query.pointer);
    CHECK(query.pointer == packed && query.sentinel == 0x11223344);
    CHECK(glUnmapBuffer(PIXEL_PACK_BUFFER));
    glBindBufferARB(PIXEL_PACK_BUFFER, 0);

    GL(glBufferParameteriAPPLE, void, (U32, U32, int));
    GL(glFlushMappedBufferRangeAPPLE, void, (U32, int, int));
    enum { SERIALIZED_MODIFY_APPLE = 0x8a12, FLUSHING_UNMAP_APPLE = 0x8a13 };
    glBufferParameteriAPPLE(ARRAY_BUFFER, SERIALIZED_MODIFY_APPLE, 0);
    glBufferParameteriAPPLE(ARRAY_BUFFER, FLUSHING_UNMAP_APPLE, 0);
    mapped = glMapBufferARB(ARRAY_BUFFER, WRITE_ONLY);
    CHECK(mapped);
    mapped[1] = -2;
    glFlushMappedBufferRangeAPPLE(ARRAY_BUFFER, 4, 4);
    CHECK(glUnmapBuffer(ARRAY_BUFFER));
    glBufferParameteriAPPLE(ARRAY_BUFFER, SERIALIZED_MODIFY_APPLE, 1);
    glBufferParameteriAPPLE(ARRAY_BUFFER, FLUSHING_UNMAP_APPLE, 1);
    mapped = glMapBufferARB(ARRAY_BUFFER, READ_ONLY);
    CHECK(mapped && mapped[0] == -1 && mapped[1] == -2 && mapped[2] == 0);
    CHECK(glUnmapBuffer(ARRAY_BUFFER));

    GL(glFenceSync, void *, (U32, U32));
    GL(glClientWaitSync, U32, (void *, U32, U64));
    GL(glDeleteSync, void, (void *));
    void *sync = glFenceSync(0x9117, 0); // GL_SYNC_GPU_COMMANDS_COMPLETE
    CHECK(sync);
    U32 wait = glClientWaitSync(sync, 1, 1000000000ULL);
    CHECK(wait == 0x911a || wait == 0x911c); // ALREADY_SIGNALED or CONDITION_SATISFIED
    glDeleteSync(sync);
    CHECK(glGetError() == 0);
    benchGL = glGetError;
    return 0;
}

EXPORT int platform_map_range(void) {
    CHECK(SDL_GL_SetAttribute(21, 1) == 0); // SDL_GL_CONTEXT_PROFILE_MASK, CORE
    CHECK(SDL_GL_SetAttribute(17, 4) == 0); // SDL_GL_CONTEXT_MAJOR_VERSION
    CHECK(SDL_GL_SetAttribute(18, 1) == 0); // SDL_GL_CONTEXT_MINOR_VERSION
    void *window = SDL_CreateWindow("core fixture", 0, 0, 8, 8, 0x0a);
    CHECK(window);
    void *context = SDL_GL_CreateContext(window);
    CHECK(context);
    GL(glGetError, U32, (void));
    GL(glGetString, const char *, (U32));
    CHECK(glGetString(VERSION)[0] == '4');
    GL(glGenBuffers, void, (int, U32 *));
    GL(glBindBuffer, void, (U32, U32));
    GL(glBufferData, void, (U32, int, const void *, U32));
    GL(glMapBuffer, void *, (U32, U32));
    GL(glUnmapBuffer, U8, (U32));
    U32 buffer;
    glGenBuffers(1, &buffer);
    glBindBuffer(ARRAY_BUFFER, buffer);
    glBufferData(ARRAY_BUFFER, 64, 0, STREAM_DRAW);

    // Check an explicit flush from a nonzero mapping offset.
    GL(glMapBufferRange, void *, (U32, int, int, U32));
    GL(glFlushMappedBufferRange, void, (U32, int, int));
    GL(glBufferSubData, void, (U32, int, int, const void *));
    U32 data[] = {11, 22, 33, 44};
    glBufferSubData(ARRAY_BUFFER, 0, sizeof(data), data);
    U32 *range = glMapBufferRange(ARRAY_BUFFER, 4, 8, MAP_WRITE | FLUSH_EXPLICIT | UNSYNCHRONIZED);
    CHECK(range);
    range[0] = 99;
    glFlushMappedBufferRange(ARRAY_BUFFER, 0, 4);
    CHECK(glUnmapBuffer(ARRAY_BUFFER));
    const U32 *read = glMapBuffer(ARRAY_BUFFER, READ_ONLY);
    CHECK(read && read[0] == 11 && read[1] == 99 && read[2] == 33 && read[3] == 44);
    CHECK(glUnmapBuffer(ARRAY_BUFFER));

    range = glMapBufferRange(ARRAY_BUFFER, 4, 8, MAP_WRITE | INVALIDATE_RANGE);
    CHECK(range);
    range[0] = 100;
    range[1] = 200;
    CHECK(glUnmapBuffer(ARRAY_BUFFER));
    read = glMapBuffer(ARRAY_BUFFER, READ_ONLY);
    CHECK(read && read[0] == 11 && read[1] == 100 && read[2] == 200 && read[3] == 44);
    CHECK(glUnmapBuffer(ARRAY_BUFFER));
    CHECK(glGetError() == 0);
    SDL_GL_DeleteContext(context);
    SDL_DestroyWindow(window);
    return 0;
}

EXPORT U32 platform_bench(U32 count) {
    U32 result = 0;
    for (U32 i = 0; i < count; ++i) result |= benchGL();
    return result;
}

static U32 audioCalls;
static U32 mainTEB;
static volatile U32 audioTEB;
static volatile int audioError;
static U32 audioUserdata = 1234;

static U32 teb(void) {
    U32 address;
    __asm__ volatile ("movl %%fs:0x18, %0" : "=r"(address));
    return address;
}

static void audioCallback(void *user, U8 *pcm, int length) {
    audioTEB = teb();
    if (user != &audioUserdata || *(U32 *)user != 1234 || length != 512 || !pcm)
        audioError = 1;
    for (int i = 0; i < length; ++i) pcm[i] = 0;
    __atomic_add_fetch(&audioCalls, 1, __ATOMIC_RELEASE);
}

EXPORT int platform_audio(void) {
    CHECK(SDL_Init(0x10) == 0);
    CHECK(equal(SDL_GetCurrentAudioDriver(), "dummy"));
    mainTEB = teb();
    AudioSpec wanted;
    CHECK(SDL_memset(&wanted, 0, sizeof(wanted)) == &wanted);
    wanted.freq = 22050;
    wanted.format = 0x8010; // AUDIO_S16LSB
    wanted.channels = 1;
    wanted.samples = 256;
    wanted.callback = audioCallback;
    wanted.userdata = &audioUserdata;
    AudioSpec got;
    const U32 device = SDL_OpenAudioDevice(0, 0, &wanted, &got, 0);
    CHECK(device && SDL_AudioDeviceConnected(device));
    CHECK(got.callback == audioCallback && got.userdata == &audioUserdata && got.size == 512);
    SDL_PauseAudioDevice(device, 0);
    for (int i = 0; i < 100 && __atomic_load_n(&audioCalls, __ATOMIC_ACQUIRE) < 3; ++i) SDL_Delay(10);
    SDL_CloseAudioDevice(device);
    CHECK(audioCalls >= 3 && !audioError && audioTEB && mainTEB != audioTEB);
    CHECK(!SDL_AudioDeviceConnected(device));
    return 0;
}

static U32 eventType;
static U32 eventData = 0x12345678;
static U32 watchCalls, hintCalls, logCalls;
static U32 watchTEB, logTEB;

static int eventWatch(void *data, Event *event) {
    if (event->type == eventType && event->user.code == 42 && data == &eventData &&
        event->user.data1 == &eventData && !event->user.data2) {
        ++watchCalls;
        watchTEB = teb();
    }
    return 0;
}

static int eventFilter(void *data, Event *event) {
    if (data == &eventData && event->type == eventType && event->user.code == 41)
        return 0;
    return 1;
}

static void hintWatch(void *data, const char *name, const char *old, const char *value) {
    (void)old;
    if (data == &eventData && equal(name, "X86B_PLATFORM_TEST") && equal(value, "fixture")) ++hintCalls;
}

static void logWatch(void *data, int category, int priority, const char *message) {
    if (data == &eventData && category == 0 && priority == 4 && equal(message, "platform log fixture")) {
        ++logCalls;
        logTEB = teb();
    }
}

EXPORT int platform_events_setup(void) {
    mainTEB = teb();
    eventType = SDL_RegisterEvents(1);
    CHECK(eventType >= 0x8000 && eventType != (U32)-1);
    SDL_AddEventWatch(eventWatch, &eventData);
    SDL_SetEventFilter(eventFilter, &eventData);
    SDL_AddHintCallback("X86B_PLATFORM_TEST", hintWatch, &eventData);
    SDL_SetHint("X86B_PLATFORM_TEST", "fixture");
    CHECK(hintCalls == 1);
    SDL_DelHintCallback("X86B_PLATFORM_TEST", hintWatch, &eventData);
    SDL_LogSetOutputFunction(logWatch, &eventData);
    JoystickGUID guid = SDL_JoystickGetDeviceGUID(-1);
    char guidText[33];
    SDL_JoystickGetGUIDString(guid, guidText, sizeof(guidText));
    CHECK(equal(guidText, "00000000000000000000000000000000"));
    return 0;
}

EXPORT int platform_events_push(void) {
    Event event = {0};
    event.user.type = eventType;
    event.user.code = 41;
    event.user.data1 = &eventData;
    CHECK(SDL_PushEvent(&event) == 0);
    event.user.code = 42;
    CHECK(SDL_PushEvent(&event) == 1);
    return 0;
}

EXPORT int platform_events_verify(void) {
    Event event;
    int user = 0, drop = 0;
    for (int i = 0; i < 8 && SDL_WaitEventTimeout(&event, 30); ++i) {
        if (event.type == eventType) {
            CHECK(event.user.code == 42 && event.user.data1 == &eventData && !event.user.data2);
            ++user;
        } else if (event.type == 0x1000) {
            CHECK(equal(event.drop.file, "event.txt"));
            SDL_free(event.drop.file);
            ++drop;
        }
    }
    CHECK(user == 1 && drop == 1);
    CHECK(watchCalls == 1 && watchTEB && watchTEB != mainTEB);
    CHECK(logCalls == 1 && logTEB == watchTEB);
    SDL_DelEventWatch(eventWatch, &eventData);
    SDL_SetEventFilter(0, 0);
    SDL_LogSetOutputFunction(0, 0);
    while (SDL_PollEvent(&event)) {}
    return 0;
}

EXPORT void platform_quit(void) {
    SDL_Quit();
}
