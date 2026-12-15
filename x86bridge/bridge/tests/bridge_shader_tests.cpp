// A mod shader library through the generated adapters: the guest DLL (bt_shader_guest.cpp,
// Mapbase v7.0 headers, i686) exports ShaderDLL004, and this host side drives it the way the
// material system does (connect, parameters, fallback, instance, shadow and dynamic draws,
// per-material state) with fake shader APIs that record the calls that cross back.
//
//   bridge_shader_tests <directory containing bt_shader_guest.dll>
#include "../../tests/quiet_crashes.h"
#include "sdk_headers.h"
#include "sdk_conv.h"
#include "guestwindow.h"
#include "x86bridge_pe.h"
#include "xb.h"
#include "xbgen.h"
#include "shaderapi/commandbuffer.h"
#include "shaderlib/BaseShader.h"
#include "shader_stubs.h"

#include <cstdio>
#include <string>

namespace {
int failures = 0, checks = 0;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(cond)) {                                                                                                 \
            ++failures;                                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                            \
        }                                                                                                              \
    } while (0)

std::string calls;
void record(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void record(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    calls += buf;
    calls += ';';
}

struct Var : StubIMaterialVar {
    const char *name = "";
    void set(const char *n, int v) {
        name = n;
        SetIntValue(v);
    }
    const char *GetName() const override { return name; }
    void SetIntValue(int v) override {
        m_intVal = v;
        m_VecVal.Init(float(v), float(v), float(v), float(v));
        m_Type = MATERIAL_VAR_TYPE_INT;
        m_nNumVectorComps = 1;
    }
    int GetIntValueInternal() const override { return m_intVal; }
};

struct ShaderSystem : IShaderSystem {
    ShaderAPITextureHandle_t GetShaderAPITextureBindHandle(ITexture *, int, int) override { return 0; }
    void BindTexture(Sampler_t, ITexture *, int) override {}
    void BindTexture(Sampler_t, Sampler_t, ITexture *, int) override {}
    void TakeSnapshot() override { record("snapshot"); }
    void DrawSnapshot(bool draw) override { record("draw %d", draw); }
    bool IsUsingGraphics() const override { return true; }
    bool CanUseEditorMaterials() const override { return false; }
};

struct ShaderInit : IShaderInit {
    void LoadTexture(IMaterialVar *var, const char *group, int flags) override {
        record("texture %s %s %d", var->GetName(), group, flags);
    }
    void LoadBumpMap(IMaterialVar *, const char *) override {}
    void LoadCubeMap(IMaterialVar **params, IMaterialVar *var, int) override {
        record("cubemap %s %s", var->GetName(), params[FLAGS2]->GetName());
    }
};

struct Shadow : StubIShaderShadow {
    void EnableDepthWrites(bool enable) override { record("depthwrites %d", enable); }
    void SetVertexShader(const char *name, int index) override { record("vs %s %d", name, index); }
    void SetPixelShader(const char *name, int index) override { record("ps %s %d", name, index); }
};

struct Dynamic : StubIShaderDynamicAPI {
    FlashlightState_t flashlight;
    void SetPixelShaderConstant(int reg, const float *v, int n, bool) override {
        record("psconst %d %d %g %g", reg, n, v[0], v[4 * n - 1]);
    }
    const FlashlightState_t &GetFlashlightStateEx(VMatrix &worldToTexture, ITexture **depth) const override {
        worldToTexture.Identity();
        worldToTexture[1][2] = 6;
        *depth = nullptr;
        return flashlight;
    }
    // The host layout: 4-byte commands and registers, 8-byte texture handles.
    void ExecuteCommandBuffer(uint8 *p) override {
        std::string out = "commands";
        for (;;) {
            int cmd;
            memcpy(&cmd, p, 4);
            auto at = [&](int i) { int v; memcpy(&v, p + 4 * i, 4); return v; };
            auto fat = [&](int i) { float v; memcpy(&v, p + 4 * i, 4); return v; };
            char buf[96];
            if (cmd == CBCMD_END) break;
            if (cmd == CBCMD_SET_PSHINDEX) {
                snprintf(buf, sizeof(buf), " psh %d", at(1));
                p += 8;
            } else if (cmd == CBCMD_BIND_SHADERAPI_TEXTURE_HANDLE) {
                ShaderAPITextureHandle_t h;
                memcpy(&h, p + 8, sizeof(h));
                snprintf(buf, sizeof(buf), " bind %d %lld", at(1), (long long)h);
                p += 8 + sizeof(h);
            } else if (cmd == CBCMD_SET_PIXEL_SHADER_FLOAT_CONST || cmd == CBCMD_SET_VERTEX_SHADER_FLOAT_CONST) {
                const int n = at(2);
                snprintf(buf, sizeof(buf), " %s %d %d %g %g", cmd == CBCMD_SET_PIXEL_SHADER_FLOAT_CONST ? "ps" : "vs",
                         at(1), n, fat(3), fat(3 + 4 * n - 1));
                p += 12 + 16 * n;
            } else {
                snprintf(buf, sizeof(buf), " unknown %d", cmd);
                out += buf;
                break;
            }
            out += buf;
        }
        record("%s", out.c_str());
    }
};

ShaderSystem shader_system;
MaterialSystem_Config_t config;

void *host_factory(const char *name, int *rc) {
    void *result = nullptr;
    if (!strcmp(name, SHADERSYSTEM_INTERFACE_VERSION)) result = static_cast<IShaderSystem *>(&shader_system);
    else if (!strcmp(name, MATERIALSYSTEM_CONFIG_VERSION)) result = &config;
    if (rc) *rc = result ? IFACE_OK : IFACE_FAILED;
    return result;
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    x86bridge::quietCrashes();
    // The window and the arena the bridge's window copies and aliases come from, as the host
    // library sets them up.
    if (x86b_use_window(GuestWindow_Base()) != 0 || x86b_init() != 0) return 3;
    x86bp_config pe{};
    pe.main_image = X86B_HOST_EXE;
    pe.bin_directory = argv[1];
    if (x86bp_init(&pe) != 0) return 3;
    const x86b_gptr arena = x86b_map(0, GuestWindow_ArenaSize(), X86B_PROT_R | X86B_PROT_W);
    if (!arena) return 3;
    GuestWindow_SetArena(arena);
    xbgen::register_versions();
    xbsdk::install_shader_hooks();
    x86b_gptr module = x86bp_load("bt_shader_guest.dll");
    if (!module) {
        fprintf(stderr, "cannot load bt_shader_guest.dll: %s\n", x86bp_error());
        return 3;
    }

    // The material system's LoadShaderDLL.
    auto factory = reinterpret_cast<CreateInterfaceFn>(xb::factory_to_host(x86bp_proc(module, "CreateInterface", 0)));
    auto *dll = static_cast<IShaderDLLInternal *>(factory(SHADER_DLL_INTERFACE_VERSION, nullptr));
    CHECK(dll != nullptr);
    if (!dll) return 1;
    config.dxSupportLevel = 95;
    CHECK(dll->Connect(host_factory, false));
    CHECK(dll->ShaderCount() == 1);
    IShader *shader = dll->GetShader(0);
    CHECK(shader && std::string(shader->GetName()) == "BtShader");
    if (!shader) return 1;
    const int count = shader->GetNumParams();
    CHECK(count == NUM_SHADER_MATERIAL_VARS + 2);
    CHECK(std::string(shader->GetParamName(count - 2)) == "$scale");

    // A material: its variables, one per parameter.
    Var vars[NUM_SHADER_MATERIAL_VARS + 2];
    IMaterialVar *params[NUM_SHADER_MATERIAL_VARS + 2];
    static const char *const names[] = {"$flags", "$flags_defined", "$flags2", "$flags_defined2", "$color", "$alpha",
                                        "$basetexture", "$frame", "$basetexturetransform", "$flashlighttexture",
                                        "$flashlighttextureframe", "$color2", "$srgbtint", "$scale", "$envmap"};
    for (int i = 0; i < count; ++i) {
        vars[i].set(names[i], i == count - 2 ? 3 : 0);
        params[i] = &vars[i];
    }
    vars[FLAGS].SetIntValue(MATERIAL_VAR_MODEL);

    shader->InitShaderParams(params, "bt/material");
    CHECK(vars[FLAGS].GetIntValueInternal() == (MATERIAL_VAR_MODEL | MATERIAL_VAR_NOFOG));
    CHECK(std::string(shader->GetFallbackShader(params) ? shader->GetFallbackShader(params) : "") == "BtFallback");
    vars[count - 2].SetIntValue(4);
    CHECK(shader->GetFallbackShader(params) == nullptr);
    ShaderInit init;
    shader->InitShaderInstance(params, &init, "bt/material", "World textures");

    // The snapshot pass, then dynamic passes with the material's per-pass state.
    Shadow shadow;
    Dynamic dynamic;
    dynamic.flashlight.m_FarZ = 512;
    dynamic.flashlight.m_nSpotlightTextureFrame = 3;
    dynamic.flashlight.m_bEnableShadows = true;
    CBasePerMaterialContextData *context = nullptr;
    shader->DrawElements(params, 0, &shadow, nullptr, VERTEX_COMPRESSION_NONE, &context);
    CHECK(context == nullptr);
    shader->DrawElements(params, 0, nullptr, &dynamic, VERTEX_COMPRESSION_NONE, &context);
    CHECK(context != nullptr && !context->m_bMaterialVarsChanged);
    if (context) {
        // The material system's variable change stamp (CShaderSystem::DrawElements).
        context->m_bMaterialVarsChanged = true;
        context->m_nVarChangeID = 42;
    }
    config.dxSupportLevel = 98;
    CBasePerMaterialContextData *before = context;
    shader->DrawElements(params, 0, nullptr, &dynamic, VERTEX_COMPRESSION_NONE, &context);
    CHECK(context == before && context && !context->m_bMaterialVarsChanged && context->m_nVarChangeID == 42);
    CHECK(shader->ComputeModulationFlags(params, &dynamic) == 4);
    CHECK(!shader->IsTranslucent(params));
    delete context; // the material goes away: the shader's own object is freed
    dll->Disconnect(false);

    const char *expected_calls =
        "texture $basetexture World textures 0;cubemap $envmap $flags2;depthwrites 1;vs bt_vs20 7;ps bt_ps20b 0;"
        "snapshot;psconst 4 2 1 8;commands psh 9 bind 2 77 ps 3 1 13 16 vs 6 1 9 12;draw 1;"
        "psconst 4 2 1 8;commands psh 9 bind 2 77 ps 3 1 13 16 vs 6 1 9 12;draw 1;";
    CHECK(calls == expected_calls);
    if (calls != expected_calls) fprintf(stderr, "calls: %s\n", calls.c_str());

    x86b_call_desc none{X86B_CDECL, X86B_RET_U32, 0, 0, 0, nullptr, 0};
    const char *log = static_cast<const char *>(x86b_host(x86b_call(x86bp_proc(module, "bt_shader_log", 0), &none).u32));
    const char *expected_log = "connect:95;params:bt/material:18432:4;fallback:3;fallback:3;fallback:4;"
                               "instance:bt/material;shadow;ctxnew;flashlight:512:3:1:1:6;config:95;"
                               "ctx:1:42;flashlight:512:3:1:1:6;config:98;ctxfree;disconnect;";
    CHECK(log && std::string(log) == expected_log);
    if (log && std::string(log) != expected_log) fprintf(stderr, "guest log: %s\n", log);

    printf("bridge shader tests: %d checks, %d failures\n", checks, failures);
    x86bp_free(module);
    x86b_shutdown();
    return failures ? 1 : 0;
}
