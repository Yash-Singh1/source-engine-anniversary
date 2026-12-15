// A mod's shader library (game_shader_dx*.dll, IShaderDLLInternal): what crosses with the
// material system's calls besides the generated adapters.
//
// IMaterialVar keeps its value in data members that SDK code reads inline (GetType, IsTexture,
// the *Fast getters, and every getter in shader libraries built with FAST_MATERIALVAR_ACCESS;
// the client decides whether water reflects by GetType() == MATERIAL_VAR_TYPE_TEXTURE). The
// guest proxy is the class's i386 size; its members are filled from the native variable when
// the proxy is handed to the mod, called, or changed by a call (xb::IfaceState::sync_data).
//
// A shader keeps per-material state in an object of its own (CBasePerMaterialContextData),
// which the material system holds in the material, flags when the material's variables
// change and deletes with the material. The engine holds a native stand-in whose fields go to
// the guest object before each call that hands it over and come back after it; deleting the
// stand-in deletes the guest object.
//
// Shaders hand the shader API command buffers in their own layout (shaderapi/commandbuffer.h):
// jump and subroutine addresses and texture handles are 4 bytes. ExecuteCommandBuffer
// rewrites one into the host layout, following jumps and subroutines, and runs that.
#include "sdk_headers.h"
#include "sdk_conv.h"
#include "xb.h"
#include "xbgen.h"
#include "materialsystem/imaterialvar.h"
#include "shaderapi/commandbuffer.h"
#include "shaderapi/ishaderdynamic.h"
#include "shaderlib/BaseShader.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

// ---- IMaterialVar ------------------------------------------------------------------------------
// i386 IMaterialVar: vfptr 0, m_pStringVal 4, m_intVal 8, m_VecVal 12, then a byte of
// m_Type:4 / m_nNumVectorComps:3 / m_bFakeMaterialVar:1, m_nTempIndex 29, m_Name 30.
struct MaterialVar32 {
    uint32_t vfptr;
    uint32_t stringVal;
    int32_t intVal;
    float vecVal[4];
    uint8_t bits;
    uint8_t tempIndex;
    uint16_t name;
};
static_assert(sizeof(MaterialVar32) == 32 && offsetof(MaterialVar32, stringVal) == 4 &&
              offsetof(MaterialVar32, vecVal) == 12 && offsetof(MaterialVar32, bits) == 28 &&
              offsetof(MaterialVar32, name) == 30, "i386 IMaterialVar");

// The protected members, read through a derived view.
struct MaterialVarView : IMaterialVar {
    static void fill(const IMaterialVar *v, MaterialVar32 *g) {
        auto *s = static_cast<const MaterialVarView *>(v);
        g->stringVal = 0; // read only through GetStringValue (virtual)
        g->intVal = s->m_intVal;
        memcpy(g->vecVal, s->m_VecVal.Base(), sizeof(g->vecVal));
        g->bits = uint8_t((s->m_Type & 0xf) | ((s->m_nNumVectorComps & 7) << 4) | ((s->m_bFakeMaterialVar & 1) << 7));
        g->tempIndex = s->m_nTempIndex;
        g->name = uint16_t(UtlSymId_t(s->m_Name));
    }
};

void syncMaterialVar(const void *host, x86b_gptr proxy) {
    MaterialVarView::fill(static_cast<const IMaterialVar *>(host), static_cast<MaterialVar32 *>(x86b_host(proxy)));
}

// ---- CBasePerMaterialContextData ---------------------------------------------------------------
// i386: vfptr 0, m_nVarChangeID 4, m_bMaterialVarsChanged 8.
struct ContextData32 {
    uint32_t vfptr;
    uint32_t varChangeID;
    uint8_t materialVarsChanged;
};
static_assert(offsetof(ContextData32, varChangeID) == 4 && offsetof(ContextData32, materialVarsChanged) == 8,
              "i386 CBasePerMaterialContextData");

struct GuestContextData;
std::mutex g_contextLock;
std::unordered_map<x86b_gptr, GuestContextData *> g_contexts;

struct GuestContextData final : CBasePerMaterialContextData {
    explicit GuestContextData(x86b_gptr g) : guest(g) {}
    ~GuestContextData() override {
        {
            std::lock_guard lock(g_contextLock);
            g_contexts.erase(guest);
        }
        // The class's only virtual: MSVC's scalar deleting destructor, flag 1 frees it.
        xb::Call c(guest, uint32_t(0), "CBasePerMaterialContextData::~CBasePerMaterialContextData");
        c.u32(1);
        c.run(X86B_RET_U32);
    }
    const x86b_gptr guest;
};

x86b_gptr contextToGuest(const void *host) {
    auto *data = dynamic_cast<GuestContextData *>(
        static_cast<CBasePerMaterialContextData *>(const_cast<void *>(host)));
    if (!data) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 4) xb::log("shader context data %p is not the mod shader's; passed as none", host);
        return 0;
    }
    auto *g = static_cast<ContextData32 *>(x86b_host(data->guest));
    g->varChangeID = data->m_nVarChangeID;
    g->materialVarsChanged = data->m_bMaterialVarsChanged;
    return data->guest;
}

void *contextToHost(x86b_gptr guest) {
    GuestContextData *data;
    {
        std::lock_guard lock(g_contextLock);
        GuestContextData *&slot = g_contexts[guest];
        if (!slot) slot = new GuestContextData(guest);
        data = slot;
    }
    const auto *g = static_cast<const ContextData32 *>(x86b_host(guest));
    data->m_nVarChangeID = g->varChangeID;
    data->m_bMaterialVarsChanged = g->materialVarsChanged != 0;
    return static_cast<CBasePerMaterialContextData *>(data);
}

// ---- command buffers -----------------------------------------------------------------------------
template <class T> T load(x86b_gptr g) {
    T v;
    memcpy(&v, x86b_host(g), sizeof(v));
    return v;
}

template <class T> void put(std::vector<uint8_t> &out, T v) {
    const size_t at = out.size();
    out.resize(at + sizeof(v));
    memcpy(out.data() + at, &v, sizeof(v));
}

void putGuest(std::vector<uint8_t> &out, x86b_gptr g, size_t n) {
    const size_t at = out.size();
    out.resize(at + n);
    memcpy(out.data() + at, x86b_host(g), n);
}

void unknownCommand(const char *what, int cmd) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 8) xb::log("ExecuteCommandBuffer: %s %d; the rest of the buffer is skipped", what, cmd);
}

// Appends the commands of the guest buffer at g up to its END; false when it stops early.
bool translate(x86b_gptr g, std::vector<uint8_t> &out, int depth) {
    constexpr int MaxRegs = 256; // more float registers than any shader model has
    for (;;) {
        const int cmd = load<int32_t>(g);
        switch (cmd) {
        case CBCMD_END:
            return true;
        case CBCMD_JUMP:
            g = load<uint32_t>(g + 4);
            break;
        case CBCMD_JSR:
            if (depth >= 16) {
                unknownCommand("subroutine nesting deeper than 16 at", cmd);
                return false;
            }
            if (!translate(load<uint32_t>(g + 4), out, depth + 1)) return false;
            g += 8;
            break;
        case CBCMD_SET_PIXEL_SHADER_FLOAT_CONST:
        case CBCMD_SET_VERTEX_SHADER_FLOAT_CONST: {
            const int n = load<int32_t>(g + 8);
            if (n < 0 || n > MaxRegs) {
                unknownCommand("register count out of range in command", cmd);
                return false;
            }
            putGuest(out, g, 12 + 16 * size_t(n));
            g += 12 + 16 * n;
            break;
        }
        case CBCMD_SET_VERTEX_SHADER_FLOAT_CONST_REF: {
            // The values by address; the host runs them as inline constants.
            const int n = load<int32_t>(g + 8);
            if (n < 0 || n > MaxRegs) {
                unknownCommand("register count out of range in command", cmd);
                return false;
            }
            put<int32_t>(out, CBCMD_SET_VERTEX_SHADER_FLOAT_CONST);
            putGuest(out, g + 4, 8);
            putGuest(out, load<uint32_t>(g + 12), 16 * size_t(n));
            g += 16;
            break;
        }
        case CBCMD_SETPIXELSHADERFOGPARAMS:
        case CBCMD_STORE_EYE_POS_IN_PSCONST:
        case CBCMD_COMMITPIXELSHADERLIGHTING:
        case CBCMD_SETPIXELSHADERSTATEAMBIENTLIGHTCUBE:
        case CBCMD_SET_PSHINDEX:
        case CBCMD_SET_VSHINDEX:
            putGuest(out, g, 8);
            g += 8;
            break;
        case CBCMD_SETAMBIENTCUBEDYNAMICSTATEVERTEXSHADER:
            putGuest(out, g, 4);
            g += 4;
            break;
        case CBCMD_SET_DEPTH_FEATHERING_CONST:
        case CBCMD_BIND_STANDARD_TEXTURE:
            putGuest(out, g, 12);
            g += 12;
            break;
        case CBCMD_BIND_SHADERAPI_TEXTURE_HANDLE:
            putGuest(out, g, 8);
            put<ShaderAPITextureHandle_t>(out, ShaderAPITextureHandle_t(load<int32_t>(g + 8)));
            g += 12;
            break;
        default:
            // Includes the flashlight and uberlight commands, which the host's shader API does not run.
            unknownCommand("unsupported command", cmd);
            return false;
        }
    }
}

} // namespace

namespace xbsdk {

void install_shader_hooks() {
    xbgen::IF_IMaterialVar.state->sync_data.store(syncMaterialVar);
    xb::TypeHooks *context = xb::type_hooks("CBasePerMaterialContextData");
    context->to_guest.store(contextToGuest);
    context->to_host.store(contextToHost);
}

// void ExecuteCommandBuffer(uint8 *pCmdBuffer)
void shaderapi_execute_command_buffer(x86b_thread *t, IShaderDynamicAPI *api) {
    thread_local std::vector<uint8_t> buffer;
    buffer.clear();
    translate(x86b_arg(t, 0), buffer, 0);
    put<int32_t>(buffer, CBCMD_END);
    api->ExecuteCommandBuffer(buffer.data());
}

} // namespace xbsdk
