# SDL2 and OpenGL for the PE32 guest

Link the `x86bridge_platform` CMake target alongside `x86bridge_pe` and the
core. Add this directory with `add_subdirectory` after the core target and
point `SDL2_DIR` at Homebrew's sdl2-compat SDL2 CMake package. The target
requires macOS arm64 and links the native SDL2 compatibility library and
system OpenGL.

Call `x86b_platform_init()` on the main thread after `x86b_init()`. Pass
`x86b_platform_resolve` and `x86b_platform_has_module` to the PE
configuration or compose them with the existing engine resolver. The
loader already supports built-in DLLs through these callbacks. This work
required no edits to `pe/`, `core/`, or `guest-build/`.

`x86b_platform_set_background()` is for unattended runs on a desktop in use:
fullscreen and input-grab window flags are removed; raising, pointer warping,
grabbing, hiding and cursor changes, clipboard access, URL opening and message
boxes answer without doing anything (box text is logged); and an audio device
opens only on SDL's dummy driver. It does not hide windows. The runner's test
script injects `libnofocus.dylib` for that.

The queued material system renders on a worker thread. Buffer swaps, the swap
interval, the drawable size and read-only window queries therefore run on the
calling thread. Other window calls from a worker are dropped and named once in
the log. Before this, every in-game swap was silently ignored.

`X86B_FRAME_STATS=<seconds>` prints frame count, rate, percentiles and time in
the native swap at that interval.

Run the guest launcher and event pump on the macOS main thread. Join guest
workers, call `x86b_platform_quiesce()` to stop SDL audio and unregister
guest callbacks, detach PE modules, then call `x86b_platform_shutdown()`
before `x86b_shutdown()`. The platform owns SDL lifetime in this process.

## SDL coverage and layouts

The resolver covers all 74 SDL2 imports in
`guest-build/out/platform-imports.txt`. The source scan also identified
SDL functions in platform-conditional paths, including clipboard, message
boxes, window management, audio status, and SDL version calls. SDL2 calls
use i386 cdecl. The joystick GUID has a hidden i386 result pointer and a
separate four-word by-value argument on the string conversion path.

Windows, cursors, controllers, joysticks, haptics, and GL contexts use
opaque 32-bit tokens. Display modes preserve native driver data behind a
token. The Windows `SDL_SysWMinfo` arm uses the associated SDL window
token as a logical HWND. Win32 consumers still need a shim that understands
that identity. The current guest build assigns the logical HWND directly
and has no SDL static import for this query.

The engine passes SDL's file and BMP objects through `SDL_RWFromFile`,
`SDL_LoadBMP_RW`, `SDL_SetWindowIcon`, and `SDL_FreeSurface`. This path
keeps native RWops and surfaces opaque. It supports Z: paths from the
guest filesystem and slash normalization. C: drive and guest working
directory resolution require additional integration if those names reach
SDL. Guest code that dereferences SDL_Surface fields or constructs its
own RWops needs additional translations.

Borrowed strings are copied into stable guest storage. Poll and wait copy
native drop and extended-edit text into guest-owned allocations released
by `SDL_free`. The same string type in a callback lives for that
callback. User-event data retains guest addresses. Native Cocoa system
messages have no guest Windows payload. Guest-side injection supports
inline and user events. SDL2's compat layer has no drag-and-drop producer
path for guest injection.

Event watches, event filters, hint callbacks, and log output callbacks
re-enter the guest on the calling host thread. SDL audio uses a 24-byte
PE32 specification and a separate guest PCM buffer for each callback
device. The audio thread acquires its own guest thread state and TEB.
The callback reuses its PCM buffer, copies capture bytes in or playback
bytes out, and emits silence if SDL requests more than the negotiated
buffer can hold. Queue-based devices forward SDL's queue operations.
The fixture exercises the callback path. Native-device latency and
underruns need live audio measurements.

## OpenGL

The thunk table takes signatures directly from the Windows togl list
and includes a few core aliases and fixture calls. GL uses i386 stdcall.
The thunk distinguishes guest client-memory pointers from VBO, element,
pack and unpack offsets. It widens shader source pointer arrays, interns
GL text, and translates GLsync objects as opaque tokens. Legacy VAO
calls use the Apple VAO entry points. Driver debug callbacks write to the
host log.

Mapped buffers retain a native pointer and a guest address per buffer
name in the GL share group. The bridge can pass an address through if the
native storage is already in the guest window. Otherwise it reuses guest
shadows across maps. Read mappings copy in. Synchronized write maps that
must preserve untouched bytes also copy in. Invalidated ranges and
explicitly flushed write ranges skip that copy. Explicit flush copies
only the specified subrange and forwards the original offset and flags
to the driver. Other writable maps copy back before native unmap. On
CGL 2.1 the bridge uses `GL_APPLE_flush_buffer_range` for the
compatibility mapping path. The core profile supports
`glMapBufferRange`.

Unsynchronized writes require explicit flush or invalidation so the
bridge can preserve data without a synchronized read. Persistent and
coherent mappings require shared driver storage. System OpenGL has no
`GL_ARB_buffer_storage` and the bridge returns null for `glBufferStorage`.
The current retail guest's lookup list omits it. The separate non-retail
path in togl is gated on the extension.

A framework export can exist in a profile where the driver rejects
calls to it. The CGL 2.1 audit resolved 173 of the 193 engine GL names and
all names marked required. A direct native probe found that
`glGenSamplers` returns `GL_INVALID_OPERATION` in that profile. The
retail Windows togl source initializes sampler objects even with
`-gl_disablesamplerobjects`. The guest build's `togl` overlay takes the macOS
path (per-texture sampling state) instead. Switching to CGL core would also
require adapting its legacy fixed-function and ARB shader calls.

## Headless verification

Run `x86bridge/tests/run-platform-tests.sh` after building the core.
The script uses Homebrew LLVM, lld, sdl2-compat and SDL3. It selects SDL
offscreen video and dummy audio, uses drawable-free CGL framebuffers,
and never launches the game. A CGL compatibility context tests texture
upload, VBO mapping, drawing, client-memory and PBO readback, GLsync,
and an Apple explicit flush. A separate core context tests unsynchronized explicit
range flush and range invalidation. The PE32 fixture also checks guest
audio callbacks with a separate TEB, event filtering, a user-event
watch on a worker thread, native drop text, and hint and log callbacks.

On an M5 Pro with macOS 26.5.2, one million warm calls to
`glGetError` took 103–110 ns per guest call versus 4 ns per direct
native call in two runs. This measures a scalar thunk inside a guest loop. Draw
submission, synchronous readback and staging copies have separate costs.
