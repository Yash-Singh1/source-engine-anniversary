#include "x86bridge_togl.h"
#include "launcher.h"
#include "guest_layout.h"

#include "togl/linuxwin/dxabstract.h"
#include "tier0/icommandline.h"
#include "x86bridge_platform.h"
#include "native_gl.h"

#include <SDL.h>
#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace {
// The guest's retail togl uses MSVC concrete classes with a scalar deleting
// destructor in slot zero. Their other calls are ordinary imported methods.
struct Proxy32 {
    x86b_gptr vtable;
    int32_t unusedRefCount;
    int32_t nativeMarker;
    x86b_gptr batch;
};
static_assert(sizeof(Proxy32) == 16);
static_assert(offsetof(Proxy32, batch) == TOGL_PROXY_BATCH);

struct CommandBuffer {
    uint32_t cursor;
    x86b_gptr stackLow;
    x86b_gptr stackSize;
    uint32_t data[(TOGL_BATCH_SIZE - TOGL_BATCH_DATA) / sizeof(uint32_t)];
};
static_assert(sizeof(CommandBuffer) == TOGL_BATCH_SIZE);
static_assert(offsetof(CommandBuffer, cursor) == TOGL_BATCH_CURSOR);
static_assert(offsetof(CommandBuffer, stackLow) == TOGL_BATCH_STACK_LOW);
static_assert(offsetof(CommandBuffer, stackSize) == TOGL_BATCH_STACK_SIZE);
static_assert(offsetof(CommandBuffer, data) == TOGL_BATCH_DATA);

// togl grants a thread exclusive use of the device and its CGL context.
struct ActiveBatch {
    CommandBuffer *buffer;
    IDirect3DDevice9 *device;
};
thread_local ActiveBatch activeBatch;
x86b_gptr recorders;

struct Object {
    IUnknown *native = nullptr;
    unsigned references[2]{};
    x86b_gptr shadow = 0;
    size_t capacity = 0;
    unsigned lockSize = 0;
};

constexpr size_t MaxObjects = 65536;
std::array<Object, MaxObjects> objects;
std::vector<uint32_t> freeSlots;
std::unordered_map<IUnknown *, x86b_gptr> guestObjects;
std::mutex objectsMutex;
x86b_gptr proxies;
x86b_gptr vtable;
uint32_t nextSlot;

void *guestPointer(uint32_t address) {
    return x86b_host(address);
}

Proxy32 &proxy(x86b_gptr address) {
    return *static_cast<Proxy32 *>(guestPointer(address));
}

void result(x86b_thread *thread, uint32_t value) {
    x86b_set_reg(thread, X86B_EAX, value);
}

Object &object(x86b_gptr address) {
    const uint32_t offset = address - proxies;
    if (offset >= MaxObjects * sizeof(Proxy32) || offset % sizeof(Proxy32) ||
        !objects[offset / sizeof(Proxy32)].native) {
        fprintf(stderr, "x86bridge native togl: invalid proxy %08x\n", address);
        abort();
    }
    return objects[offset / sizeof(Proxy32)];
}

template<class T> T *unwrap(x86b_gptr address) {
    return address ? static_cast<T *>(object(address).native) : nullptr;
}

void setBatchOwner(x86b_gptr address, x86b_thread *thread) {
    if (auto *buffer = activeBatch.buffer) buffer->stackLow = buffer->stackSize = 0;
    activeBatch = {};
    if (!address || !proxy(address).batch) return;
    auto *buffer = static_cast<CommandBuffer *>(guestPointer(proxy(address).batch));
    x86b_gptr high;
    x86b_stack_bounds(thread, &buffer->stackLow, &high);
    buffer->stackSize = high - buffer->stackLow;
    activeBatch = {buffer, unwrap<IDirect3DDevice9>(address)};
}

x86b_gptr wrap(IUnknown *native) {
    if (!native) return 0;
    std::lock_guard lock(objectsMutex);
    if (auto found = guestObjects.find(native); found != guestObjects.end()) {
        ++object(found->second).references[0];
        return found->second;
    }
    uint32_t slot;
    if (!freeSlots.empty()) {
        slot = freeSlots.back();
        freeSlots.pop_back();
    } else {
        if (nextSlot == MaxObjects) abort();
        slot = nextSlot++;
    }
    const x86b_gptr address = proxies + slot * sizeof(Proxy32);
    proxy(address) = {vtable, 0, (std::numeric_limits<int32_t>::min)(), 0};
    objects[slot] = {native, {1, 0}};
    guestObjects.emplace(native, address);
    return address;
}

uint32_t ref(x86b_gptr address, unsigned which, bool add) {
    std::lock_guard lock(objectsMutex);
    auto &entry = object(address);
    auto *native = entry.native;
    if (which > 1 || (!add && !entry.references[which])) abort();
    if (add) {
        ++entry.references[which];
        native->AddRef(which);
        return 0;
    }
    --entry.references[which];
    if (!entry.references[0] && !entry.references[1]) {
        if (const auto buffer = proxy(address).batch) {
            if (activeBatch.buffer == guestPointer(buffer)) setBatchOwner(0, nullptr);
            x86b_unmap(buffer, sizeof(CommandBuffer));
        }
        guestObjects.erase(native);
        if (entry.shadow) x86b_unmap(entry.shadow, entry.capacity);
        entry = {};
        freeSlots.push_back((address - proxies) / sizeof(Proxy32));
    }
    return native->Release(which);
}

uint32_t addRef(x86b_thread *thread, void *) {
    ref(x86b_arg(thread, 0), x86b_arg(thread, 1), true);
    return 0;
}

uint32_t release(x86b_thread *thread, void *) {
    result(thread, ref(x86b_arg(thread, 0), x86b_arg(thread, 1), false));
    return 0;
}

uint32_t deletingDestructor(x86b_thread *thread, void *) {
    const auto address = x86b_get_reg(thread, X86B_ECX);
    ref(address, 0, false);
    result(thread, address);
    return 4;
}

struct Present32 {
    uint32_t width, height, format, count, multiSampleType, multiSampleQuality, swapEffect;
    x86b_gptr window;
    uint32_t windowed, enableAutoDepthStencil, autoDepthStencilFormat, flags, refresh, interval;
};
static_assert(sizeof(Present32) == 56);
static_assert(sizeof(RECT) == 16);
static_assert(sizeof(D3DCAPS9) == 156);
static_assert(sizeof(D3DVERTEXELEMENT9) == 8);
static_assert(sizeof(D3DSURFACE_DESC) == 32);
static_assert(sizeof(D3DVOLUME_DESC) == 28);
static_assert(sizeof(GLMShaderPairInfo) == 276);

SDL_Window *window(x86b_gptr handle) {
    return static_cast<SDL_Window *>(x86b_platform::getHandle('w', handle));
}

bool validWindow(x86b_gptr token) {
    if (!token) return true;
    const auto *resolved = window(token);
    return resolved && useToGLWindow(resolved);
}

D3DPRESENT_PARAMETERS presentParameters(const Present32 &p) {
    return {p.width, p.height, static_cast<D3DFORMAT>(p.format), p.count,
            static_cast<D3DMULTISAMPLE_TYPE>(p.multiSampleType), p.multiSampleQuality,
            static_cast<D3DSWAPEFFECT>(p.swapEffect), window(p.window),
            static_cast<BOOL>(p.windowed), static_cast<BOOL>(p.enableAutoDepthStencil),
            static_cast<D3DFORMAT>(p.autoDepthStencilFormat), p.flags, p.refresh, p.interval};
}

// Every formal parameter below occupies one i386 stack word. Widen object
// outputs through a local pointer and publish a proxy only on success.
template<class T> struct Argument {
    T value;
    explicit Argument(uint32_t word) {
        if constexpr (std::is_pointer_v<T>) {
            using Pointee = std::remove_pointer_t<T>;
            if constexpr (std::is_class_v<Pointee> && std::is_base_of_v<IUnknown, Pointee>)
                value = unwrap<Pointee>(word);
            else
                value = static_cast<T>(guestPointer(word));
        } else if constexpr (std::is_same_v<T, float>) {
            memcpy(&value, &word, sizeof(value));
        } else {
            static_assert(sizeof(T) <= 4, "Untranslated guest parameter");
            value = static_cast<T>(word);
        }
    }
    bool valid() const { return true; }
    T get() const { return value; }
    void finish() {}
};

template<class T> struct Argument<T **> {
    x86b_gptr *out;
    T *value = nullptr;
    explicit Argument(uint32_t word) : out(static_cast<x86b_gptr *>(guestPointer(word))) {}
    bool valid() const { return true; }
    T **get() { return out ? &value : nullptr; }
    void finish() {
        static_assert(std::is_base_of_v<IUnknown, T>, "Untranslated guest output");
        if (out) *out = wrap(value);
    }
};

// Native togl does not support D3D9 shared handles.
template<> struct Argument<void **> {
    uint32_t address;
    explicit Argument(uint32_t word) : address(word) {}
    bool valid() const { return !address; }
    void **get() const { return nullptr; }
    void finish() {}
};

template<auto Member, bool Stdcall> struct Method;

template<class R, class C, class... A, R (C::*Member)(A...), bool Stdcall>
struct Method<Member, Stdcall> {
    template<class Word, size_t... I>
    static R apply(C *self, Word word, std::index_sequence<I...>) {
        std::tuple<Argument<A>...> args{Argument<A>(word(I))...};
        auto call = [&](auto &...arg) { return (self->*Member)(arg.get()...); };
        if constexpr (std::is_void_v<R>) {
            std::apply(call, args);
        } else {
            if (!std::apply([](const auto &...arg) { return (arg.valid() && ...); }, args))
                return static_cast<R>(D3DERR_INVALIDCALL);
            const R status = std::apply(call, args);
            if constexpr (std::is_same_v<R, HRESULT>) {
                if (status >= 0) std::apply([](auto &...arg) { (arg.finish(), ...); }, args);
            }
            return status;
        }
    }

    static uint32_t call(x86b_thread *thread, void *) {
        C *self = unwrap<C>(Stdcall ? x86b_arg(thread, 0) : x86b_get_reg(thread, X86B_ECX));
        auto word = [&](size_t i) { return x86b_arg(thread, i + Stdcall); };
        if constexpr (std::is_void_v<R>)
            apply(self, word, std::index_sequence_for<A...>{});
        else
            result(thread, uint32_t(apply(self, word, std::index_sequence_for<A...>{})));
        return 4 * (sizeof...(A) + Stdcall);
    }

    template<size_t ArgCount, bool CopyConstants>
    static void replay(IDirect3DDevice9 *device, const uint32_t *words) {
        static_assert(ArgCount == sizeof...(A));
        if constexpr (CopyConstants) {
            static_assert(Stdcall && ArgCount == 3);
            // The copied record stores start, count, then the constant data.
            using Data = std::tuple_element_t<1, std::tuple<A...>>;
            (device->*Member)(words[0], reinterpret_cast<Data>(words + 2), words[1]);
        } else {
            apply(device, [words](size_t i) { return words[i]; }, std::index_sequence_for<A...>{});
        }
    }
};

uint32_t createD3D9(x86b_thread *thread, void *) {
    if (!initNativeToGL()) {
        fprintf(stderr, "x86bridge native togl: guest SDL context is missing\n");
        abort();
    }
    result(thread, wrap(Direct3DCreate9(x86b_arg(thread, 0))));
    return 0;
}

uint32_t createDevice(x86b_thread *thread, void *) {
    auto *self = unwrap<IDirect3D9>(x86b_arg(thread, 0));
    const auto focus = x86b_arg(thread, 3);
    const auto *parameters = static_cast<Present32 *>(guestPointer(x86b_arg(thread, 5)));
    auto *out = static_cast<x86b_gptr *>(guestPointer(x86b_arg(thread, 6)));
    HRESULT status = D3DERR_INVALIDCALL;
    if (parameters && out && validWindow(focus) && validWindow(parameters->window)) {
        auto native = presentParameters(*parameters);
        IDirect3DDevice9 *device = nullptr;
        status = self->CreateDevice(x86b_arg(thread, 1), static_cast<D3DDEVTYPE>(x86b_arg(thread, 2)),
                                    window(focus), x86b_arg(thread, 4), &native, &device);
        if (status >= 0) {
            *out = wrap(device);
            if (recorders && *out && !proxy(*out).batch) {
                auto &address = proxy(*out).batch;
                address = x86b_map(0, sizeof(CommandBuffer), X86B_PROT_R | X86B_PROT_W);
                if (address) {
                    static_cast<CommandBuffer *>(guestPointer(address))->cursor = TOGL_BATCH_DATA;
                    setBatchOwner(*out, thread);
                }
            }
        }
    }
    result(thread, status);
    return 28;
}

uint32_t reset(x86b_thread *thread, void *) {
    auto *self = unwrap<IDirect3DDevice9>(x86b_arg(thread, 0));
    const auto *parameters = static_cast<Present32 *>(guestPointer(x86b_arg(thread, 1)));
    HRESULT status = D3DERR_INVALIDCALL;
    if (parameters && validWindow(parameters->window)) {
        auto native = presentParameters(*parameters);
        status = self->Reset(&native);
    }
    result(thread, status);
    return 8;
}

uint32_t present(x86b_thread *thread, void *) {
    auto *self = unwrap<IDirect3DDevice9>(x86b_arg(thread, 0));
    const auto overrideWindow = x86b_arg(thread, 3);
    HRESULT status = D3DERR_INVALIDCALL;
    if (validWindow(overrideWindow)) {
        status = self->Present(static_cast<const RECT *>(guestPointer(x86b_arg(thread, 1))),
            static_cast<const RECT *>(guestPointer(x86b_arg(thread, 2))), window(overrideWindow),
            static_cast<const RGNDATA *>(guestPointer(x86b_arg(thread, 4))));
    }
    result(thread, status);
    return 20;
}

// Both records contain the same fields. Copy only through the last field
// because arm64 and i386 may pad LARGE_INTEGER differently.
static_assert(offsetof(D3DADAPTER_IDENTIFIER9, DriverVersion) == 1056);
static_assert(offsetof(D3DADAPTER_IDENTIFIER9, VideoMemory) == 1080);

uint32_t adapterIdentifier(x86b_thread *thread, void *) {
    auto *self = unwrap<IDirect3D9>(x86b_arg(thread, 0));
    auto *out = guestPointer(x86b_arg(thread, 3));
    D3DADAPTER_IDENTIFIER9 native{};
    HRESULT status = out ? self->GetAdapterIdentifier(x86b_arg(thread, 1), x86b_arg(thread, 2), &native)
                         : D3DERR_INVALIDCALL;
    if (status >= 0) memcpy(out, &native, 1084);
    result(thread, status);
    return 16;
}

void replaySamplerStates(IDirect3DDevice9 *device, const uint32_t *words) {
    device->SetSamplerStates(words[0], words[1], words[2], words[3],
                             words[4], words[5], words[6], 0, 0.0f);
}

uint32_t samplerStates(x86b_thread *thread, void *) {
    auto *self = unwrap<IDirect3DDevice9>(x86b_arg(thread, 0));
    uint32_t words[7];
    for (size_t i = 0; i < std::size(words); ++i) words[i] = x86b_arg(thread, i + 1);
    replaySamplerStates(self, words);
    return 32;
}

template<bool Acquire> uint32_t threadOwnership(x86b_thread *thread, void *) {
    const auto address = x86b_arg(thread, 0);
    auto *device = unwrap<IDirect3DDevice9>(address);
    if constexpr (Acquire) {
        device->AcquireThreadOwnership();
        setBatchOwner(address, thread);
    } else {
        setBatchOwner(0, nullptr);
        device->ReleaseThreadOwnership();
    }
    return 4;
}

struct LockedRect32 { int32_t pitch; x86b_gptr bits; };
struct LockedBox32 { int32_t rowPitch, slicePitch; x86b_gptr bits; };

uint32_t lockRect(x86b_thread *thread, void *) {
    auto *self = unwrap<IDirect3DSurface9>(x86b_arg(thread, 0));
    auto *out = static_cast<LockedRect32 *>(guestPointer(x86b_arg(thread, 1)));
    const auto *region = static_cast<const RECT *>(guestPointer(x86b_arg(thread, 2)));
    const RECT full{0, 0, static_cast<LONG>(self->m_desc.Width), static_cast<LONG>(self->m_desc.Height)};
    const DWORD flags = x86b_arg(thread, 3);
    D3DLOCKED_RECT native{};
    HRESULT status = out ? self->LockRect(&native, region ? region : &full,
        (flags & D3DLOCK_READONLY) ? flags | D3DLOCK_NOSYSLOCK : flags) : D3DERR_INVALIDCALL;
    if (status >= 0) {
        *out = {native.Pitch, x86b_guest(native.pBits)};
        if (!out->bits) abort();
    }
    result(thread, status);
    return 16;
}

uint32_t lockBox(x86b_thread *thread, void *) {
    auto *self = unwrap<IDirect3DVolumeTexture9>(x86b_arg(thread, 0));
    const auto level = x86b_arg(thread, 1);
    auto *out = static_cast<LockedBox32 *>(guestPointer(x86b_arg(thread, 2)));
    const auto *region = static_cast<const D3DBOX *>(guestPointer(x86b_arg(thread, 3)));
    D3DBOX full{};
    D3DLOCKED_BOX native{};
    HRESULT status = D3DERR_INVALIDCALL;
    if (out && level < self->GetLevelCount()) {
        if (!region) {
            D3DVOLUME_DESC desc{};
            if (self->GetLevelDesc(level, &desc) >= 0) {
                full = {0, 0, desc.Width, desc.Height, 0, desc.Depth};
                region = &full;
            }
        }
        if (region) status = self->LockBox(level, &native, region, x86b_arg(thread, 4));
    }
    if (status >= 0) {
        *out = {native.RowPitch, native.SlicePitch, x86b_guest(native.pBits)};
        if (!out->bits) abort();
    }
    result(thread, status);
    return 20;
}

template<class Buffer> uint32_t lockBuffer(x86b_thread *thread, void *) {
    const auto address = x86b_get_reg(thread, X86B_ECX);
    auto &entry = object(address);
    auto *buffer = static_cast<Buffer *>(entry.native);
    const auto offset = x86b_arg(thread, 0);
    auto size = x86b_arg(thread, 1);
    auto *out = static_cast<x86b_gptr *>(guestPointer(x86b_arg(thread, 2)));
    const auto flags = x86b_arg(thread, 3);
    const auto length = [&] {
        if constexpr (std::is_same_v<Buffer, IDirect3DVertexBuffer9>) return buffer->m_vtxDesc.Size;
        else return buffer->m_idxDesc.Size;
    }();
    if (offset > length || size > length - offset || !out || entry.lockSize) {
        result(thread, D3DERR_INVALIDCALL);
        return 16;
    }
    if (!size) size = length - offset;
    if (!size) {
        result(thread, D3DERR_INVALIDCALL);
        return 16;
    }
    if (entry.capacity < size) {
        const auto newShadow = x86b_map(0, size, X86B_PROT_R | X86B_PROT_W);
        if (!newShadow) {
            result(thread, D3DERR_OUTOFVIDEOMEMORY);
            return 16;
        }
        if (entry.shadow) x86b_unmap(entry.shadow, entry.capacity);
        entry.shadow = newShadow;
        entry.capacity = size;
    }
    void *native = nullptr;
    HRESULT status = buffer->Lock(offset, size, &native, flags);
    if (status >= 0 && native) {
        entry.lockSize = size;
        *out = entry.shadow;
        if (flags & D3DLOCK_READONLY) memcpy(guestPointer(entry.shadow), native, size);
    } else if (status >= 0) {
        buffer->UnlockActualSize(0);
        status = D3DERR_INVALIDCALL;
    }
    result(thread, status);
    return 16;
}

template<class Buffer, bool Actual> uint32_t unlockBuffer(x86b_thread *thread, void *) {
    auto &entry = object(x86b_get_reg(thread, X86B_ECX));
    auto *buffer = static_cast<Buffer *>(entry.native);
    const auto size = Actual ? x86b_arg(thread, 0) : entry.lockSize;
    const auto data = Actual ? x86b_arg(thread, 1) : 0;
    if (!entry.lockSize || size > entry.lockSize) {
        result(thread, D3DERR_INVALIDCALL);
    } else {
        buffer->UnlockActualSize(size, guestPointer(data ? data : entry.shadow));
        entry.lockSize = 0;
        result(thread, S_OK);
    }
    return Actual ? 8 : 0;
}

struct Command {
    std::string_view name;
    x86b_host_fn synchronous;
    void (*replay)(IDirect3DDevice9 *, const uint32_t *);
    uint32_t argc, constantWords;
    x86b_gptr recorder = 0;
    x86b_gptr stub = 0;
};

void flushCommands();

template<x86b_host_fn Call> uint32_t dispatch(x86b_thread *thread, void *context) {
    ++x86b_platform::d3dCalls;
    if (recorders) flushCommands();
    return Call(thread, context);
}

#define TOGL_NAME_0(name) "?" #name "@IDirect3DDevice9@@QAE"
#define TOGL_NAME_1(name) "?" #name "@IDirect3DDevice9@@QAG"
#define TOGL_COMMAND(name, stdcall, argc, vectors) \
    {TOGL_NAME_##stdcall(name), dispatch<Method<&IDirect3DDevice9::name, stdcall>::call>, \
     Method<&IDirect3DDevice9::name, stdcall>::replay<argc, vectors != 0>, argc, vectors},
#define TOGL_SAMPLERS(name, stdcall, argc, vectors) \
    {TOGL_NAME_##stdcall(name), dispatch<samplerStates>, replaySamplerStates, argc, vectors},
Command commands[]{
#include "commands.inc"
};
#undef TOGL_SAMPLERS
#undef TOGL_COMMAND
#undef TOGL_NAME_1
#undef TOGL_NAME_0

[[noreturn]] void invalidCommandBuffer() {
    fputs("x86bridge native togl: invalid command buffer\n", stderr);
    abort();
}

void flushCommands() {
    auto *buffer = activeBatch.buffer;
    if (!buffer || buffer->cursor == TOGL_BATCH_DATA) return;
    const auto cursor = buffer->cursor;
    if (cursor < TOGL_BATCH_DATA || cursor > sizeof(*buffer) || cursor % sizeof(uint32_t))
        invalidCommandBuffer();
    auto *device = activeBatch.device;
    const uint32_t *next = buffer->data;
    const auto *end = next + (cursor - TOGL_BATCH_DATA) / sizeof(uint32_t);
    while (next < end) {
        const auto opcode = *next++;
        if (opcode >= std::size(commands)) invalidCommandBuffer();
        const auto &command = commands[opcode];
        uint32_t size = command.argc;
        if (command.constantWords) {
            if (end - next < 2 || next[1] > TOGL_BATCH_MAX_CONSTANTS) invalidCommandBuffer();
            size = 2 + next[1] * command.constantWords;
        }
        if (size > end - next) invalidCommandBuffer();
        command.replay(device, next);
        next += size;
    }
    buffer->cursor = TOGL_BATCH_DATA;
}

uint32_t commandFallback(x86b_thread *thread, void *) {
    const auto opcode = x86b_get_reg(thread, X86B_EAX);
    if (opcode >= std::size(commands)) invalidCommandBuffer();
    return commands[opcode].synchronous(thread, nullptr);
}

#include "togl_guest.inc"

bool initRecorders() {
    const auto fallback = x86b_make_host_stub(commandFallback, nullptr, "togl!batch fallback");
    if (!fallback) return false;
    static_assert(sizeof(togl_guest_bin) <= 16384 - 16);
    recorders = vtable + 16;
    auto *code = static_cast<uint8_t *>(guestPointer(recorders));
    memcpy(code, togl_guest_bin, sizeof(togl_guest_bin));
    const uint32_t displacement = fallback - (recorders + 5);
    memcpy(code + 1, &displacement, sizeof(displacement));
    const auto *offsets = reinterpret_cast<const uint32_t *>(code + 8);
    for (size_t i = 0; i < std::size(commands); ++i) commands[i].recorder = recorders + offsets[i];
    x86b_platform::beforeGuestGL = flushCommands;
    return true;
}

struct Export {
    std::string_view name;
    x86b_host_fn call;
    x86b_gptr stub = 0;
};

// The prefix includes the i386 convention: QAG is stdcall and QAE is thiscall.
// The effective shaderapidx9 imports contain no overloads within these classes.
#define STD(cls, name) {"?" #name "@" #cls "@@QAG", dispatch<Method<&cls::name, true>::call>}
#define THIS(cls, name) {"?" #name "@" #cls "@@QAE", dispatch<Method<&cls::name, false>::call>}
#define D3D(name) STD(IDirect3D9, name)
#define DEVICE(name) STD(IDirect3DDevice9, name)
#define BUFFER(cls) \
    {"?Lock@" #cls "@@QAE", dispatch<lockBuffer<cls>>}, \
    {"?Unlock@" #cls "@@QAE", dispatch<unlockBuffer<cls, false>>}, \
    {"?UnlockActualSize@" #cls "@@QAE", dispatch<unlockBuffer<cls, true>>}
Export exports[]{
    {"Direct3DCreate9", dispatch<createD3D9>},
    {"X86BridgeToGLAddRef", dispatch<addRef>},
    {"X86BridgeToGLRelease", dispatch<release>},
    D3D(GetAdapterCount), D3D(GetAdapterDisplayMode), D3D(GetAdapterModeCount),
    D3D(GetDeviceCaps), D3D(EnumAdapterModes), D3D(CheckDeviceFormat),
    D3D(CheckDepthStencilMatch), D3D(CheckDeviceMultiSampleType), D3D(CheckDeviceType),
    {"?GetAdapterIdentifier@IDirect3D9@@QAG", dispatch<adapterIdentifier>},
    {"?CreateDevice@IDirect3D9@@QAG", dispatch<createDevice>},
    {"?Present@IDirect3DDevice9@@QAG", dispatch<present>},
    {"?Reset@IDirect3DDevice9@@QAG", dispatch<reset>},
    {"?AcquireThreadOwnership@IDirect3DDevice9@@QAG", dispatch<threadOwnership<true>>},
    {"?ReleaseThreadOwnership@IDirect3DDevice9@@QAG", dispatch<threadOwnership<false>>},
    DEVICE(BeginScene), DEVICE(EndScene), DEVICE(Clear),
    DEVICE(CreateCubeTexture), DEVICE(CreateDepthStencilSurface), DEVICE(CreateIndexBuffer),
    DEVICE(CreateOffscreenPlainSurface), DEVICE(CreatePixelShader), DEVICE(CreateQuery),
    DEVICE(CreateRenderTarget), DEVICE(CreateTexture), DEVICE(CreateVolumeTexture),
    THIS(IDirect3DDevice9, CreateVertexBuffer), DEVICE(CreateVertexDeclaration), DEVICE(CreateVertexShader),
    DEVICE(DrawIndexedPrimitive), DEVICE(DrawPrimitive), DEVICE(DrawIndexedPrimitiveUP),
    DEVICE(EvictManagedResources), DEVICE(GetDepthStencilSurface), DEVICE(GetDeviceCaps),
    DEVICE(GetRenderTarget), DEVICE(GetRenderTargetData), DEVICE(GetFrontBufferData),
    DEVICE(GetTexture), DEVICE(LightEnable), DEVICE(LinkShaderPair), DEVICE(ValidateShaderPair),
    DEVICE(QueryShaderPair), DEVICE(SetClipPlane), DEVICE(SetDepthStencilSurface),
    DEVICE(SetGammaRamp), DEVICE(SetLight), DEVICE(SetMaterial),
    DEVICE(SetPixelShaderConstantI), DEVICE(SetRenderTarget),
    DEVICE(SetScissorRect), DEVICE(SetTextureStageState), DEVICE(SetTransform), DEVICE(SetViewport),
    DEVICE(ShowCursor), DEVICE(StretchRect), DEVICE(TestCooperativeLevel), DEVICE(ValidateDevice),
    STD(IDirect3DBaseTexture9, GetType), STD(IDirect3DBaseTexture9, GetLevelCount),
    STD(IDirect3DBaseTexture9, GetLevelDesc), STD(IDirect3DCubeTexture9, GetLevelDesc),
    STD(IDirect3DCubeTexture9, GetCubeMapSurface), STD(IDirect3DVolumeTexture9, GetLevelDesc),
    STD(IDirect3DVolumeTexture9, UnlockBox), STD(IDirect3DTexture9, GetSurfaceLevel),
    {"?LockBox@IDirect3DVolumeTexture9@@QAG", dispatch<lockBox>},
    {"?LockRect@IDirect3DSurface9@@QAG", dispatch<lockRect>},
    STD(IDirect3DSurface9, UnlockRect), STD(IDirect3DSurface9, GetDesc),
    THIS(IDirect3DResource9, SetPriority), THIS(IDirect3DQuery9, Issue), THIS(IDirect3DQuery9, GetData),
    THIS(IDirect3DIndexBuffer9, GetDesc), BUFFER(IDirect3DIndexBuffer9), BUFFER(IDirect3DVertexBuffer9),
};
#undef BUFFER
#undef DEVICE
#undef D3D
#undef THIS
#undef STD
} // namespace

bool x86b_togl_init(int argc, char **argv) {
    CommandLine()->CreateCmdLine(argc, argv);
    const char *setting = std::getenv("X86B_TOGL_BATCH");
    const bool batch = !setting || strcmp(setting, "0") != 0;
    const size_t codeSize = batch ? 16384 : 4096;
    vtable = x86b_map(0, codeSize, X86B_PROT_R | X86B_PROT_W);
    proxies = x86b_map(0, MaxObjects * sizeof(Proxy32), X86B_PROT_R | X86B_PROT_W);
    if (!proxies || !vtable) return false;
    const auto stub = x86b_make_host_stub(dispatch<deletingDestructor>, nullptr, "togl!scalar deleting destructor");
    *static_cast<x86b_gptr *>(guestPointer(vtable)) = stub;
    return stub && (!batch || initRecorders()) &&
           x86b_protect(vtable, codeSize, X86B_PROT_R | (batch ? X86B_PROT_X : 0)) == 0;
}

x86b_gptr x86b_togl_resolve(const char *dll, const char *name, unsigned ordinal, void *user) {
    if (!name || strcmp(dll, "togl.dll") != 0)
        return x86b_platform_resolve(dll, name, ordinal, user);

    const std::string_view symbol(name);
    for (auto &command : commands) {
        if (symbol.substr(0, command.name.size()) != command.name) continue;
        if (command.recorder) return command.recorder;
        if (!command.stub) command.stub = x86b_make_host_stub(command.synchronous, nullptr, name);
        return command.stub;
    }
    for (auto &entry : exports) {
        if (entry.name.front() == '?' ? symbol.substr(0, entry.name.size()) != entry.name : symbol != entry.name)
            continue;
        if (!entry.stub) entry.stub = x86b_make_host_stub(entry.call, nullptr, name);
        return entry.stub;
    }
    // CPU-only D3DX helpers and the guest launcher's GL entry table stay local.
    if (symbol.find("@IDirect3D") != std::string_view::npos) {
        fprintf(stderr, "x86bridge native togl: missing adapter for %s\n", name);
        abort();
    }
    return 0;
}
