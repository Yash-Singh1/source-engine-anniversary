// See sdk_conv.h.
#include "sdk_headers.h"
#include "sdk_conv.h"
#include "utl_i386.h"
#include "soundinfo.h"
#include "xbgen.h"
#include "vcollide_parse.h"
#include "engine/IStaticPropMgr.h"

namespace xbsdk {

void VectorAppend::copy_back() {
    if (!guest_) return;
    auto *dst = xb::gptr<CUtlVector_i386<Vector>>(guest_);
    for (int i = 0; i < added_.Count(); ++i) {
        if (dst->AddToTail(added_[i]) < 0) break;
    }
}

namespace {
// i386 CCommand: m_nArgc 0, m_nArgv0Size 4, m_pArgSBuffer[512] 8, m_pArgvBuffer[512] 520,
// m_ppArgv[64] 1032 (pointers into the object's own buffers); 1288 bytes.
constexpr uint32_t CmdArgc = 0, CmdArgv0Size = 4, CmdArgS = 8, CmdArgvBuf = 520, CmdArgv = 1032, CmdSize = 1288;
constexpr uint32_t CmdMaxLength = 512, CmdMaxArgc = 64;

// i386 bf_read / bf_write: m_pData 0, m_nDataBytes 4, m_nDataBits 8, m_iCurBit 12,
// m_bOverflow 16, m_bAssertOnOverflow 17, m_pDebugName 20; 24 bytes.
struct BitBuf32 {
    uint32_t data;
    int32_t bytes, bits, cur;
    uint8_t overflow, assert_on_overflow, pad[2];
    uint32_t debug_name;
};
static_assert(sizeof(BitBuf32) == 24, "i386 bit buffer layout");

template <class T> T *at(x86b_gptr g, uint32_t offset) { return static_cast<T *>(x86b_host(g + offset)); }
} // namespace

x86b_gptr ccommand_to_guest(xb::Call &, CCommand *cmd) {
    if (!cmd) return 0;
    if (x86b_gptr g = x86b_guest(cmd)) return g;
    // Rebuild the i386 image from the accessors, so this works whatever the native layout.
    x86b_gptr g = xb::Scratch::alloc(CmdSize, 4);
    memset(x86b_host(g), 0, CmdSize);
    int argc = cmd->ArgC();
    if (argc > int(CmdMaxArgc)) argc = CmdMaxArgc;
    const char *line = cmd->GetCommandString();
    size_t line_len = line ? strlen(line) : 0;
    if (line_len >= CmdMaxLength) line_len = CmdMaxLength - 1;
    memcpy(at<char>(g, CmdArgS), line ? line : "", line_len);
    const char *args = cmd->ArgS();
    // ArgS() is the tail of the full line; m_nArgv0Size is its offset.
    int32_t argv0 = 0;
    if (line && args && args >= line && args <= line + line_len) argv0 = int32_t(args - line);
    else if (args && *args && line_len >= strlen(args)) argv0 = int32_t(line_len - strlen(args));
    *at<int32_t>(g, CmdArgc) = argc;
    *at<int32_t>(g, CmdArgv0Size) = argv0;
    uint32_t used = 0;
    for (int i = 0; i < argc; ++i) {
        const char *a = cmd->Arg(i);
        size_t n = strlen(a);
        if (used + n + 1 > CmdMaxLength) break;
        memcpy(at<char>(g, CmdArgvBuf + used), a, n + 1);
        at<uint32_t>(g, CmdArgv)[i] = g + CmdArgvBuf + used;
        used += uint32_t(n + 1);
    }
    return g;
}

x86b_gptr bfread_to_guest(xb::Call &c, bf_read *buf) {
    if (!buf) return 0;
    if (x86b_gptr g = x86b_guest(buf)) return g;
    x86b_gptr g = xb::Scratch::alloc(sizeof(BitBuf32), 4);
    auto *d = static_cast<BitBuf32 *>(x86b_host(g));
    memset(d, 0, sizeof(*d));
    const unsigned char *base = buf->GetBasePointer();
    int bytes = buf->TotalBytesAvailable();
    if (base && !(d->data = x86b_guest(base))) {
        d->data = xb::Scratch::alloc(size_t((bytes + 3) & ~3) + 4, 4);
        memcpy(x86b_host(d->data), base, size_t(bytes));
    }
    d->bytes = bytes;
    d->bits = buf->GetNumBitsRead() + buf->GetNumBitsLeft();
    d->cur = buf->GetNumBitsRead();
    d->overflow = buf->IsOverflowed();
    d->debug_name = buf->GetDebugName() ? xb::intern(buf->GetDebugName()) : 0;
    c.after([](void *host, x86b_gptr guest) {
        auto *b = static_cast<bf_read *>(host);
        auto *s = static_cast<BitBuf32 *>(x86b_host(guest));
        b->Seek(s->cur);
        if (s->overflow && !b->IsOverflowed()) b->SetOverflowFlag();
    }, buf, g);
    return g;
}

x86b_gptr bfwrite_to_guest(xb::Call &c, bf_write *buf) {
    if (!buf) return 0;
    if (x86b_gptr g = x86b_guest(buf)) return g;
    x86b_gptr g = xb::Scratch::alloc(sizeof(BitBuf32), 4);
    auto *d = static_cast<BitBuf32 *>(x86b_host(g));
    memset(d, 0, sizeof(*d));
    unsigned char *base = buf->GetBasePointer();
    int bits = buf->GetMaxNumBits();
    int bytes = (bits + 7) / 8;
    if (base && !(d->data = x86b_guest(base))) {
        d->data = xb::Scratch::alloc(size_t((bytes + 3) & ~3) + 4, 4);
        memcpy(x86b_host(d->data), base, size_t(bytes));
    }
    d->bytes = bytes;
    d->bits = bits;
    d->cur = buf->GetNumBitsWritten();
    d->overflow = buf->IsOverflowed();
    d->debug_name = buf->GetDebugName() ? xb::intern(buf->GetDebugName()) : 0;
    c.after([](void *host, x86b_gptr guest) {
        auto *b = static_cast<bf_write *>(host);
        auto *s = static_cast<BitBuf32 *>(x86b_host(guest));
        unsigned char *base = b->GetBasePointer();
        if (base && !x86b_guest(base) && s->data) memcpy(base, x86b_host(s->data), size_t(s->bytes));
        b->SeekToBit(s->cur);
        if (s->overflow && !b->IsOverflowed()) b->SetOverflowFlag();
    }, buf, g);
    return g;
}
} // namespace xbsdk

// ---- KeyValues --------------------------------------------------------------------------------
#include "x86bridge_pe.h"
#include <array>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace xbsdk {
namespace {
// Mapbase v7.0 i386 KeyValues: 32 bytes.
struct KV32 {
    int32_t key;          // symbol in the guest's KeyValuesSystem
    uint32_t str;         // char *
    uint32_t wstr;        // UTF-16
    union {
        int32_t i;
        float f;
        uint32_t ptr;
        uint8_t color[4];
    };
    uint8_t type, escapes, conditionals, pad;
    uint32_t peer, sub, chain;
};
static_assert(sizeof(KV32) == 32, "i386 KeyValues");
enum { KV_NONE, KV_STRING, KV_INT, KV_FLOAT, KV_PTR, KV_WSTRING, KV_COLOR, KV_UINT64 };

KV32 *kv(x86b_gptr g) { return static_cast<KV32 *>(x86b_host(g)); }

x86b_gptr guestBytes(const void *p, size_t n) {
    x86b_gptr g = x86bp_heap_alloc(n ? n : 1, 0);
    if (g && n) memcpy(x86b_host(g), p, n);
    return g;
}

void freeValue(KV32 *k) {
    if (k->str) x86bp_heap_free(k->str);
    if (k->wstr) x86bp_heap_free(k->wstr);
    k->str = k->wstr = 0;
}

void freeChildren(KV32 *k) {
    for (x86b_gptr c = k->sub; c;) {
        x86b_gptr next = kv(c)->peer;
        kv_free_guest(c);
        c = next;
    }
    k->sub = 0;
}

// Value and children of host node `h` into guest node `k` (name and peer untouched).
void fillGuest(KV32 *k, const KeyValues *hc) {
    auto *h = const_cast<KeyValues *>(hc);
    k->type = uint8_t(h->GetDataType());
    k->conditionals = 1;
    switch (h->GetDataType()) {
    case KeyValues::TYPE_STRING: {
        const char *s = h->GetString();
        k->str = guestBytes(s, strlen(s) + 1);
        break;
    }
    case KeyValues::TYPE_WSTRING: {
        const wchar_t *w = h->GetWString();
        size_t n = wcslen(w);
        k->wstr = x86bp_heap_alloc((n + 1) * 2, 0);
        auto *d = static_cast<uint16_t *>(x86b_host(k->wstr));
        for (size_t i = 0; i < n; ++i) d[i] = uint16_t(w[i] > 0xffff ? 0xfffd : w[i]);
        d[n] = 0;
        break;
    }
    case KeyValues::TYPE_INT: k->i = h->GetInt(); break;
    case KeyValues::TYPE_FLOAT: k->f = h->GetFloat(); break;
    case KeyValues::TYPE_PTR: k->ptr = xb::opaque_to_guest(h->GetPtr()); break;
    case KeyValues::TYPE_COLOR: {
        Color c = h->GetColor();
        k->color[0] = uint8_t(c.r()), k->color[1] = uint8_t(c.g()), k->color[2] = uint8_t(c.b()),
        k->color[3] = uint8_t(c.a());
        break;
    }
    case KeyValues::TYPE_UINT64: {
        uint64_t v = h->GetUint64();
        k->str = guestBytes(&v, 8);
        break;
    }
    default: k->type = KV_NONE; break;
    }
    x86b_gptr *tail = &k->sub;
    for (KeyValues *c = h->GetFirstSubKey(); c; c = c->GetNextKey()) {
        x86b_gptr g = kv_to_guest(c);
        *tail = g;
        tail = &kv(g)->peer;
    }
}

void fillHost(KeyValues *h, const KV32 *k) {
    switch (k->type) {
    case KV_STRING: h->SetStringValue(k->str ? static_cast<const char *>(x86b_host(k->str)) : ""); break;
    case KV_WSTRING: {
        std::wstring w;
        if (k->wstr)
            for (auto *s = static_cast<const uint16_t *>(x86b_host(k->wstr)); *s; ++s) w += wchar_t(*s);
        h->SetWString(nullptr, w.c_str());
        break;
    }
    case KV_INT: h->SetInt(nullptr, k->i); break;
    case KV_FLOAT: h->SetFloat(nullptr, k->f); break;
    case KV_PTR: h->SetPtr(nullptr, xb::opaque_to_host(k->ptr)); break;
    case KV_COLOR: h->SetColor(nullptr, Color(k->color[0], k->color[1], k->color[2], k->color[3])); break;
    case KV_UINT64: {
        uint64_t v = 0;
        if (k->str) memcpy(&v, x86b_host(k->str), 8);
        h->SetUint64(nullptr, v);
        break;
    }
    default: break;
    }
    for (x86b_gptr c = k->sub; c; c = kv(c)->peer) h->AddSubKey(kv_to_host(c));
}

const char *guestName(const KV32 *k) {
    x86b_gptr n = x86bp_keyvalues_name(k->key);
    return n ? static_cast<const char *>(x86b_host(n)) : "";
}
} // namespace

KeyValues *kv_to_host(x86b_gptr g) {
    if (!g) return nullptr;
    const KV32 *k = kv(g);
    auto *h = new KeyValues(guestName(k));
    fillHost(h, k);
    return h;
}

x86b_gptr kv_to_guest(const KeyValues *h) {
    if (!h) return 0;
    x86b_gptr g = x86bp_heap_alloc(sizeof(KV32), 1);
    if (!g) return 0;
    kv(g)->key = x86bp_keyvalues_symbol(const_cast<KeyValues *>(h)->GetName(), 1);
    fillGuest(kv(g), h);
    return g;
}

void kv_assign_host(KeyValues *h, x86b_gptr g) {
    if (!h || !g) return;
    h->Clear();
    h->SetName(guestName(kv(g)));
    fillHost(h, kv(g));
}

// Loading a file renames the head to its first section and chains the other top-level
// sections as the head's peers; the guest tree takes both, as the guest's KeyValues would.
void kv_assign_guest(x86b_gptr g, const KeyValues *h) {
    if (!g || !h) return;
    KV32 *k = kv(g);
    freeChildren(k);
    freeValue(k);
    k->i = 0;
    k->key = x86bp_keyvalues_symbol(const_cast<KeyValues *>(h)->GetName(), 1);
    fillGuest(k, h);
    x86b_gptr *tail = &k->peer;
    for (KeyValues *p = const_cast<KeyValues *>(h)->GetNextKey(); p; p = p->GetNextKey()) {
        x86b_gptr n = kv_to_guest(p);
        *tail = n;
        tail = &kv(n)->peer;
    }
}

void kv_free_host(const KeyValues *h) {
    if (h) const_cast<KeyValues *>(h)->deleteThis();
}

x86b_gptr kv_to_guest_cached(const KeyValues *h) {
    static std::mutex lock;
    static std::unordered_map<const KeyValues *, x86b_gptr> copies;
    if (!h) return 0;
    std::lock_guard guard(lock);
    auto &g = copies[h];
    if (!g) g = kv_to_guest(h);
    return g;
}

KeyValues *kv_to_host_cached(x86b_gptr g) {
    static std::mutex lock;
    static std::unordered_map<x86b_gptr, KeyValues *> copies;
    if (!g) return nullptr;
    std::lock_guard guard(lock);
    auto &h = copies[g];
    if (!h) h = kv_to_host(g);
    return h;
}

void kv_free_guest(x86b_gptr g) {
    if (!g) return;
    KV32 *k = kv(g);
    freeChildren(k);
    freeValue(k);
    x86bp_heap_free(g);
}
} // namespace xbsdk

// ---- filesystem read buffers --------------------------------------------------------------------
namespace xbsdk {
namespace {
void *guestHeapAlloc(const char *, unsigned size) { return x86b_host(x86bp_heap_alloc(size ? size : 1, 0)); }
} // namespace

// int ReadFileEx(const char *pFileName, const char *pPath, void **ppBuf, bool bNullTerminate,
//                bool bOptimalAlloc, int nMaxBytes, int nStartingByte, FSAllocFunc_t pfnAlloc)
void fs_read_file_ex(x86b_thread *t, IFileSystem *fs) {
    const char *name = static_cast<const char *>(x86b_host(x86b_arg(t, 0)));
    const char *path = static_cast<const char *>(x86b_host(x86b_arg(t, 1)));
    auto *out = static_cast<uint32_t *>(x86b_host(x86b_arg(t, 2)));
    const bool nul = (x86b_arg(t, 3) & 0xff) != 0;
    const int max_bytes = int(x86b_arg(t, 5)), start = int(x86b_arg(t, 6));
    if (x86b_arg(t, 7)) xb::log("IFileSystem::ReadFileEx(%s): the mod's allocator is replaced by its heap", name);
    void *buf = out && *out ? x86b_host(*out) : nullptr;
    const int n = fs->ReadFileEx(name, path, out ? &buf : nullptr, nul, false, max_bytes, start, guestHeapAlloc);
    if (out) *out = x86b_guest(buf);
    x86b_set_reg(t, X86B_EAX, uint32_t(n));
}

// void *AllocOptimalReadBuffer(FileHandle_t hFile, unsigned nSize, unsigned nOffset)
void fs_alloc_optimal_read_buffer(x86b_thread *t, IFileSystem *fs) {
    unsigned size = x86b_arg(t, 1);
    if (!size) {
        auto file = static_cast<FileHandle_t>(xb::opaque_to_host(x86b_arg(t, 0)));
        size = file ? fs->Size(file) : 0;
    }
    x86b_set_reg(t, X86B_EAX, x86bp_heap_alloc(size ? size : 1, 0));
}

// void FreeOptimalReadBuffer(void *)
void fs_free_optimal_read_buffer(x86b_thread *t, IFileSystem *) {
    const x86b_gptr g = x86b_arg(t, 0);
    if (g && !x86bp_heap_free(g)) xb::log("IFileSystem::FreeOptimalReadBuffer: 0x%08x is not a mod heap block", g);
}
} // namespace xbsdk

// ---- filesystem CUtlBuffer parameters -----------------------------------------------------------
#include "tier1/utlbuffer.h"

namespace xbsdk {
namespace {
CUtlBuffer_i386 *guestBuffer(x86b_gptr g) { return static_cast<CUtlBuffer_i386 *>(x86b_host(g)); }
int nativeFlags(const CUtlBuffer_i386 *b) {
    return (b->m_Flags & CUtlBuffer_i386::TEXT_BUFFER) ? CUtlBuffer::TEXT_BUFFER : 0;
}
void appendToGuest(CUtlBuffer_i386 *b, CUtlBuffer &data) {
    if (data.TellPut() > 0) b->Put(data.Base(), data.TellPut());
    else if (b->IsText()) b->AddNullTermination();
}
} // namespace

// bool ReadFile(const char *pFileName, const char *pPath, CUtlBuffer &buf, int nMaxBytes,
//               int nStartingByte, FSAllocFunc_t pfnAlloc)
void fs_read_file(x86b_thread *t, IBaseFileSystem *fs) {
    auto *b = guestBuffer(x86b_arg(t, 2));
    CUtlBuffer data(0, 0, nativeFlags(b));
    const bool ok = fs->ReadFile(static_cast<const char *>(x86b_host(x86b_arg(t, 0))),
                                 static_cast<const char *>(x86b_host(x86b_arg(t, 1))), data, int(x86b_arg(t, 3)),
                                 int(x86b_arg(t, 4)));
    if (ok) appendToGuest(b, data);
    x86b_set_reg(t, X86B_EAX, ok && !(b->m_Error & CUtlBuffer_i386::PUT_OVERFLOW) ? 1 : 0);
}

// bool ReadToBuffer(FileHandle_t hFile, CUtlBuffer &buf, int nMaxBytes, FSAllocFunc_t pfnAlloc)
void fs_read_to_buffer(x86b_thread *t, IFileSystem *fs) {
    auto file = static_cast<FileHandle_t>(xb::opaque_to_host(x86b_arg(t, 0)));
    auto *b = guestBuffer(x86b_arg(t, 1));
    CUtlBuffer data(0, 0, nativeFlags(b));
    const bool ok = fs->ReadToBuffer(file, data, int(x86b_arg(t, 2)));
    if (ok) appendToGuest(b, data);
    x86b_set_reg(t, X86B_EAX, ok && !(b->m_Error & CUtlBuffer_i386::PUT_OVERFLOW) ? 1 : 0);
}

// bool GetModelKeyValue(const model_t *model, CUtlBuffer &buf)
void modelinfo_get_model_key_value(x86b_thread *t, IVModelInfo *info) {
    static xb::TypeHooks *modelHooks = xb::type_hooks("model_t");
    auto *model = static_cast<const model_t *>(xb::opaque_to_host(x86b_arg(t, 0), modelHooks));
    auto *b = guestBuffer(x86b_arg(t, 1));
    CUtlBuffer data(0, 0, nativeFlags(b));
    const bool ok = info->GetModelKeyValue(model, data);
    if (ok) appendToGuest(b, data);
    x86b_set_reg(t, X86B_EAX, ok ? 1 : 0);
}

// bool WriteFile(const char *pFileName, const char *pPath, CUtlBuffer &buf)
void fs_write_file(x86b_thread *t, IBaseFileSystem *fs) {
    auto *b = guestBuffer(x86b_arg(t, 2));
    // The bytes between the get position and the furthest put, as CUtlBuffer::PeekGet sees them.
    const int end = b->m_nMaxPut > b->m_Put ? b->m_nMaxPut : b->m_Put;
    const int size = end - b->m_Get;
    CUtlBuffer data(0, size > 0 ? size : 0, nativeFlags(b));
    const unsigned char *memory = b->m_Memory.m_pMemory;
    if (size > 0 && memory) data.Put(memory + (b->m_Get - b->m_nOffset), size);
    const bool ok = fs->WriteFile(static_cast<const char *>(x86b_host(x86b_arg(t, 0))),
                                  static_cast<const char *>(x86b_host(x86b_arg(t, 1))), data);
    x86b_set_reg(t, X86B_EAX, ok ? 1 : 0);
}
} // namespace xbsdk

// ---- engine memory the mod uses as its own --------------------------------------------------------
namespace xbsdk {
// void *PvAllocEntPrivateData(long cb): calloc on the engine side.
void engine_alloc_ent_private_data(x86b_thread *t, IVEngineServer *) {
    const uint32_t size = x86b_arg(t, 0);
    x86b_set_reg(t, X86B_EAX, x86bp_heap_alloc(size ? size : 1, 1));
}
// void FreeEntPrivateData(void *pEntity)
void engine_free_ent_private_data(x86b_thread *t, IVEngineServer *) {
    if (const x86b_gptr g = x86b_arg(t, 0)) x86bp_heap_free(g);
}
// void *LockRenderData(int nSizeInBytes) / void UnlockRenderData(void *pData): the engine
// keeps render data on a stack it releases when the last lock goes away; so do we, per thread.
namespace {
thread_local int t_renderLocks;
thread_local std::vector<x86b_gptr> t_renderBlocks;
} // namespace
void render_lock_data(x86b_thread *t, IMatRenderContext *) {
    const uint32_t size = x86b_arg(t, 0);
    const x86b_gptr g = x86bp_heap_alloc(size ? size : 1, 0);
    if (g) t_renderBlocks.push_back(g);
    ++t_renderLocks;
    x86b_set_reg(t, X86B_EAX, g);
}
void render_unlock_data(x86b_thread *, IMatRenderContext *) {
    if (t_renderLocks > 0 && --t_renderLocks == 0) {
        for (x86b_gptr g : t_renderBlocks) x86bp_heap_free(g);
        t_renderBlocks.clear();
    }
}
} // namespace xbsdk

// ---- vcollide_t ---------------------------------------------------------------------------------
namespace xbsdk {
namespace {
// i386 vcollide_t: solidCount:15 + isPacked:1 at 0, descSize 2, solids 4, pKeyValues 8.
struct VCollide32 {
    uint16_t count_packed, descSize;
    uint32_t solids, keyValues;
};
static_assert(sizeof(VCollide32) == 12 && offsetof(VCollide32, solids) == 4 &&
              offsetof(VCollide32, keyValues) == 8, "i386 vcollide_t");

std::mutex g_vcollideLock;
struct EngineCopy {
    x86b_gptr guest;
    std::vector<CPhysCollide *> solids; // the engine's solids when the copy was made
    const char *keyValues;
    bool matches(const vcollide_t *s) const {
        if (int(solids.size()) != s->solidCount || keyValues != s->pKeyValues) return false;
        for (int i = 0; i < s->solidCount; ++i)
            if (solids[size_t(i)] != s->solids[i]) return false;
        return true;
    }
};
std::unordered_map<const vcollide_t *, EngineCopy> g_engineVCollides; // engine record -> window copy
std::unordered_map<x86b_gptr, const vcollide_t *> g_vcollideHost;     // window copy -> engine record
std::unordered_map<x86b_gptr, vcollide_t *> g_modVCollides;           // mod record -> native data

x86b_gptr solidToken(CPhysCollide *solid) {
    static xb::TypeHooks *hooks = xb::type_hooks("CPhysCollide");
    return xb::opaque_to_guest(solid, hooks);
}

void fillGuest(VCollide32 *d, const vcollide_t *s, x86b_gptr (*alloc)(size_t)) {
    d->count_packed = uint16_t(s->solidCount | (s->isPacked << 15));
    d->descSize = s->descSize;
    d->solids = s->solidCount ? alloc(4 * s->solidCount) : 0;
    for (int i = 0; i < s->solidCount; ++i)
        static_cast<uint32_t *>(x86b_host(d->solids))[i] = solidToken(s->solids[i]);
    d->keyValues = 0;
    if (s->pKeyValues) {
        size_t n = strlen(s->pKeyValues) + 1;
        d->keyValues = alloc(n);
        memcpy(x86b_host(d->keyValues), s->pKeyValues, n);
    }
}

x86b_gptr windowAlloc(size_t n) { return x86b_guest(GuestWindow_Alloc(n)); }
x86b_gptr heapAlloc(size_t n) { return x86bp_heap_alloc(n, 1); }

x86b_gptr vcollideToGuest(const void *host) {
    auto *s = static_cast<const vcollide_t *>(host);
    static const bool debug = getenv("X86B_DEBUG_VCOLLIDE") != nullptr;
    if (debug) xb::log("vcollide_t %p: %d solids at %p", host, s ? s->solidCount : -1, s ? (void *)s->solids : nullptr);
    if (x86b_gptr g = x86b_guest(s)) return g;
    std::lock_guard guard(g_vcollideLock);
    auto it = g_engineVCollides.find(s);
    // The MDL cache unloads a model's collision data and loads it again into the same
    // vcollide_t (a level change), where the new solids array can land where the old one was:
    // the copy is checked solid by solid, or the mod builds objects from freed solids (and
    // saves a garbage CollideIndex for them, so they do not restore).
    if (it != g_engineVCollides.end() && it->second.matches(s)) return it->second.guest;
    const x86b_gptr g = windowAlloc(sizeof(VCollide32));
    fillGuest(static_cast<VCollide32 *>(x86b_host(g)), s, windowAlloc);
    EngineCopy copy{g, std::vector<CPhysCollide *>(s->solids, s->solids + s->solidCount), s->pKeyValues};
    if (debug && it != g_engineVCollides.end()) xb::log("vcollide_t %p reloaded: new copy 0x%08x", host, g);
    g_engineVCollides[s] = std::move(copy);
    g_vcollideHost[g] = s;
    return g;
}

void *vcollideToHost(x86b_gptr g) {
    std::lock_guard guard(g_vcollideLock);
    if (auto it = g_vcollideHost.find(g); it != g_vcollideHost.end()) return const_cast<vcollide_t *>(it->second);
    if (auto it = g_modVCollides.find(g); it != g_modVCollides.end()) return it->second;
    xb::log("vcollide_t: guest 0x%08x is neither an engine record nor one the mod loaded", g);
    return nullptr;
}
} // namespace

void install_vcollide_hooks() {
    auto *h = xb::type_hooks("vcollide_t");
    h->to_guest.store(vcollideToGuest);
    h->to_host.store(vcollideToHost);
}

// void VCollideLoad(vcollide_t *pOutput, int solidCount, const char *pBuffer, int size, bool swap)
void physics_vcollide_load(x86b_thread *t, IPhysicsCollision *collision) {
    const x86b_gptr out = x86b_arg(t, 0);
    auto *native = new vcollide_t{};
    collision->VCollideLoad(native, int(x86b_arg(t, 1)), static_cast<const char *>(x86b_host(x86b_arg(t, 2))),
                            int(x86b_arg(t, 3)), (x86b_arg(t, 4) & 0xff) != 0);
    if (!out) {
        collision->VCollideUnload(native);
        delete native;
        return;
    }
    fillGuest(static_cast<VCollide32 *>(x86b_host(out)), native, heapAlloc);
    std::lock_guard guard(g_vcollideLock);
    if (auto it = g_modVCollides.find(out); it != g_modVCollides.end()) {
        collision->VCollideUnload(it->second);
        delete it->second;
    }
    g_modVCollides[out] = native;
}

// void VCollideUnload(vcollide_t *pVCollide)
void physics_vcollide_unload(x86b_thread *t, IPhysicsCollision *collision) {
    const x86b_gptr g = x86b_arg(t, 0);
    if (!g) return;
    vcollide_t *native = nullptr;
    {
        std::lock_guard guard(g_vcollideLock);
        auto it = g_modVCollides.find(g);
        if (it == g_modVCollides.end()) {
            xb::log("IPhysicsCollision::VCollideUnload: guest 0x%08x was not loaded by the mod", g);
            return;
        }
        native = it->second;
        g_modVCollides.erase(it);
    }
    auto *d = static_cast<VCollide32 *>(x86b_host(g));
    if (d->solids) x86bp_heap_free(d->solids);
    if (d->keyValues) x86bp_heap_free(d->keyValues);
    memset(d, 0, sizeof(*d));
    collision->VCollideUnload(native);
    delete native;
}
} // namespace xbsdk

// ---- void * records named by the call they are made in --------------------------------------------
namespace xbsdk {
namespace {
thread_local const char *t_recordType;

// CStaticProp::CreateVPhysics parses each prop's solid with the mod's key handler; its solid_t
// is uninitialized until SetDefaults, so the handler gets it zeroed.
class SolidDefaults final : public IVPhysicsKeyHandler {
public:
    explicit SolidDefaults(IVPhysicsKeyHandler *mod) : mod_(mod) {}
    void ParseKeyValue(void *data, const char *key, const char *value) override {
        RecordScope scope("solid_t");
        mod_->ParseKeyValue(data, key, value);
    }
    void SetDefaults(void *data) override {
        memset(data, 0, sizeof(solid_t));
        RecordScope scope("solid_t");
        mod_->SetDefaults(data);
    }

private:
    IVPhysicsKeyHandler *mod_;
};
} // namespace

void client_frame_stage_notify(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                               int stage) {
    if (stage == FRAME_START) xb::frame_started();
    xb::Call c(p, off, slot, method, false);
    c.u32(uint32_t(stage));
    c.run(X86B_RET_NONE);
}

RecordScope::RecordScope(const char *type) : prev_(t_recordType) { t_recordType = type; }
RecordScope::~RecordScope() { t_recordType = prev_; }

// void CreateVPhysicsRepresentations(IPhysicsEnvironment *, IVPhysicsKeyHandler *pDefaults, void *pGameData)
void staticprops_create_vphysics(x86b_thread *t, IStaticPropMgr *props) {
    auto *env = xb::to_host<::IPhysicsEnvironment>(x86b_arg(t, 0), xbgen::IF_IPhysicsEnvironment);
    auto *handler = xb::to_host<::IVPhysicsKeyHandler>(x86b_arg(t, 1), xbgen::IF_IVPhysicsKeyHandler);
    void *gameData = xb::opaque_to_host(x86b_arg(t, 2), nullptr);
    SolidDefaults defaults(handler);
    props->CreateVPhysicsRepresentations(env, handler ? &defaults : nullptr, gameData);
}

// The guest copy is preceded by its table entry, for the copy back after the call.
x86b_gptr typed_to_guest(xb::Call &c, void *host, const TypedRecord *table, bool out_only) {
    if (!host) return 0;
    if (x86b_gptr g = x86b_guest(host)) return g;
    const char *type = t_recordType;
    const TypedRecord *e = table;
    while (e->name && (!type || strcmp(e->name, type) != 0)) ++e;
    if (!e->name) {
        static std::atomic<int> reported{0};
        if (reported.fetch_add(1) < 16)
            xb::log("void * record %p has no known type (%s); the mod gets an opaque value", host, type ? type : "unnamed");
        return xb::opaque_to_guest(host);
    }
    const x86b_gptr block = xb::Scratch::alloc(8 + e->guest_size, 8);
    memcpy(x86b_host(block), &e, sizeof(e));
    const x86b_gptr g = block + 8;
    if (out_only) memset(x86b_host(g), 0, e->guest_size);
    else if (e->to_guest) e->to_guest(host, g);
    else memcpy(x86b_host(g), host, e->guest_size);
    c.after([](void *h, x86b_gptr guest) {
        const TypedRecord *entry;
        memcpy(&entry, x86b_host(guest - 8), sizeof(entry));
        if (entry->to_host) entry->to_host(guest, h);
        else memcpy(h, x86b_host(guest), entry->guest_size);
    }, host, g);
    return g;
}
} // namespace xbsdk

// ---- CSoundParametersInternal -----------------------------------------------------------------------
namespace xbsdk {
namespace {
// i386: m_pSoundNames 0, m_pConvertedNames 4, counts 8/10, then 16 bytes of plain fields.
struct SoundParams32 {
    uint32_t names, converted;
    uint16_t nNames, nConverted;
    uint8_t rest[16];
};
static_assert(sizeof(SoundParams32) == 28, "i386 CSoundParametersInternal");
struct SoundCopy {
    SoundParams32 *guest;
    void *names, *converted;
    int nNamesCap, nConvertedCap;
};
std::mutex g_soundLock;
std::unordered_map<const void *, SoundCopy> g_soundCopies;

// A SoundFile list: inline in the pointer field when there is one entry (as the SDK does).
uint32_t soundFiles(const SoundFile *list, int count, void *&block, int &cap) {
    if (count == 1) {
        uint32_t inline_value;
        memcpy(&inline_value, list, 4);
        return inline_value;
    }
    if (count <= 0) return 0;
    if (count > cap) {
        GuestWindow_Free(block);
        block = GuestWindow_Alloc(4 * size_t(count));
        cap = count;
    }
    memcpy(block, list, 4 * size_t(count));
    return GuestWindow_ToGuest(block);
}
} // namespace

void sound_internal_parameters(x86b_thread *t, ISoundEmitterSystemBase *sounds) {
    CSoundParametersInternal *p = sounds->InternalGetParametersForSound(int(x86b_arg(t, 0)));
    if (!p) {
        x86b_set_reg(t, X86B_EAX, 0);
        return;
    }
    std::lock_guard guard(g_soundLock);
    SoundCopy &c = g_soundCopies[p];
    if (!c.guest) c.guest = static_cast<SoundParams32 *>(GuestWindow_Alloc(sizeof(SoundParams32)));
    c.guest->nNames = uint16_t(p->NumSoundNames());
    c.guest->nConverted = uint16_t(p->NumConvertedNames());
    c.guest->names = soundFiles(p->GetSoundNames(), p->NumSoundNames(), c.names, c.nNamesCap);
    c.guest->converted = soundFiles(p->GetConvertedNames(), p->NumConvertedNames(), c.converted, c.nConvertedCap);
    // volume, soundlevel, pitch, channel, delay_msec, flags, reserved: same bytes after the
    // two counts (host offset 20, guest offset 12).
    memcpy(c.guest->rest, reinterpret_cast<const char *>(p) + 20, sizeof(c.guest->rest));
    x86b_set_reg(t, X86B_EAX, GuestWindow_ToGuest(c.guest));
}
} // namespace xbsdk

// ---- CCheckTransmitInfo -------------------------------------------------------------------------------
namespace xbsdk {
namespace {
// i386: m_pClientEnt 0, m_PVS[8192] 4, m_nPVSSize 8196, m_pTransmitEdict 8200,
// m_pTransmitAlways 8204, m_AreasNetworked 8208, m_Areas[8] 8212, m_AreaFloodNums[256] 8244,
// m_nMapAreas 8500.
struct CheckTransmit32 {
    uint32_t clientEnt;
    uint8_t pvs[8192];
    int32_t pvsSize;
    uint32_t transmitEdict, transmitAlways;
    int32_t areasNetworked;
    int32_t areas[8];
    uint8_t areaFloodNums[256];
    int32_t mapAreas;
};
static_assert(sizeof(CheckTransmit32) == 8504 && offsetof(CheckTransmit32, pvsSize) == 8196 &&
              offsetof(CheckTransmit32, transmitEdict) == 8200 && offsetof(CheckTransmit32, transmitAlways) == 8204 &&
              offsetof(CheckTransmit32, areas) == 8212 && offsetof(CheckTransmit32, mapAreas) == 8500,
              "i386 CCheckTransmitInfo");
constexpr size_t BitVecBytes = sizeof(CBitVec<MAX_EDICTS>);

void fillCheckTransmit(CheckTransmit32 *d, const CCheckTransmitInfo *s, uint8_t *bits, x86b_gptr gbits) {
    d->clientEnt = xb::mirror_to_guest(s->m_pClientEnt, XB_TYPE("edict_t"));
    static_assert(sizeof(s->m_PVS) == sizeof(d->pvs), "PVS size");
    memcpy(d->pvs, s->m_PVS, sizeof(d->pvs));
    d->pvsSize = s->m_nPVSSize;
    d->transmitEdict = d->transmitAlways = 0;
    if (s->m_pTransmitEdict) {
        memcpy(bits, s->m_pTransmitEdict, BitVecBytes);
        d->transmitEdict = gbits;
    }
    if (s->m_pTransmitAlways) {
        memcpy(bits + BitVecBytes, s->m_pTransmitAlways, BitVecBytes);
        d->transmitAlways = gbits + BitVecBytes;
    }
    d->areasNetworked = s->m_AreasNetworked;
    memcpy(d->areas, s->m_Areas, sizeof(d->areas));
    memcpy(d->areaFloodNums, s->m_AreaFloodNums, sizeof(d->areaFloodNums));
    d->mapAreas = s->m_nMapAreas;
}

std::mutex g_prevLock;
std::unordered_map<const CCheckTransmitInfo *, x86b_gptr> g_prevCopies;

x86b_gptr checkTransmitToGuest(const void *host) {
    auto *s = static_cast<const CCheckTransmitInfo *>(host);
    if (x86b_gptr g = x86b_guest(s)) return g;
    std::lock_guard guard(g_prevLock);
    x86b_gptr &g = g_prevCopies[s];
    if (!g) g = x86b_guest(GuestWindow_Alloc(sizeof(CheckTransmit32) + 2 * BitVecBytes));
    fillCheckTransmit(static_cast<CheckTransmit32 *>(x86b_host(g)), s,
                      static_cast<uint8_t *>(x86b_host(g + sizeof(CheckTransmit32))), g + sizeof(CheckTransmit32));
    return g;
}
} // namespace

x86b_gptr checktransmit_to_guest(xb::Call &c, CCheckTransmitInfo *info) {
    if (!info) return 0;
    if (x86b_gptr g = x86b_guest(info)) return g;
    const x86b_gptr g = xb::Scratch::alloc(sizeof(CheckTransmit32) + 2 * BitVecBytes, 8);
    fillCheckTransmit(static_cast<CheckTransmit32 *>(x86b_host(g)), info,
                      static_cast<uint8_t *>(x86b_host(g + sizeof(CheckTransmit32))), g + sizeof(CheckTransmit32));
    c.after([](void *host, x86b_gptr guest) {
        auto *s = static_cast<CCheckTransmitInfo *>(host);
        auto *d = static_cast<const CheckTransmit32 *>(x86b_host(guest));
        if (s->m_pTransmitEdict && d->transmitEdict)
            memcpy(s->m_pTransmitEdict, x86b_host(d->transmitEdict), BitVecBytes);
        if (s->m_pTransmitAlways && d->transmitAlways)
            memcpy(s->m_pTransmitAlways, x86b_host(d->transmitAlways), BitVecBytes);
        s->m_AreasNetworked = d->areasNetworked;
        memcpy(s->m_Areas, d->areas, sizeof(d->areas));
    }, info, g);
    return g;
}

void install_checktransmit_hooks() {
    xb::type_hooks("CCheckTransmitInfo")->to_guest.store(checkTransmitToGuest);
}
} // namespace xbsdk

// ---- autoplay lists and flashlight states ------------------------------------------------------------
#include "xbgen.h"
#include "modes.h"
namespace xbsdk {
namespace {
std::mutex g_copyLock;
struct ListCopy {
    const unsigned short *source;
    int count;
    x86b_gptr guest;
};
std::unordered_map<const void *, ListCopy> g_autoplay;     // per studiohdr_t
std::unordered_map<uint32_t, x86b_gptr> g_flashlights;      // per shadow handle
} // namespace

void modelinfo_get_autoplay_list(x86b_thread *t, IVModelInfo *info) {
    auto *hdr = static_cast<const studiohdr_t *>(xb::mirror_to_host(x86b_arg(t, 0), XB_TYPE("studiohdr_t")));
    auto *out = static_cast<uint32_t *>(x86b_host(x86b_arg(t, 1)));
    unsigned short *list = nullptr;
    const int count = info->GetAutoplayList(hdr, &list);
    if (out) {
        uint32_t g = 0;
        if (list && count > 0) {
            std::lock_guard guard(g_copyLock);
            ListCopy &c = g_autoplay[hdr];
            if (c.source != list || c.count != count || !c.guest) {
                if (c.guest) GuestWindow_Free(x86b_host(c.guest));
                c = {list, count, x86b_guest(GuestWindow_Alloc(sizeof(unsigned short) * size_t(count)))};
            }
            memcpy(x86b_host(c.guest), list, sizeof(unsigned short) * size_t(count));
            g = c.guest;
        }
        *out = g;
    }
    x86b_set_reg(t, X86B_EAX, uint32_t(count));
}

namespace {
// The mod reads the list after the call and may keep the pointer (legacy GameUI's video
// options do not, GamepadUI's resolution list does not either): one window block, refreshed
// on every call. A longer list gets a new block; the old one stays valid.
x86b_gptr video_modes_copy(const vmode_s *modes, int count) {
    static x86b_gptr copy;
    static int capacity;
    if (!modes || count <= 0) return 0;
    std::lock_guard guard(g_copyLock);
    if (count > capacity) {
        copy = x86b_guest(GuestWindow_Alloc(sizeof(vmode_s) * size_t(count)));
        capacity = copy ? count : 0;
    }
    if (!copy) return 0;
    memcpy(x86b_host(copy), modes, sizeof(vmode_s) * size_t(count));
    return copy;
}
} // namespace

// void GetVideoModes(struct vmode_s **liststart, int *count)
void gameuifuncs_get_video_modes(x86b_thread *t, IGameUIFuncs *funcs) {
    vmode_s *modes = nullptr;
    int count = 0;
    funcs->GetVideoModes(&modes, &count);
    const x86b_gptr copy = video_modes_copy(modes, count);
    if (auto *out = static_cast<uint32_t *>(x86b_host(x86b_arg(t, 0)))) *out = copy;
    if (auto *n = static_cast<int32_t *>(x86b_host(x86b_arg(t, 1)))) *n = copy ? count : 0;
}

// void SetOverlayBindProxy(int iOverlayID, void *pBindProxy). The overlay manager keeps the
// renderable (C_InfoOverlayAccessor's, a host proxy) and binds every overlay material with it
// until the next map, but IClientEntity::Release frees the proxy when the mod releases the
// entity. Each overlay with a bind proxy is remembered here and cleared through the engine when
// that proxy leaves the registry, before it is freed.
namespace {
struct OverlayBind {
    IVEngineClient013 *engine;
    void *renderable;
};
std::mutex g_overlayBindLock;
std::unordered_map<int, OverlayBind> g_overlayBinds; // overlay id -> its bind proxy

void overlayBindRetired(const xb::HostProxy *proxy) {
    std::vector<std::pair<int, OverlayBind>> cleared;
    {
        std::lock_guard guard(g_overlayBindLock);
        for (auto it = g_overlayBinds.begin(); it != g_overlayBinds.end();) {
            if (xb::host_proxy_is(proxy, it->second.renderable)) {
                cleared.push_back(*it);
                it = g_overlayBinds.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto &[id, bind] : cleared) bind.engine->SetOverlayBindProxy(id, nullptr);
    static std::atomic<int> told{0};
    if (!cleared.empty() && told.fetch_add(1) < 4)
        xb::log("overlay bind proxy for guest 0x%08x retired: cleared %zu overlay(s)", proxy->guest_,
                cleared.size());
}
} // namespace

void engine_set_overlay_bind_proxy(x86b_thread *t, IVEngineClient013 *engine) {
    static std::once_flag listen;
    std::call_once(listen, [] { xb::add_host_retire_listener(overlayBindRetired); });
    const int id = int(x86b_arg(t, 0));
    IClientRenderable *renderable = xb::to_host<::IClientRenderable>(x86b_arg(t, 1), xbgen::IF_IClientRenderable);
    {
        std::lock_guard guard(g_overlayBindLock);
        if (renderable) g_overlayBinds[id] = {engine, renderable};
        else g_overlayBinds.erase(id);
    }
    engine->SetOverlayBindProxy(id, renderable);
}

// void ShowMessageDialog(const uint nType, vgui::Panel *pOwner). CMessageDialog calls
// pOwner->OnCommand when a button is pressed: a native virtual call, so the mod's own panel (a
// guest object, no host proxy) cannot be the owner. Without one the dialog reports to GameUI's
// base panel, which closes it.
void gameui_show_message_dialog(x86b_thread *t, IGameUI *ui) {
    const uint32_t type = x86b_arg(t, 0);
    auto *owner = static_cast<vgui::Panel *>(xb::opaque_to_host(x86b_arg(t, 1), XB_TYPE("vgui::Panel")));
    if (owner && x86b_guest(owner)) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 4)
            xb::log("IGameUI::ShowMessageDialog(%u): the mod's owner panel 0x%08x is a guest object; "
                    "the dialog reports to GameUI instead", type, x86b_guest(owner));
        owner = nullptr;
    }
    ui->ShowMessageDialog(type, owner);
}

// void GetVideoModes(int &nCount, vmode_s *&pModes)
void engine_get_video_modes(x86b_thread *t, IVEngineClient013 *engine) {
    vmode_s *modes = nullptr;
    int count = 0;
    engine->GetVideoModes(count, modes);
    const x86b_gptr copy = video_modes_copy(modes, count);
    if (auto *n = static_cast<int32_t *>(x86b_host(x86b_arg(t, 0)))) *n = copy ? count : 0;
    if (auto *out = static_cast<uint32_t *>(x86b_host(x86b_arg(t, 1)))) *out = copy;
}

void shadow_get_flashlight_state(x86b_thread *t, IShadowMgr *shadows) {
    const uint32_t handle = x86b_arg(t, 0);
    const FlashlightState_t &state = shadows->GetFlashlightState(ShadowHandle_t(handle));
    std::lock_guard guard(g_copyLock);
    x86b_gptr &g = g_flashlights[handle];
    if (!g) g = x86b_guest(GuestWindow_Alloc(256)); // the i386 record is 132 bytes
    xbgen::fc_FlashlightState_t_to_guest(&state, g);
    x86b_set_reg(t, X86B_EAX, g);
}
} // namespace xbsdk

namespace xbsdk {
namespace {
struct ResourceCopy {
    x86b_gptr guest;
    size_t size;
};
std::map<std::pair<const ITexture *, uint32_t>, ResourceCopy> g_resources;
} // namespace

void texture_get_resource_data(x86b_thread *t, ITexture *texture) {
    const uint32_t type = x86b_arg(t, 0);
    auto *out = static_cast<uint32_t *>(x86b_host(x86b_arg(t, 1)));
    size_t size = 0;
    const void *data = texture->GetResourceData(type, &size);
    x86b_gptr g = 0;
    if (data && size) {
        std::lock_guard guard(g_copyLock);
        ResourceCopy &c = g_resources[{texture, type}];
        if (!c.guest || c.size < size) {
            if (c.guest) GuestWindow_Free(x86b_host(c.guest));
            c = {x86b_guest(GuestWindow_Alloc(size)), size};
        }
        memcpy(x86b_host(c.guest), data, size);
        g = c.guest;
    }
    if (out) *out = uint32_t(size);
    x86b_set_reg(t, X86B_EAX, g);
}
} // namespace xbsdk

namespace xbsdk {
void render_get_area_bits(x86b_thread *t, IVRenderView *render) {
    // [0] the pointer slot the mod reads, [4..] MAX_AREA_STATE_BYTES (32) of area bits.
    static x86b_gptr block = x86b_guest(GuestWindow_Alloc(4 + 32));
    unsigned char **bits = render->GetAreaBits();
    auto *slot = static_cast<uint32_t *>(x86b_host(block));
    if (bits && *bits) {
        memcpy(x86b_host(block + 4), *bits, 32);
        *slot = block + 4;
    } else {
        *slot = 0;
    }
    x86b_set_reg(t, X86B_EAX, bits ? block : 0);
}
} // namespace xbsdk

namespace xbsdk {
namespace {
struct FlexLock {
    float *weights = nullptr, *delayed = nullptr;
    int count = 0;
    x86b_gptr guest = 0;
    int capacity = 0;
};
thread_local FlexLock t_flex;
} // namespace

void studio_lock_flex_weights(x86b_thread *t, IStudioRender *studio) {
    const int count = int(x86b_arg(t, 0));
    auto *outWeights = static_cast<uint32_t *>(x86b_host(x86b_arg(t, 1)));
    auto *outDelayed = static_cast<uint32_t *>(x86b_host(x86b_arg(t, 2)));
    FlexLock &f = t_flex;
    f.weights = f.delayed = nullptr;
    studio->LockFlexWeights(count, &f.weights, outDelayed ? &f.delayed : nullptr);
    f.count = count;
    if (count > f.capacity) {
        if (f.guest) GuestWindow_Free(x86b_host(f.guest));
        f.guest = x86b_guest(GuestWindow_Alloc(2 * sizeof(float) * size_t(count)));
        f.capacity = count;
    }
    const size_t bytes = sizeof(float) * size_t(count);
    if (f.weights && count) memcpy(x86b_host(f.guest), f.weights, bytes);
    if (f.delayed && count) memcpy(x86b_host(f.guest + bytes), f.delayed, bytes);
    if (outWeights) *outWeights = f.weights ? f.guest : 0;
    if (outDelayed) *outDelayed = f.delayed ? f.guest + uint32_t(bytes) : 0;
}

void studio_unlock_flex_weights(x86b_thread *, IStudioRender *studio) {
    FlexLock &f = t_flex;
    const size_t bytes = sizeof(float) * size_t(f.count);
    if (f.weights && f.count) memcpy(f.weights, x86b_host(f.guest), bytes);
    if (f.delayed && f.count) memcpy(f.delayed, x86b_host(f.guest + bytes), bytes);
    f.weights = f.delayed = nullptr;
    studio->UnlockFlexWeights();
}
} // namespace xbsdk

namespace xbsdk {
namespace {
struct CharRenderInfo32 {
    int32_t x, y;
    uint32_t verts;
    int32_t textureId, abcA, abcB, abcC, fontTall;
    uint32_t currentFont;
    int32_t drawType;
    uint16_t ch;
    uint8_t valid, shouldclip;
};
static_assert(sizeof(CharRenderInfo32) == 44 && offsetof(CharRenderInfo32, verts) == 8 &&
              offsetof(CharRenderInfo32, drawType) == 36 && offsetof(CharRenderInfo32, valid) == 42,
              "i386 CharRenderInfo");
static_assert(sizeof(vgui::Vertex_t) == 16, "i386 Vertex_t");

// A render surface batches two vertices per character. They belong to the
// surface between DrawGetUnicodeCharRenderInfo and DrawRenderCharFromInfo.
struct GlyphVertices {
    vgui::ISurface *surface;
    vgui::Vertex_t *native;
    x86b_gptr guest;
};
thread_local GlyphVertices t_glyph{};
constexpr size_t GlyphBytes = 2 * sizeof(vgui::Vertex_t);
} // namespace

void surface_get_glyph(x86b_thread *t, vgui::ISurface *surface) {
    const wchar_t ch = uint16_t(x86b_arg(t, 0));
    const x86b_gptr g = x86b_arg(t, 1);
    auto *guest = xb::gptr<CharRenderInfo32>(g);
    vgui::CharRenderInfo info{};
    info.drawType = vgui::FontDrawType_t(guest->drawType);
    const bool ok = surface->DrawGetUnicodeCharRenderInfo(ch, info);
    t_glyph = {};
    if (ok) {
        if (info.verts) t_glyph = {surface, info.verts, xb::ret_slot(info.verts, GlyphBytes)};
        info.verts = nullptr;
        xbgen::fc_vgui__CharRenderInfo_to_guest(&info, g);
        guest->verts = t_glyph.guest;
    } else {
        guest->valid = 0;
    }
    xb::ret_u32(t, ok);
}

void surface_draw_glyph(x86b_thread *t, vgui::ISurface *surface) {
    const x86b_gptr g = x86b_arg(t, 0);
    const auto *guest = xb::gptr<const CharRenderInfo32>(g);
    vgui::CharRenderInfo info{};
    xbgen::fc_vgui__CharRenderInfo_to_host(g, &info);
    if (info.valid && info.verts && t_glyph.surface == surface && t_glyph.guest == guest->verts) {
        memcpy(t_glyph.native, info.verts, GlyphBytes);
        info.verts = t_glyph.native;
        t_glyph = {};
    }
    surface->DrawRenderCharFromInfo(info);
}
} // namespace xbsdk

namespace xbsdk {
namespace {
struct ChildList {
    CUtlVector_i386<uint32_t> *vec = nullptr;
    uint32_t *items = nullptr;
    int capacity = 0;
};
std::unordered_map<uint64_t, ChildList> g_children;
} // namespace

void panel_get_children(x86b_thread *t, ::vgui::IPanel *panels) {
    const uint64_t panel = xb::handle_to_host(x86b_arg(t, 0), "vpanel");
    CUtlVector<vgui::VPANEL> &children = panels->GetChildren(vgui::VPANEL(panel));
    std::lock_guard guard(g_copyLock);
    ChildList &c = g_children[panel];
    if (!c.vec) c.vec = static_cast<CUtlVector_i386<uint32_t> *>(GuestWindow_Alloc(sizeof(CUtlVector_i386<uint32_t>)));
    const int n = children.Count();
    if (n > c.capacity) {
        GuestWindow_Free(c.items);
        c.capacity = n + 8;
        c.items = static_cast<uint32_t *>(GuestWindow_Alloc(sizeof(uint32_t) * size_t(c.capacity)));
    }
    for (int i = 0; i < n; ++i) c.items[i] = xb::handle_to_guest(uint64_t(children[i]), "vpanel");
    // An external buffer the mod never grows or frees (CUtlMemory::EXTERNAL_BUFFER_MARKER).
    c.vec->m_Memory.m_pMemory = c.items;
    c.vec->m_Memory.m_nAllocationCount = c.capacity;
    c.vec->m_Memory.m_nGrowSize = -1;
    c.vec->m_Size = n;
    c.vec->m_pElements = c.items;
    x86b_set_reg(t, X86B_EAX, x86b_guest(c.vec));
}
} // namespace xbsdk

#include <atomic>
#include "engine/ivmodelrender.h"
#include "studio.h"
namespace xbsdk {
namespace {
// Bone matrices live as long as studiorender's LockBoneMatrices memory: until the frame's
// models are drawn. A ring in the window keeps each copy alive for many frames' worth of draws.
constexpr size_t BoneRingBytes = 16u << 20;
std::atomic<size_t> g_boneHead{0};
char *g_boneRing = nullptr;
std::once_flag g_boneOnce;

matrix3x4_t *allocBones(int count) {
    static_assert(sizeof(matrix3x4_t) == 48 && sizeof(matrix3x4_t) % 16 == 0, "i386 bone matrix");
    if (count <= 0 || size_t(count) > BoneRingBytes / sizeof(matrix3x4_t)) return nullptr;
    std::call_once(g_boneOnce, [] { g_boneRing = static_cast<char *>(GuestWindow_Alloc(BoneRingBytes)); });
    if (!g_boneRing) return nullptr;
    const size_t bytes = sizeof(matrix3x4_t) * size_t(count);
    size_t head = g_boneHead.load();
    size_t at;
    size_t next;
    do {
        at = head % BoneRingBytes;
        const size_t tail = BoneRingBytes - at;
        if (bytes > tail) {
            at = 0;
            next = head + tail + bytes;
        } else {
            next = head + bytes;
        }
    } while (!g_boneHead.compare_exchange_weak(head, next));
    return reinterpret_cast<matrix3x4_t *>(g_boneRing + at);
}

matrix3x4_t *boneCopy(const matrix3x4_t *bones, int count) {
    auto *out = allocBones(count);
    if (out) memcpy(out, bones, sizeof(matrix3x4_t) * size_t(count));
    return out;
}
} // namespace

// The guest fills the returned matrices and passes the same array to DrawModel.
void studio_lock_bone_matrices(x86b_thread *t, IStudioRender *) {
    x86b_set_reg(t, X86B_EAX, x86b_guest(allocBones(int(x86b_arg(t, 0)))));
}

void modelrender_draw_model_setup(x86b_thread *t, IVModelRender *render) {
    const x86b_gptr infoG = x86b_arg(t, 0), stateG = x86b_arg(t, 1), outG = x86b_arg(t, 3);
    auto *custom = static_cast<matrix3x4_t *>(x86b_host(x86b_arg(t, 2)));
    alignas(16) unsigned char infoRaw[sizeof(ModelRenderInfo_t)] = {};
    auto *info = reinterpret_cast<ModelRenderInfo_t *>(infoRaw);
    xbgen::fc_ModelRenderInfo_t_to_host(infoG, info);
    DrawModelState_t state = {}; // out only: the mod passes an uninitialised local
    matrix3x4_t *bones = nullptr;
    const bool ok = render->DrawModelSetup(*info, &state, custom, &bones);
    uint32_t bonesG = 0;
    if (bones) {
        if (x86b_gptr g = x86b_guest(bones)) bonesG = g;
        else if (state.m_pStudioHdr)
            bonesG = x86b_guest(boneCopy(bones, state.m_pStudioHdr->numbones));
    }
    if (stateG) xbgen::fc_DrawModelState_t_to_guest(&state, stateG);
    if (auto *out = static_cast<uint32_t *>(x86b_host(outG))) *out = bonesG;
    x86b_set_reg(t, X86B_EAX, ok ? 1u : 0u);
}

void modelrender_draw_model_shadow_setup(x86b_thread *t, IVModelRender *render) {
    auto *renderable = xb::to_host<IClientRenderable>(x86b_arg(t, 0), xbgen::IF_IClientRenderable);
    const int body = int(x86b_arg(t, 1)), skin = int(x86b_arg(t, 2));
    const x86b_gptr infoG = x86b_arg(t, 3);
    auto *custom = static_cast<matrix3x4_t *>(x86b_host(x86b_arg(t, 4)));
    if (!infoG) {
        x86b_set_reg(t, X86B_EAX, 0);
        return;
    }
    DrawModelInfo_t info{};  // an output record, often uninitialized on the guest stack
    matrix3x4_t *bones = render->DrawModelShadowSetup(renderable, body, skin, &info, custom);
    uint32_t bonesG = 0;
    if (bones) {
        if (x86b_gptr g = x86b_guest(bones)) bonesG = g;
        else if (info.m_pStudioHdr)
            bonesG = x86b_guest(boneCopy(bones, info.m_pStudioHdr->numbones));
    }
    xbgen::fc_DrawModelInfo_t_to_guest(&info, infoG);
    x86b_set_reg(t, X86B_EAX, bonesG);
}
} // namespace xbsdk

#include "client_textmessage.h"
namespace xbsdk {
namespace {
// client_textmessage_t (IVEngineClient::TextMessageGet): engine-owned, read inline by the mod.
// Each engine message gets an i386 copy in the window. The mod also writes it, as it writes
// the engine's record on Windows: CHudMessage::MsgFunc_HudMsg fills the __NETMESSAGE__ records
// (position, colours, times, font) and reads the text into pMessage with a length of 512, the
// size of the engine's gNetworkTextMessageBuffer ("see tmessage.cpp why 512"), then
// MessageAdd() gets the same record again by name and draws what it wrote. So a copy keeps
// what the mod wrote and takes only what the engine changed since the last crossing, and its
// text is a buffer of its own, at least 512 bytes.
struct TextMessage32 {
    int32_t effect;
    uint8_t r1, g1, b1, a1, r2, g2, b2, a2;
    float x, y, fadein, fadeout, holdtime, fxtime;
    uint32_t pVGuiSchemeFontName, pName, pMessage;
    uint8_t bRoundedRectBackdropBox, pad[3];
    float flBoxSize;
    uint8_t boxcolor[4];
    uint32_t pClearMessage;
};
static_assert(sizeof(TextMessage32) == 64, "i386 client_textmessage_t");
constexpr size_t TextMessageBuffer = 512;
struct TextCopy {
    TextMessage32 *guest = nullptr;
    char *text = nullptr;          // the copy's own pMessage buffer, in the window
    size_t textSize = 0;
    client_textmessage_t last{};   // the engine record as of the last crossing
    std::string lastText;
};
std::mutex g_textLock;
std::unordered_map<const client_textmessage_t *, TextCopy> g_texts;
std::unordered_map<x86b_gptr, const client_textmessage_t *> g_textsBack;

uint32_t textString(const char *s) {
    if (!s) return 0;
    if (x86b_gptr g = x86b_guest(s)) return g;
    return x86b_guest(GuestWindow_String(s));
}

void textMessageText(TextCopy &c, const char *s) {
    const size_t length = s ? strlen(s) + 1 : 1;
    if (length > c.textSize) {
        // The old buffer may still be referenced by the mod (a drawn message); keep it.
        c.textSize = length > TextMessageBuffer ? length : TextMessageBuffer;
        c.text = static_cast<char *>(GuestWindow_Alloc(c.textSize));
    }
    memcpy(c.text, s ? s : "", length);
    c.guest->pMessage = x86b_guest(c.text);
}

x86b_gptr textToGuest(const void *host) {
    auto *m = static_cast<const client_textmessage_t *>(host);
    if (x86b_gptr g = x86b_guest(m)) return g;
    std::lock_guard guard(g_textLock);
    TextCopy &c = g_texts[m];
    const bool fresh = !c.guest;
    if (fresh) {
        c.guest = static_cast<TextMessage32 *>(GuestWindow_Alloc(sizeof(TextMessage32)));
        g_textsBack[x86b_guest(c.guest)] = m;
    }
    TextMessage32 *out = c.guest;
    const client_textmessage_t &last = c.last;
#define XB_TEXT_FIELD(f, value) if (fresh || memcmp(&m->f, &last.f, sizeof(m->f))) out->f = value
    XB_TEXT_FIELD(effect, m->effect);
    XB_TEXT_FIELD(r1, m->r1); XB_TEXT_FIELD(g1, m->g1); XB_TEXT_FIELD(b1, m->b1); XB_TEXT_FIELD(a1, m->a1);
    XB_TEXT_FIELD(r2, m->r2); XB_TEXT_FIELD(g2, m->g2); XB_TEXT_FIELD(b2, m->b2); XB_TEXT_FIELD(a2, m->a2);
    XB_TEXT_FIELD(x, m->x); XB_TEXT_FIELD(y, m->y);
    XB_TEXT_FIELD(fadein, m->fadein); XB_TEXT_FIELD(fadeout, m->fadeout);
    XB_TEXT_FIELD(holdtime, m->holdtime); XB_TEXT_FIELD(fxtime, m->fxtime);
    XB_TEXT_FIELD(pVGuiSchemeFontName, textString(m->pVGuiSchemeFontName));
    XB_TEXT_FIELD(pName, textString(m->pName));
    XB_TEXT_FIELD(bRoundedRectBackdropBox, m->bRoundedRectBackdropBox);
    XB_TEXT_FIELD(flBoxSize, m->flBoxSize);
    if (fresh || memcmp(m->boxcolor, last.boxcolor, 4)) memcpy(out->boxcolor, m->boxcolor, 4);
    XB_TEXT_FIELD(pClearMessage, textString(m->pClearMessage));
#undef XB_TEXT_FIELD
    // The engine rewrites its buffers in place (the demo message), so compare the text too.
    const char *text = m->pMessage ? m->pMessage : "";
    if (fresh || m->pMessage != last.pMessage || c.lastText != text) {
        textMessageText(c, m->pMessage);
        c.lastText = text;
    }
    c.last = *m;
    return x86b_guest(out);
}

void *textToHost(x86b_gptr g) {
    std::lock_guard guard(g_textLock);
    auto it = g_textsBack.find(g);
    return it != g_textsBack.end() ? const_cast<client_textmessage_t *>(it->second) : x86b_host(g);
}
} // namespace

void install_textmessage_hooks() {
    auto *h = xb::type_hooks("client_textmessage_t");
    h->to_guest.store(textToGuest);
    h->to_host.store(textToHost);
}
} // namespace xbsdk

// ---- filesystem async I/O ----------------------------------------------------------------
namespace xbsdk {
namespace {
// With bFreeMemory the filesystem frees the source after writing; a mod heap block gets a
// host copy, and the block goes back to the mod heap now.
const void *ownedSource(x86b_gptr g, int bytes, bool freeMemory) {
    if (!g) return nullptr;
    if (!freeMemory) return x86b_host(g);
    void *copy = malloc(size_t(bytes > 0 ? bytes : 1));
    if (bytes > 0) memcpy(copy, x86b_host(g), size_t(bytes));
    if (!x86bp_heap_free(g)) xb::log("IFileSystem async write: 0x%08x is not a mod heap block; not freed", g);
    return copy;
}
void writeControl(x86b_gptr out, FSAsyncControl_t control) {
    if (auto *p = static_cast<uint32_t *>(x86b_host(out))) *p = xb::opaque_to_guest(control, XB_TYPE("FSAsyncControl_t__"));
}
} // namespace

namespace {
struct AsyncRequest32 {
    uint32_t filename, data;
    int32_t offset, bytes;
    uint32_t callback, context;
    int32_t priority;
    uint32_t flags, pathID, specificFile, allocator;
};
static_assert(sizeof(AsyncRequest32) == 44 && offsetof(AsyncRequest32, callback) == 16 &&
              offsetof(AsyncRequest32, context) == 20 && offsetof(AsyncRequest32, pathID) == 32 &&
              offsetof(AsyncRequest32, allocator) == 40, "i386 FileAsyncRequest_t");

constexpr size_t AsyncCallbackSlots = 32;
std::atomic<x86b_gptr> g_asyncReadCallbacks[AsyncCallbackSlots];

uint32_t toAsyncFile(FSAsyncFile_t file) {
    if (file == FS_INVALID_ASYNC_FILE) return uint32_t(uintptr_t(file));
    return xb::opaque_to_guest(file, XB_TYPE("FSAsyncFile_t__"));
}

FSAsyncFile_t fromAsyncFile(uint32_t file) {
    if (file == uint32_t(uintptr_t(FS_INVALID_ASYNC_FILE))) return FS_INVALID_ASYNC_FILE;
    return static_cast<FSAsyncFile_t>(xb::opaque_to_host(file, XB_TYPE("FSAsyncFile_t__")));
}

template <size_t Index>
void asyncReadComplete(const FileAsyncRequest_t &request, int nBytesRead, FSAsyncStatus_t status) {
    // The request belongs to the filesystem job. The callback gets a fresh i386
    // view and the same guest-owned input buffer and context it gave the job.
    xb::Scratch scratch;
    xb::Call c(g_asyncReadCallbacks[Index].load(), false, "FSAsyncCallbackFunc_t");
    const x86b_gptr g = xb::Scratch::alloc(sizeof(AsyncRequest32), alignof(AsyncRequest32));
    *xb::gptr<AsyncRequest32>(g) = {
        c.str(request.pszFilename), x86b_guest(request.pData), request.nOffset, request.nBytes,
        g_asyncReadCallbacks[Index].load(), x86b_guest(request.pContext), request.priority, request.flags,
        c.str(request.pszPathID), toAsyncFile(request.hSpecificAsyncFile), 0,
    };
    c.ptr(g);
    c.u32(uint32_t(nBytesRead));
    c.u32(uint32_t(status));
    c.run(X86B_RET_NONE);
}

template <size_t... Index>
auto asyncReadTrampolines(std::index_sequence<Index...>) {
    return std::array<void *, sizeof...(Index)>{reinterpret_cast<void *>(&asyncReadComplete<Index>)...};
}

FSAsyncCallbackFunc_t asyncReadCallback(x86b_gptr guest) {
    static const auto table = asyncReadTrampolines(std::make_index_sequence<AsyncCallbackSlots>{});
    return reinterpret_cast<FSAsyncCallbackFunc_t>(
        xb::fnptr_to_host(guest, g_asyncReadCallbacks, table.data(), "FSAsyncCallbackFunc_t"));
}

FSAsyncStatus_t asyncRead(x86b_thread *t, IFileSystem *fs, bool credit) {
    const auto *guest = xb::gptr<const AsyncRequest32>(x86b_arg(t, 0));
    const int count = int(x86b_arg(t, 1));
    if (count == 0) return FSASYNC_OK;
    if (!guest || count < 0) return FSASYNC_ERR_FAILURE;

    std::vector<FileAsyncRequest_t> native(size_t(count), FileAsyncRequest_t{});
    for (int i = 0; i < count; ++i) {
        const AsyncRequest32 &from = guest[i];
        // RTBR captions read into their own buffer. Ownership transfer and
        // allocator callbacks require a separate policy for native job cleanup.
        constexpr unsigned bufferFlags = FSASYNC_FLAGS_ALLOCNOFREE | FSASYNC_FLAGS_FREEDATAPTR |
                                         FSASYNC_FLAGS_NULLTERMINATE;
        if (!from.filename || (from.bytes >= 0 && !from.data) || from.allocator ||
            (from.flags & bufferFlags)) {
            xb::log("IFileSystem async read: unsupported buffer ownership (request %d)", i);
            return FSASYNC_ERR_FAILURE;
        }
        FileAsyncRequest_t &to = native[i];
        to.pszFilename = xb::gptr<const char>(from.filename);
        to.pData = x86b_host(from.data);
        to.nOffset = from.offset;
        to.nBytes = from.bytes;
        to.pfnCallback = asyncReadCallback(from.callback);
        if (from.callback && !to.pfnCallback) return FSASYNC_ERR_FAILURE;
        to.pContext = x86b_host(from.context);
        to.priority = from.priority;
        to.flags = from.flags;
        // The job duplicates the filename. It only retains the path ID pointer.
        const auto *path = xb::gptr<const char>(from.pathID);
        to.pszPathID = path ? xb::gptr<const char>(xb::intern(path)) : nullptr;
        to.hSpecificAsyncFile = fromAsyncFile(from.specificFile);
    }

    const x86b_gptr controlG = x86b_arg(t, credit ? 4 : 2);
    std::vector<FSAsyncControl_t> controls(controlG ? size_t(count) : 0);
    const char *file = credit ? xb::gptr<const char>(x86b_arg(t, 2)) : nullptr;
    if (file) file = xb::gptr<const char>(xb::intern(file));
    auto *out = controlG ? controls.data() : nullptr;
    const auto status = credit
        ? fs->AsyncReadMultipleCreditAlloc(native.data(), count, file, int(x86b_arg(t, 3)), out)
        : fs->AsyncReadMultiple(native.data(), count, out);
    for (size_t i = 0; i < controls.size(); ++i)
        writeControl(controlG + x86b_gptr(i * sizeof(uint32_t)), controls[i]);
    return status;
}
} // namespace

void fs_async_read(x86b_thread *t, IFileSystem *fs) {
    xb::ret_u32(t, uint32_t(asyncRead(t, fs, false)));
}

void fs_async_read_credit(x86b_thread *t, IFileSystem *fs) {
    xb::ret_u32(t, uint32_t(asyncRead(t, fs, true)));
}

void fs_async_write(x86b_thread *t, IFileSystem *fs) {
    const auto *name = static_cast<const char *>(x86b_host(x86b_arg(t, 0)));
    const int bytes = int(x86b_arg(t, 2));
    const bool freeMemory = (x86b_arg(t, 3) & 0xff) != 0;
    const bool append = (x86b_arg(t, 4) & 0xff) != 0;
    const x86b_gptr controlG = x86b_arg(t, 5);
    FSAsyncControl_t control = nullptr;
    const FSAsyncStatus_t r = fs->AsyncWrite(name, ownedSource(x86b_arg(t, 1), bytes, freeMemory), bytes, freeMemory,
                                             append, controlG ? &control : nullptr);
    writeControl(controlG, control);
    x86b_set_reg(t, X86B_EAX, uint32_t(r));
}

void fs_async_append(x86b_thread *t, IFileSystem *fs) {
    const auto *name = static_cast<const char *>(x86b_host(x86b_arg(t, 0)));
    const int bytes = int(x86b_arg(t, 2));
    const bool freeMemory = (x86b_arg(t, 3) & 0xff) != 0;
    const x86b_gptr controlG = x86b_arg(t, 4);
    FSAsyncControl_t control = nullptr;
    const FSAsyncStatus_t r = fs->AsyncAppend(name, ownedSource(x86b_arg(t, 1), bytes, freeMemory), bytes, freeMemory,
                                              controlG ? &control : nullptr);
    writeControl(controlG, control);
    x86b_set_reg(t, X86B_EAX, uint32_t(r));
}
} // namespace xbsdk

// ---- IMatRenderContext::GetCallQueue ---------------------------------------------------------
namespace xbsdk {
// The queued material system's call queue runs functors on the render thread; the mod's
// functors are guest code. With no queue the mod makes those calls itself (as with
// mat_queue_mode 0), and they reach the queued render context in order.
void render_no_call_queue(x86b_thread *t, IMatRenderContext *) { x86b_set_reg(t, X86B_EAX, 0); }
} // namespace xbsdk

// ---- IVModelRender::SetViewTarget ---------------------------------------------------------
namespace xbsdk {
// SetViewTarget(const CStudioHdr *, int, const Vector &) reads only GetRenderHdr(), the
// studiohdr_t * that is CStudioHdr's first member in both layouts. The engine gets a stand-in
// holding the native studio header behind the mod's.
void modelrender_set_view_target(x86b_thread *t, IVModelRender *render) {
    const auto *hdr = static_cast<const uint32_t *>(x86b_host(x86b_arg(t, 0)));
    const auto *target = static_cast<const Vector *>(x86b_host(x86b_arg(t, 2)));
    if (!hdr || !*hdr || !target) return;
    const void *standIn[8] = {xb::mirror_to_host(*hdr, XB_TYPE("studiohdr_t"))};
    render->SetViewTarget(reinterpret_cast<const CStudioHdr *>(standIn), int(x86b_arg(t, 1)), *target);
}
} // namespace xbsdk

// ---- OverlayText_t (IVDebugOverlay::GetFirst/GetNext) ----------------------------------------
#include "overlaytext.h"
namespace xbsdk {
namespace {
// The engine's debug text list, read inline by the mod. Same layout up to the next pointer
// (offset 568); each entry gets a window copy, linked to the copies of the following ones.
constexpr size_t OverlayBody = 568;
static_assert(offsetof(OverlayText_t, nextOverlayText) == OverlayBody, "native OverlayText_t");
std::mutex g_overlayLock;
std::unordered_map<const OverlayText_t *, char *> g_overlays;
std::unordered_map<x86b_gptr, const OverlayText_t *> g_overlaysBack;

x86b_gptr overlayToGuest(const void *host) {
    if (!host) return 0;
    if (x86b_gptr g = x86b_guest(host)) return g;
    std::lock_guard guard(g_overlayLock);
    x86b_gptr first = 0;
    uint32_t *link = nullptr;
    for (auto *o = static_cast<const OverlayText_t *>(host); o; o = o->nextOverlayText) {
        char *&copy = g_overlays[o];
        if (!copy) {
            copy = static_cast<char *>(GuestWindow_Alloc(OverlayBody + 4));
            g_overlaysBack[x86b_guest(copy)] = o;
        }
        memcpy(copy, o, OverlayBody);
        const x86b_gptr g = x86b_guest(copy);
        if (link) *link = g;
        else first = g;
        link = reinterpret_cast<uint32_t *>(copy + OverlayBody);
        *link = 0;
    }
    return first;
}

void *overlayToHost(x86b_gptr g) {
    std::lock_guard guard(g_overlayLock);
    auto it = g_overlaysBack.find(g);
    return it != g_overlaysBack.end() ? const_cast<OverlayText_t *>(it->second) : nullptr;
}
} // namespace

void install_overlay_hooks() {
    auto *h = xb::type_hooks("OverlayText_t");
    h->to_guest.store(overlayToGuest);
    h->to_host.store(overlayToHost);
}
} // namespace xbsdk

// ---- IPhysicsCollision::CreateDebugMesh / DestroyDebugMesh -----------------------------------
namespace xbsdk {
namespace {
std::mutex g_debugMeshLock;
std::unordered_map<x86b_gptr, Vector *> g_debugMeshes; // window copy -> vphysics's array
} // namespace

// int CreateDebugMesh(const CPhysCollide *, Vector **outVerts): vphysics allocates the
// vertices; the mod gets a window copy, freed with the original by DestroyDebugMesh.
void physics_create_debug_mesh(x86b_thread *t, IPhysicsCollision *collision) {
    auto *collide = static_cast<const CPhysCollide *>(xb::opaque_to_host(x86b_arg(t, 0), XB_TYPE("CPhysCollide")));
    auto *out = static_cast<uint32_t *>(x86b_host(x86b_arg(t, 1)));
    Vector *verts = nullptr;
    const int count = collide ? collision->CreateDebugMesh(collide, &verts) : 0;
    x86b_gptr copy = 0;
    if (verts && count > 0) {
        void *block = GuestWindow_Alloc(sizeof(Vector) * size_t(count));
        memcpy(block, verts, sizeof(Vector) * size_t(count));
        copy = x86b_guest(block);
        std::lock_guard guard(g_debugMeshLock);
        g_debugMeshes[copy] = verts;
    } else if (verts) {
        collision->DestroyDebugMesh(count, verts);
    }
    if (out) *out = copy;
    x86b_set_reg(t, X86B_EAX, uint32_t(copy ? count : 0));
}

void physics_destroy_debug_mesh(x86b_thread *t, IPhysicsCollision *collision) {
    const int count = int(x86b_arg(t, 0));
    const x86b_gptr copy = x86b_arg(t, 1);
    Vector *verts = nullptr;
    {
        std::lock_guard guard(g_debugMeshLock);
        auto it = g_debugMeshes.find(copy);
        if (it == g_debugMeshes.end()) return;
        verts = it->second;
        g_debugMeshes.erase(it);
    }
    collision->DestroyDebugMesh(count, verts);
    GuestWindow_Free(x86b_host(copy));
}
// i386 SpatializationInfo_t (soundinfo.h, pack(4)): type 0, SoundInfo_t info 4 (92 bytes:
// pszName at +12 is a pointer), pOrigin 96, pAngles 100, pflRadius 104; 108 bytes.
namespace {
#pragma pack(push, 4)
struct SoundInfo32 {
    int32_t sequence, entity, channel;
    uint32_t name;
    Vector origin, direction;
    float volume;
    int32_t soundlevel;
    bool looping;
    int32_t pitch, special_dsp;
    Vector listener_origin;
    int32_t flags, sound_num;
    float delay;
    bool sentence, ambient;
    int32_t speaker_entity;
};
struct Spatialization32 {
    int32_t type;
    SoundInfo32 info;
    uint32_t origin, angles, radius;
};
#pragma pack(pop)
static_assert(sizeof(SoundInfo32) == 92 && offsetof(SoundInfo32, pitch) == 52 && offsetof(SoundInfo32, speaker_entity) == 88,
              "i386 SoundInfo_t layout");
static_assert(sizeof(Spatialization32) == 108 && offsetof(Spatialization32, origin) == 96, "i386 SpatializationInfo_t layout");
} // namespace

bool entity_get_sound_spatialization(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method,
                                     SpatializationInfo_t &info) {
    xb::Scratch scratch;
    const x86b_gptr g = xb::Scratch::alloc(sizeof(Spatialization32), 4);
    auto *s = static_cast<Spatialization32 *>(x86b_host(g));
    memset(s, 0, sizeof(*s));
    const SoundInfo_t &in = info.info;
    s->type = int32_t(info.type);
    s->info.sequence = in.nSequenceNumber;
    s->info.entity = in.nEntityIndex;
    s->info.channel = in.nChannel;
    if (in.pszName) {
        s->info.name = x86b_guest(in.pszName);
        if (!s->info.name) {
            const size_t n = strlen(in.pszName) + 1;
            s->info.name = xb::Scratch::alloc(n, 1);
            memcpy(x86b_host(s->info.name), in.pszName, n);
        }
    }
    s->info.origin = in.vOrigin;
    s->info.direction = in.vDirection;
    s->info.volume = in.fVolume;
    s->info.soundlevel = int32_t(in.Soundlevel);
    s->info.looping = in.bLooping;
    s->info.pitch = in.nPitch;
    s->info.special_dsp = in.nSpecialDSP;
    s->info.listener_origin = in.vListenerOrigin;
    s->info.flags = in.nFlags;
    s->info.sound_num = in.nSoundNum;
    s->info.delay = in.fDelay;
    s->info.sentence = in.bIsSentence;
    s->info.ambient = in.bIsAmbient;
    s->info.speaker_entity = in.nSpeakerEntity;
    // Each requested output starts as the caller's value, as the mod may only adjust it.
    auto out = [](const void *host, size_t n) -> x86b_gptr {
        if (!host) return 0;
        const x86b_gptr o = xb::Scratch::alloc(n, 4);
        memcpy(x86b_host(o), host, n);
        return o;
    };
    s->origin = out(info.pOrigin, sizeof(Vector));
    s->angles = out(info.pAngles, sizeof(QAngle));
    s->radius = out(info.pflRadius, sizeof(float));

    xb::Call c(p, off, slot, method, false);
    c.u32(g);
    const bool r = (c.run(X86B_RET_U32).u32 & 0xff) != 0;
    if (info.pOrigin) memcpy(info.pOrigin, x86b_host(s->origin), sizeof(Vector));
    if (info.pAngles) memcpy(info.pAngles, x86b_host(s->angles), sizeof(QAngle));
    if (info.pflRadius) memcpy(info.pflRadius, x86b_host(s->radius), sizeof(float));
    return r;
}
} // namespace xbsdk

// ---- bf_write (IVEngineServer message writers) -----------------------------------------------
namespace xbsdk {
// IVEngineServer::UserMessageBegin/EntityMessageBegin return the engine's message writer; the
// mod writes into it with its own tier1 until MessageEnd. The mod gets a window descriptor in
// the i386 layout over a window copy of the payload, kept per native writer; MessageEnd copies
// the result back before the engine reads the writer.
namespace {
struct BitWriter32 {
    uint32_t data;
    int32_t bytes, bits, cur;
    uint8_t overflow, assert_on_overflow, pad[2];
    uint32_t debug_name;
};
static_assert(sizeof(BitWriter32) == 24, "i386 bf_write");
struct WindowWriter {
    BitWriter32 *desc;
    uint8_t *payload;
    int capacity;
    bool pending;
};
std::mutex g_writerLock;
std::unordered_map<const bf_write *, WindowWriter> g_writers;

x86b_gptr bfWriterToGuest(const void *host) {
    auto *buf = static_cast<bf_write *>(const_cast<void *>(host));
    if (x86b_gptr g = x86b_guest(buf)) return g;
    std::lock_guard guard(g_writerLock);
    WindowWriter &w = g_writers[buf];
    const int bytes = (buf->GetMaxNumBits() + 7) / 8;
    if (!w.desc || w.capacity < bytes) {
        GuestWindow_Free(w.payload);
        if (!w.desc) w.desc = static_cast<BitWriter32 *>(GuestWindow_Alloc(sizeof(BitWriter32)));
        w.payload = static_cast<uint8_t *>(GuestWindow_Alloc(size_t((bytes + 3) & ~3) + 4));
        w.capacity = bytes;
    }
    const int cur = buf->GetNumBitsWritten();
    if (buf->GetBasePointer()) memcpy(w.payload, buf->GetBasePointer(), size_t((cur + 7) / 8));
    w.desc->data = GuestWindow_ToGuest(w.payload);
    w.desc->bytes = bytes;
    w.desc->bits = buf->GetMaxNumBits();
    w.desc->cur = cur;
    w.desc->overflow = buf->IsOverflowed();
    w.desc->assert_on_overflow = 0;
    w.desc->debug_name = buf->GetDebugName() ? GuestWindow_ToGuest(GuestWindow_String(buf->GetDebugName())) : 0;
    w.pending = true;
    return GuestWindow_ToGuest(w.desc);
}
void syncWriter(bf_write *buf, WindowWriter &w) {
    if (!w.pending) return;
    w.pending = false;
    int cur = w.desc->cur;
    if (cur > buf->GetMaxNumBits()) cur = buf->GetMaxNumBits();
    if (buf->GetBasePointer()) memcpy(buf->GetBasePointer(), w.payload, size_t((cur + 7) / 8));
    buf->SeekToBit(cur);
    if (w.desc->overflow && !buf->IsOverflowed()) buf->SetOverflowFlag();
}
} // namespace

// void MessageEnd(void)
void engine_message_end(x86b_thread *, IVEngineServer *engine) {
    {
        std::lock_guard guard(g_writerLock);
        for (auto &[buf, w] : g_writers) syncWriter(const_cast<bf_write *>(buf), w);
    }
    engine->MessageEnd();
}

void install_bitwriter_hooks() { xb::type_hooks("bf_write")->to_guest.store(bfWriterToGuest); }
} // namespace xbsdk
