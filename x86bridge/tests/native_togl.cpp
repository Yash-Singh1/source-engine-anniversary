#include "../runner/quiet_crashes.h"
#include "x86bridge_platform.h"
#include "x86bridge_togl.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <thread>

namespace {
uint32_t call(const char *dll, const char *name, std::initializer_list<uint32_t> args,
              x86b_conv convention = X86B_CDECL, uint32_t self = 0) {
    const auto address = x86b_togl_resolve(dll, name, 0, nullptr);
    if (!address) {
        fprintf(stderr, "Missing %s!%s\n", dll, name);
        abort();
    }
    const x86b_call_desc desc{convention, X86B_RET_U32, self, 0, 0, args.begin(), uint32_t(args.size())};
    return x86b_call(address, &desc).u32;
}

void require(bool condition, const char *operation) {
    if (!condition) {
        fprintf(stderr, "%s failed\n", operation);
        exit(1);
    }
}

void d3d(const char *symbol, std::initializer_list<uint32_t> args) {
    require(call("togl.dll", symbol, args, X86B_STDCALL) == 0, symbol);
}

void buffer(const char *symbol, uint32_t self, std::initializer_list<uint32_t> args) {
    require(call("togl.dll", symbol, args, X86B_THISCALL, self) == 0, symbol);
}
} // namespace

int main(int argc, char **argv) {
    x86bridge::quietCrashes();
    require(!x86b_init() && !x86b_platform_init() && x86b_togl_init(argc, argv), "Bridge setup");
    const auto memory = x86b_map(0, 4096, X86B_PROT_R | X86B_PROT_W);
    require(memory != 0, "Guest scratch allocation");
    auto *words = static_cast<uint32_t *>(x86b_host(memory));

    // The SDL stub uses a drawable-free CGL context with the offscreen driver.
    require(call("sdl2.dll", "SDL_Init", {0x20}) == 0, "SDL video");
    memcpy(words, "offscreen", 10);
    const auto window = call("sdl2.dll", "SDL_CreateWindow", {memory, 0, 0, 640, 480, 0xa});
    require(window && call("sdl2.dll", "SDL_GL_CreateContext", {window}), "CGL setup");

    const auto adapter = call("togl.dll", "Direct3DCreate9", {32});
    require(adapter && call("togl.dll", "?GetAdapterCount@IDirect3D9@@QAGIXZ", {adapter}, X86B_STDCALL),
            "D3D9 adapter");
    // PE32 D3DPRESENT_PARAMETERS for a 640x480 window with a depth buffer.
    const uint32_t parameters[]{640, 480, 22, 1, 0, 0, 1, window, 1, 1, 75, 0, 0, 0x80000000};
    memcpy(words, parameters, sizeof(parameters));
    d3d("?CreateDevice@IDirect3D9@@QAGJIW4_D3DDEVTYPE@@PAXKPAU_D3DPRESENT_PARAMETERS_@@PAPAUIDirect3DDevice9@@@Z",
        {adapter, 0, 1, window, 0, memory, memory + 64});
    const auto device = words[16];
    require(device != 0, "D3D9 device proxy");

    call("togl.dll", "?ReleaseThreadOwnership@IDirect3DDevice9@@QAGXXZ", {device}, X86B_STDCALL);
    std::thread render([&] {
        call("togl.dll", "?AcquireThreadOwnership@IDirect3DDevice9@@QAGXXZ", {device}, X86B_STDCALL);
        d3d("?CreateTexture@IDirect3DDevice9@@QAGJIIIKW4_D3DFORMAT@@W4_D3DPOOL@@PAPAUIDirect3DTexture9@@PAPAXPAD@Z",
            {device, 8, 8, 1, 0, 21, 0, memory + 68, 0, 0});
        const auto texture = words[17];
        d3d("?GetSurfaceLevel@IDirect3DTexture9@@QAGJIPAPAUIDirect3DSurface9@@@Z", {texture, 0, memory + 72});
        const auto surface = words[18];
        constexpr auto lock = "?LockRect@IDirect3DSurface9@@QAGJPAU_D3DLOCKED_RECT@@PBUtagRECT@@K@Z";
        constexpr auto unlock = "?UnlockRect@IDirect3DSurface9@@QAGJXZ";
        d3d(lock, {surface, memory + 76, 0, 0});
        require(words[19] == 32 && words[20], "Guest texture pitch and address");
        memset(x86b_host(words[20]), 0x5a, 8 * 8 * 4);
        d3d(unlock, {surface});
        d3d(lock, {surface, memory + 76, 0, 0x10});
        require(words[19] == 32 && words[20], "Guest readback pitch and address");
        const auto *pixels = static_cast<const uint8_t *>(x86b_host(words[20]));
        for (size_t i = 0; i < 8 * 8 * 4; ++i)
            require(pixels[i] == 0x5a, "Texture readback");
        d3d(unlock, {surface});

        buffer("?CreateVertexBuffer@IDirect3DDevice9@@QAEJIKKW4_D3DPOOL@@PAPAUIDirect3DVertexBuffer9@@PAPAX@Z",
               device, {256, 0x208, 0, 0, memory + 84, 0});
        const auto vertexBuffer = words[21];
        buffer("?Lock@IDirect3DVertexBuffer9@@QAEJIIPAPAXK@Z", vertexBuffer, {0, 64, memory + 88, 0x2000});
        require(words[22] != 0, "Vertex buffer guest shadow");
        memset(x86b_host(words[22]), 0x12, 32);
        buffer("?UnlockActualSize@IDirect3DVertexBuffer9@@QAEXIPBX@Z", vertexBuffer, {32, 0});

        for (const auto object : {vertexBuffer, surface, texture})
            call("togl.dll", "X86BridgeToGLRelease", {object, 0});
        // The native renderer processes deferred texture deletes at Present.
        d3d("?Present@IDirect3DDevice9@@QAGJPBUtagRECT@@0PAXPBU_RGNDATA@@@Z", {device, 0, 0, 0, 0});
        call("togl.dll", "?ReleaseThreadOwnership@IDirect3DDevice9@@QAGXXZ", {device}, X86B_STDCALL);
    });
    render.join();
    call("togl.dll", "?AcquireThreadOwnership@IDirect3DDevice9@@QAGXXZ", {device}, X86B_STDCALL);
    call("togl.dll", "X86BridgeToGLRelease", {device, 0});
    call("togl.dll", "X86BridgeToGLRelease", {adapter, 0});

    x86b_platform_shutdown();
    x86b_shutdown();
}
