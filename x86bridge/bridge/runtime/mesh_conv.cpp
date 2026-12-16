// Mesh and vertex/index buffer locks for 32-bit mod code (see mesh_conv in sdk_conv.h).
//
// The mod's own CMeshBuilder/CVertexBuilder/CIndexBuilder are inline SDK code: after a
// lock they write vertices and indices through the pointers in MeshDesc_t, VertexDesc_t and
// IndexDesc_t, which the material system points into its locked (native) buffers. The mod
// gets i386 descriptors whose pointers refer to window mirrors of the locked ranges; unlock
// and modify-end copy what the mod wrote into the native buffers before the native call.
// Components a vertex format lacks point at a dummy with stride 0, as natively.
// Spew and ValidateData (CMeshBuilder::End(bSpewData) and debug builds) get the locked
// descriptor with its pointers moved into the mirrors, which hold what the mod wrote so far.
#include "sdk_headers.h"
#include "sdk_conv.h"
#include "materialsystem/imesh.h"
#include "guestwindow.h"

#include <mutex>
#include <unordered_map>

namespace xbsdk {
namespace {

// i386 layouts (Mapbase v7.0): 21 ints, 18 pointers, m_nFirstVertex, m_nOffset.
constexpr int VertexSizes = 21, VertexPointers = 18;
struct VertexDesc32 {
    int32_t sizes[VertexSizes];
    uint32_t pointers[VertexPointers];
    int32_t firstVertex;
    uint32_t offset;
};
static_assert(sizeof(VertexDesc32) == 164, "i386 VertexDesc_t");
struct IndexDesc32 {
    uint32_t indices, offset, firstIndex;
    uint8_t indexSize, pad[3];
};
static_assert(sizeof(IndexDesc32) == 16, "i386 IndexDesc_t");
struct MeshDesc32 {
    VertexDesc32 v;
    IndexDesc32 i;
};
static_assert(sizeof(MeshDesc32) == 180, "i386 MeshDesc_t");
static_assert(VERTEX_MAX_TEXTURE_COORDINATES == 8, "texture coordinate count");

// The native pointer of component k (same order as the size fields).
unsigned char *&nativePointer(VertexDesc_t &d, int k) {
    switch (k) {
    case 0: return reinterpret_cast<unsigned char *&>(d.m_pPosition);
    case 1: return reinterpret_cast<unsigned char *&>(d.m_pBoneWeight);
    case 2: return reinterpret_cast<unsigned char *&>(d.m_pBoneMatrixIndex);
    case 3: return reinterpret_cast<unsigned char *&>(d.m_pNormal);
    case 4: return d.m_pColor;
    case 5: return d.m_pSpecular;
    case 14: return reinterpret_cast<unsigned char *&>(d.m_pTangentS);
    case 15: return reinterpret_cast<unsigned char *&>(d.m_pTangentT);
    case 16: return reinterpret_cast<unsigned char *&>(d.m_pWrinkle);
    case 17: return reinterpret_cast<unsigned char *&>(d.m_pUserData);
    default: return reinterpret_cast<unsigned char *&>(d.m_pTexCoord[k - 6]);
    }
}
int componentSize(const VertexDesc_t &d, int k) {
    const int sizes[VertexPointers] = {d.m_VertexSize_Position, d.m_VertexSize_BoneWeight,
                                       d.m_VertexSize_BoneMatrixIndex, d.m_VertexSize_Normal,
                                       d.m_VertexSize_Color, d.m_VertexSize_Specular,
                                       d.m_VertexSize_TexCoord[0], d.m_VertexSize_TexCoord[1],
                                       d.m_VertexSize_TexCoord[2], d.m_VertexSize_TexCoord[3],
                                       d.m_VertexSize_TexCoord[4], d.m_VertexSize_TexCoord[5],
                                       d.m_VertexSize_TexCoord[6], d.m_VertexSize_TexCoord[7],
                                       d.m_VertexSize_TangentS, d.m_VertexSize_TangentT,
                                       d.m_VertexSize_Wrinkle, d.m_VertexSize_UserData};
    return sizes[k];
}

// A window block that grows as needed.
struct Block {
    void *host = nullptr;
    size_t capacity = 0;
    void *ensure(size_t size) {
        if (size > capacity) {
            GuestWindow_Free(host);
            capacity = size + size / 2 + 256;
            host = GuestWindow_Alloc(capacity);
        }
        return host;
    }
};

struct VertexMirror {
    VertexDesc_t native{};
    unsigned char *base = nullptr; // start of the native range the mirror shadows
    size_t bytes = 0;
    Block window, dummy;
    bool active = false;
};
struct IndexMirror {
    IndexDesc_t native{};
    Block window;
    size_t count = 0;
    bool active = false;
};
struct Lock {
    VertexMirror v;
    IndexMirror i;
};

std::mutex g_lock;
std::unordered_map<x86b_gptr, Lock> g_locks; // by the guest descriptor's address

Lock &lockFor(x86b_gptr desc) {
    std::lock_guard guard(g_lock);
    return g_locks[desc];
}
Lock *findLock(x86b_gptr desc) {
    std::lock_guard guard(g_lock);
    auto it = g_locks.find(desc);
    return it == g_locks.end() ? nullptr : &it->second;
}

// The mod's inline CVertexBuilder writes colors in Direct3D's D3DCOLOR byte order (B, G, R, A);
// with OPENGL_SWAP_COLORS (imesh.h) the native vertex formats hold R, G, B, A. Swaps red and
// blue of the color and specular components of `count` vertices of a range laid out as m's.
void swapVertexColors(const VertexMirror &m, unsigned char *range, size_t count) {
#ifdef OPENGL_SWAP_COLORS
    const size_t stride = size_t(m.native.m_ActualVertexSize);
    for (int k : {4, 5}) {
        unsigned char *p = nativePointer(const_cast<VertexDesc_t &>(m.native), k);
        if (!p || !componentSize(m.native, k) || p < m.base || p + 4 > m.base + stride) continue;
        for (unsigned char *c = range + (p - m.base), *end = c + stride * count; c < end; c += stride)
            std::swap(c[0], c[2]);
    }
#else
    (void)m, (void)range, (void)count;
#endif
}

// Mirror a locked native vertex range of `count` vertices; `copyIn` for modify locks.
void mirrorVertices(VertexMirror &m, const VertexDesc_t &native, int count, bool copyIn, VertexDesc32 &out) {
    m.native = native;
    m.active = true;
    const size_t stride = size_t(native.m_ActualVertexSize > 0 ? native.m_ActualVertexSize : 0);
    unsigned char *lo = nullptr;
    for (int k = 0; k < VertexPointers; ++k) {
        unsigned char *p = nativePointer(m.native, k);
        if (p && componentSize(native, k) && (!lo || p < lo)) lo = p;
    }
    m.base = lo;
    m.bytes = lo && count > 0 ? stride * size_t(count) : 0;
    auto *window = static_cast<unsigned char *>(m.window.ensure(m.bytes + 64));
    auto *dummy = static_cast<unsigned char *>(m.dummy.ensure(256));
    memset(dummy, 0, 256);
    if (copyIn && m.bytes) {
        memcpy(window, m.base, m.bytes);
        swapVertexColors(m, window, m.bytes / stride);
    }
    static_assert(sizeof(out.sizes) == VertexSizes * sizeof(int32_t), "size fields");
    memcpy(out.sizes, &native, sizeof(out.sizes)); // the 21 leading ints share their layout
    for (int k = 0; k < VertexPointers; ++k) {
        unsigned char *p = nativePointer(m.native, k);
        uint32_t g;
        if (p && componentSize(native, k) && m.bytes && p >= m.base && p < m.base + m.bytes)
            g = x86b_guest(window + (p - m.base));
        else
            g = x86b_guest(dummy); // absent component: CMeshBuilder writes with stride 0
        out.pointers[k] = g;
    }
    out.firstVertex = native.m_nFirstVertex;
    out.offset = native.m_nOffset;
    static const bool debug = getenv("X86B_DEBUG_MESH") != nullptr;
    if (debug) {
        char line[512];
        int n = snprintf(line, sizeof(line), "mesh lock: %d vertices stride %d base %p bytes %zu:", count,
                         native.m_ActualVertexSize, (void *)m.base, m.bytes);
        for (int k = 0; k < VertexPointers && n < int(sizeof(line)) - 32; ++k)
            if (componentSize(native, k))
                n += snprintf(line + n, sizeof(line) - size_t(n), " %d:%d@+%ld", k, componentSize(native, k),
                              long(nativePointer(m.native, k) - m.base));
        xb::log("%s", line);
    }
}

// Copy what the mod wrote (`count` vertices, or the whole range when count < 0) back.
void flushVertices(VertexMirror &m, int count) {
    if (!m.active) return;
    m.active = false;
    if (!m.bytes) return;
    const size_t stride = size_t(m.native.m_ActualVertexSize);
    size_t bytes = count < 0 ? m.bytes : stride * size_t(count);
    if (bytes > m.bytes) bytes = m.bytes;
    memcpy(m.base, m.window.host, bytes);
    swapVertexColors(m, m.base, bytes / stride);
}

void mirrorIndices(IndexMirror &m, const IndexDesc_t &native, int count, bool copyIn, IndexDesc32 &out) {
    m.native = native;
    m.active = true;
    m.count = native.m_pIndices && native.m_nIndexSize && count > 0 ? size_t(count) : 0;
    auto *window = static_cast<unsigned short *>(m.window.ensure(sizeof(unsigned short) * m.count + 64));
    if (copyIn && m.count) memcpy(window, native.m_pIndices, sizeof(unsigned short) * m.count);
    if (!m.count) memset(window, 0, 64); // dummy indices (m_nIndexSize 0: stride 0)
    out.indices = x86b_guest(window);
    out.offset = native.m_nOffset;
    out.firstIndex = native.m_nFirstIndex;
    out.indexSize = native.m_nIndexSize;
}

void flushIndices(IndexMirror &m, int count) {
    if (!m.active) return;
    m.active = false;
    size_t n = count < 0 ? m.count : size_t(count);
    if (n > m.count) n = m.count;
    if (n) memcpy(m.native.m_pIndices, m.window.host, sizeof(unsigned short) * n);
}

// The native descriptor of a lock, reading the mirror instead of the native range.
VertexDesc_t mirroredVertices(const VertexMirror &m) {
    VertexDesc_t d = m.native;
    for (int k = 0; k < VertexPointers; ++k) {
        unsigned char *&p = nativePointer(d, k);
        if (p && m.bytes && p >= m.base && p < m.base + m.bytes)
            p = static_cast<unsigned char *>(m.window.host) + (p - m.base);
    }
    return d;
}
IndexDesc_t mirroredIndices(const IndexMirror &m) {
    IndexDesc_t d = m.native;
    if (m.count) d.m_pIndices = static_cast<unsigned short *>(m.window.host);
    return d;
}
Lock *lockedFor(x86b_gptr desc, const char *method) {
    Lock *l = findLock(desc);
    if (!l) xb::log("%s: descriptor 0x%08x was not locked", method, desc);
    return l;
}

template <class T> T *guestAt(x86b_gptr g) { return static_cast<T *>(x86b_host(g)); }
int arg(x86b_thread *t, int i) { return int(x86b_arg(t, uint32_t(i))); }
bool argBool(x86b_thread *t, int i) { return (x86b_arg(t, uint32_t(i)) & 0xff) != 0; }

} // namespace

// IMesh::LockMesh(int nVertexCount, int nIndexCount, MeshDesc_t &desc)
void mesh_lock(x86b_thread *t, IMesh *mesh) {
    const int nv = arg(t, 0), ni = arg(t, 1);
    const x86b_gptr g = x86b_arg(t, 2);
    MeshDesc_t desc{};
    mesh->LockMesh(nv, ni, desc);
    Lock &l = lockFor(g);
    auto *out = guestAt<MeshDesc32>(g);
    mirrorVertices(l.v, desc, nv, false, out->v);
    mirrorIndices(l.i, desc, ni, false, out->i);
}

// IMesh::UnlockMesh(int nVertexCount, int nIndexCount, MeshDesc_t &desc)
void mesh_unlock(x86b_thread *t, IMesh *mesh) {
    const int nv = arg(t, 0), ni = arg(t, 1);
    const x86b_gptr g = x86b_arg(t, 2);
    Lock *l = findLock(g);
    if (!l) {
        xb::log("IMesh::UnlockMesh: descriptor 0x%08x was not locked", g);
        return;
    }
    flushVertices(l->v, nv);
    flushIndices(l->i, ni);
    MeshDesc_t desc{};
    static_cast<VertexDesc_t &>(desc) = l->v.native;
    static_cast<IndexDesc_t &>(desc) = l->i.native;
    mesh->UnlockMesh(nv, ni, desc);
}

// IMesh::ModifyBeginEx(bool bReadOnly, int nFirstVertex, int nVertexCount, int nFirstIndex,
//                      int nIndexCount, MeshDesc_t &desc)
void mesh_modify_begin_ex(x86b_thread *t, IMesh *mesh) {
    const bool readOnly = argBool(t, 0);
    const int fv = arg(t, 1), nv = arg(t, 2), fi = arg(t, 3), ni = arg(t, 4);
    const x86b_gptr g = x86b_arg(t, 5);
    MeshDesc_t desc{};
    mesh->ModifyBeginEx(readOnly, fv, nv, fi, ni, desc);
    Lock &l = lockFor(g);
    auto *out = guestAt<MeshDesc32>(g);
    mirrorVertices(l.v, desc, nv, true, out->v);
    mirrorIndices(l.i, desc, ni, true, out->i);
    if (readOnly) l.v.active = l.i.active = false; // nothing to copy back
}

// IMesh::ModifyBegin(int nFirstVertex, int nVertexCount, int nFirstIndex, int nIndexCount,
//                    MeshDesc_t &desc)
void mesh_modify_begin(x86b_thread *t, IMesh *mesh) {
    const int fv = arg(t, 0), nv = arg(t, 1), fi = arg(t, 2), ni = arg(t, 3);
    const x86b_gptr g = x86b_arg(t, 4);
    MeshDesc_t desc{};
    mesh->ModifyBegin(fv, nv, fi, ni, desc);
    Lock &l = lockFor(g);
    auto *out = guestAt<MeshDesc32>(g);
    mirrorVertices(l.v, desc, nv, true, out->v);
    mirrorIndices(l.i, desc, ni, true, out->i);
}

// IMesh::ModifyEnd(MeshDesc_t &desc)
void mesh_modify_end(x86b_thread *t, IMesh *mesh) {
    const x86b_gptr g = x86b_arg(t, 0);
    MeshDesc_t desc{};
    if (Lock *l = findLock(g)) {
        flushVertices(l->v, -1);
        flushIndices(l->i, -1);
        static_cast<VertexDesc_t &>(desc) = l->v.native;
        static_cast<IndexDesc_t &>(desc) = l->i.native;
    }
    mesh->ModifyEnd(desc);
}

// IVertexBuffer::Lock(int nVertexCount, bool bAppend, VertexDesc_t &desc)
void vertexbuffer_lock(x86b_thread *t, IVertexBuffer *vb) {
    const int nv = arg(t, 0);
    const bool append = argBool(t, 1);
    const x86b_gptr g = x86b_arg(t, 2);
    VertexDesc_t desc{};
    const bool ok = vb->Lock(nv, append, desc);
    Lock &l = lockFor(g);
    mirrorVertices(l.v, desc, ok ? nv : 0, false, *guestAt<VertexDesc32>(g));
    x86b_set_reg(t, X86B_EAX, ok ? 1 : 0);
}

// IVertexBuffer::Unlock(int nVertexCount, VertexDesc_t &desc)
void vertexbuffer_unlock(x86b_thread *t, IVertexBuffer *vb) {
    const int nv = arg(t, 0);
    const x86b_gptr g = x86b_arg(t, 1);
    VertexDesc_t desc{};
    if (Lock *l = findLock(g)) {
        flushVertices(l->v, nv);
        desc = l->v.native;
    }
    vb->Unlock(nv, desc);
}

// IIndexBuffer::Lock(int nMaxIndexCount, bool bAppend, IndexDesc_t &desc)
void indexbuffer_lock(x86b_thread *t, IIndexBuffer *ib) {
    const int ni = arg(t, 0);
    const bool append = argBool(t, 1);
    const x86b_gptr g = x86b_arg(t, 2);
    IndexDesc_t desc{};
    const bool ok = ib->Lock(ni, append, desc);
    Lock &l = lockFor(g);
    mirrorIndices(l.i, desc, ok ? ni : 0, false, *guestAt<IndexDesc32>(g));
    x86b_set_reg(t, X86B_EAX, ok ? 1 : 0);
}

// IIndexBuffer::Unlock(int nWrittenIndexCount, IndexDesc_t &desc)
void indexbuffer_unlock(x86b_thread *t, IIndexBuffer *ib) {
    const int ni = arg(t, 0);
    const x86b_gptr g = x86b_arg(t, 1);
    IndexDesc_t desc{};
    if (Lock *l = findLock(g)) {
        flushIndices(l->i, ni);
        desc = l->i.native;
    }
    ib->Unlock(ni, desc);
}

// IIndexBuffer::ModifyBegin(bool bReadOnly, int nFirstIndex, int nIndexCount, IndexDesc_t &desc)
void indexbuffer_modify_begin(x86b_thread *t, IIndexBuffer *ib) {
    const bool readOnly = argBool(t, 0);
    const int fi = arg(t, 1), ni = arg(t, 2);
    const x86b_gptr g = x86b_arg(t, 3);
    IndexDesc_t desc{};
    ib->ModifyBegin(readOnly, fi, ni, desc);
    Lock &l = lockFor(g);
    mirrorIndices(l.i, desc, ni, true, *guestAt<IndexDesc32>(g));
    if (readOnly) l.i.active = false;
}

// IIndexBuffer::ModifyEnd(IndexDesc_t &desc)
void indexbuffer_modify_end(x86b_thread *t, IIndexBuffer *ib) {
    const x86b_gptr g = x86b_arg(t, 0);
    IndexDesc_t desc{};
    if (Lock *l = findLock(g)) {
        flushIndices(l->i, -1);
        desc = l->i.native;
    }
    ib->ModifyEnd(desc);
}

// IMesh::Spew / ValidateData(int nVertexCount, int nIndexCount, const MeshDesc_t &desc)
void mesh_spew(x86b_thread *t, IMesh *mesh) {
    if (Lock *l = lockedFor(x86b_arg(t, 2), "IMesh::Spew")) {
        MeshDesc_t desc{};
        static_cast<VertexDesc_t &>(desc) = mirroredVertices(l->v);
        static_cast<IndexDesc_t &>(desc) = mirroredIndices(l->i);
        mesh->Spew(arg(t, 0), arg(t, 1), desc);
    }
}
void mesh_validate_data(x86b_thread *t, IMesh *mesh) {
    if (Lock *l = lockedFor(x86b_arg(t, 2), "IMesh::ValidateData")) {
        MeshDesc_t desc{};
        static_cast<VertexDesc_t &>(desc) = mirroredVertices(l->v);
        static_cast<IndexDesc_t &>(desc) = mirroredIndices(l->i);
        mesh->ValidateData(arg(t, 0), arg(t, 1), desc);
    }
}

// IVertexBuffer::Spew / ValidateData(int nVertexCount, const VertexDesc_t &desc)
void vertexbuffer_spew(x86b_thread *t, IVertexBuffer *vb) {
    if (Lock *l = lockedFor(x86b_arg(t, 1), "IVertexBuffer::Spew")) vb->Spew(arg(t, 0), mirroredVertices(l->v));
}
void vertexbuffer_validate_data(x86b_thread *t, IVertexBuffer *vb) {
    if (Lock *l = lockedFor(x86b_arg(t, 1), "IVertexBuffer::ValidateData"))
        vb->ValidateData(arg(t, 0), mirroredVertices(l->v));
}

// IIndexBuffer::Spew / ValidateData(int nIndexCount, const IndexDesc_t &desc)
void indexbuffer_spew(x86b_thread *t, IIndexBuffer *ib) {
    if (Lock *l = lockedFor(x86b_arg(t, 1), "IIndexBuffer::Spew")) ib->Spew(arg(t, 0), mirroredIndices(l->i));
}
void indexbuffer_validate_data(x86b_thread *t, IIndexBuffer *ib) {
    if (Lock *l = lockedFor(x86b_arg(t, 1), "IIndexBuffer::ValidateData"))
        ib->ValidateData(arg(t, 0), mirroredIndices(l->i));
}
} // namespace xbsdk
