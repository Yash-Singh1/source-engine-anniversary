// i386 views of tier1 containers that 32-bit mod code owns. When an interface hands the
// engine a mod's CUtlVector or CUtlBuffer by reference, the converters read and fill the mod's
// object in place through these views: the mod's layout, tier1's inline growth rules, and the
// mod's own heap, so the mod later frees or grows the memory with its own code. Elements must
// be in their i386 layout.
#pragma once

#include "guestwindow.h"
#include "x86bridge.h"

#include <stddef.h>
#include <string.h>

// A pointer field of an i386 record: a 32-bit guest address that reads as T *.
template <class T> class gref {
  public:
    gref() = default;
    gref(T *p) : guest_(x86b_guest(p)) {}
    gref &operator=(T *p) {
        guest_ = x86b_guest(p);
        return *this;
    }
    operator T *() const { return Get(); }
    T *operator->() const { return Get(); }
    T *Get() const { return static_cast<T *>(x86b_host(guest_)); }
    uint32_t Guest() const { return guest_; }
    void SetGuest(uint32_t g) { guest_ = g; }

  private:
    uint32_t guest_ = 0;
};

template <class T> struct CUtlMemory_i386 {
    enum { EXTERNAL_BUFFER_MARKER = -1, EXTERNAL_CONST_BUFFER_MARKER = -2 };

    gref<T> m_pMemory;
    int m_nAllocationCount;
    int m_nGrowSize;

    bool IsExternallyAllocated() const { return m_nGrowSize < 0; }
    bool IsReadOnly() const { return m_nGrowSize == EXTERNAL_CONST_BUFFER_MARKER; }
    int NumAllocated() const { return m_nAllocationCount; }
    T &operator[](int i) const { return m_pMemory[i]; }

    // UtlMemory_CalcNewAllocationCount, as compiled into the mod.
    static int CalcNewAllocationCount(int nAllocationCount, int nGrowSize, int nNewSize, int nBytesItem) {
        if (nGrowSize) return (1 + ((nNewSize - 1) / nGrowSize)) * nGrowSize;
        if (!nAllocationCount) nAllocationCount = (31 + nBytesItem) / nBytesItem;
        while (nAllocationCount < nNewSize)
            nAllocationCount *= 2;
        return nAllocationCount;
    }

    // CUtlMemory::Grow. False if the memory is external or the heap is gone.
    bool Grow(int num = 1) {
        if (IsExternallyAllocated() || num <= 0) return false;
        int nNew = CalcNewAllocationCount(m_nAllocationCount, m_nGrowSize, m_nAllocationCount + num, sizeof(T));
        uint32_t nMemory = GuestHeap_Realloc(m_pMemory.Guest(), (size_t)nNew * sizeof(T));
        if (!nMemory) return false;
        m_pMemory.SetGuest(nMemory);
        m_nAllocationCount = nNew;
        return true;
    }

    bool EnsureCapacity(int num) { return m_nAllocationCount >= num || Grow(num - m_nAllocationCount); }

    // CUtlMemory::ConvertToGrowableMemory.
    bool ConvertToGrowableMemory(int nGrowSize) {
        if (!IsExternallyAllocated()) return true;
        m_nGrowSize = nGrowSize;
        if (!m_nAllocationCount) {
            m_pMemory = nullptr;
            return true;
        }
        size_t nBytes = (size_t)m_nAllocationCount * sizeof(T);
        uint32_t nMemory = GuestHeap_Alloc(nBytes);
        if (!nMemory) return false;
        memcpy(x86b_host(nMemory), m_pMemory, nBytes);
        m_pMemory.SetGuest(nMemory);
        return true;
    }
};

template <class T> struct CUtlVector_i386 {
    CUtlMemory_i386<T> m_Memory;
    int m_Size;
    gref<T> m_pElements; // debugger view; tier1 keeps it equal to m_Memory.m_pMemory

    int Count() const { return m_Size; }
    T &operator[](int i) const { return m_Memory[i]; }
    T *Base() const { return m_Memory.m_pMemory; }

    // CUtlVector::AddToTail for an element already in its i386 layout. -1 on failure.
    int AddToTail(const T &src) {
        if (m_Size + 1 > m_Memory.NumAllocated() && !m_Memory.Grow(m_Size + 1 - m_Memory.NumAllocated())) return -1;
        m_pElements = m_Memory.m_pMemory;
        memcpy((void *)&m_Memory[m_Size], &src, sizeof(T));
        return m_Size++;
    }

    void RemoveAll() { m_Size = 0; }
};

// CUtlString (one CUtlBinaryBlock): the characters and their terminator in the mod's heap;
// m_nActualLength counts the terminator, 0 for an empty string.
struct CUtlString_i386 {
    CUtlMemory_i386<char> m_Memory;
    int m_nActualLength;

    const char *Get() const { return m_nActualLength > 0 && m_Memory.m_pMemory.Guest() ? m_Memory.m_pMemory.Get() : ""; }

    // A new string in the mod's heap; the previous contents are not freed.
    bool Init(const char *s) {
        const size_t n = s ? strlen(s) + 1 : 0;
        const uint32_t memory = n ? GuestHeap_Alloc(n) : 0;
        m_Memory.m_pMemory.SetGuest(memory);
        m_Memory.m_nAllocationCount = memory ? int(n) : 0;
        m_Memory.m_nGrowSize = 0;
        m_nActualLength = m_Memory.m_nAllocationCount;
        if (memory) memcpy(m_Memory.m_pMemory.Get(), s, n);
        return n == 0 || memory != 0;
    }

    // CUtlMemory::Purge.
    void Purge() {
        if (!m_Memory.IsExternallyAllocated() && m_Memory.m_pMemory.Guest()) GuestHeap_Free(m_Memory.m_pMemory.Guest());
        m_Memory.m_pMemory.SetGuest(0);
        m_Memory.m_nAllocationCount = 0;
        m_nActualLength = 0;
    }
};

struct CUtlBuffer_i386 {
    enum { TEXT_BUFFER = 0x1, EXTERNAL_GROWABLE = 0x2, CONTAINS_CRLF = 0x4, READ_ONLY = 0x8 };
    enum { PUT_OVERFLOW = 0x1, GET_OVERFLOW = 0x2 };

    CUtlMemory_i386<unsigned char> m_Memory;
    int m_Get;
    int m_Put;
    unsigned char m_Error;
    unsigned char m_Flags;
    unsigned char m_Reserved;
    int m_nTab;
    int m_nMaxPut;
    int m_nOffset;
    uint32_t m_GetOverflowFunc; // MSVC member function pointers into the mod
    uint32_t m_PutOverflowFunc;
    uint32_t m_Byteswap; // CByteswap bit fields

    bool IsReadOnly() const { return (m_Flags & READ_ONLY) != 0; }
    bool IsGrowable() const { return (m_Flags & EXTERNAL_GROWABLE) != 0; }
    bool IsText() const { return (m_Flags & TEXT_BUFFER) != 0; }
    int TellPut() const { return m_Put; }

    // CUtlBuffer::PutOverflow, the mod's default. A buffer with a custom
    // overflow function (CUtlInplaceBuffer and the like) needs a guest call.
    bool PutOverflow(int nSize) {
        if (m_Memory.IsExternallyAllocated()) {
            if (!IsGrowable() || !m_Memory.ConvertToGrowableMemory(0)) return false;
        }
        while (m_Memory.NumAllocated() < m_Put - m_nOffset + nSize) {
            if (!m_Memory.Grow()) return false;
        }
        return true;
    }

    bool CheckPut(int nSize) {
        if ((m_Error & PUT_OVERFLOW) || IsReadOnly()) return false;
        if (m_Put < m_nOffset || m_Memory.NumAllocated() < m_Put - m_nOffset + nSize) {
            if (!PutOverflow(nSize)) {
                m_Error |= PUT_OVERFLOW;
                return false;
            }
        }
        return true;
    }

    void AddNullTermination() {
        if (m_Put <= m_nMaxPut) return;
        if (!IsReadOnly() && !(m_Error & PUT_OVERFLOW)) {
            if (CheckPut(1)) {
                int nIndex = m_Put - m_nOffset;
                if (nIndex >= 0) m_Memory[nIndex] = 0;
            } else {
                m_Error &= ~PUT_OVERFLOW;
            }
        }
        m_nMaxPut = m_Put;
    }

    // CUtlBuffer::Put.
    void Put(const void *pMem, int nSize) {
        if (nSize && CheckPut(nSize)) {
            int nIndex = m_Put - m_nOffset;
            if (nIndex >= 0) {
                memcpy(&m_Memory[nIndex], pMem, nSize);
                m_Put += nSize;
                AddNullTermination();
            }
        }
    }

    // CUtlBuffer::EnsureCapacity.
    bool EnsureCapacity(int num) {
        if (IsText()) ++num; // room for the null terminator
        return m_Memory.EnsureCapacity(num);
    }
};

// i386 layouts (Mapbase, i686 MSVC).
static_assert(sizeof(CUtlMemory_i386<int>) == 12, "CUtlMemory i386 size");
static_assert(sizeof(CUtlVector_i386<int>) == 20, "CUtlVector i386 size");
static_assert(offsetof(CUtlVector_i386<int>, m_Size) == 12, "CUtlVector::m_Size i386 offset");
static_assert(offsetof(CUtlVector_i386<int>, m_pElements) == 16, "CUtlVector::m_pElements i386 offset");
static_assert(sizeof(CUtlString_i386) == 16, "CUtlString i386 size");
static_assert(sizeof(CUtlBuffer_i386) == 48, "CUtlBuffer i386 size");
static_assert(offsetof(CUtlBuffer_i386, m_Get) == 12, "CUtlBuffer::m_Get i386 offset");
static_assert(offsetof(CUtlBuffer_i386, m_Put) == 16, "CUtlBuffer::m_Put i386 offset");
static_assert(offsetof(CUtlBuffer_i386, m_Error) == 20, "CUtlBuffer::m_Error i386 offset");
static_assert(offsetof(CUtlBuffer_i386, m_nTab) == 24, "CUtlBuffer::m_nTab i386 offset");
static_assert(offsetof(CUtlBuffer_i386, m_nMaxPut) == 28, "CUtlBuffer::m_nMaxPut i386 offset");
static_assert(offsetof(CUtlBuffer_i386, m_nOffset) == 32, "CUtlBuffer::m_nOffset i386 offset");
static_assert(offsetof(CUtlBuffer_i386, m_GetOverflowFunc) == 36, "CUtlBuffer::m_GetOverflowFunc i386 offset");
static_assert(offsetof(CUtlBuffer_i386, m_PutOverflowFunc) == 40, "CUtlBuffer::m_PutOverflowFunc i386 offset");
static_assert(offsetof(CUtlBuffer_i386, m_Byteswap) == 44, "CUtlBuffer::m_Byteswap i386 offset");
