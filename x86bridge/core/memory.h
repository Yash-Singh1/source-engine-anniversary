#pragma once

#include "internal.h"
#include <FEXCore/HLE/SyscallHandler.h>

#include <mutex>
#include <vector>

namespace x86b {

struct GuestRange {
    uint64_t start{};
    uint64_t end{};

    explicit operator bool() const { return start < end; }
};

class GuestMemory {
public:
    // The FEX code-invalidation mutex is held exclusively by the caller
    // before changing mappings. Decoder queries run under its shared lock.
    bool reserve();
    ~GuestMemory();

    GuestRange map(x86b_gptr address, size_t size, int prot, GuestRange &invalidate,
                   size_t alignment = GuestPage, uint64_t ceiling = WindowSize);
    // Return the range to invalidate on success, empty on failure.
    GuestRange protect(GuestRange range, int prot);
    GuestRange unmap(GuestRange range);
    FEXCore::HLE::ExecutableRangeInfo executable(uint64_t address);

    uint8_t *base() const { return window; }
    static GuestRange range(x86b_gptr address, size_t size);
    static bool valid_prot(int prot) { return (prot & ~7) == 0; }

private:
    enum : uint8_t { Mapped = 8 };
    struct HostRun {
        size_t first;
        size_t last;
        uint8_t before;
        uint8_t after;
    };

    GuestRange change(GuestRange range, uint8_t replacement, bool allocating);
    uint8_t host_flags(size_t first) const;
    static int permissions(uint8_t flags);

    uint8_t *window{};
    std::mutex mutex;
    std::vector<uint8_t> pages;
};

} // namespace x86b
