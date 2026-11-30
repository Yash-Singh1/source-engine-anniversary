#include "platform_internal.h"

#include <SDL_opengl.h>
#include <OpenGL/OpenGL.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <vector>

// Legacy macOS VAOs use the APPLE spellings in the OpenGL framework.
extern "C" void glGetBufferParameteriv(GLenum, GLenum, GLint *);
extern "C" void glBindVertexArrayAPPLE(GLuint);
extern "C" void glGenVertexArraysAPPLE(GLsizei, GLuint *);
extern "C" void glDeleteVertexArraysAPPLE(GLsizei, const GLuint *);

namespace x86b_platform {
thread_local uint64_t glCalls;
void (*beforeGuestGL)();
namespace {

#if !defined(__arm64__) || !defined(__APPLE__)
#error "x86bridge_platform requires arm64 macOS"
#endif

// Use the same signature list as Windows togl. Instantiate both retail and
// optional paths whose declarations are selected by host-independent defines.
#define HAVE_GL_ARB_SYNC 1
#define GL_EXT(...)
#define GL_FUNC(group, required, ret, name, args, call) name,
#define GL_FUNC_VOID(group, required, name, args, call) name,
enum class Id {
#include "../../public/togl/linuxwin/glfuncs.h"
#include "gl_extra.inl"
};
#undef GL_FUNC
#undef GL_FUNC_VOID

struct Mapping {
    void *native;
    std::unique_ptr<GuestBlock> shadow;
    x86b_gptr guest;
    size_t size;
    bool writes, explicitFlush;
};

struct ShareGroup {
    std::mutex mutex;
    std::vector<std::pair<GLuint, Mapping>> mappings;
    std::vector<std::unique_ptr<GuestBlock>> spares;

    ShareGroup() {
        mappings.reserve(8);
        spares.reserve(8);
    }

    auto find(GLuint name) {
        return std::find_if(mappings.begin(), mappings.end(),
                            [name](const auto &entry) { return entry.first == name; });
    }
};

enum class Binding : unsigned { Array, Element, PixelPack, PixelUnpack };
constexpr std::array<GLenum, 4> bindingQueries{GL_ARRAY_BUFFER_BINDING, GL_ELEMENT_ARRAY_BUFFER_BINDING,
    GL_PIXEL_PACK_BUFFER_BINDING, GL_PIXEL_UNPACK_BUFFER_BINDING};

struct Context {
    GLBinding binding{};
    SDL_GLContext native = nullptr;
    CGLContextObj offscreen = nullptr;
    std::shared_ptr<ShareGroup> group;
    std::array<GLint, 4> cache{-1, -1, -1, -1};
    GLenum bridgeError = GL_NO_ERROR;
    bool legacy = false;
    bool appleFlush = false;
};

thread_local Context *current = nullptr;
std::mutex contextsMutex;
std::unordered_map<x86b_gptr, std::unique_ptr<Context>> contexts;
x86b_gptr nextContext = 1;
int requestedProfile = 0;
int requestedMajor = 2;
int requestedMinor = 1;
bool shareCurrent = false;

static_assert(words<GLintptr> == 1 && words<GLsizeiptr> == 1 && words<GLuint64> == 2);

using GetStringProc = const GLubyte *(*)(GLenum);
using UnmapProc = GLboolean (*)(GLenum);
using DebugProc = void (*)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar *, const void *);
void *glLibrary = nullptr;

void *nativeProc(const char *name) {
    if (!current) return nullptr;
    if (!current->offscreen) return SDL_GL_GetProcAddress(name);
    // SDL's offscreen driver has no desktop OpenGL loader on macOS.
    if (!glLibrary)
        glLibrary = dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL", RTLD_LOCAL | RTLD_LAZY);
    return glLibrary ? dlsym(glLibrary, name) : nullptr;
}

bool hasExtension(const char *name) {
    const auto fn = reinterpret_cast<GetStringProc>(nativeProc("glGetString"));
    const auto *extensions = fn ? reinterpret_cast<const char *>(fn(GL_EXTENSIONS)) : nullptr;
    if (!extensions) return false;
    const auto length = std::strlen(name);
    for (auto p = extensions; (p = std::strstr(p, name)); p += length) {
        if ((p == extensions || p[-1] == ' ') && (p[length] == ' ' || !p[length])) return true;
    }
    return false;
}

void setError(GLenum error) {
    if (current && current->bridgeError == GL_NO_ERROR) current->bridgeError = error;
}

GLint integer(GLenum query) {
    // Both SDL Cocoa and the offscreen path use the system OpenGL dispatch.
    GLint value = 0;
    ::glGetIntegerv(query, &value);
    return value;
}

bool hasBinding(Binding which) {
    const auto index = unsigned(which);
    if (!current) return false;
    auto &value = current->cache[index];
    if (value < 0) value = integer(bindingQueries[index]);
    return value != 0;
}

GLuint boundBuffer(GLenum target) {
    switch (target) {
        case GL_ARRAY_BUFFER: return integer(GL_ARRAY_BUFFER_BINDING);
        case GL_ELEMENT_ARRAY_BUFFER: return integer(GL_ELEMENT_ARRAY_BUFFER_BINDING);
        case GL_PIXEL_PACK_BUFFER: return integer(GL_PIXEL_PACK_BUFFER_BINDING);
        case GL_PIXEL_UNPACK_BUFFER: return integer(GL_PIXEL_UNPACK_BUFFER_BINDING);
        case GL_COPY_READ_BUFFER: return integer(GL_COPY_READ_BUFFER_BINDING);
        case GL_COPY_WRITE_BUFFER: return integer(GL_COPY_WRITE_BUFFER_BINDING);
        case GL_TRANSFORM_FEEDBACK_BUFFER: return integer(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING);
        case GL_TEXTURE_BUFFER: return integer(GL_TEXTURE_BUFFER_BINDING);
        case GL_UNIFORM_BUFFER: return integer(GL_UNIFORM_BUFFER_BINDING);
        default: return 0;
    }
}

GLint bufferParam(GLenum target, GLenum param) {
    GLint value = 0;
    ::glGetBufferParameteriv(target, param, &value);
    return value;
}

bool nativeUnmap(GLenum target) {
    const auto fn = reinterpret_cast<UnmapProc>(nativeProc("glUnmapBuffer"));
    return fn && fn(target);
}

x86b_gptr shadowMapping(GLenum target, GLuint name, void *ptr, size_t size, bool reads,
                        bool writes, bool explicitFlush) {
    if (!ptr) return 0;
    if (!current || !name || !size) {
        nativeUnmap(target);
        setError(GL_INVALID_OPERATION);
        return 0;
    }
    auto &group = *current->group;
    const auto nativeGuest = x86b_guest(ptr);
    std::unique_ptr<GuestBlock> shadow;
    if (!nativeGuest) {
        auto spare = group.spares.end();
        for (auto it = group.spares.begin(); it != group.spares.end(); ++it) {
            if ((*it)->size >= size && (spare == group.spares.end() || (*it)->size < (*spare)->size))
                spare = it;
        }
        if (spare != group.spares.end()) {
            shadow = std::move(*spare);
            group.spares.erase(spare);
        } else shadow = std::make_unique<GuestBlock>(size);
        if (!shadow->address) {
            nativeUnmap(target);
            setError(GL_OUT_OF_MEMORY);
            return 0;
        }
        if (reads) std::memcpy(shadow->data(), ptr, size);
    }
    const auto guest = shadow ? shadow->address : nativeGuest;
    group.mappings.emplace_back(name, Mapping{ptr, std::move(shadow), guest, size, writes, explicitFlush});
    return guest;
}

void recycleMapping(ShareGroup &group, GLuint name) {
    auto found = group.find(name);
    if (found == group.mappings.end()) return;
    auto &shadow = found->second.shadow;
    constexpr size_t maxCached = 32 * 1024 * 1024;
    size_t cached = 0;
    for (const auto &block : group.spares) cached += block->size;
    if (shadow && group.spares.size() < 8 && shadow->size <= maxCached - cached)
        group.spares.push_back(std::move(shadow));
    group.mappings.erase(found);
}

Context *getContext(x86b_gptr token) {
    auto found = contexts.find(token);
    return found == contexts.end() ? nullptr : found->second.get();
}

void logDebug(GLenum, GLenum, GLuint id, GLenum, GLsizei length, const GLchar *message, const void *) {
    std::fprintf(stderr, "x86bridge GL message %u: %.*s\n", id, length < 0 ? int(std::strlen(message)) : length, message);
}

template<Id id, size_t index, class T>
T glArgument(x86b_thread *t, unsigned wordIndex) {
    if constexpr (std::is_same_v<T, GLsync>) {
        return static_cast<GLsync>(getHandle('y', x86b_arg(t, wordIndex)));
    } else if constexpr (((id == Id::glAttachObjectARB || id == Id::glDetachObjectARB) && index < 2) ||
                         (index == 0 && (id == Id::glBindAttribLocationARB || id == Id::glCompileShaderARB ||
                          id == Id::glDeleteObjectARB || id == Id::glGetInfoLogARB ||
                          id == Id::glGetObjectParameterivARB || id == Id::glGetUniformLocationARB ||
                          id == Id::glLinkProgramARB || id == Id::glShaderSourceARB ||
                          id == Id::glUseProgramObjectARB || id == Id::glValidateProgramARB))) {
        // macOS declares these ARB object IDs as void*, but returns the same
        // numeric names as the core GLuint APIs. Keep guest/native IDs unified.
        return reinterpret_cast<GLhandleARB>(uintptr_t(x86b_arg(t, wordIndex)));
    } else if constexpr (std::is_pointer_v<T>) {
        constexpr auto binding = []() -> int {
            if constexpr ((id == Id::glVertexAttribPointer && index == 5) ||
                          ((id == Id::glVertexPointer || id == Id::glTexCoordPointer) && index == 3))
                return int(Binding::Array);
            if constexpr (((id == Id::glDrawRangeElements || id == Id::glDrawRangeElementsBaseVertex) && index == 5)
                          || (id == Id::glDrawElements && index == 3))
                return int(Binding::Element);
            if constexpr ((id == Id::glGetTexImage && index == 4) ||
                          (id == Id::glGetCompressedTexImage && index == 2) ||
                          (id == Id::glReadPixels && index == 6))
                return int(Binding::PixelPack);
            if constexpr ((id == Id::glTexImage2D && index == 8) ||
                          (id == Id::glTexImage3D && index == 9) ||
                          (id == Id::glTexSubImage2D && index == 8) ||
                          (id == Id::glCompressedTexImage2D && index == 7) ||
                          (id == Id::glCompressedTexImage3D && index == 8))
                return int(Binding::PixelUnpack);
            return -1;
        }();
        const auto value = x86b_arg(t, wordIndex);
        if constexpr (binding >= 0)
            if (value && hasBinding(Binding(binding))) return reinterpret_cast<T>(uintptr_t(value));
        return pointerArg<T>(value);
    } else {
        return arg<T>(t, wordIndex);
    }
}

template<Id id, class Signature> struct GLThunk;
template<Id id, class R, class... Args> struct GLThunk<id, R(Args...)> {
    using Fn = R (*)(Args...);
    static constexpr unsigned bytes = (0 + ... + words<Args>) * 4;

    template<size_t... I>
    static auto arguments(x86b_thread *t, std::index_sequence<I...>) {
        constexpr std::array<unsigned, sizeof...(Args) + 1> widths{0, words<Args>...};
        constexpr auto indices = [](auto lengths) {
            for (size_t i = 1; i < lengths.size(); ++i) lengths[i] += lengths[i - 1];
            return lengths;
        }(widths);
        return std::tuple<Args...>{glArgument<id, I, Args>(t, indices[I])...};
    }

    static uint32_t call(x86b_thread *t, void *native) {
        guestGLBarrier();
        ++glCalls;
        if constexpr (id == Id::glBindVertexArray || id == Id::glGenVertexArrays ||
                      id == Id::glDeleteVertexArrays) {
            if (current && current->legacy) {
                if constexpr (id == Id::glBindVertexArray)
                    ::glBindVertexArrayAPPLE(arg<GLuint>(t, 0));
                if constexpr (id == Id::glGenVertexArrays)
                    ::glGenVertexArraysAPPLE(arg<GLsizei>(t, 0), arg<GLuint *>(t, 1));
                if constexpr (id == Id::glDeleteVertexArrays)
                    ::glDeleteVertexArraysAPPLE(arg<GLsizei>(t, 0), arg<const GLuint *>(t, 1));
                if constexpr (id != Id::glGenVertexArrays) current->cache.fill(-1);
                return bytes;
            }
        }
        const auto fn = reinterpret_cast<Fn>(native);
        if constexpr (id == Id::glMapBuffer || id == Id::glMapBufferARB) {
            const auto target = arg<GLenum>(t, 0), access = arg<GLenum>(t, 1);
            result(t, 0);
            if (!current) return bytes;
            const auto name = boundBuffer(target);
            const auto size = bufferParam(target, GL_BUFFER_SIZE);
            const bool writes = access == GL_WRITE_ONLY || access == GL_READ_WRITE;
            const bool explicitFlush = current->appleFlush &&
                bufferParam(target, GL_BUFFER_FLUSHING_UNMAP_APPLE) == GL_FALSE;
            std::lock_guard lock(current->group->mutex);
            const bool preserve = access == GL_WRITE_ONLY && !explicitFlush;
            if (preserve && current->appleFlush &&
                bufferParam(target, GL_BUFFER_SERIALIZED_MODIFY_APPLE) == GL_FALSE) {
                setError(GL_INVALID_OPERATION);
                return bytes;
            }
            auto *ptr = fn(target, preserve ? GL_READ_WRITE : access);
            result(t, shadowMapping(target, name, ptr, size > 0 ? size_t(size) : 0,
                preserve || access == GL_READ_ONLY || access == GL_READ_WRITE, writes, explicitFlush));
        } else if constexpr (id == Id::glMapBufferRange) {
            const auto target = arg<GLenum>(t, 0);
            const auto offset = arg<GLintptr>(t, 1);
            const auto length = arg<GLsizeiptr>(t, 2);
            const auto flags = arg<GLbitfield>(t, 3);
            result(t, 0);
            if (!current) return bytes;
            if (flags & (GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT)) {
                setError(GL_INVALID_OPERATION);
                return bytes;
            }
            const bool writes = flags & GL_MAP_WRITE_BIT;
            const bool explicitFlush = flags & GL_MAP_FLUSH_EXPLICIT_BIT;
            const bool preserve = writes && !(flags & (GL_MAP_READ_BIT | GL_MAP_INVALIDATE_BUFFER_BIT |
                                                       GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT));
            if (preserve && (flags & GL_MAP_UNSYNCHRONIZED_BIT)) {
                setError(GL_INVALID_OPERATION);
                return bytes;
            }
            const auto name = boundBuffer(target);
            std::lock_guard lock(current->group->mutex);
            auto *ptr = fn(target, offset, length, preserve ? flags | GL_MAP_READ_BIT : flags);
            result(t, shadowMapping(target, name, ptr, length > 0 ? size_t(length) : 0,
                preserve || (flags & GL_MAP_READ_BIT), writes, explicitFlush));
        } else if constexpr (id == Id::glUnmapBuffer || id == Id::glUnmapBufferARB) {
            const auto target = arg<GLenum>(t, 0);
            if (!current) {
                result(t, GL_FALSE);
                return bytes;
            }
            const auto name = boundBuffer(target);
            auto &group = *current->group;
            std::lock_guard lock(group.mutex);
            auto found = group.find(name);
            if (found != group.mappings.end()) {
                const auto &mapping = found->second;
                if (mapping.shadow && mapping.writes && !mapping.explicitFlush)
                    std::memcpy(mapping.native, mapping.shadow->data(), mapping.size);
            }
            result(t, fn(target));
            recycleMapping(group, name);
        } else if constexpr (id == Id::glFlushMappedBufferRange || id == Id::glFlushMappedBufferRangeAPPLE) {
            const auto target = arg<GLenum>(t, 0);
            const auto offset = arg<GLintptr>(t, 1);
            const auto length = arg<GLsizeiptr>(t, 2);
            if (!current) return bytes;
            const auto name = boundBuffer(target);
            auto &group = *current->group;
            std::lock_guard lock(group.mutex);
            auto found = group.find(name);
            if (found != group.mappings.end()) {
                const auto &mapping = found->second;
                constexpr bool apple = id == Id::glFlushMappedBufferRangeAPPLE;
                if (mapping.shadow && mapping.writes && (apple || mapping.explicitFlush) &&
                    offset >= 0 && length > 0 && size_t(offset) <= mapping.size &&
                    size_t(length) <= mapping.size - size_t(offset))
                    std::memcpy(static_cast<char *>(mapping.native) + offset,
                                static_cast<char *>(mapping.shadow->data()) + offset, length);
            }
            fn(target, offset, length);
        } else if constexpr (id == Id::glDeleteBuffers || id == Id::glDeleteBuffersARB) {
            const auto count = arg<GLsizei>(t, 0);
            const auto *names = arg<const GLuint *>(t, 1);
            fn(count, names);
            if (current && names && count > 0) {
                auto &group = *current->group;
                std::lock_guard lock(group.mutex);
                for (GLsizei i = 0; i < count; ++i) recycleMapping(group, names[i]);
                current->cache.fill(-1);
            }
        } else if constexpr (id == Id::glGetBufferPointerv) {
            const auto target = arg<GLenum>(t, 0), pname = arg<GLenum>(t, 1);
            auto *out = arg<x86b_gptr *>(t, 2);
            if (!current || !out) return bytes;
            void *ptr = nullptr;
            fn(target, pname, &ptr);
            if (pname == GL_BUFFER_MAP_POINTER) {
                auto &group = *current->group;
                const auto name = boundBuffer(target);
                std::lock_guard lock(group.mutex);
                auto found = group.find(name);
                *out = found != group.mappings.end() ? found->second.guest : x86b_guest(ptr);
            }
        } else if constexpr (id == Id::glGetTexParameterPointervAPPLE) {
            if (auto *out = arg<x86b_gptr *>(t, 2)) {
                void *ptr = nullptr;
                fn(arg<GLenum>(t, 0), arg<GLenum>(t, 1), &ptr);
                *out = x86b_guest(ptr);
            }
        } else if constexpr (id == Id::glShaderSource || id == Id::glShaderSourceARB) {
            using Shader = std::tuple_element_t<0, std::tuple<Args...>>;
            auto shader = glArgument<id, 0, Shader>(t, 0);
            const auto count = arg<GLsizei>(t, 1);
            const auto *strings = arg<const x86b_gptr *>(t, 2);
            const auto *lengths = arg<const GLint *>(t, 3);
            std::array<const GLchar *, 16> local{};
            std::vector<const GLchar *> large;
            if (count > GLsizei(local.size())) large.resize(count);
            auto *translated = large.empty() ? local.data() : large.data();
            if (strings)
                for (GLsizei i = 0; i < count; ++i) translated[i] = pointerArg<const GLchar *>(strings[i]);
            if (strings || count <= 0) fn(shader, count, translated, lengths);
            else setError(GL_INVALID_VALUE);
        } else if constexpr (id == Id::glGetString || id == Id::glGetStringi) {
            const auto *value = std::apply(fn, arguments(t, std::index_sequence_for<Args...>{}));
            result(t, stableString(reinterpret_cast<const char *>(value)));
        } else if constexpr (id == Id::glDebugMessageCallbackARB || id == Id::glDebugMessageCallback) {
            using NativeDebug = void (*)(DebugProc, const void *);
            reinterpret_cast<NativeDebug>(native)(x86b_arg(t, 0) ? logDebug : nullptr, nullptr);
        } else if constexpr (id == Id::glGetError) {
            if (current && current->bridgeError != GL_NO_ERROR) {
                result(t, current->bridgeError);
                current->bridgeError = GL_NO_ERROR;
            } else result(t, fn());
        } else if constexpr (id == Id::glBufferStorage) {
            // No supported driver can share persistent mappings with the guest.
            setError(GL_INVALID_OPERATION);
        } else {
            auto decoded = arguments(t, std::index_sequence_for<Args...>{});
            if constexpr (std::is_void_v<R>) {
                std::apply(fn, decoded);
                if constexpr (id == Id::glDeleteSync) forgetHandle('y', x86b_arg(t, 0));
                if constexpr (id == Id::glBindBuffer || id == Id::glBindBufferARB) {
                    if (current) {
                        switch (std::get<0>(decoded)) {
                            case GL_ARRAY_BUFFER: current->cache[unsigned(Binding::Array)] = -1; break;
                            case GL_ELEMENT_ARRAY_BUFFER: current->cache[unsigned(Binding::Element)] = -1; break;
                            case GL_PIXEL_PACK_BUFFER: current->cache[unsigned(Binding::PixelPack)] = -1; break;
                            case GL_PIXEL_UNPACK_BUFFER: current->cache[unsigned(Binding::PixelUnpack)] = -1; break;
                            default: break;
                        }
                    }
                }
                if constexpr (id == Id::glBindVertexArray || id == Id::glDeleteVertexArrays ||
                              id == Id::glPopClientAttrib)
                    if (current) current->cache.fill(-1);
            } else {
                auto value = std::apply(fn, decoded);
                if constexpr (std::is_same_v<R, GLsync>) result(t, saveHandle('y', value));
                else if constexpr (std::is_same_v<R, GLhandleARB>) result(t, uintptr_t(value));
                else scalarResult(t, value);
            }
        }
        return bytes;
    }
};

#define GL_FUNC(group, required, ret, name, args, params) {#name, GLThunk<Id::name, ret args>::call},
#define GL_FUNC_VOID(group, required, name, args, call) GL_FUNC(group, required, void, name, args, call)
Entry entries[]{
#include "../../public/togl/linuxwin/glfuncs.h"
#include "gl_extra.inl"
};
#undef GL_FUNC_VOID
#undef GL_FUNC
#undef GL_EXT
#undef HAVE_GL_ARB_SYNC

std::mutex procMutex;
} // namespace

bool glOffscreen() {
    const char *driver = SDL_GetCurrentVideoDriver();
    return driver && std::strcmp(driver, "offscreen") == 0;
}

GLBinding glCurrentBinding() {
    return current ? current->binding : GLBinding{};
}

void *glNativeProc(const char *name) {
    return nativeProc(name);
}

void glRecordAttribute(SDL_GLattr attr, int value) {
    switch (attr) {
        case SDL_GL_CONTEXT_PROFILE_MASK: requestedProfile = value; break;
        case SDL_GL_CONTEXT_MAJOR_VERSION: requestedMajor = value; break;
        case SDL_GL_CONTEXT_MINOR_VERSION: requestedMinor = value; break;
        case SDL_GL_SHARE_WITH_CURRENT_CONTEXT: shareCurrent = value != 0; break;
        default: break;
    }
}

x86b_gptr glCreate(SDL_Window *window) {
    if (!window) {
        SDL_SetError("SDL_GL_CreateContext needs an SDL window");
        return 0;
    }
    auto record = std::make_unique<Context>();
    record->group = shareCurrent && current ? current->group : std::make_shared<ShareGroup>();
    if (glOffscreen()) {
        // A drawable-free compatibility context can render to FBOs without
        // connecting a Cocoa window to the desktop.
        const auto profile = requestedProfile == SDL_GL_CONTEXT_PROFILE_CORE ?
            ((requestedMajor > 3 || (requestedMajor == 3 && requestedMinor > 2))
                ? kCGLOGLPVersion_GL4_Core : kCGLOGLPVersion_3_2_Core) : kCGLOGLPVersion_Legacy;
        if (requestedProfile == SDL_GL_CONTEXT_PROFILE_ES || requestedMajor > 4 ||
            (requestedMajor == 4 && requestedMinor > 1)) {
            SDL_SetError("Requested profile is unavailable in offscreen CGL");
            return 0;
        }
        const CGLPixelFormatAttribute attributes[]{kCGLPFAAccelerated, kCGLPFAOpenGLProfile,
            CGLPixelFormatAttribute(profile), CGLPixelFormatAttribute(0)};
        CGLPixelFormatObj format = nullptr;
        GLint count = 0;
        auto status = CGLChoosePixelFormat(attributes, &format, &count);
        if (!status && format) {
            status = CGLCreateContext(format, shareCurrent && current ? current->offscreen : nullptr, &record->offscreen);
            CGLReleasePixelFormat(format);
        }
        if (status || !record->offscreen || CGLSetCurrentContext(record->offscreen) != kCGLNoError) {
            if (record->offscreen) CGLReleaseContext(record->offscreen);
            SDL_SetError("Failed to initialize offscreen CGL context");
            return 0;
        }
    } else {
        record->native = SDL_GL_CreateContext(window);
        if (!record->native) return 0;
    }
    std::lock_guard lock(contextsMutex);
    const auto token = nextContext++;
    record->binding = {window, token};
    current = record.get();
    const auto getString = reinterpret_cast<GetStringProc>(nativeProc("glGetString"));
    const auto *version = getString ? reinterpret_cast<const char *>(getString(GL_VERSION)) : nullptr;
    record->legacy = version && version[0] == '2';
    record->appleFlush = record->legacy && hasExtension("GL_APPLE_flush_buffer_range");
    contexts.emplace(token, std::move(record));
    return token;
}

int glMakeCurrent(SDL_Window *window, x86b_gptr token) {
    std::lock_guard lock(contextsMutex);
    auto *next = token ? getContext(token) : nullptr;
    if (token && !next) return SDL_SetError("Invalid SDL GL context");
    int status;
    if ((next && next->offscreen) || (!next && current && current->offscreen)) {
        status = CGLSetCurrentContext(next ? next->offscreen : nullptr) == kCGLNoError ?
            0 : SDL_SetError("CGLSetCurrentContext failed");
    } else {
        status = SDL_GL_MakeCurrent(window, next ? next->native : nullptr);
    }
    if (!status) {
        current = next;
        if (current) current->cache.fill(-1);
    }
    return status;
}

void glDelete(x86b_gptr token) {
    std::lock_guard lock(contextsMutex);
    auto *context = getContext(token);
    if (!context) return;
    if (context->offscreen) {
        if (current == context) CGLSetCurrentContext(nullptr);
        CGLReleaseContext(context->offscreen);
    } else {
        SDL_GL_DeleteContext(context->native);
    }
    if (current == context) current = nullptr;
    contexts.erase(token);
}

void glShutdown() {
    while (!contexts.empty()) glDelete(contexts.begin()->first);
    clearHandles("y");
    requestedProfile = 0;
    requestedMajor = 2;
    requestedMinor = 1;
    shareCurrent = false;
    std::lock_guard lock(procMutex);
    for (auto &entry : entries) entry.guest = 0;
    // The framework stays loaded as long as its function addresses can be in stubs.
}

x86b_gptr glProc(const char *name) {
    if (!name || !current || std::strcmp(name, "glBufferStorage") == 0) return 0;
    if (current->legacy && (std::strcmp(name, "glMapBufferRange") == 0 ||
                           std::strcmp(name, "glFlushMappedBufferRange") == 0)) return 0;
    std::lock_guard lock(procMutex);
    for (auto &entry : entries) {
        if (std::strcmp(entry.name, name) != 0) continue;
        const auto native = nativeProc(name);
        if (!native) return 0;
        if (!entry.guest) entry.guest = x86b_make_host_stub(entry.call, native, entry.name);
        return entry.guest;
    }
    return 0;
}
} // namespace x86b_platform
