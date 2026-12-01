#include "memory.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

namespace x86b {
namespace {

constexpr size_t NullGuard = 64 * 1024;
constexpr size_t PagesPerHostPage = HostPage / GuestPage;

} // namespace

bool GuestMemory::reserve() {
    if (getpagesize() != HostPage) {
        return false;
    }
    pages.resize(WindowSize / GuestPage);
    if (adopted) {
        return window != nullptr && (reinterpret_cast<uintptr_t>(window) & (WindowSize - 1)) == 0;
    }
    auto *reservation = mmap(nullptr, 2 * WindowSize, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (reservation == MAP_FAILED) {
        return false;
    }
    const auto start = reinterpret_cast<uintptr_t>(reservation);
    const auto aligned = (start + WindowSize - 1) & ~(WindowSize - 1);
    window = reinterpret_cast<uint8_t *>(aligned);
    const size_t prefix = aligned - start;
    if (prefix) {
        munmap(reservation, prefix);
    }
    munmap(window + WindowSize, WindowSize - prefix);
    return true;
}

GuestMemory::~GuestMemory() {
    if (window && !adopted) {
        munmap(window, WindowSize);
    }
}

GuestRange GuestMemory::range(x86b_gptr address, size_t size) {
    if (address < NullGuard || size == 0 || size > WindowSize - address) {
        return {};
    }
    return {address & ~(GuestPage - 1), (address + size + GuestPage - 1) & ~(GuestPage - 1)};
}

GuestRange GuestMemory::map(x86b_gptr address, size_t size, int prot, GuestRange &invalidate,
                            size_t alignment, uint64_t ceiling) {
    if (!valid_prot(prot) || size == 0 || size > WindowSize - NullGuard) {
        return {};
    }
    std::lock_guard lock(mutex);
    GuestRange region = range(address, size);
    if (address == 0) {
        const size_t needed = (size + GuestPage - 1) / GuestPage;
        const size_t stride = alignment / GuestPage;
        size_t start = NullGuard / GuestPage;
        for (size_t i = start; i < ceiling / GuestPage; ++i) {
            if (pages[i] != 0) {
                start = (i + stride) & ~(stride - 1);
            } else if (i >= start && i + 1 - start == needed) {
                region = {start * GuestPage, (i + 1) * GuestPage};
                break;
            }
        }
    }
    if (region) {
        invalidate = change(region, Mapped | prot, true);
    }
    return invalidate ? region : GuestRange{};
}

GuestRange GuestMemory::protect(GuestRange region, int prot) {
    if (!region || !valid_prot(prot)) {
        return {};
    }
    std::lock_guard lock(mutex);
    return change(region, Mapped | prot, false);
}

GuestRange GuestMemory::unmap(GuestRange region) {
    if (!region) {
        return {};
    }
    std::lock_guard lock(mutex);
    return change(region, 0, false);
}

bool GuestMemory::claim(GuestRange region, int prot) {
    if (!region || !valid_prot(prot) || (region.start | region.end) & (HostPage - 1)) {
        return false;
    }
    std::lock_guard lock(mutex);
    const size_t first = region.start / GuestPage;
    const size_t last = region.end / GuestPage;
    for (size_t i = first; i < last; ++i) {
        if (pages[i] != 0) {
            return false;
        }
    }
    std::fill(pages.begin() + first, pages.begin() + last, static_cast<uint8_t>(Mapped | prot));
    return true;
}

uint8_t GuestMemory::host_flags(size_t first) const {
    uint8_t flags = 0;
    for (size_t i = first; i < first + PagesPerHostPage; ++i) {
        flags |= pages[i];
    }
    return flags;
}

int GuestMemory::permissions(uint8_t flags) {
    // FEX reads x86 instructions as data and executes ARM64 elsewhere.
    int prot = PROT_NONE;
    if (flags & (X86B_PROT_R | X86B_PROT_X)) {
        prot |= PROT_READ;
    }
    if (flags & X86B_PROT_W) {
        prot |= PROT_READ | PROT_WRITE;
    }
    return prot;
}

GuestRange GuestMemory::change(GuestRange region, uint8_t replacement, bool allocating) {
    const size_t first = region.start / GuestPage;
    const size_t last = region.end / GuestPage;
    for (size_t i = first; i < last; ++i) {
        if ((pages[i] != 0) == allocating) {
            return {};
        }
    }

    // Group adjacent host pages that need the same VM operations. Delay updating
    // the 4 KiB metadata until each host operation has succeeded.
    GuestRange invalidate = region;
    std::vector<HostRun> runs;
    for (size_t i = first & ~(PagesPerHostPage - 1); i < last; i += PagesPerHostPage) {
        const auto before = host_flags(i);
        uint8_t after = 0;
        for (size_t p = i; p < i + PagesPerHostPage; ++p) {
            after |= (p >= first && p < last) ? replacement : pages[p];
        }
        // Writable neighbors change whether existing code needs byte checks.
        if (((before ^ after) & X86B_PROT_W) && (before & after & X86B_PROT_X)) {
            invalidate.start = std::min<uint64_t>(invalidate.start, i * GuestPage);
            invalidate.end = std::max<uint64_t>(invalidate.end, (i + PagesPerHostPage) * GuestPage);
        }
        if (!runs.empty() && runs.back().before == before && runs.back().after == after) {
            runs.back().last += PagesPerHostPage;
        } else {
            runs.push_back({i, i + PagesPerHostPage, before, after});
        }
    }

    size_t done = 0;
    for (const auto &run : runs) {
        auto *address = window + run.first * GuestPage;
        const size_t size = (run.last - run.first) * GuestPage;
        int prot = permissions(run.after);
        if (allocating && run.before) {
            // Reused subpages share backing with live neighbors and must be zeroed.
            if (mprotect(address, size, PROT_READ | PROT_WRITE) != 0) {
                break;
            }
            const size_t begin = std::max(run.first, first);
            const size_t end = std::min(run.last, last);
            std::memset(window + begin * GuestPage, 0, (end - begin) * GuestPage);
        } else if (allocating) {
            if (mmap(address, size, prot, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED) {
                break;
            }
        }
        if ((!allocating || run.before) && mprotect(address, size, prot) != 0) {
            if (allocating && mprotect(address, size, permissions(run.before)) != 0) {
                std::abort();
            }
            break;
        }
        ++done;
    }

    if (done != runs.size()) {
        while (done != 0) {
            const auto &run = runs[--done];
            if (mprotect(window + run.first * GuestPage, (run.last - run.first) * GuestPage,
                         permissions(run.before)) != 0) {
                std::abort();
            }
        }
        return {};
    }

    std::fill(pages.begin() + first, pages.begin() + last, replacement);
    if (replacement == 0) {
        for (const auto &run : runs) {
            if (run.after == 0) {
                madvise(window + run.first * GuestPage, (run.last - run.first) * GuestPage, MADV_FREE);
            }
        }
    }
    return invalidate;
}

FEXCore::HLE::ExecutableRangeInfo GuestMemory::executable(uint64_t address) {
    if (address >= WindowSize) {
        return {};
    }
    std::lock_guard lock(mutex);
    const size_t index = address / GuestPage;
    if (!(pages[index] & X86B_PROT_X)) {
        return {};
    }
    const auto flags = host_flags(index & ~(PagesPerHostPage - 1));
    return {index * GuestPage, GuestPage, (flags & X86B_PROT_W) != 0};
}

} // namespace x86b
