// i686 test shader library compiled against the Mapbase v7.0 SDK headers with the defines of
// SDK shader libraries (FAST_MATERIALVAR_ACCESS: material variables are read inline), with no
// CRT. It exports ShaderDLL004 with one shader that calls the material system back through
// the generated adapters (IShaderSystem, IShaderInit, IShaderShadow, IShaderDynamicAPI,
// IMaterialVar) and keeps per-material state. Built by bridge/CMakeLists.txt; run by
// bridge_shader_tests.
#include "tier1/interface.h"
#include "materialsystem/IShader.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/ishaderapi.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/materialsystem_config.h"
#include "shaderapi/ishaderdynamic.h"
#include "shaderapi/ishadershadow.h"
#include "shaderapi/commandbuffer.h"
#include "shaderlib/BaseShader.h"
#include "../../../materialsystem/IShaderSystem.h"

extern "C" {
int _fltused = 0;
int __cdecl _purecall() { __builtin_trap(); }
void *__cdecl memcpy(void *d, const void *s, size_t n) {
    char *dc = (char *)d;
    const char *sc = (const char *)s;
    while (n--) *dc++ = *sc++;
    return d;
}
void *__cdecl memset(void *d, int c, size_t n) {
    char *dc = (char *)d;
    while (n--) *dc++ = (char)c;
    return d;
}
int __stdcall DllMain(void *, unsigned, void *) { return 1; }
}
void operator delete(void *, unsigned int) noexcept {}
void operator delete(void *) noexcept {}

static int same(const char *a, const char *b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

// What the host's calls into this library saw, read back through bt_shader_log().
static char g_log[1024];
static int g_log_len;
static void put(const char *s) {
    while (*s && g_log_len < (int)sizeof(g_log) - 1) g_log[g_log_len++] = *s++;
    g_log[g_log_len] = 0;
}
static void put_int(int v) {
    char buf[16];
    int n = 0;
    unsigned u = v < 0 ? (unsigned)-v : (unsigned)v;
    do buf[n++] = (char)('0' + u % 10); while (u /= 10);
    if (v < 0) buf[n++] = '-';
    char out[17];
    for (int i = 0; i < n; ++i) out[i] = buf[n - 1 - i];
    out[n] = 0;
    put(out);
}

static IShaderSystem *g_shaderSystem;
static const MaterialSystem_Config_t *g_config;

// The shader's parameters: the standard ones every shader starts with, then its own.
enum { SCALE = NUM_SHADER_MATERIAL_VARS, ENVMAP, PARAM_COUNT };

class Context : public CBasePerMaterialContextData {
public:
    ~Context() { put("ctxfree;"); }
};
alignas(8) static char g_context_mem[sizeof(Context)];

class Shader : public IShader {
public:
    const char *GetName() const override { return "BtShader"; }
    const char *GetFallbackShader(IMaterialVar **params) const override {
        put("fallback:");
        put_int(params[SCALE]->GetIntValue());
        put(";");
        return params[SCALE]->GetIntValue() == 3 ? "BtFallback" : 0;
    }
    int GetNumParams() const override { return PARAM_COUNT; }
    const char *GetParamName(int i) const override { return i == SCALE ? "$scale" : i == ENVMAP ? "$envmap" : "$std"; }
    const char *GetParamHelp(int) const override { return ""; }
    ShaderParamType_t GetParamType(int) const override { return SHADER_PARAM_TYPE_INTEGER; }
    const char *GetParamDefault(int) const override { return "0"; }
    int GetParamFlags(int) const override { return 0; }
    int GetFlags() const override { return 0; }

    void InitShaderParams(IMaterialVar **params, const char *material) override {
        put("params:");
        put(material);
        // SET_FLAGS: the new value is read back inline.
        params[FLAGS]->SetIntValue(params[FLAGS]->GetIntValue() | MATERIAL_VAR_NOFOG);
        put(":");
        put_int(params[FLAGS]->GetIntValue());
        put(":");
        put_int(params[SCALE]->GetType());
        put(";");
    }

    void InitShaderInstance(IMaterialVar **params, IShaderInit *init, const char *material,
                            const char *group) override {
        put("instance:");
        put(material);
        put(";");
        init->LoadTexture(params[BASETEXTURE], group, 0);
        init->LoadCubeMap(params, params[ENVMAP], 0);
    }

    void DrawElements(IMaterialVar **params, int modulation, IShaderShadow *shadow, IShaderDynamicAPI *api,
                      VertexCompressionType_t, CBasePerMaterialContextData **contextPtr) override {
        if (shadow) {
            shadow->EnableDepthWrites(true);
            shadow->SetVertexShader("bt_vs20", 7);
            shadow->SetPixelShader("bt_ps20b", 0);
            g_shaderSystem->TakeSnapshot();
            put("shadow;");
            return;
        }
        Context *context = static_cast<Context *>(*contextPtr);
        if (!context) {
            *contextPtr = context = new (g_context_mem) Context();
            put("ctxnew;");
        } else {
            put("ctx:");
            put_int(context->m_bMaterialVarsChanged);
            put(":");
            put_int((int)context->m_nVarChangeID);
            put(";");
        }
        context->m_bMaterialVarsChanged = false;

        static const float constants[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        api->SetPixelShaderConstant(4, constants, 2, false);

        VMatrix worldToTexture;
        ITexture *depth = (ITexture *)1;
        const FlashlightState_t &state = api->GetFlashlightStateEx(worldToTexture, &depth);
        put("flashlight:");
        put_int((int)state.m_FarZ);
        put(":");
        put_int(state.m_nSpotlightTextureFrame);
        put(":");
        put_int(state.m_bEnableShadows);
        put(":");
        put_int(depth == 0);
        put(":");
        put_int((int)worldToTexture[1][2]);
        put(";");

        // main: index, a subroutine, a constant by address; sub: a texture handle, a jump to
        // sub2: an inline constant.
        static float byAddress[4] = {9, 10, 11, 12};
        static int sub2[] = {CBCMD_SET_PIXEL_SHADER_FLOAT_CONST, 3, 1, 0, 0, 0, 0, CBCMD_END};
        static int sub[] = {CBCMD_BIND_SHADERAPI_TEXTURE_HANDLE, 2, 77, CBCMD_JUMP, 0};
        static int main[] = {CBCMD_SET_PSHINDEX, 9, CBCMD_JSR, 0, CBCMD_SET_VERTEX_SHADER_FLOAT_CONST_REF, 6, 1, 0,
                             CBCMD_END};
        float values[4] = {13, 14, 15, 16};
        memcpy(&sub2[3], values, sizeof(values));
        sub[4] = (int)sub2;
        main[3] = (int)sub;
        main[7] = (int)byAddress;
        api->ExecuteCommandBuffer((uint8 *)main);

        put("config:");
        put_int(g_config->dxSupportLevel);
        put(";");
        g_shaderSystem->DrawSnapshot(true);
    }

    int ComputeModulationFlags(IMaterialVar **params, IShaderDynamicAPI *) override {
        return params[SCALE]->GetIntValue();
    }
    bool NeedsPowerOfTwoFrameBufferTexture(IMaterialVar **, bool) const override { return false; }
    bool NeedsFullFrameBufferTexture(IMaterialVar **, bool) const override { return false; }
    bool IsTranslucent(IMaterialVar **params) const override {
        return (params[FLAGS]->GetIntValue() & MATERIAL_VAR_TRANSLUCENT) != 0;
    }
};
alignas(8) static char g_shader_mem[sizeof(Shader)];

class ShaderDLL : public IShaderDLLInternal {
public:
    bool Connect(CreateInterfaceFn factory, bool) override {
        g_shaderSystem = (IShaderSystem *)factory(SHADERSYSTEM_INTERFACE_VERSION, 0);
        g_config = (const MaterialSystem_Config_t *)factory(MATERIALSYSTEM_CONFIG_VERSION, 0);
        put("connect:");
        put_int(g_config ? g_config->dxSupportLevel : -1);
        put(";");
        return g_shaderSystem && g_config;
    }
    void Disconnect(bool) override { put("disconnect;"); }
    int ShaderCount() const override { return 1; }
    IShader *GetShader(int i) override { return i == 0 ? (Shader *)g_shader_mem : 0; }
};
alignas(8) static char g_dll_mem[sizeof(ShaderDLL)];

extern "C" __declspec(dllexport) const char *__cdecl bt_shader_log() { return g_log; }

extern "C" __declspec(dllexport) void *__cdecl CreateInterface(const char *name, int *rc) {
    static ShaderDLL *dll;
    if (!dll) {
        new (g_shader_mem) Shader();
        dll = new (g_dll_mem) ShaderDLL();
    }
    void *result = same(name, SHADER_DLL_INTERFACE_VERSION) ? (IShaderDLLInternal *)dll : 0;
    if (rc) *rc = result ? IFACE_OK : IFACE_FAILED;
    return result;
}
