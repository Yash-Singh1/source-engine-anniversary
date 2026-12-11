// The guest window and the bridge's arena in it (include/guestwindow.h). The arena holds the
// window copies the bridge makes of engine records; the mod's own allocations come from the
// PE loader's heap (GuestHeap_*), which never touches the arena's range.
#include "guestwindow.h"
#include "x86bridge_pe.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include <string>
#include <unordered_set>

uint8_t *g_pGuestWindowBase = nullptr;

namespace {

const uint64_t kWindowSize = (uint64_t)1 << 32;
// Engine records live in [0x60000000, 0x80000000): below 2 GiB, because mod
// code may treat addresses as signed, and away from the PE images at 0x10000000
// and the guest heaps that grow up from 64 KiB.
const uint32_t kArenaStart = 0x60000000u;
const uint32_t kArenaEnd = 0x80000000u;
const size_t kCommitStep = 1u << 20;
const size_t kHeader = 16;
const size_t kSlab = 256 * 1024;
const size_t kPage = 16 * 1024;
const uint32_t kMagic = 0x57474e44u; // "DNGW"

// Size classes: 16-byte steps to 1 KiB, then eight steps per doubling to 32 KiB.
const int kClassCount = 64 + 5 * 8;

struct BlockHeader {
    uint64_t nSize;  // usable bytes
    uint32_t nClass; // size class, or kClassCount for a page run
    uint32_t nMagic;
};
static_assert(sizeof(BlockHeader) == kHeader, "block header size");

struct FreeBlock {
    FreeBlock *pNext;
};

struct FreeRun {
    FreeRun *pNext;
    size_t nBytes; // whole run including the header
};

pthread_mutex_t s_Lock = PTHREAD_MUTEX_INITIALIZER;
pthread_once_t s_ReserveOnce = PTHREAD_ONCE_INIT;
uint8_t *s_pBump;      // next unused arena byte
uint8_t *s_pCommitted; // end of the committed part of the arena
uint8_t *s_pArenaEnd;
FreeBlock *s_FreeLists[kClassCount];
uint8_t *s_pSlabCursor[kClassCount];
uint8_t *s_pSlabEnd[kClassCount];
FreeRun *s_pFreeRuns;

size_t ClassSize(int nClass) {
    if (nClass < 64) return (nClass + 1) * 16;
    int nOctave = (nClass - 64) / 8; // 0: 1..2 KiB, 4: 16..32 KiB
    int nStep = (nClass - 64) % 8 + 1;
    size_t nBase = (size_t)1024 << nOctave;
    return nBase + nStep * (nBase / 8);
}

int ClassFor(size_t nSize) {
    if (nSize <= 1024) return nSize ? (int)((nSize + 15) / 16) - 1 : 0;
    for (int nClass = 64; nClass < kClassCount; ++nClass) {
        if (ClassSize(nClass) >= nSize) return nClass;
    }
    return kClassCount;
}

void Reserve() {
    // Reserve twice the window and keep the 4 GiB-aligned middle.
    void *pReservation = mmap(NULL, 2 * kWindowSize, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (pReservation == MAP_FAILED) {
        fprintf(stderr, "x86bridge: cannot reserve the 4 GiB guest window\n");
        return;
    }
    uintptr_t nStart = (uintptr_t)pReservation;
    uintptr_t nAligned = (nStart + kWindowSize - 1) & ~(kWindowSize - 1);
    if (nAligned > nStart) munmap(pReservation, nAligned - nStart);
    munmap((void *)(nAligned + kWindowSize), kWindowSize - (nAligned - nStart));

    uint8_t *pBase = (uint8_t *)nAligned;
    s_pBump = s_pCommitted = pBase + kArenaStart;
    s_pArenaEnd = pBase + kArenaEnd;
    __atomic_store_n(&g_pGuestWindowBase, pBase, __ATOMIC_RELEASE);
}

// Called with s_Lock held. Returns nBytes of fresh arena, page aligned.
uint8_t *TakeArena(size_t nBytes) {
    nBytes = (nBytes + kPage - 1) & ~(kPage - 1);
    if ((size_t)(s_pArenaEnd - s_pBump) < nBytes) return NULL;
    uint8_t *pResult = s_pBump;
    s_pBump += nBytes;
    if (s_pBump > s_pCommitted) {
        size_t nCommit = ((s_pBump - s_pCommitted) + kCommitStep - 1) & ~(kCommitStep - 1);
        if (nCommit > (size_t)(s_pArenaEnd - s_pCommitted)) nCommit = s_pArenaEnd - s_pCommitted;
        if (mprotect(s_pCommitted, nCommit, PROT_READ | PROT_WRITE) != 0) {
            s_pBump = pResult;
            return NULL;
        }
        s_pCommitted += nCommit;
    }
    return pResult;
}

// Called with s_Lock held.
void *AllocLocked(size_t nSize) {
    int nClass = ClassFor(nSize);
    if (nClass < kClassCount) {
        size_t nBlock = kHeader + ClassSize(nClass);
        BlockHeader *pHeader;
        if (FreeBlock *pFree = s_FreeLists[nClass]) {
            s_FreeLists[nClass] = pFree->pNext;
            pHeader = (BlockHeader *)pFree - 1;
            memset(pFree, 0, ClassSize(nClass));
        } else {
            if ((size_t)(s_pSlabEnd[nClass] - s_pSlabCursor[nClass]) < nBlock) {
                size_t nSlab = nBlock > kSlab / 4 ? nBlock * 4 : kSlab;
                uint8_t *pSlab = TakeArena(nSlab);
                if (!pSlab) return NULL;
                s_pSlabCursor[nClass] = pSlab;
                s_pSlabEnd[nClass] = pSlab + ((nSlab + kPage - 1) & ~(kPage - 1));
            }
            pHeader = (BlockHeader *)s_pSlabCursor[nClass];
            s_pSlabCursor[nClass] += nBlock;
        }
        pHeader->nSize = ClassSize(nClass);
        pHeader->nClass = nClass;
        pHeader->nMagic = kMagic;
        return pHeader + 1;
    }

    // Page runs for large blocks: first fit from freed runs, else fresh arena.
    size_t nRun = (nSize + kHeader + kPage - 1) & ~(kPage - 1);
    uint8_t *pRun = NULL;
    for (FreeRun **ppLink = &s_pFreeRuns; *ppLink; ppLink = &(*ppLink)->pNext) {
        FreeRun *pFree = *ppLink;
        if (pFree->nBytes < nRun) continue;
        if (pFree->nBytes == nRun) {
            *ppLink = pFree->pNext;
        } else {
            FreeRun *pRest = (FreeRun *)((uint8_t *)pFree + nRun);
            pRest->pNext = pFree->pNext;
            pRest->nBytes = pFree->nBytes - nRun;
            *ppLink = pRest;
        }
        pRun = (uint8_t *)pFree;
        memset(pRun, 0, nRun);
        break;
    }
    if (!pRun) pRun = TakeArena(nRun);
    if (!pRun) return NULL;
    BlockHeader *pHeader = (BlockHeader *)pRun;
    pHeader->nSize = nRun - kHeader;
    pHeader->nClass = kClassCount;
    pHeader->nMagic = kMagic;
    return pHeader + 1;
}

BlockHeader *HeaderOf(void *pMem) {
    BlockHeader *pHeader = (BlockHeader *)pMem - 1;
    if (!GuestWindow_Contains(pMem) || pHeader->nMagic != kMagic) {
        fprintf(stderr, "x86bridge: %p is not a guest window allocation\n", pMem);
        abort();
    }
    return pHeader;
}

void FreeLocked(void *pMem) {
    BlockHeader *pHeader = HeaderOf(pMem);
    if (pHeader->nClass < (uint32_t)kClassCount) {
        FreeBlock *pFree = (FreeBlock *)pMem;
        pFree->pNext = s_FreeLists[pHeader->nClass];
        s_FreeLists[pHeader->nClass] = pFree;
        return;
    }
    FreeRun *pRun = (FreeRun *)pHeader;
    pRun->nBytes = pHeader->nSize + kHeader;
    pRun->pNext = s_pFreeRuns;
    s_pFreeRuns = pRun;
    // Let the system reclaim the pages; a reused run is cleared again.
    if (pRun->nBytes > kPage) madvise((uint8_t *)pRun + kPage, pRun->nBytes - kPage, MADV_FREE);
}

struct StringHash {
    size_t operator()(const char *p) const { return std::hash<std::string>()(p); }
};
struct StringEqual {
    bool operator()(const char *a, const char *b) const { return strcmp(a, b) == 0; }
};
std::unordered_set<const char *, StringHash, StringEqual> *s_pStrings;

} // namespace

uint8_t *GuestWindow_Base() {
    pthread_once(&s_ReserveOnce, Reserve);
    return g_pGuestWindowBase;
}

void *GuestWindow_Alloc(size_t nSize) {
    if (!GuestWindow_Base()) return NULL;
    pthread_mutex_lock(&s_Lock);
    void *pResult = AllocLocked(nSize);
    pthread_mutex_unlock(&s_Lock);
    if (!pResult) fprintf(stderr, "x86bridge: the guest window arena is out of space (%zu bytes)\n", nSize);
    return pResult;
}

void GuestWindow_Free(void *pMem) {
    if (!pMem) return;
    pthread_mutex_lock(&s_Lock);
    FreeLocked(pMem);
    pthread_mutex_unlock(&s_Lock);
}

size_t GuestWindow_Size(const void *pMem) { return pMem ? HeaderOf((void *)pMem)->nSize : 0; }

void *GuestWindow_Realloc(void *pMem, size_t nSize) {
    if (!pMem) return GuestWindow_Alloc(nSize);
    if (!nSize) {
        GuestWindow_Free(pMem);
        return NULL;
    }
    size_t nOld = GuestWindow_Size(pMem);
    if (nSize <= nOld && ClassFor(nSize) == ClassFor(nOld)) return pMem;
    void *pNew = GuestWindow_Alloc(nSize);
    if (pNew) {
        memcpy(pNew, pMem, nOld < nSize ? nOld : nSize);
        GuestWindow_Free(pMem);
    }
    return pNew;
}

const char *GuestWindow_String(const char *pString) {
    if (!pString) return NULL;
    if (GuestWindow_Contains(pString)) return pString;
    if (!GuestWindow_Base()) return NULL;
    pthread_mutex_lock(&s_Lock);
    if (!s_pStrings) s_pStrings = new std::unordered_set<const char *, StringHash, StringEqual>;
    const char *pResult;
    auto it = s_pStrings->find(pString);
    if (it != s_pStrings->end()) {
        pResult = *it;
    } else {
        size_t nLength = strlen(pString) + 1;
        char *pCopy = (char *)AllocLocked(nLength);
        if (pCopy) {
            memcpy(pCopy, pString, nLength);
            s_pStrings->insert(pCopy);
        }
        pResult = pCopy;
    }
    pthread_mutex_unlock(&s_Lock);
    return pResult;
}

uint32_t GuestHeap_Alloc(size_t size) { return x86bp_heap_alloc(size, 0); }

uint32_t GuestHeap_Realloc(uint32_t guest, size_t size) {
    return guest ? x86bp_heap_realloc(guest, size) : x86bp_heap_alloc(size, 0);
}

void GuestHeap_Free(uint32_t guest) {
    if (guest) x86bp_heap_free(guest);
}

void GuestWindow_ArenaRange(uint32_t *start, uint32_t *end) {
    *start = kArenaStart;
    *end = kArenaEnd;
}
