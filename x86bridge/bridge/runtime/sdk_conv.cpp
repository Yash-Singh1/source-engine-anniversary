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
