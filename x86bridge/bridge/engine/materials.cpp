// IMaterialVar keeps its value in data members that Mapbase reads inline (GetType, IsTexture,
// GetIntValueFast, GetFloatValueFast, GetVecValueFast; the client decides whether water
// reflects and refracts by GetType() == MATERIAL_VAR_TYPE_TEXTURE). The guest proxy is the
// class's i386 size; this fills its members from the native variable whenever the proxy is
// handed to the mod or called (xb::IfaceState::sync_data).
#include "sdk_headers.h"
#include "xb.h"
#include "xbgen.h"
#include "materialsystem/imaterialvar.h"

#include <cstring>

namespace {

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

} // namespace

namespace xbabi {
void install_material_hooks() { xbgen::IF_IMaterialVar.state->sync_data.store(syncMaterialVar); }
} // namespace xbabi
