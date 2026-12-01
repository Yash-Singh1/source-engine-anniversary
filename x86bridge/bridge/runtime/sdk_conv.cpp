// See sdk_conv.h.
#include "sdk_headers.h"
#include "sdk_conv.h"

namespace xbsdk {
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
#include <mutex>
#include <string>
#include <unordered_map>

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

void kv_assign_guest(x86b_gptr g, const KeyValues *h) {
    if (!g || !h) return;
    KV32 *k = kv(g);
    freeChildren(k);
    freeValue(k);
    k->i = 0;
    fillGuest(k, h);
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
#include "tier1/utl_i386.h"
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
