#include "../runner/quiet_crashes.h"
#include "x86bridge_platform.h"
#include "x86bridge_togl.h"

#include <OpenGL/OpenGL.h>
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

    const auto context = CGLGetCurrentContext();
    const auto adapter = call("togl.dll", "Direct3DCreate9", {32});
    require(adapter && call("togl.dll", "?GetAdapterCount@IDirect3D9@@QAGIXZ", {adapter}, X86B_STDCALL),
            "D3D9 adapter");
    require(context && CGLGetCurrentContext() == context, "Display probe restores the guest CGL context");
    // PE32 D3DPRESENT_PARAMETERS for a 640x480 window with a depth buffer.
    const uint32_t parameters[]{640, 480, 22, 1, 0, 0, 1, window, 1, 1, 75, 0, 0, 0x80000000};
    memcpy(words, parameters, sizeof(parameters));
    d3d("?CreateDevice@IDirect3D9@@QAGJIW4_D3DDEVTYPE@@PAXKPAU_D3DPRESENT_PARAMETERS_@@PAPAUIDirect3DDevice9@@@Z",
        {adapter, 0, 1, window, 0, memory, memory + 64});
    const auto device = words[16];
    require(device != 0, "D3D9 device proxy");

    const char *setting = std::getenv("X86B_TOGL_BATCH");
    const bool batch = !setting || strcmp(setting, "0") != 0;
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
        struct Point { float x, y, z; uint32_t color; };
        constexpr uint32_t red = 0xffff0000;  // D3DCOLOR ARGB, stored as BGRA.
        const Point points[]{{-0.8f, -0.8f, 0.5f, red}, {0.8f, -0.8f, 0.5f, red}, {0.0f, 0.8f, 0.5f, red}};
        memcpy(x86b_host(words[22]), points, sizeof(points));
        buffer("?UnlockActualSize@IDirect3DVertexBuffer9@@QAEXIPBX@Z", vertexBuffer, {sizeof(points), 0});

        d3d("?CreateIndexBuffer@IDirect3DDevice9@@QAGJIKW4_D3DFORMAT@@W4_D3DPOOL@@PAPAUIDirect3DIndexBuffer9@@PAPAX@Z",
            {device, 256, 0x208, 101, 0, memory + 92, 0});
        const auto indexBuffer = words[23];
        buffer("?Lock@IDirect3DIndexBuffer9@@QAEJIIPAPAXK@Z", indexBuffer, {0, 6, memory + 88, 0x2000});
        const uint16_t indices[]{0,1,2};
        memcpy(x86b_host(words[22]), indices, sizeof(indices));
        buffer("?UnlockActualSize@IDirect3DIndexBuffer9@@QAEXIPBX@Z", indexBuffer, {sizeof(indices), 0});

        // D3D9 vs_2_0 passes position and color through unchanged.
        const uint32_t vs[]{
            0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
            0x0200001f, 0x8000000a, 0x900f0001,
            0x02000001, 0xc00f0000, 0x90e40000,
            0x02000001, 0xd00f0000, 0x90e40001, 0x0000ffff
        };
        // D3D9 ps_2_0 multiplies the interpolated color by c0.
        const uint32_t ps[]{
            0xffff0200, 0x0200001f, 0x80000000, 0x900f0000,
            0x03000005, 0x800f0800, 0x90e40000, 0xa0e40000, 0x0000ffff
        };
        const uint32_t decl[]{0, 2, 12 << 16, 4 | (10 << 16), 255, 17};
        memcpy(words + 32, vs, sizeof(vs));
        memcpy(words + 48, ps, sizeof(ps));
        memcpy(words + 64, decl, sizeof(decl));
        memcpy(words + 72, "probe", 6);
        d3d("?CreateVertexShader@IDirect3DDevice9@@QAGJPBKPAPAUIDirect3DVertexShader9@@PBDPAD@Z",
            {device, memory + 128, memory + 96, memory + 288, memory + 288});
        d3d("?CreatePixelShader@IDirect3DDevice9@@QAGJPBKPAPAUIDirect3DPixelShader9@@PBDPADPBI@Z",
            {device, memory + 192, memory + 100, memory + 288, memory + 288, 0});
        d3d("?CreateVertexDeclaration@IDirect3DDevice9@@QAGJPBU_D3DVERTEXELEMENT9@@PAPAUIDirect3DVertexDeclaration9@@@Z",
            {device, memory + 256, memory + 104});
        constexpr auto renderState = "?SetRenderState@IDirect3DDevice9@@QAGJW4_D3DRENDERSTATETYPE@@K@Z";
        const auto *thread = x86b_current_thread();
        // Refill the command buffer several times before a synchronous call.
        const auto start = x86b_host_calls(thread);
        for (int i = 0; i < 2300; ++i) d3d(renderState, {device, 7, uint32_t(i % 2)});
        const auto crossings = x86b_host_calls(thread) - start;
        require(batch ? crossings > 0 && crossings < 10 : crossings == 2300,
                "Bounded batch fallback");
        d3d("?GetRenderTarget@IDirect3DDevice9@@QAGJKPAPAUIDirect3DSurface9@@@Z", {device, 0, memory + 108});
        const auto beforeBindings = x86b_host_calls(thread);
        d3d("?SetVertexShaderNonInline@IDirect3DDevice9@@QAGJPAUIDirect3DVertexShader9@@@Z", {device, words[24]});
        d3d("?SetPixelShaderNonInline@IDirect3DDevice9@@QAGJPAUIDirect3DPixelShader9@@@Z", {device, words[25]});
        d3d("?SetVertexDeclarationNonInline@IDirect3DDevice9@@QAGJPAUIDirect3DVertexDeclaration9@@@Z", {device, words[26]});
        buffer("?SetStreamSourceNonInline@IDirect3DDevice9@@QAEJIPAUIDirect3DVertexBuffer9@@II@Z",
               device, {0, vertexBuffer, 0, 16});
        d3d("?SetIndicesNonInline@IDirect3DDevice9@@QAGJPAUIDirect3DIndexBuffer9@@@Z", {device, indexBuffer});
        d3d(renderState, {device, 22, 1});
        d3d(renderState, {device, 7, 0});
        constexpr uint32_t constantsOffset = 320;
        const float tint[]{1, 1, 1, 1};
        memcpy(words + constantsOffset / 4, tint, sizeof(tint));
        d3d("?SetPixelShaderConstantFNonInline@IDirect3DDevice9@@QAGJIPBMI@Z",
            {device, 0, memory + constantsOffset, 1});
        memset(words + constantsOffset / 4, 0, sizeof(tint));
        require(x86b_host_calls(thread) - beforeBindings == (batch ? 0 : 8), "Binding crossings");
        d3d("?DrawIndexedPrimitive@IDirect3DDevice9@@QAGJW4_D3DPRIMITIVETYPE@@HIIII@Z", {device, 4, 0, 0, 3, 0, 1});
        d3d(lock, {words[27], memory + 76, 0, 0x10});
        const auto *target = static_cast<const uint8_t *>(x86b_host(words[20]));
        auto *pixel = target + 240 * words[19] + 320 * 4;
        require(pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 255, "Packed D3D vertex color readback");
        d3d(unlock, {words[27]});
        call("togl.dll", "X86BridgeToGLRelease", {words[27], 0});
        for (const auto resource : {words[24], words[25], words[26], indexBuffer})
            call("togl.dll", "X86BridgeToGLRelease", {resource, 0});

        for (const auto object : {vertexBuffer, surface})
            call("togl.dll", "X86BridgeToGLRelease", {object, 0});
        // Release must replay the pending binding before it frees the proxy.
        d3d("?SetTextureNonInline@IDirect3DDevice9@@QAGJKPAUIDirect3DBaseTexture9@@@Z", {device, 0, texture});
        call("togl.dll", "X86BridgeToGLRelease", {texture, 0});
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
