#include "internal.h"

#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fnmatch.h>
#include <iconv.h>
#include <array>
#include <deque>
#include <map>
#include <set>
#include <mach/mach.h>
#include <os/os_sync_wait_on_address.h>
#include <pwd.h>
#include <pthread.h>
#include <shared_mutex>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/mount.h>
#include <poll.h>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <unistd.h>
#include <uuid/uuid.h>

namespace pe {
namespace {
template<class Next>
std::string guestFormatArgs(const std::string &format, Next next, bool windowsPrintf) {    std::string result;
    for (size_t i = 0; i < format.size() && result.size() < 32768; ++i) {
        if (format[i] != '%') { result += format[i]; continue; }
        if (++i == format.size()) break;
        if (format[i] == '%') { result += '%'; continue; }
        const auto digits = [&](size_t &position) {
            int value = 0;
            while (position < format.size() && format[position] >= '0' && format[position] <= '9')
                value = std::min(4096, value * 10 + format[position++] - '0');
            return value;
        };
        std::string spec = "%";
        while (i < format.size() && strchr("-+ #0", format[i])) spec += format[i++];
        if (i < format.size() && format[i] == '*') {
            const auto width = int32_t(next());
            spec += std::to_string(std::clamp(width, -4096, 4096));
            ++i;
        } else {
            const int width = digits(i);
            if (width) spec += std::to_string(width);
        }
        if (i < format.size() && format[i] == '.') {
            ++i;
            if (i < format.size() && format[i] == '*') {
                const auto precision = int32_t(next());
                if (precision >= 0) spec += "." + std::to_string(std::min(precision, 4096));
                ++i;
            } else spec += "." + std::to_string(digits(i));
        }
        std::string length;
        for (auto marker : {"I64", "I32", "ll", "hh", "l", "h", "z", "t", "j", "L", "w", "I"}) {
            if (std::string_view(format).substr(i).starts_with(marker)) {
                length = marker;
                i += length.size();
                break;
            }
        }
        if (i == format.size()) break;
        const char conversion = format[i];
        char buffer[8192]{};
        const auto read64 = [&] {
            const auto low = next();
            return uint64_t(low) | uint64_t(next()) << 32;
        };
        if (strchr("diouxX", conversion)) {
            const bool big = length == "ll" || length == "I64" || length == "j";
            uint64_t value = big ? read64() : next();
            spec += "ll";
            spec += conversion;
            if (conversion == 'd' || conversion == 'i') {
                const auto signedValue = big ? int64_t(value) : length == "hh" ? int8_t(value) :
                                         length == "h" ? int16_t(value) : int32_t(value);
                snprintf(buffer, sizeof(buffer), spec.c_str(), static_cast<long long>(signedValue));
            } else {
                if (length == "hh") value = uint8_t(value);
                if (length == "h") value = uint16_t(value);
                snprintf(buffer, sizeof(buffer), spec.c_str(), static_cast<unsigned long long>(value));
            }
        } else if (strchr("aAeEfFgG", conversion) && !windowsPrintf) {
            const auto bits = read64();
            double number;
            memcpy(&number, &bits, sizeof(number));
            spec += conversion;
            snprintf(buffer, sizeof(buffer), spec.c_str(), number);
        } else if (conversion == 's' || conversion == 'S') {
            const auto address = next();
            const auto string = !address ? "(null)" :
                (length == "l" || length == "w" || (conversion == 'S' && length != "h"))
                ? readW(address) : readA(address);
            spec += 's';
            snprintf(buffer, sizeof(buffer), spec.c_str(), string.c_str());
        } else if (conversion == 'c' || conversion == 'C') {
            spec += 'c';
            snprintf(buffer, sizeof(buffer), spec.c_str(), int(next()));
        } else if (conversion == 'p') {
            snprintf(buffer, sizeof(buffer), "%08X", next());
        } else if (conversion == 'n') {
            (void)next(); // Do not allow a logging call to write into the guest.
        } else {
            result += '%';
            result += conversion;
        }
        result += buffer;
    }
    return result;
}


using Clock = std::chrono::steady_clock;
const auto start = Clock::now();
constexpr uint32_t Heap = 0x100, InvalidParam = 87, InvalidHandle = 6;
constexpr uint32_t BufferTooSmall = 122, OutOfMemory = 8, NotImplemented = 120;
constexpr uint32_t WaitTimeout = 258, StillActive = 259;
constexpr uint64_t FileTimeEpoch = 11644473600ULL;

std::recursive_mutex heapLock;
// Address order finds adjacent blocks on free. Size order avoids walking every
// undersized hole on allocation.
std::map<x86b_gptr, size_t> freeBlocks, heapRegions;
std::set<std::pair<size_t, x86b_gptr>> freeBlocksBySize;
struct HeapBlock { size_t requested, capacity; };
std::unordered_map<x86b_gptr, HeapBlock> heapBlocks;

// Blocks up to 16 KiB come in size classes, like the Windows low-fragmentation
// heap: a freed block is only reused by an allocation of the same class, oldest
// first, and never merges with its neighbours. Game code that reads an object
// shortly after freeing it then sees stale data, as it does on Windows, rather
// than a larger allocation that was carved over it.
constexpr size_t SmallBlockLimit = 16384;
// Every block keeps at least this many bytes after the requested size that no other
// block uses. On Windows the next block's 8-byte header (or LFH bucket rounding) follows
// each block, so a mod that writes a few bytes past an allocation corrupts heap metadata
// or slack there and goes on. Packed back to back, the same write clobbered the next
// block's data, or faulted when the block ended a heap region: Mapbase's
// Mapbase_GetChapterMaps copies each chapter name with sizeof(MODCHAPTER) (68) into a
// 64-byte field, 4 bytes past a full CUtlVector (ez2_bg_night_alpha, LevelInit).
constexpr size_t BlockSlack = 8;
constexpr size_t smallClass(size_t size) {
    // 16-byte steps to 1 KiB, then 16 steps per doubling.
    if (size <= 1024) return (size + 15) & ~size_t(15);
    size_t step = 64;
    while (size > step * 32) step <<= 1;
    return (size + step - 1) & ~(step - 1);
}
constexpr size_t smallIndex(size_t size) {
    if (size <= 1024) return size / 16 - 1;
    size_t step = 64, index = 63;
    while (size > step * 32) { step <<= 1; index += 16; }
    return index + (size - step * 16) / step;
}
static_assert(smallIndex(16) == 0 && smallIndex(1024) == 63 && smallIndex(1088) == 64 &&
              smallIndex(2048) == 79 && smallIndex(2176) == 80 && smallIndex(16384) == 127 &&
              smallClass(7059) == 7168 && smallClass(1025) == 1088);
std::array<std::deque<x86b_gptr>, smallIndex(SmallBlockLimit) + 1> smallBins;

// X86B_HEAP_DEBUG=quarantine[,poison][,fill][,nostacks][,<MiB>][,track=<bytes>]
// holds freed blocks back from reuse (default 512 MiB; 0 releases them at once)
// and records where each block was allocated and freed, so a fault report can
// say which block a register points into. `poison` fills freed blocks with 0xdd,
// `fill` fills new ones with 0xcd, `nostacks` skips the stack captures. `track`
// keeps the history of every freed block of that requested size after the
// quarantine lets it go.
struct HeapDebug {
    bool enabled = false, poison = false, fill = false, stacks = true;
    size_t limit = size_t(512) << 20, held = 0;
    struct Stack { uint32_t pc[40]; unsigned count; uint64_t thread; };
    struct Freed { x86b_gptr pointer; size_t size, requested; Stack allocated, freed; };
    std::deque<Freed> quarantine;
    std::unordered_map<x86b_gptr, Stack> allocations;
    size_t track = 0;
    std::map<x86b_gptr, Freed> history;
    HeapDebug() {
        const char *value = std::getenv("X86B_HEAP_DEBUG");
        if (!value || !*value || !strcmp(value, "0")) return;
        enabled = true;
        poison = strstr(value, "poison") != nullptr;
        fill = strstr(value, "fill") != nullptr;
        stacks = strstr(value, "nostacks") == nullptr;
        if (const char *t = strstr(value, "track=")) track = strtoul(t + 6, nullptr, 10);
        for (const char *c = value; *c; ++c) {
            if (*c >= '0' && *c <= '9' && (c == value || c[-1] == ',')) {
                limit = size_t(strtoul(c, nullptr, 10)) << 20;
                break;
            }
        }
    }
    static Stack capture() {
        Stack stack{};
        stack.count = captureGuestStack(stack.pc, 40);
        pthread_threadid_np(nullptr, &stack.thread);
        return stack;
    }
};
HeapDebug &heapDebug() {
    static HeapDebug debug;
    return debug;
}
std::mutex objectLock;
std::condition_variable objectChanged;

struct Object {
    enum Type { File, Mapping, Event, Thread, Search, Semaphore, Mutex, Socket, Process, ProcessSnapshot } type;
    int fd = -1;
    std::mutex ioLock;
    dev_t device = 0;
    ino_t inode = 0;
    uint32_t fileAccess = 0, fileShare = 0;
    bool ready = false;
    bool manual = false;
    uint32_t count = 0, maximum = 0;
    uint32_t status = StillActive;
    uint32_t suspendCount = 0, threadId = 0;
    int32_t priority = 0;
    uint32_t affinity = 0;
    bool started = false;
    uint32_t handleFlags = 0, consoleMode = 0;
    uint32_t snapshotFlags = 0;
    std::vector<uint32_t> threadIds;
    std::array<uint32_t, 6> debugRegisters{};
    std::thread::id owner;
    bool abandoned = false;
    bool overlapped = false;
    uint32_t protection = 0;
    uint64_t length = 0;
    std::vector<std::filesystem::path> matches;
    size_t next = 0;
    explicit Object(Type kind) : type(kind) {}
    ~Object() { if (fd >= 0) close(fd); }
};
std::unordered_map<uint32_t, std::shared_ptr<Object>> objects;
uint32_t nextHandle = 0x1000;
std::array<uint32_t, 3> stdHandles{};
std::unordered_map<std::string, std::weak_ptr<Object>> namedObjects;
struct MappedView {
    size_t length;
    std::shared_ptr<Object> section;
};
std::unordered_map<x86b_gptr, MappedView> mappedViews;
std::unordered_map<uint32_t, std::weak_ptr<Object>> threadHandles;
std::atomic<uint32_t> errorMode;
std::atomic<unsigned> socketUsers;
thread_local uint32_t socketError;
x86b_gptr threadEntry, threadReturn;
thread_local x86b_gptr threadStartStack;
thread_local x86b_gptr threadStartSeh;
thread_local int32_t currentPriority;
thread_local uint32_t currentAffinity;

uint32_t cpuMask() {
    return (1ULL << std::clamp(std::thread::hardware_concurrency(), 1U, 32U)) - 1;
}
uint32_t waitLocked(std::unique_lock<std::mutex> &lock, const uint32_t *handles,
                    size_t count, bool all, uint32_t timeout);

uint32_t registerThreadStart(x86b_thread *thread, void *) {
    threadStartStack = arg(thread, 0);
    const auto teb = x86b_get_fs_base(thread);
    threadStartSeh = teb ? at<x86b_gptr>(teb, 0) : Invalid;
    return 0;
}
uint32_t exitThread(x86b_thread *thread, const Api &) {
    if (!threadStartStack) { lastError(thread, NotImplemented); return 0; }
    x86b_cpu_context cpu{};
    x86b_get_context(thread, &cpu);
    cpu.reg[X86B_EAX] = arg(thread, 0);
    cpu.reg[X86B_ESP] = threadStartStack;
    cpu.eip = threadReturn;
    if (const auto teb = x86b_get_fs_base(thread)) at<x86b_gptr>(teb, 0) = threadStartSeh;
    x86b_resume(thread, &cpu);
    return 0;
}
std::unordered_map<x86b_gptr, std::shared_ptr<std::shared_mutex>> srw;
std::unordered_map<x86b_gptr, std::shared_ptr<std::condition_variable_any>> condition;

struct VmRange {
    std::vector<uint32_t> pages;
    uint32_t protection;
};
std::mutex vmLock;
std::map<x86b_gptr, VmRange> virtualRegions;
std::recursive_mutex stateLock;
x86b_gptr commandA, commandW, exceptionFilter;
std::map<std::string, std::string> environment;
std::unordered_map<x86b_gptr, bool> environmentBlocks;

uint32_t fail(x86b_thread *thread, uint32_t code, uint32_t value = 0) {
    lastError(thread, code);
    return value;
}

uint32_t fileError(int code) {
    switch (code) {
    case ENOENT: return 2;
    case ENOTDIR: return 3;
    case EACCES: case EPERM: return 5;
    case EBADF: return 6;
    case EEXIST: return 80;
    case ENOSPC: return 112;
    case EPIPE: return 109;
    default: return 87;
    }
}

uint32_t addObject(std::shared_ptr<Object> object) {
    // OVERLAPPED.hEvent can carry a completion flag in its low bit.
    const auto id = nextHandle;
    nextHandle += 4;
    objects.emplace(id, std::move(object));
    return id;
}

std::shared_ptr<Object> getObject(uint32_t id, Object::Type type) {
    const auto it = objects.find(id);
    return it != objects.end() && it->second->type == type ? it->second : nullptr;
}

// The object behind the calling thread's pseudo handle. objectLock is held.
std::shared_ptr<Object> currentThreadObject() {
    uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    if (const auto found = threadHandles.find(id); found != threadHandles.end())
        if (auto object = found->second.lock()) return object;
    // Threads the guest did not create, such as the main thread, get one on demand.
    thread_local std::shared_ptr<Object> self;
    if (!self) self = std::make_shared<Object>(Object::Thread);
    self->threadId = id;
    self->started = true;
    threadHandles[id] = self;
    return self;
}

template<class T> std::shared_ptr<T> lockObject(std::unordered_map<x86b_gptr, std::shared_ptr<T>> &map,
                                                x86b_gptr address) {
    std::lock_guard lock(objectLock);
    auto &object = map[address];
    if (!object) object = std::make_shared<T>();
    return object;
}

int pageFlags(uint32_t protect) {
    switch (protect) {
    case 1: return 0;
    case 2: return X86B_PROT_R;
    case 4: case 8: return X86B_PROT_R | X86B_PROT_W;
    case 0x10: return X86B_PROT_X;
    case 0x20: return X86B_PROT_X | X86B_PROT_R;
    case 0x40: case 0x80: return X86B_PROT_X | X86B_PROT_R | X86B_PROT_W;
    default: return -1;
    }
}

auto vmRegion(x86b_gptr address) {
    auto it = virtualRegions.upper_bound(address);
    if (it == virtualRegions.begin()) return virtualRegions.end();
    --it;
    return (address - it->first) / 4096 < it->second.pages.size() ? it : virtualRegions.end();
}

bool vmProtect(x86b_gptr base, const std::vector<uint32_t> &pages, size_t first, size_t last) {
    for (size_t page = first; page < last;) {
        const auto protection = pages[page] ? pageFlags(pages[page]) : 0;
        size_t end = page + 1;
        while (end < last && pages[end] == pages[page]) ++end;
        if (x86b_protect(base + page * 4096, (end - page) * 4096, protection)) return false;
        page = end;
    }
    return true;
}

uint32_t virtualAlloc(x86b_thread *t, const Api &) {
    const auto address = arg(t, 0), size = arg(t, 1), type = arg(t, 2), protection = arg(t, 3);
    constexpr uint32_t commit = 0x1000, reserve = 0x2000;
    if (!size || !type || (type & ~(commit | reserve)) || pageFlags(protection) < 0)
        return fail(t, InvalidParam);
    std::lock_guard lock(vmLock);
    auto region = vmRegion(address);
    x86b_gptr base = address & ~0xfff;
    if (!(type & reserve) && address && region != virtualRegions.end()) {
        const size_t first = (base - region->first) / 4096;
        const size_t last = (uint64_t(address) - region->first + size + 4095) / 4096;
        if (last > region->second.pages.size()) return fail(t, 487);
        auto &pages = region->second.pages;
        std::fill(pages.begin() + first, pages.begin() + last, protection);
        if (!vmProtect(region->first, pages, first, last)) return fail(t, 487);
        return base;
    }
    if (!(type & reserve) && address) return fail(t, 487);
    base = address & ~0xffff;
    const size_t bytes = (uint64_t(address) - base + size + 4095) & ~size_t(4095);
    if (!bytes || bytes > UINT32_MAX || uint64_t(base) + bytes > (1ULL << 32))
        return fail(t, OutOfMemory);
    const int flags = type & commit ? pageFlags(protection) : 0;
    auto mapped = base ? x86b_map(base, bytes, flags) : address ? 0 : mapAligned(bytes, flags);
    if (!mapped) return fail(t, address ? 487 : OutOfMemory);
    virtualRegions.emplace(mapped, VmRange{std::vector<uint32_t>(bytes / 4096, type & commit ? protection : 0), protection});
    return mapped;
}

uint32_t virtualFree(x86b_thread *t, const Api &) {
    const auto address = arg(t, 0), size = arg(t, 1), type = arg(t, 2);
    std::lock_guard lock(vmLock);
    auto region = vmRegion(address);
    if (region == virtualRegions.end()) return fail(t, 487);
    auto &range = region->second;
    if (type == 0x8000 && !size && region->first == address) {
        if (x86b_unmap(address, range.pages.size() * 4096)) return fail(t, 487);
        virtualRegions.erase(region);
        return 1;
    }
    if (type != 0x4000) return fail(t, InvalidParam);
    const size_t first = (address - region->first) / 4096;
    const size_t last = size ? (uint64_t(address) - region->first + size + 4095) / 4096 : range.pages.size();
    if ((!size && address != region->first) || last > range.pages.size()) return fail(t, 487);
    // Clear complete host pages before making them inaccessible so recommit sees zeroes.
    for (size_t i = first; i < last; ++i) {
        if (!range.pages[i]) continue;
        const auto at = region->first + i * 4096;
        if (x86b_protect(at, 4096, X86B_PROT_R | X86B_PROT_W))
            return fail(t, 487);
        memset(guest<void>(at), 0, 4096);
    }
    std::fill(range.pages.begin() + first, range.pages.begin() + last, 0);
    return vmProtect(region->first, range.pages, first, last) ? 1 : fail(t, 487);
}

uint32_t virtualProtect(x86b_thread *t, const Api &) {
    const auto address = arg(t, 0), size = arg(t, 1), protection = arg(t, 2), old = arg(t, 3);
    if (!old || !size || pageFlags(protection) < 0) return fail(t, InvalidParam);
    const auto apply = [&](x86b_gptr base, std::vector<uint32_t> &pages) {
        const size_t first = (address - base) / 4096;
        const size_t last = (uint64_t(address) - base + size + 4095) / 4096;
        if (last > pages.size() ||
            std::find(pages.begin() + first, pages.begin() + last, 0) != pages.begin() + last)
            return fail(t, 487);
        const auto original = pages[first];
        const std::vector<uint32_t> saved(pages.begin() + first, pages.begin() + last);
        std::fill(pages.begin() + first, pages.begin() + last, protection);
        if (!vmProtect(base, pages, first, last)) {
            std::copy(saved.begin(), saved.end(), pages.begin() + first);
            vmProtect(base, pages, first, last);
            return fail(t, 487);
        }
        at<uint32_t>(old, 0) = original;
        return 1U;
    };
    {
        std::lock_guard lock(vmLock);
        auto region = vmRegion(address);
        if (region != virtualRegions.end()) return apply(region->first, region->second.pages);
    }
    std::lock_guard lock(loaderLock);
    auto *module = containing(address);
    return module && !module->pages.empty() && address >= module->base && address - module->base < module->size
        ? apply(module->base, module->pages) : fail(t, 487);
}

uint32_t virtualQuery(x86b_thread *t, const Api &) {
    const auto address = arg(t, 0), buffer = arg(t, 1);
    if (!buffer || arg(t, 2) < 28) return fail(t, InvalidParam);
    uint32_t info[7]{address & ~0xfff, 0, 0, 4096, 0x10000, 1, 0};
    {
        std::lock_guard lock(vmLock);
        auto region = vmRegion(address);
        if (region != virtualRegions.end()) {
            const auto &pages = region->second.pages;
            const size_t first = (address - region->first) / 4096;
            size_t last = first + 1;
            while (last < pages.size() && pages[last] == pages[first]) ++last;
            info[1] = region->first;
            info[2] = region->second.protection;
            info[3] = (last - first) * 4096;
            info[4] = pages[first] ? 0x1000 : 0x2000;
            info[5] = pages[first];
            info[6] = 0x20000;
        }
    }
    if (!info[1]) {
        std::lock_guard lock(loaderLock);
        if (auto *module = containing(address); module && address >= module->base &&
            address - module->base < module->size) {
            info[1] = module->base;
            info[2] = module->builtin ? 2 : 0x20;
            info[4] = 0x1000;
            info[5] = info[2];
            if (!module->pages.empty()) {
                const auto index = (address - module->base) / 4096;
                info[5] = module->pages[index];
                size_t end = index + 1;
                while (end < module->pages.size() && module->pages[end] == info[5]) ++end;
                info[3] = (end - index) * 4096;
            }
            info[6] = 0x1000000;
        }
    }
    memcpy(guest<void>(buffer), info, sizeof(info));
    return sizeof(info);
}

uint32_t writeString(x86b_gptr buffer, uint32_t count, std::string_view string, bool unicode,
                     bool truncate = false) {
    if (unicode) {
        const auto value = wide(string);
        if (count <= value.size() && !truncate) return value.size() + 1;
        if (!count || !buffer) return value.size() + 1;
        const size_t chars = std::min<size_t>(value.size(), count - 1);
        memcpy(guest<void>(buffer), value.data(), chars * 2);
        at<char16_t>(buffer, chars * 2) = 0;
        return count <= value.size() ? count : chars;
    }
    if (count <= string.size() && !truncate) return string.size() + 1;
    if (!count || !buffer) return string.size() + 1;
    const size_t chars = std::min<size_t>(string.size(), count - 1);
    memcpy(guest<void>(buffer), string.data(), chars);
    at<char>(buffer, chars) = 0;
    return count <= string.size() ? count : chars;
}

bool unicode(const Api &api) { return std::string_view(api.name).ends_with('W'); }
std::string string(x86b_thread *t, const Api &api, unsigned index) {
    return unicode(api) ? readW(arg(t, index)) : readA(arg(t, index));
}

uint32_t loadLibrary(x86b_thread *t, const Api &api) {
    if (!arg(t, 0)) return fail(t, InvalidParam);
    // Data-file, image-resource and no-resolve loads require a separate handle type.
    if (api.words == 3 && (arg(t, 1) || (arg(t, 2) & ~0x1f08U))) return fail(t, NotImplemented);
    const auto name = string(t, api, 0);
    static const bool trace = std::getenv("X86BP_TRACE") != nullptr;
    if (trace) fprintf(stderr, "  module %s\n", name.c_str());
    const auto handle = x86bp_load(name.c_str());
    return handle ? handle : fail(t, 126);
}

uint32_t freeLibrary(x86b_thread *t, const Api &) {
    return x86bp_free(arg(t, 0)) ? 1 : fail(t, InvalidHandle);
}

uint32_t getModule(x86b_thread *t, const Api &api) {
    const auto name = string(t, api, 0);
    const auto module = x86bp_module(arg(t, 0) ? name.c_str() : nullptr);
    return module ? module : fail(t, 126);
}

uint32_t getModuleEx(x86b_thread *t, const Api &api) {
    const auto flags = arg(t, 0), name = arg(t, 1), output = arg(t, 2);
    if (!output) return fail(t, InvalidParam);
    at<uint32_t>(output, 0) = 0;
    if (flags > 7 || (flags & 3) == 3 || (!name && (flags & 4)))
        return fail(t, InvalidParam);
    std::lock_guard lock(loaderLock);
    auto *module = (flags & 4) ? containing(name) : (name ? find(string(t, api, 1)) : find(mainModule));
    if (!module) return fail(t, 126);
    if (flags & 1) module->pinned = true;
    else if (!(flags & 2)) ++module->refs;
    at<uint32_t>(output, 0) = module->base;
    return 1;
}

uint32_t moduleFilename(x86b_thread *t, const Api &api) {
    std::lock_guard lock(loaderLock);
    auto *module = find(arg(t, 0) ? arg(t, 0) : mainModule);
    if (!module) return fail(t, InvalidHandle);
    const auto capacity = arg(t, 2);
    if (!capacity || !arg(t, 1)) return fail(t, BufferTooSmall);
    const auto n = writeString(arg(t, 1), capacity, windowsPath(module->path), unicode(api), true);
    if (n == capacity) lastError(t, BufferTooSmall);
    return n;
}

uint32_t procAddress(x86b_thread *t, const Api &) {
    const auto address = arg(t, 1);
    const auto name = address > 0xffff ? readA(address) : std::string{};
    static const bool trace = std::getenv("X86BP_TRACE") != nullptr;
    if (trace && !name.empty()) fprintf(stderr, "  export %s\n", name.c_str());
    const auto proc = x86bp_proc(arg(t, 0), address > 0xffff ? name.c_str() : nullptr,
                                address <= 0xffff ? address : 0);
    return proc ? proc : fail(t, 127);
}

uint32_t slots(x86b_thread *t, const Api &api) {
    const bool fls = api.name[0] == 'F';
    const std::string_view operation(api.name + 3);
    if (operation == "Alloc") {
        const auto index = slotAlloc(fls, fls ? arg(t, 0) : 0);
        return index == Invalid ? fail(t, OutOfMemory, Invalid) : index;
    }
    if (operation == "Free") return slotFree(fls, arg(t, 0)) ? 1 : fail(t, InvalidParam);
    if (operation == "SetValue") return slotSet(t, fls, arg(t, 0), arg(t, 1)) ? 1 : fail(t, InvalidParam);
    x86b_gptr value = 0;
    if (!slotGet(t, fls, arg(t, 0), value)) return fail(t, InvalidParam);
    if (operation != "GetValue2") lastError(t, 0);
    return value;
}

uint32_t heapApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "GetProcessHeap") return Heap;
    if (arg(t, 0) != Heap) return fail(t, InvalidHandle, name == "HeapSize" ? Invalid : 0);
    const bool clear = arg(t, 1) & 8;
    if (name == "HeapFree") return arg(t, 2) && heapFree(arg(t, 2)) ? 1 : fail(t, InvalidParam);
    if (name == "HeapSize") return heapSize(arg(t, 2));
    if (name == "HeapValidate") return !arg(t, 2) || heapSize(arg(t, 2)) != size_t(-1);
    if (name == "HeapReAlloc" && !arg(t, 2)) return fail(t, InvalidParam);
    const auto pointer = name == "HeapAlloc" ? heapAlloc(arg(t, 2), clear)
        : heapRealloc(arg(t, 2), arg(t, 3), clear, arg(t, 1) & 16);
    return pointer ? pointer : fail(t, OutOfMemory);
}

uint32_t heapWalk(x86b_thread *t, const Api &) {
    if (arg(t, 0) != Heap) return fail(t, InvalidHandle);
    const auto entry = arg(t, 1);
    if (!entry) return fail(t, InvalidParam);
    const auto previous = at<x86b_gptr>(entry, 0);
    std::lock_guard lock(heapLock);
    auto next = heapBlocks.end();
    for (auto it = heapBlocks.begin(); it != heapBlocks.end(); ++it) {
        if (it->first > previous && (next == heapBlocks.end() || it->first < next->first))
            next = it;
    }
    if (next == heapBlocks.end()) return fail(t, 259);
    memset(guest<void>(entry), 0, 28);
    at<x86b_gptr>(entry, 0) = next->first;
    at<uint32_t>(entry, 4) = next->second.requested;
    at<uint8_t>(entry, 8) = std::min<size_t>(255, next->second.capacity - next->second.requested);
    at<uint16_t>(entry, 10) = 4; // PROCESS_HEAP_ENTRY_BUSY
    return 1;
}

uint32_t eventApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name.starts_with("CreateEvent") || name.starts_with("CreateSemaphore") ||
        name.starts_with("CreateMutex")) {
        const bool event = name.starts_with("CreateEvent");
        const bool mutex = name.starts_with("CreateMutex");
        const bool extended = name.find("Ex") != name.npos;
        const auto label = string(t, api, extended ? 1 : mutex ? 2 : 3);
        auto object = std::make_shared<Object>(event ? Object::Event : mutex ? Object::Mutex : Object::Semaphore);
        if (event) {
            const auto flags = arg(t, 2);
            if (extended && (flags & ~3U)) return fail(t, InvalidParam);
            object->manual = extended ? flags & 1 : arg(t, 1);
            object->ready = extended ? flags & 2 : arg(t, 2);
        } else if (mutex) {
            if (arg(t, 1)) {
                object->count = 1;
                object->owner = std::this_thread::get_id();
            }
        } else {
            object->count = arg(t, extended ? 2 : 1);
            object->maximum = arg(t, extended ? 3 : 2);
            if (!object->maximum || object->maximum > INT32_MAX || object->count > object->maximum)
                return fail(t, InvalidParam);
        }
        std::lock_guard lock(objectLock);
        if (!label.empty()) {
            auto &slot = namedObjects[label];
            if (auto prior = slot.lock()) {
                if (prior->type != object->type) return fail(t, InvalidHandle);
                lastError(t, 183);
                return addObject(std::move(prior));
            }
            slot = object;
        }
        return addObject(std::move(object));
    }
    std::lock_guard lock(objectLock);
    if (name == "ReleaseSemaphore") {
        auto object = getObject(arg(t, 0), Object::Semaphore);
        if (!object) return fail(t, InvalidHandle);
        const auto count = arg(t, 1);
        if (!count || count > object->maximum - object->count) return fail(t, 298);
        if (arg(t, 2)) at<uint32_t>(arg(t, 2), 0) = object->count;
        object->count += count;
    } else if (name == "ReleaseMutex") {
        auto object = getObject(arg(t, 0), Object::Mutex);
        if (!object) return fail(t, InvalidHandle);
        if (object->owner != std::this_thread::get_id()) return fail(t, 288);
        if (!--object->count) object->owner = {};
    } else {
        auto object = getObject(arg(t, 0), Object::Event);
        if (!object) return fail(t, InvalidHandle);
        object->ready = name == "SetEvent";
    }
    objectChanged.notify_all();
    return 1;
}

uint32_t waitApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    const auto handle = arg(t, 0);
    if (name == "SignalObjectAndWait") {
        const auto waiting = arg(t, 1);
        std::unique_lock lock(objectLock);
        if (!objects.contains(waiting)) return fail(t, InvalidHandle, Invalid);
        const auto found = objects.find(handle);
        if (found == objects.end()) return fail(t, InvalidHandle, Invalid);
        auto &object = *found->second;
        if (object.type == Object::Event) {
            object.ready = true;
        } else if (object.type == Object::Semaphore) {
            if (object.count == object.maximum) return fail(t, 298, Invalid);
            ++object.count;
        } else if (object.type == Object::Mutex) {
            if (object.owner != std::this_thread::get_id()) return fail(t, 288, Invalid);
            if (!--object.count) object.owner = {};
        } else {
            return fail(t, InvalidHandle, Invalid);
        }
        objectChanged.notify_all();
        const auto result = waitLocked(lock, &waiting, 1, false, arg(t, 2));
        return result == Invalid ? fail(t, InvalidHandle, Invalid) : result;
    }
    const bool single = name.starts_with("WaitForSingle");
    if (!single && (!handle || handle > 64 || !arg(t, 1))) return fail(t, InvalidParam, Invalid);
    const auto result = single
        ? waitObjects(&handle, 1, false, arg(t, 1))
        : waitObjects(guest<uint32_t>(arg(t, 1)), handle, arg(t, 2), arg(t, 3));
    return result == Invalid ? fail(t, InvalidHandle, Invalid) : result;
}

uint32_t threadApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "CreateThread") {
        if (!arg(t, 2) || (arg(t, 4) & ~0x10004U)) return fail(t, InvalidParam);
        const auto handle = createGuestThread(arg(t, 2), arg(t, 3), arg(t, 4), arg(t, 5));
        return handle ? handle : fail(t, OutOfMemory);
    }
    std::lock_guard lock(objectLock);
    if (name == "OpenThread") {
        const auto found = threadHandles.find(arg(t, 2));
        if (found != threadHandles.end()) {
            if (auto object = found->second.lock()) return addObject(std::move(object));
        }
        return fail(t, InvalidParam);
    }
    const auto handle = arg(t, 0);
    auto object = getObject(handle, Object::Thread);
    const bool self = handle == Invalid - 1;
    const auto failure = name == "GetThreadPriority" ? 0x7fffffffU :
        name == "ResumeThread" || name == "SuspendThread" ? Invalid : 0;
    if (!object && !self) return fail(t, InvalidHandle, failure);
    if (name == "GetThreadPriority") return self ? currentPriority : object->priority;
    if (name == "SetThreadPriority") {
        const auto priority = int32_t(arg(t, 1));
        if ((priority < -2 || priority > 2) && priority != -15 && priority != 15 &&
            (priority < -7 || priority > 6)) return fail(t, InvalidParam);
        (self ? currentPriority : object->priority) = priority;
        return 1;
    }
    if (name == "SetThreadPriorityBoost") return 1;
    if (name == "SetThreadAffinityMask") {
        const auto mask = arg(t, 1);
        if (!mask || (mask & ~cpuMask())) return fail(t, InvalidParam);
        auto &affinity = self ? currentAffinity : object->affinity;
        const auto previous = affinity ? affinity : cpuMask();
        affinity = mask;
        return previous;
    }
    if (name == "ResumeThread" || name == "SuspendThread") {
        if (self || object->ready) return fail(t, 5, Invalid);
        const auto previous = object->suspendCount;
        if (name == "SuspendThread") {
            if (object->started) return fail(t, 5, Invalid);
            if (previous == 127) return fail(t, 156, Invalid);
            ++object->suspendCount;
        } else if (previous) {
            --object->suspendCount;
            objectChanged.notify_all();
        }
        return previous;
    }
    if (name == "GetThreadContext" || name == "SetThreadContext") {
        const auto context = arg(t, 1);
        if (!context) return fail(t, InvalidParam);
        constexpr uint32_t debug = 0x10;
        const auto flags = at<uint32_t>(context, 0);
        if (self || object->started || !object->suspendCount ||
            (flags & 0xffff) != debug || (flags >> 16) != 1)
            return fail(t, 5);
        if (name == "SetThreadContext") {
            // Source sets disabled x86 breakpoints on each newly created thread.
            // The core cannot install guest hardware breakpoints.
            if (at<uint32_t>(context, 24) & 0xffU) return fail(t, 5);
            memcpy(object->debugRegisters.data(), guest<void>(context + 4), 24);
        } else {
            memcpy(guest<void>(context + 4), object->debugRegisters.data(), 24);
        }
        return 1;
    }
    if (!arg(t, 1)) return fail(t, InvalidParam);
    at<uint32_t>(arg(t, 1), 0) = self ? StillActive : object->status;
    return 1;
}

#include "fast.inl"

// Entering and leaving are guest code (fast.inl).
uint32_t criticalApi(x86b_thread *t, const Api &api) {
    const auto address = arg(t, 0);
    const std::string_view name(api.name);
    if (!address) return fail(t, InvalidParam);
    if (name.starts_with("Initialize")) {
        memset(guest<void>(address), 0, 24);
        at<uint32_t>(address, 4) = Invalid;
        if (api.words > 1) at<uint32_t>(address, 20) = arg(t, 1);
    }
    return 1;
}

template<class Lock> uint32_t conditionWait(x86b_thread *t, std::condition_variable_any &cv,
                                             Lock &lock, uint32_t timeout) {
    if (timeout == Invalid) {
        cv.wait(lock);
        return 1;
    }
    return cv.wait_for(lock, std::chrono::milliseconds(timeout)) == std::cv_status::timeout
        ? fail(t, 1460) : 1;
}

uint32_t srwApi(x86b_thread *t, const Api &api) {
    const auto address = arg(t, 0);
    const std::string_view name(api.name);
    if (!address) return fail(t, InvalidParam);
    if (name.starts_with("Wake")) {
        auto cv = lockObject(condition, address);
        if (name == "WakeAllConditionVariable") cv->notify_all();
        else cv->notify_one();
    } else if (name == "SleepConditionVariableCS") {
        const auto target = arg(t, 1);
        if (!target) return fail(t, InvalidParam);
        auto cv = lockObject(condition, address);
        SectionLock section{target, currentThreadId(t)};
        return conditionWait(t, *cv, section, arg(t, 2));
    } else if (name == "SleepConditionVariableSRW") {
        if (!arg(t, 1)) return fail(t, InvalidParam);
        auto cv = lockObject(condition, address);
        auto mutex = lockObject(srw, arg(t, 1));
        if (arg(t, 3) & 1) {
            auto lock = std::shared_lock(*mutex, std::adopt_lock);
            const auto result = conditionWait(t, *cv, lock, arg(t, 2));
            lock.release();
            return result;
        }
        auto lock = std::unique_lock(*mutex, std::adopt_lock);
        const auto result = conditionWait(t, *cv, lock, arg(t, 2));
        lock.release();
        return result;
    } else {
        auto mutex = lockObject(srw, address);
        if (name == "AcquireSRWLockExclusive") mutex->lock();
        else if (name == "AcquireSRWLockShared") mutex->lock_shared();
        else if (name == "ReleaseSRWLockExclusive") mutex->unlock();
        else if (name == "ReleaseSRWLockShared") mutex->unlock_shared();
        else at<uint32_t>(address, 0) = 0;
    }
    return 1;
}

uint32_t interlocked(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    const auto address = arg(t, 0), value = api.words > 1 ? arg(t, 1) : 0;
    if (name.find("SList") != name.npos) {
        if (address & 7) return 0;
        auto &head = at<uint64_t>(address, 0);
        std::atomic_ref atomic(head);
        if (name == "InitializeSListHead") { atomic.store(0); return 0; }
        auto previous = atomic.load();
        uint64_t next;
        do {
            const uint32_t depth = previous >> 32 & 0xffff;
            const uint32_t sequence = ((previous >> 48) + 1) & 0xffff;
            if (value) at<uint32_t>(value, 0) = previous;
            next = value | (uint64_t(value ? (depth + 1) & 0xffff : 0) << 32) |
                   (uint64_t(sequence) << 48);
        } while (!atomic.compare_exchange_weak(previous, next));
        return previous;
    }
    std::atomic_ref atomic(at<uint32_t>(address, 0));
    if (name == "InterlockedIncrement") return atomic.fetch_add(1) + 1;
    if (name == "InterlockedDecrement") return atomic.fetch_sub(1) - 1;
    if (name == "InterlockedExchangeAdd") return atomic.fetch_add(value);
    if (name == "InterlockedExchange") return atomic.exchange(value);
    auto expected = arg(t, 2);
    atomic.compare_exchange_strong(expected, value);
    return expected;
}

uint64_t filetime(const timespec &ts) {
    return (FileTimeEpoch + ts.tv_sec) * 10000000 + ts.tv_nsec / 100;
}
void systemtime(x86b_gptr output, const tm &tm, unsigned milliseconds) {
    const uint16_t data[]{uint16_t(tm.tm_year + 1900), uint16_t(tm.tm_mon + 1), uint16_t(tm.tm_wday),
                          uint16_t(tm.tm_mday), uint16_t(tm.tm_hour), uint16_t(tm.tm_min),
                          uint16_t(tm.tm_sec), uint16_t(milliseconds)};
    memcpy(guest<void>(output), data, sizeof(data));
}
uint32_t timeApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "Sleep") { std::this_thread::sleep_for(std::chrono::milliseconds(arg(t, 0))); return 0; }
    const auto now = Clock::now() - start;
    if (name.starts_with("GetTickCount")) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
        if (name.ends_with("64")) x86b_set_reg(t, X86B_EDX, uint64_t(ms) >> 32);
        return ms;
    }
    const auto output = arg(t, 0);
    if (!output) return fail(t, InvalidParam);
    if (name == "QueryPerformanceFrequency") {
        at<int64_t>(output, 0) = 1000000000;
    } else if (name == "QueryPerformanceCounter") {
        at<int64_t>(output, 0) = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    } else if (name == "GetSystemTimeAsFileTime" || name == "GetSystemTimePreciseAsFileTime") {
        timespec time{};
        clock_gettime(CLOCK_REALTIME, &time);
        at<uint64_t>(output, 0) = filetime(time);
    } else if (name == "GetSystemTime") {
        timespec time{};
        clock_gettime(CLOCK_REALTIME, &time);
        tm result{};
        gmtime_r(&time.tv_sec, &result);
        systemtime(output, result, time.tv_nsec / 1000000);
    } else if (name == "GetTimeZoneInformation") {
        const auto now = time(nullptr);
        tm local{};
        if (!localtime_r(&now, &local)) return fail(t, InvalidParam, Invalid);
        memset(guest<void>(output), 0, 172);
        at<int32_t>(output, 0) = -local.tm_gmtoff / 60;
        writeString(output + 4, 32, local.tm_zone, true, true);
        return 0;
    } else if (name == "SystemTimeToTzSpecificLocalTime") {
        // A caller-supplied time zone includes its own daylight rules.
        if (output) return fail(t, NotImplemented);
    } else {
        const auto value = at<uint64_t>(output, 0);
        const time_t seconds = static_cast<int64_t>(value / 10000000) - int64_t(FileTimeEpoch);
        const auto destination = arg(t, 1);
        if (!destination) return fail(t, InvalidParam);
        tm result{};
        if (name == "FileTimeToSystemTime") {
            if (!gmtime_r(&seconds, &result)) return fail(t, InvalidParam);
            systemtime(destination, result, (value / 10000) % 1000);
        } else {
            if (!localtime_r(&seconds, &result)) return fail(t, InvalidParam);
            at<uint64_t>(destination, 0) = value + int64_t(result.tm_gmtoff) * 10000000;
        }
    }
    return 1;
}

uint32_t localTimeApi(x86b_thread *t, const Api &) {
    if (arg(t, 0) || !arg(t, 1) || !arg(t, 2)) return fail(t, InvalidParam);
    const auto *input = guest<uint16_t>(arg(t, 1));
    tm utc{};
    utc.tm_year = input[0] - 1900;
    utc.tm_mon = input[1] - 1;
    utc.tm_mday = input[3];
    utc.tm_hour = input[4];
    utc.tm_min = input[5];
    utc.tm_sec = input[6];
    const auto seconds = timegm(&utc);
    tm local{};
    if (!localtime_r(&seconds, &local)) return fail(t, InvalidParam);
    systemtime(arg(t, 2), local, input[7]);
    return 1;
}

uint32_t processApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "CreateToolhelp32Snapshot") {
        const auto flags = arg(t, 0) & ~0x80000000U;
        if (!flags || (flags & ~6U)) return fail(t, InvalidParam, Invalid);
        auto snapshot = std::make_shared<Object>(Object::ProcessSnapshot);
        snapshot->snapshotFlags = flags;
        std::lock_guard loader(loaderLock);
        std::lock_guard lock(objectLock);
        if (flags & 4) {
            for (const auto *thread : threads) snapshot->threadIds.push_back(at<uint32_t>(thread->teb, 0x24));
            for (const auto &[id, worker] : threadHandles)
                if (std::find(snapshot->threadIds.begin(), snapshot->threadIds.end(), id) == snapshot->threadIds.end())
                    snapshot->threadIds.push_back(id);
        }
        return addObject(std::move(snapshot));
    }
    if (name == "OpenProcess") {
        if (arg(t, 2) != static_cast<uint32_t>(getpid())) return fail(t, InvalidParam);
        std::lock_guard lock(objectLock);
        return addObject(std::make_shared<Object>(Object::Process));
    }
    if (name == "GetExitCodeProcess") {
        const auto handle = arg(t, 0);
        std::lock_guard lock(objectLock);
        if (handle != Invalid && !getObject(handle, Object::Process)) return fail(t, InvalidHandle);
        if (!arg(t, 1)) return fail(t, InvalidParam);
        at<uint32_t>(arg(t, 1), 0) = StillActive;
        return 1;
    }
    if (name == "Thread32First" || name == "Thread32Next") {
        const auto output = arg(t, 1);
        if (!output || at<uint32_t>(output, 0) < 28) return fail(t, InvalidParam);
        std::lock_guard lock(objectLock);
        auto snapshot = getObject(arg(t, 0), Object::ProcessSnapshot);
        if (!snapshot) return fail(t, InvalidHandle);
        if (name == "Thread32First") snapshot->next = 0;
        if (snapshot->next >= snapshot->threadIds.size()) return fail(t, 18);
        const uint32_t info[]{28, 0, snapshot->threadIds[snapshot->next++], uint32_t(getpid()), 8, 0, 0};
        memcpy(guest<void>(output), info, sizeof(info));
        return 1;
    }
    const auto output = arg(t, 1);
    if (!output || at<uint32_t>(output, 0) < 296) return fail(t, InvalidParam);
    std::lock_guard loader(loaderLock);
    std::lock_guard lock(objectLock);
    auto snapshot = getObject(arg(t, 0), Object::ProcessSnapshot);
    if (!snapshot) return fail(t, InvalidHandle);
    if (!(snapshot->snapshotFlags & 2) || name == "Process32Next") return fail(t, 18);
    memset(guest<void>(output), 0, 296);
    at<uint32_t>(output, 0) = 296;
    at<uint32_t>(output, 8) = getpid();
    at<uint32_t>(output, 20) = threads.size();
    at<uint32_t>(output, 28) = 8;
    writeString(output + 36, 260, std::filesystem::path(executable).filename().string(), false, true);
    return 1;
}

uint32_t cpuApi(x86b_thread *t, const Api &) {
    const auto output = arg(t, 0), size = arg(t, 1);
    if (!size) return fail(t, InvalidParam);
    const uint32_t count = std::clamp(std::thread::hardware_concurrency(), 1U, 32U);
    const size_t bytes = (count + 1) * 24;
    const auto available = at<uint32_t>(size, 0);
    at<uint32_t>(size, 0) = bytes;
    if (!output || available < bytes) return fail(t, BufferTooSmall);
    memset(guest<void>(output), 0, bytes);
    for (uint32_t cpu = 0; cpu < count; ++cpu) {
        at<uint32_t>(output, cpu * 24) = 1U << cpu;
        at<uint32_t>(output, cpu * 24 + 4) = 0; // RelationProcessorCore
    }
    at<uint32_t>(output, count * 24) = (1ULL << count) - 1;
    at<uint32_t>(output, count * 24 + 4) = 3; // RelationProcessorPackage
    return 1;
}

uint32_t userSettings(x86b_thread *t, const Api &) {
    const auto operation = arg(t, 0), output = arg(t, 2);
    if (!output) return fail(t, InvalidParam);
    switch (operation) {
    case 0x68: // SPI_GETWHEELSCROLLLINES
        at<uint32_t>(output, 0) = 3;
        return 1;
    case 0x6c: // SPI_GETKEYBOARDCUES
        at<uint32_t>(output, 0) = 0;
        return 1;
    case 0x70: // SPI_GETMOUSESPEED
        at<uint32_t>(output, 0) = 10;
        return 1;
    default:
        return fail(t, 1439); // ERROR_INVALID_SPI_VALUE
    }
}

uint32_t infoApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "GetCurrentProcess") return Invalid;
    if (name == "GetCurrentThread") return Invalid - 1;
    if (name == "GetCurrentProcessId") return getpid();
    if (name == "GetCurrentProcessorNumber" || name == "IsDebuggerPresent") return 0;
    if (name == "SetThreadStackGuarantee") {
        const auto output = arg(t, 0);
        if (!output) return fail(t, InvalidParam);
        const auto amount = at<uint32_t>(output, 0);
        if (amount > HostPage) return fail(t, OutOfMemory);
        at<uint32_t>(output, 0) = HostPage;
        return 1;
    }
    if (name == "AreFileApisANSI") return 1;
    if (name == "IsProcessorFeaturePresent") {
        switch (arg(t, 0)) {
        case 1: case 2: case 3: case 6: case 8: case 10: case 12: case 13: case 14: return 1;
        default: return 0;
        }
    }
    if (name == "GetDriveTypeW") {
        auto path = readW(arg(t, 0));
        return path.empty() || path.starts_with("C:") || path.starts_with("Z:") ||
               path.starts_with("c:") || path.starts_with("z:") ? 3 : 1;
    }
    if (name == "GetStartupInfoW") {
        if (!arg(t, 0)) return 0;
        memset(guest<void>(arg(t, 0)), 0, 68);
        at<uint32_t>(arg(t, 0), 0) = 68;
        return 0;
    }
    if (name == "GetSystemInfo" || name == "GetNativeSystemInfo") {
        if (!arg(t, 0)) return 0;
        // SYSTEM_INFO, using the guest's page size and processor architecture.
        const uint32_t cpus = std::clamp(std::thread::hardware_concurrency(), 1U, 32U);
        const uint32_t info[]{0, 4096, 0x10000, 0xfffeffff, uint32_t((1ULL << cpus) - 1),
                              cpus, 586, 65536, 6};
        memcpy(guest<void>(arg(t, 0)), info, sizeof(info));
        return 0;
    }
    if (name == "SetUnhandledExceptionFilter") {
        std::lock_guard lock(stateLock);
        const auto previous = exceptionFilter;
        exceptionFilter = arg(t, 0);
        return previous;
    }
    return 0;
}

uint32_t directoryApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    std::lock_guard lock(loaderLock);
    const bool w = unicode(api);
    if (name.starts_with("GetCurrentDirectory"))
        return writeString(arg(t, 1), arg(t, 0), windowsPath(currentDirectory), w);
    if (name.starts_with("GetTempPath")) {
        const auto temporary = windowsPath(std::filesystem::temp_directory_path()) + "\\";
        return writeString(arg(t, 1), arg(t, 0), temporary, w);
    }
    const auto resolved = hostPath(string(t, api, 0));
    if (resolved.empty()) return fail(t, 3);
    if (name.starts_with("SetCurrentDirectory")) {
        std::error_code ec;
        if (!std::filesystem::is_directory(resolved, ec)) return fail(t, 3);
        currentDirectory = resolved;
        return 1;
    }
    const auto path = windowsPath(resolved);
    const auto value = writeString(arg(t, 2), arg(t, 1), path, w);
    const auto part = arg(t, 3);
    if (part) {
        const size_t length = w ? wide(path).size() : path.size();
        const auto component = resolved.filename().string();
        at<x86b_gptr>(part, 0) = arg(t, 2) && value == length && !component.empty()
            ? arg(t, 2) + (length - (w ? wide(component).size() : component.size())) * (w ? 2 : 1) : 0;
    }
    return value;
}

uint32_t environmentApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name.starts_with("GetCommandLine")) {
        std::lock_guard loader(loaderLock);
        std::lock_guard state(stateLock);
        auto &pointer = unicode(api) ? commandW : commandA;
        if (!pointer) pointer = unicode(api) ? copyW(commandLine) : copyA(commandLine);
        return pointer;
    }
    std::lock_guard state(stateLock);
    if (name == "FreeEnvironmentStringsW") {
        const auto pointer = arg(t, 0);
        if (!environmentBlocks.erase(pointer)) return fail(t, InvalidParam);
        return heapFree(pointer);
    }
    if (name == "GetEnvironmentStringsW") {
        std::u16string block;
        for (const auto &[key, value] : environment) {
            block += wide(key + "=" + value);
            block.push_back(0);
        }
        if (block.empty()) block.push_back(0);
        block.push_back(0);
        const auto pointer = heapAlloc(block.size() * 2);
        if (!pointer) return fail(t, OutOfMemory);
        memcpy(guest<void>(pointer), block.data(), block.size() * 2);
        environmentBlocks[pointer] = true;
        return pointer;
    }
    auto key = string(t, api, 0);
    if (key.empty() || key.find('=') != key.npos) return fail(t, InvalidParam);
    for (char &c : key) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    if (name.starts_with("GetEnvironmentVariable")) {
        const auto it = environment.find(key);
        return it != environment.end() ? writeString(arg(t, 1), arg(t, 2), it->second, unicode(api))
                                       : fail(t, 203);
    }
    if (!arg(t, 1)) return environment.erase(key) ? 1 : fail(t, 203);
    environment[key] = string(t, api, 1);
    return 1;
}

const char *encoding(uint32_t code) {
    switch (code) {
    case 0: case 3: case 65001: return "UTF-8";
    case 1: case 437: return "CP437";
    case 1252: return "CP1252";
    case 932: return "CP932";
    case 936: return "CP936";
    case 949: return "CP949";
    case 950: return "CP950";
    default: return nullptr;
    }
}

uint32_t convert(x86b_thread *t, const Api &api) {
    const bool toUnicode = std::string_view(api.name) == "MultiByteToWideChar";
    const auto code = arg(t, 0), flags = arg(t, 1), input = arg(t, 2), output = arg(t, 4);
    const int32_t inChars = arg(t, 3), outChars = arg(t, 5);
    const auto *page = encoding(code);
    if (!page || !input || !inChars || inChars < -1 || outChars < 0 || (outChars && !output))
        return fail(t, InvalidParam);
    if (!toUnicode && (code == 65001 || code == 0 || code == 3) && (arg(t, 6) || arg(t, 7)))
        return fail(t, InvalidParam);
    size_t bytes = inChars > 0 ? uint64_t(inChars) * (toUnicode ? 1 : 2) : 0;
    if (inChars == -1) {
        if (toUnicode) bytes = strlen(guest<char>(input)) + 1;
        else {
            const auto *p = guest<char16_t>(input);
            while (p[bytes / 2]) bytes += 2;
            bytes += 2;
        }
    }
    if (bytes > 64 * 1024 * 1024) return fail(t, InvalidParam);
    auto converter = iconv_open(toUnicode ? "UTF-16LE" : page, toUnicode ? page : "UTF-16LE");
    if (converter == reinterpret_cast<iconv_t>(-1)) return fail(t, InvalidParam);
    std::vector<char> result(bytes * 4 + 4);
    auto *read = guest<char>(input);
    auto *write = result.data();
    auto available = result.size();
    bool usedDefault = false;
    while (bytes && iconv(converter, &read, &bytes, &write, &available) == size_t(-1)) {
        if (flags & (toUnicode ? 8 : 0x80)) {
            iconv_close(converter);
            return fail(t, 1113);
        }
        usedDefault = true;
        if (toUnicode) {
            *write++ = char(0xfd);
            *write++ = char(0xff);
            available -= 2;
            ++read;
            --bytes;
        } else {
            *write++ = arg(t, 6) ? at<char>(arg(t, 6), 0) : '?';
            --available;
            read += 2;
            bytes -= 2;
        }
    }
    iconv_close(converter);
    const size_t produced = write - result.data();
    const size_t units = produced / (toUnicode ? 2 : 1);
    if (!toUnicode && arg(t, 7)) at<uint32_t>(arg(t, 7), 0) = usedDefault;
    if (!outChars) return units;
    if (size_t(outChars) < units) return fail(t, BufferTooSmall);
    memcpy(guest<void>(output), result.data(), produced);
    return units;
}

uint32_t localeApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "GetACP" || name == "GetConsoleCP" || name == "GetConsoleOutputCP") return 65001;
    if (name == "GetOEMCP") return 437;
    if (name == "IsValidCodePage") return arg(t, 0) != 0 && encoding(arg(t, 0));
    if (name == "GetUserDefaultLCID") return 0x409;
    if (name == "LocaleNameToLCID" || name == "IsValidLocaleName") {
        const auto locale = readW(arg(t, 0));
        const bool invariant = arg(t, 0) && locale.empty();
        const bool supported = !arg(t, 0) || invariant || !strcasecmp(locale.c_str(), "en-US");
        if (name == "IsValidLocaleName") return supported;
        return supported ? (invariant ? 0x7f : 0x409) : fail(t, InvalidParam);
    }
    if (name == "LCIDToLocaleName") {
        const auto locale = arg(t, 0), output = arg(t, 1), count = arg(t, 2);
        if (locale != 0x409 && locale != 0x7f && locale != 0x400 && locale != 0x800)
            return fail(t, InvalidParam);
        const auto text = locale == 0x7f ? "" : "en-US";
        const auto needed = strlen(text) + 1;
        if (count && (!output || count < needed)) return fail(t, BufferTooSmall);
        return count ? writeString(output, count, text, true) + 1 : needed;
    }
    if (name == "IsValidLocale") return arg(t, 0) == 0x409 || arg(t, 0) == 0x7f;
    if (name == "GetUserDefaultLocaleName") {
        if (!arg(t, 0) || arg(t, 1) < 6) return fail(t, BufferTooSmall);
        return writeString(arg(t, 0), arg(t, 1), "en-US", true) + 1;
    }
    if (name == "IsDBCSLeadByteEx") {
        const auto code = arg(t, 0);
        const auto byte = arg(t, 1) & 0xff;
        if (!encoding(code)) return fail(t, InvalidParam);
        if (code == 932) return (byte >= 0x81 && byte <= 0x9f) || (byte >= 0xe0 && byte <= 0xfc);
        return (code == 936 || code == 949 || code == 950) && byte >= 0x81 && byte <= 0xfe;
    }
    if (name == "GetCPInfo") {
        if (!arg(t, 1) || !encoding(arg(t, 0))) return fail(t, InvalidParam);
        memset(guest<void>(arg(t, 1)), 0, 20);
        const auto code = arg(t, 0);
        const bool dbcs = code == 932 || code == 936 || code == 949 || code == 950;
        at<uint32_t>(arg(t, 1), 0) = code == 65001 || !code ? 4 : dbcs ? 2 : 1;
        at<char>(arg(t, 1), 4) = '?';
        if (dbcs) {
            at<uint8_t>(arg(t, 1), 6) = 0x81;
            at<uint8_t>(arg(t, 1), 7) = code == 932 ? 0x9f : 0xfe;
            if (code == 932) {
                at<uint8_t>(arg(t, 1), 8) = 0xe0;
                at<uint8_t>(arg(t, 1), 9) = 0xfc;
            }
        }
        return 1;
    }
    if (name == "GetLocaleInfoW" || name == "GetLocaleInfoEx") {
        std::string value;
        switch (arg(t, 1)) {
        case 0x1: value = "0409"; break;
        case 0x2: value = "English (United States)"; break;
        case 0x3: value = "ENU"; break;
        case 0x4: value = "English"; break;
        case 0x5: value = "1"; break;
        case 0x6: value = "United States"; break;
        case 0x7: value = "USA"; break;
        case 0x0e: value = "."; break;
        case 0x0f: value = ","; break;
        case 0x10: value = "3;0"; break;
        case 0x14: value = "$"; break;
        case 0x15: value = "USD"; break;
        case 0x1004: value = "1252"; break;
        case 0x5c: value = "en-US"; break;
        default: return fail(t, InvalidParam);
        }
        const auto out = arg(t, 2), count = arg(t, 3);
        if (!count) return value.size() + 1;
        if (!out || count <= value.size()) return fail(t, BufferTooSmall);
        return writeString(out, count, value, true) + 1;
    }
    if (name == "EnumSystemLocalesW" || name == "EnumSystemLocalesEx") {
        if (!arg(t, 0)) return fail(t, InvalidParam);
        const bool x = name.ends_with("Ex");
        const auto value = copyW(x ? "en-US" : "00000409");
        if (!value) return fail(t, OutOfMemory);
        if (x) call(arg(t, 0), X86B_STDCALL, X86B_RET_U32, {value, 1, arg(t, 2)});
        else call(arg(t, 0), X86B_STDCALL, X86B_RET_U32, {value});
        release(value);
        return 1;
    }
    return fail(t, NotImplemented);
}

CFStringRef cfGuestString(x86b_gptr address, int32_t count) {
    if (!address || count < -1) return nullptr;
    const auto *value = guest<UniChar>(address);
    if (count < 0) { count = 0; while (value[count]) ++count; }
    return CFStringCreateWithCharacters(nullptr, value, count);
}

uint32_t compareApi(x86b_thread *t, const Api &) {
    auto a = cfGuestString(arg(t, 2), arg(t, 3));
    auto b = cfGuestString(arg(t, 4), arg(t, 5));
    uint32_t result = 0;
    if (a && b) result = CFStringCompare(a, b, arg(t, 1) & 1 ? kCFCompareCaseInsensitive : 0) + 2;
    if (a) CFRelease(a);
    if (b) CFRelease(b);
    return result ? result : fail(t, InvalidParam);
}

uint32_t mapStringApi(x86b_thread *t, const Api &) {
    auto input = cfGuestString(arg(t, 2), arg(t, 3));
    if (!input) return fail(t, InvalidParam);
    auto value = CFStringCreateMutableCopy(nullptr, 0, input);
    CFRelease(input);
    const uint32_t flags = arg(t, 1);
    if (flags == 0x100) CFStringLowercase(value, nullptr);
    else if (flags == 0x200) CFStringUppercase(value, nullptr);
    else {
        CFRelease(value);
        return fail(t, NotImplemented);
    }
    const auto units = CFStringGetLength(value);
    const auto result = units + (int32_t(arg(t, 3)) == -1);
    const auto output = arg(t, 4), count = arg(t, 5);
    if (count && output && count >= result) {
        CFStringGetCharacters(value, CFRangeMake(0, units), guest<UniChar>(output));
        if (result != units) at<uint16_t>(output, units * 2) = 0;
    }
    CFRelease(value);
    return count && (!output || count < result) ? fail(t, BufferTooSmall) : result;
}

uint32_t dateTimeFormat(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    const bool date = name.starts_with("GetDateFormat");
    const bool legacy = name.ends_with('W');
    const auto flags = arg(t, 1);
    const auto output = arg(t, 4), capacity = arg(t, 5);
    auto seconds = time(nullptr);
    if (const auto fields = guest<uint16_t>(arg(t, 2))) {
        tm local{};
        if (!localtime_r(&seconds, &local)) return fail(t, InvalidParam);
        if (date) {
            local.tm_year = fields[0] - 1900;
            local.tm_mon = fields[1] - 1;
            local.tm_mday = fields[3];
        } else {
            local.tm_hour = fields[4];
            local.tm_min = fields[5];
            local.tm_sec = fields[6];
        }
        local.tm_isdst = -1;
        seconds = mktime(&local);
        if (seconds == -1) return fail(t, InvalidParam);
    }
    const auto requested = arg(t, 0);
    if (legacy && requested != 0x409 && requested != 0x7f && requested != 0x400 && requested != 0x800)
        return fail(t, InvalidParam);
    const auto localeId = !legacy && requested ? cfGuestString(requested, -1)
        : CFStringCreateCopy(nullptr, CFSTR("en_US"));
    if (!localeId) return fail(t, InvalidParam);
    const auto locale = CFLocaleCreate(nullptr, localeId);
    CFRelease(localeId);
    if (!locale) return fail(t, InvalidParam);
    auto formatter = CFDateFormatterCreate(nullptr, locale,
        date ? (flags & 2 ? kCFDateFormatterLongStyle : kCFDateFormatterShortStyle) : kCFDateFormatterNoStyle,
        date ? kCFDateFormatterNoStyle : (flags & 2 ? kCFDateFormatterShortStyle : kCFDateFormatterMediumStyle));
    CFRelease(locale);
    if (!formatter) return fail(t, InvalidParam);
    if (const auto format = arg(t, 3)) {
        const auto text = readW(format);
        std::string pattern;
        bool quoted = false;
        for (size_t i = 0; i < text.size();) {
            const char character = text[i];
            size_t end = i + 1;
            while (end < text.size() && text[end] == character) ++end;
            const size_t count = end - i;
            if (character == '\'' && count % 2) quoted = !quoted;
            if (!quoted && character == 'd' && count >= 3) pattern.append(count, 'E');
            else if (!quoted && character == 't') pattern += 'a';
            else pattern.append(text, i, count);
            i = end;
        }
        auto fmt = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8 *>(pattern.data()),
                                          pattern.size(), kCFStringEncodingUTF8, false);
        if (fmt) {
            CFDateFormatterSetFormat(formatter, fmt);
            CFRelease(fmt);
        }
    } else if (!date && (flags & 8)) {
        CFDateFormatterSetFormat(formatter, flags & 1 ? CFSTR("HH") :
                                            flags & 2 ? CFSTR("HH:mm") : CFSTR("HH:mm:ss"));
    }
    const auto result = CFDateFormatterCreateStringWithAbsoluteTime(nullptr, formatter,
                        double(seconds) - kCFAbsoluteTimeIntervalSince1970);
    CFRelease(formatter);
    if (!result) return fail(t, InvalidParam);
    const auto chars = CFStringGetLength(result);
    const auto needed = chars + 1;
    if (capacity && output && capacity >= needed) {
        CFStringGetCharacters(result, CFRangeMake(0, chars), guest<UniChar>(output));
        at<uint16_t>(output, chars * 2) = 0;
    }
    CFRelease(result);
    return capacity && (!output || capacity < needed) ? fail(t, BufferTooSmall) : needed;
}

uint32_t stringTypeApi(x86b_thread *t, const Api &) {
    const auto kind = arg(t, 0);
    const int32_t count = arg(t, 2);
    auto *input = guest<uint16_t>(arg(t, 1));
    auto *output = guest<uint16_t>(arg(t, 3));
    if (!input || !output || count == 0 || count < -1) return fail(t, InvalidParam);
    if (kind != 1) return fail(t, NotImplemented);
    for (int32_t i = 0; count < 0 || i < count; ++i) {
        const auto c = input[i];
        uint16_t flags = 0;
        if (iswupper(c)) flags |= 1;
        if (iswlower(c)) flags |= 2;
        if (iswdigit(c)) flags |= 4;
        if (iswspace(c)) flags |= 8;
        if (iswpunct(c)) flags |= 0x10;
        if (iswcntrl(c)) flags |= 0x20;
        if (iswblank(c)) flags |= 0x40;
        if (iswxdigit(c)) flags |= 0x80;
        if (iswalpha(c)) flags |= 0x100;
        output[i] = flags | 0x200;
        if (count < 0 && !c) break;
    }
    return 1;
}

uint32_t fileAttributes(const struct stat &st) {
    return (st.st_mode & S_IWUSR ? 0 : 1) | (S_ISDIR(st.st_mode) ? 0x10 : 0x80);
}
void fileTimes(x86b_gptr output, size_t offset, const struct stat &st) {
    at<uint64_t>(output, offset) = filetime(st.st_birthtimespec);
    at<uint64_t>(output, offset + 8) = filetime(st.st_atimespec);
    at<uint64_t>(output, offset + 16) = filetime(st.st_mtimespec);
}
void fileSize(x86b_gptr output, size_t offset, const struct stat &st) {
    at<uint32_t>(output, offset) = uint64_t(st.st_size) >> 32;
    at<uint32_t>(output, offset + 4) = st.st_size;
}
uint32_t findData(x86b_thread *t, const Object &object, x86b_gptr output, bool unicode) {
    if (!output) return fail(t, InvalidParam);
    const auto &path = object.matches[object.next];
    struct stat st{};
    if (stat(path.c_str(), &st)) return fail(t, fileError(errno));
    memset(guest<void>(output), 0, unicode ? 592 : 320);
    at<uint32_t>(output, 0) = fileAttributes(st);
    fileTimes(output, 4, st);
    fileSize(output, 28, st);
    writeString(output + 44, 260, path.filename().string(), unicode, true);
    return 1;
}

uint32_t findApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "FindClose") return closeHandle(arg(t, 0)) ? 1 : fail(t, InvalidHandle);
    if (name.starts_with("FindNext")) {
        std::lock_guard lock(objectLock);
        auto object = getObject(arg(t, 0), Object::Search);
        if (!object) return fail(t, InvalidHandle);
        if (object->next + 1 >= object->matches.size()) return fail(t, 18);
        ++object->next;
        return findData(t, *object, arg(t, 1), unicode(api));
    }
    const auto path = [&] {
        std::lock_guard lock(loaderLock);
        return hostPath(string(t, api, 0));
    }();
    const auto pattern = path.filename().string();
    const auto directory = path.parent_path();
    if (pattern.find_first_of("*?[\\") == pattern.npos &&
        pathconf(directory.c_str(), _PC_CASE_SENSITIVE) == 0) {
        // A literal miss on a case-insensitive volume cannot match a directory entry.
        struct stat st{};
        if (lstat(path.c_str(), &st) && (errno == ENOENT || errno == ENOTDIR))
            return fail(t, 2, Invalid);
    }

    auto object = std::make_shared<Object>(Object::Search);
    std::error_code ec;
    for (std::filesystem::directory_iterator it(directory, ec), end;
         it != end && !ec; it.increment(ec)) {
        if (pattern == "*.*" || !fnmatch(pattern.c_str(), it->path().filename().c_str(), FNM_CASEFOLD))
            object->matches.push_back(it->path());
    }
    if (object->matches.empty()) return fail(t, 2, Invalid);
    if (!findData(t, *object, arg(t, api.words == 2 ? 1 : 2), unicode(api))) return Invalid;
    std::lock_guard lock(objectLock);
    return addObject(std::move(object));
}

uint32_t createSymbolicLink(x86b_thread *t, const Api &) {
    const auto flags = arg(t, 2);
    if (flags & ~3U) return fail(t, InvalidParam);
    const auto link = readW(arg(t, 0));
    auto target = readW(arg(t, 1));
    if (link.empty() || target.empty()) return fail(t, InvalidParam);
    std::lock_guard lock(loaderLock);
    if (target.front() == '\\' || target.front() == '/' || (target.size() >= 2 && target[1] == ':'))
        target = hostPath(target).string();
    else
        std::replace(target.begin(), target.end(), '\\', '/');
    const auto path = hostPath(link);
    if (target.empty() || path.empty()) return fail(t, InvalidParam);
    return symlink(target.c_str(), path.c_str()) ? fail(t, fileError(errno)) : 1;
}

bool fileShareAllowed(const struct stat &file, uint32_t access, uint32_t sharing) {
    for (const auto &[handle, object] : objects) {
        if (object->type != Object::File || object->device != file.st_dev ||
            object->inode != file.st_ino || !object->inode) continue;
        if ((access & ~object->fileShare) || (object->fileAccess & ~sharing)) return false;
    }
    return true;
}

uint32_t fileApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "CreateFileA" || name == "CreateFileW" || name.starts_with("GetFileAttributes") ||
        name.starts_with("DeleteFile") || name.starts_with("CreateDirectory") ||
        name == "MoveFileExW" || name == "MoveFileA" || name == "CopyFileA" ||
        name == "SetFileAttributesW") {
        std::filesystem::path path, target;
        {
            std::lock_guard lock(loaderLock);
            path = hostPath(string(t, api, 0));
            if (name.starts_with("MoveFile") || name.starts_with("CopyFile"))
                target = hostPath(string(t, api, 1));
        }
        struct stat st{};
        if (name.starts_with("GetFileAttributes")) {
            const bool extended = name.starts_with("GetFileAttributesEx");
            if (stat(path.c_str(), &st)) return fail(t, fileError(errno), extended ? 0 : Invalid);
            if (!extended) return fileAttributes(st);
            if (arg(t, 1) || !arg(t, 2)) return fail(t, InvalidParam);
            const auto output = arg(t, 2);
            at<uint32_t>(output, 0) = fileAttributes(st);
            fileTimes(output, 4, st);
            fileSize(output, 28, st);
            return 1;
        }
        if (name.starts_with("DeleteFile")) {
            std::lock_guard lock(objectLock);
            if (stat(path.c_str(), &st)) return fail(t, fileError(errno));
            if (S_ISDIR(st.st_mode) || !(st.st_mode & S_IWUSR)) return fail(t, 5);
            if (!fileShareAllowed(st, 4, 7)) return fail(t, 32);
            return unlink(path.c_str()) ? fail(t, fileError(errno)) : 1;
        }
        if (name.starts_with("CreateDirectory"))
            return mkdir(path.c_str(), 0777) ? fail(t, errno == EEXIST ? 183 : fileError(errno)) : 1;
        if (name == "SetFileAttributesW") {
            if (stat(path.c_str(), &st)) return fail(t, fileError(errno));
            const auto mode = arg(t, 1) & 1 ? st.st_mode & ~(S_IWUSR | S_IWGRP | S_IWOTH) : st.st_mode | S_IWUSR;
            return chmod(path.c_str(), mode) ? fail(t, fileError(errno)) : 1;
        }
        if (name.starts_with("MoveFile")) {
            const uint32_t flags = api.words == 3 ? arg(t, 2) : 0;
            if (flags & ~0xbU) return fail(t, InvalidParam);
            std::lock_guard lock(objectLock);
            if ((stat(path.c_str(), &st) == 0 && !fileShareAllowed(st, 4, 7)) ||
                ((flags & 1) && stat(target.c_str(), &st) == 0 && !fileShareAllowed(st, 4, 7)))
                return fail(t, 32);
            const int result = flags & 1 ? rename(path.c_str(), target.c_str())
                : renamex_np(path.c_str(), target.c_str(), RENAME_EXCL);
            if (!result) return 1;
            if (errno != EXDEV || !(flags & 2)) return fail(t, fileError(errno));
            std::error_code ec;
            if (!std::filesystem::copy_file(path, target, flags & 1
                    ? std::filesystem::copy_options::overwrite_existing : std::filesystem::copy_options::none, ec))
                return fail(t, fileError(ec.value()));
            return unlink(path.c_str()) ? fail(t, fileError(errno)) : 1;
        }
        if (name == "CopyFileA") {
            std::error_code ec;
            return std::filesystem::copy_file(path, target, arg(t, 2)
                ? std::filesystem::copy_options::none : std::filesystem::copy_options::overwrite_existing, ec)
                ? 1 : fail(t, fileError(ec.value()));
        }
        if (path.empty()) return fail(t, 3, Invalid);
        const auto access = arg(t, 1);
        const bool read = access & (0x80000000 | 0x10000000);
        const bool write = access & (0x40000000 | 0x10000000 | 2 | 4);
        const auto disposition = arg(t, 4);
        if ((disposition == 2 || disposition == 5) && !write) return fail(t, 5, Invalid);
        const auto sharing = arg(t, 2);
        if (sharing & ~7U) return fail(t, InvalidParam, Invalid);
        const bool deleteOnClose = arg(t, 5) & 0x04000000U;
        const uint32_t accessMask = (read ? 1 : 0) | (write ? 2 : 0) |
                                    ((access & 0x00010000) || deleteOnClose ? 4 : 0);
        int flags = write ? (read ? O_RDWR : O_WRONLY) : O_RDONLY;
        if ((access & 4) && !(access & (2 | 0x50000000))) flags |= O_APPEND;
        switch (disposition) {
        case 1: flags |= O_CREAT | O_EXCL; break;
        case 2: flags |= O_CREAT | O_TRUNC; break;
        case 3: break;
        case 4: flags |= O_CREAT; break;
        case 5: flags |= O_TRUNC; break;
        default: return fail(t, InvalidParam, Invalid);
        }
        std::lock_guard lock(objectLock);
        const bool existed = stat(path.c_str(), &st) == 0;
        if (existed && !fileShareAllowed(st, accessMask, sharing)) return fail(t, 32, Invalid);
        if (existed && write && !(st.st_mode & S_IWUSR)) return fail(t, 5, Invalid);
        const auto fd = open(path.c_str(), flags | O_CLOEXEC, arg(t, 5) & 1 ? 0444 : 0666);
        if (fd < 0) return fail(t, fileError(errno), Invalid);
        if (fstat(fd, &st)) {
            const auto code = fileError(errno);
            close(fd);
            return fail(t, code, Invalid);
        }
        if (!(arg(t, 5) & 0x02000000) && S_ISDIR(st.st_mode)) {
            close(fd);
            return fail(t, 5, Invalid);
        }
        if (arg(t, 4) == 2 || arg(t, 4) == 4) lastError(t, existed ? 183 : 0);
        auto file = std::make_shared<Object>(Object::File);
        file->fd = fd;
        file->device = st.st_dev;
        file->inode = st.st_ino;
        file->fileAccess = accessMask;
        file->fileShare = sharing;
        file->overlapped = arg(t, 5) & 0x40000000;
        if (const auto security = arg(t, 3))
            file->handleFlags = at<uint32_t>(security, 8) ? 1 : 0;
        if (deleteOnClose && unlink(path.c_str())) return fail(t, fileError(errno), Invalid);
        return addObject(std::move(file));
    }
    if (name == "CreatePipe") {
        if (!arg(t, 0) || !arg(t, 1)) return fail(t, InvalidParam);
        int fds[2];
        if (pipe(fds)) return fail(t, fileError(errno));
        std::lock_guard lock(objectLock);
        for (unsigned i = 0; i < 2; ++i) {
            auto object = std::make_shared<Object>(Object::File);
            object->fd = fds[i];
            at<uint32_t>(arg(t, i), 0) = addObject(std::move(object));
        }
        return 1;
    }
    if (name == "GetStdHandle" || name == "SetStdHandle") {
        const auto slot = -10 - int32_t(arg(t, 0));
        if (slot < 0 || slot > 2) return fail(t, InvalidParam, name == "GetStdHandle" ? Invalid : 0);
        std::lock_guard lock(objectLock);
        if (name == "SetStdHandle") {
            stdHandles[slot] = arg(t, 1);
            return 1;
        }
        if (!stdHandles[slot]) {
            auto object = std::make_shared<Object>(Object::File);
            object->fd = dup(slot);
            if (object->fd < 0) return fail(t, InvalidHandle, Invalid);
            stdHandles[slot] = addObject(std::move(object));
        }
        return stdHandles[slot];
    }
    std::shared_ptr<Object> object;
    {
        std::lock_guard lock(objectLock);
        if (name == "SetHandleInformation" || name == "GetHandleInformation") {
            const auto found = objects.find(arg(t, 0));
            if (found == objects.end()) return fail(t, InvalidHandle);
            auto &flags = found->second->handleFlags;
            if (name == "SetHandleInformation") {
                const auto mask = arg(t, 1);
                if (mask & ~3U) return fail(t, InvalidParam);
                flags = (flags & ~mask) | (arg(t, 2) & mask);
            } else {
                if (!arg(t, 1)) return fail(t, InvalidParam);
                at<uint32_t>(arg(t, 1), 0) = flags;
            }
            return 1;
        }
        if (name == "DuplicateHandle") {
            const auto isSelf = [](uint32_t handle) {
                return handle == Invalid || bool(getObject(handle, Object::Process));
            };
            const bool thread = arg(t, 1) == Invalid - 1;
            const auto source = objects.find(arg(t, 1));
            if (!isSelf(arg(t, 0)) || !isSelf(arg(t, 2)) || (!thread && source == objects.end()))
                return fail(t, InvalidHandle);
            if (!arg(t, 3)) return fail(t, InvalidParam);
            auto retained = thread ? currentThreadObject() : source->second;
            if (!thread && (arg(t, 6) & 1)) objects.erase(source);
            at<uint32_t>(arg(t, 3), 0) = addObject(std::move(retained));
            return 1;
        }
        object = getObject(arg(t, 0), Object::File);
    }
    if (!object) return fail(t, InvalidHandle,
                             name == "SetFilePointer" || name == "GetFileSize" ? Invalid : 0);
    const auto fd = object->fd;
    const auto output = arg(t, 1);
    if (name == "GetOverlappedResult") {
        if (!output || !arg(t, 2)) return fail(t, InvalidParam);
        at<uint32_t>(arg(t, 2), 0) = at<uint32_t>(output, 4);
        const auto status = at<uint32_t>(output, 0);
        return status ? fail(t, status == 0x103 ? 996 : status) : 1;
    }
    if (name == "SetEndOfFile") {
        std::lock_guard lock(object->ioLock);
        const auto offset = lseek(fd, 0, SEEK_CUR);
        return offset < 0 || ftruncate(fd, offset) ? fail(t, fileError(errno)) : 1;
    }
    if (name == "SetFileTime") {
        timespec times[2]{{0, UTIME_OMIT}, {0, UTIME_OMIT}};
        for (unsigned i = 0; i < 2; ++i) {
            if (const auto stamp = arg(t, i + 2)) {
                const auto ticks = at<uint64_t>(stamp, 0);
                if (ticks && ticks != UINT64_MAX)
                    times[i] = {int64_t(ticks / 10000000) - int64_t(FileTimeEpoch), long(ticks % 10000000) * 100};
            }
        }
        return futimens(fd, times) ? fail(t, fileError(errno)) : 1;
    }
    if (name == "FlushFileBuffers") return fsync(fd) == 0 ? 1 : fail(t, fileError(errno));
    if (name == "GetConsoleMode" || name == "SetConsoleMode" ||
        name == "GetNumberOfConsoleInputEvents") {
        if (!isatty(fd)) return fail(t, InvalidHandle);
        std::lock_guard lock(objectLock);
        if (name == "SetConsoleMode") {
            object->consoleMode = output;
        } else {
            if (!output) return fail(t, InvalidParam);
            at<uint32_t>(output, 0) = name == "GetNumberOfConsoleInputEvents" ? 0 : object->consoleMode;
        }
        return 1;
    }
    if (name == "ReadConsoleW") return fail(t, InvalidHandle);
    if (name == "ReadFile" || name == "WriteFile" || name == "WriteConsoleW") {
        const auto overlap = arg(t, 4);
        const auto transferred = arg(t, 3);
        if ((!overlap || name == "WriteConsoleW") && !transferred) return fail(t, InvalidParam);
        if (transferred) at<uint32_t>(transferred, 0) = 0;
        if ((!output && arg(t, 2)) || (!overlap && object->overlapped))
            return fail(t, InvalidParam);
        if (name == "WriteConsoleW") {
            auto value = cfGuestString(output, arg(t, 2));
            if (!value) return fail(t, InvalidParam);
            std::vector<char> text(CFStringGetMaximumSizeForEncoding(CFStringGetLength(value),
                                                                    kCFStringEncodingUTF8) + 1);
            CFIndex bytes = 0;
            CFStringGetBytes(value, CFRangeMake(0, CFStringGetLength(value)), kCFStringEncodingUTF8,
                             '?', false, reinterpret_cast<UInt8 *>(text.data()), text.size(), &bytes);
            CFRelease(value);
            if (write(fd, text.data(), bytes) != bytes) return fail(t, fileError(errno));
            at<uint32_t>(transferred, 0) = arg(t, 2);
        } else {
            const bool reading = name == "ReadFile";
            auto *buffer = guest<void>(output);
            const auto bytes = arg(t, 2);
            ssize_t result;
            do {
                if (object->overlapped) {
                    const auto offset = at<int64_t>(overlap, 8);
                    if (!reading && offset == -1) {
                        std::lock_guard lock(object->ioLock);
                        result = lseek(fd, 0, SEEK_END) < 0 ? -1 : write(fd, buffer, bytes);
                    } else {
                        result = reading ? pread(fd, buffer, bytes, offset) : pwrite(fd, buffer, bytes, offset);
                    }
                } else {
                    std::lock_guard lock(object->ioLock);
                    if (overlap && lseek(fd, at<int64_t>(overlap, 8), SEEK_SET) < 0) result = -1;
                    else result = reading ? read(fd, buffer, bytes) : write(fd, buffer, bytes);
                }
            } while (result < 0 && errno == EINTR);
            const auto status = result < 0 ? fileError(errno) :
                (overlap && object->overlapped && reading && bytes && !result ? 38U : 0U);
            if (overlap) {
                at<uint32_t>(overlap, 0) = status;
                at<uint32_t>(overlap, 4) = std::max<ssize_t>(result, 0);
                const auto event = at<uint32_t>(overlap, 16) & ~1U;
                if (event) setEvent(event, true);
            }
            if (status) return fail(t, status);
            if (transferred) at<uint32_t>(transferred, 0) = result;
        }
        return 1;
    }
    if (name == "SetFilePointerEx" || name == "SetFilePointer") {
        const bool extended = name.ends_with("Ex");
        const auto high = arg(t, 2);
        const auto distance = extended ? int64_t(uint64_t(arg(t, 1)) | uint64_t(high) << 32) :
            high ? int64_t(uint64_t(arg(t, 1)) | uint64_t(at<uint32_t>(high, 0)) << 32) : int32_t(arg(t, 1));
        const auto method = arg(t, extended ? 4 : 3);
        const auto bad = extended ? 0 : Invalid;
        if (method > 2) return fail(t, InvalidParam, bad);
        std::lock_guard lock(object->ioLock);
        const auto offset = lseek(fd, distance, method);
        if (offset < 0) return fail(t, errno == EINVAL ? 131 : fileError(errno), bad);
        if (extended) {
            if (arg(t, 3)) at<int64_t>(arg(t, 3), 0) = offset;
            return 1;
        }
        if (high) at<uint32_t>(high, 0) = uint64_t(offset) >> 32;
        if (uint32_t(offset) == Invalid) lastError(t, 0);
        return offset;
    }
    if (name == "PeekNamedPipe") {
        if (output && arg(t, 2)) return fail(t, NotImplemented);
        int bytes = 0;
        if (ioctl(fd, FIONREAD, &bytes)) return fail(t, fileError(errno));
        if (arg(t, 3)) at<uint32_t>(arg(t, 3), 0) = 0;
        if (arg(t, 4)) at<uint32_t>(arg(t, 4), 0) = bytes;
        if (arg(t, 5)) at<uint32_t>(arg(t, 5), 0) = 0;
        return 1;
    }
    struct stat st{};
    if (fstat(fd, &st)) return fail(t, fileError(errno));
    if (name == "GetFileType")
        return S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode) ? 3 : S_ISCHR(st.st_mode) ? 2 : 1;
    if (name == "GetFileSize") {
        if (output) at<uint32_t>(output, 0) = uint64_t(st.st_size) >> 32;
        if (uint32_t(st.st_size) == Invalid) lastError(t, 0);
        return st.st_size;
    }
    if (name == "GetFileTime") {
        const uint64_t times[]{filetime(st.st_birthtimespec), filetime(st.st_atimespec), filetime(st.st_mtimespec)};
        for (unsigned i = 0; i < 3; ++i)
            if (const auto output = arg(t, i + 1)) at<uint64_t>(output, 0) = times[i];
        return 1;
    }
    if (!output) return fail(t, InvalidParam);
    if (name == "GetFileSizeEx") at<uint64_t>(output, 0) = st.st_size;
    else if (name == "GetFileInformationByHandle") {
        at<uint32_t>(output, 0) = fileAttributes(st);
        fileTimes(output, 4, st);
        at<uint32_t>(output, 28) = st.st_dev;
        fileSize(output, 32, st);
        at<uint32_t>(output, 40) = st.st_nlink;
        at<uint32_t>(output, 44) = uint64_t(st.st_ino) >> 32;
        at<uint32_t>(output, 48) = st.st_ino;
    }
    return 1;
}

uint32_t mappingApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    std::lock_guard lock(objectLock);
    if (name == "UnmapViewOfFile") {
        const auto address = arg(t, 0);
        const auto view = mappedViews.find(address);
        if (view == mappedViews.end()) return fail(t, 487);
        if (x86b_unmap(address, view->second.length)) return fail(t, 487);
        mappedViews.erase(view);
        return 1;
    }
    if (name == "MapViewOfFile") {
        const auto section = getObject(arg(t, 0), Object::Mapping);
        if (!section) return fail(t, InvalidHandle);
        const auto access = arg(t, 1);
        const bool write = access & 2;
        const bool copy = access == 1;
        if ((access != 0xf001f && (access & ~7U)) || (!access) ||
            (write && section->protection != 4)) return fail(t, 5);
        const uint64_t offset = (uint64_t(arg(t, 2)) << 32) | arg(t, 3);
        const uint64_t length = arg(t, 4) ? arg(t, 4) : section->length - offset;
        if (offset & 0xffff) return fail(t, 1132);
        if (offset >= section->length || !length || length > section->length - offset)
            return fail(t, 87);
        const auto rounded = (length + HostPage - 1) & ~(HostPage - 1);
        const int flags = X86B_PROT_R | (write || copy ? X86B_PROT_W : 0);
        const auto address = mapAligned(rounded, flags);
        if (!address) return fail(t, OutOfMemory);
        // Reserve full host pages in the guest allocator before overlaying the file.
        if (mmap(guest<void>(address), rounded, PROT_READ | (write || copy ? PROT_WRITE : 0),
                 MAP_FIXED | (copy ? MAP_PRIVATE : MAP_SHARED), section->fd, offset) == MAP_FAILED) {
            const auto error = fileError(errno);
            (void)x86b_unmap(address, rounded);
            return fail(t, error);
        }
        mappedViews.emplace(address, MappedView{rounded, section});
        return address;
    }

    const bool opening = name.starts_with("Open");
    const auto label = string(t, api, opening ? 2 : 5);
    if (!label.empty()) {
        if (auto section = namedObjects[label].lock()) {
            if (section->type != Object::Mapping) return fail(t, InvalidHandle);
            if (!opening) lastError(t, 183);
            return addObject(std::move(section));
        }
    }
    if (opening) return fail(t, 2);

    auto section = std::make_shared<Object>(Object::Mapping);
    section->protection = arg(t, 2) & ~0x08000000U;
    if (section->protection != 2 && section->protection != 4 && section->protection != 8)
        return fail(t, InvalidParam);
    section->length = (uint64_t(arg(t, 3)) << 32) | arg(t, 4);
    if (section->length > INT64_MAX) return fail(t, InvalidParam);
    uint64_t current = 0;
    if (arg(t, 0) == Invalid) {
        if (!section->length) return fail(t, InvalidParam);
        char backing[32];
        snprintf(backing, sizeof(backing), "/x86b-%x-%x", getpid(), nextHandle);
        section->fd = shm_open(backing, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (section->fd >= 0) {
            shm_unlink(backing);
            section->length = (section->length + HostPage - 1) & ~(HostPage - 1);
        }
    } else {
        const auto file = getObject(arg(t, 0), Object::File);
        if (!file) return fail(t, InvalidHandle);
        struct stat st{};
        if (fstat(file->fd, &st)) return fail(t, fileError(errno));
        current = st.st_size;
        if (!section->length) section->length = current;
        if (!section->length) return fail(t, 1006);
        if (section->protection == 4 && (fcntl(file->fd, F_GETFL) & O_ACCMODE) != O_RDWR)
            return fail(t, 5);
        section->fd = dup(file->fd);
    }
    if (section->fd < 0) return fail(t, fileError(errno));
    if (section->length > current && ftruncate(section->fd, section->length))
        return fail(t, fileError(errno));
    if (!label.empty()) namedObjects[label] = section;
    lastError(t, 0);
    return addObject(std::move(section));
}

// There is no GDI font table: the guest rasterises with FreeType. Registration
// succeeds so that the engine treats game fonts as loaded.
uint32_t fontResource(x86b_thread *t, const Api &) {
    return arg(t, 0) && !readA(arg(t, 0)).empty();
}

uint32_t debugApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name.starts_with("OutputDebugString")) {
        log(string(t, api, 0));
        return 0;
    }
    if (name == "MessageBoxA" || name == "MessageBoxW") {
        log(string(t, api, 2) + ": " + string(t, api, 1));
        switch (arg(t, 3) & 15) {
        case 1: case 3: case 5: case 6: return 2; // Cancel
        case 2: return 3; // Abort
        case 4: return 7; // No
        default: return 1; // OK
        }
    }
    if (name == "wsprintfA") {
        const auto text = guestFormat(t, 1, true);
        return writeString(arg(t, 0), 1024, text, false, true);
    }
    if (name == "FormatMessageA") {
        const auto flags = arg(t, 0), code = arg(t, 2);
        std::string message;
        if (flags & 0x400) message = readA(arg(t, 1));
        else if (flags & 0x1000) {
            switch (code) {
            case 2: message = "The system cannot find the file specified.\r\n"; break;
            case 5: message = "Access is denied.\r\n"; break;
            case 6: message = "The handle is invalid.\r\n"; break;
            case 87: message = "The parameter is incorrect.\r\n"; break;
            case 126: message = "The specified module could not be found.\r\n"; break;
            default: return fail(t, 317);
            }
        } else return fail(t, NotImplemented);
        const auto buffer = arg(t, 4);
        if (!buffer) return fail(t, InvalidParam);
        if (flags & 0x100) {
            const auto result = heapAlloc(message.size() + 1);
            if (!result) return fail(t, OutOfMemory);
            writeString(result, message.size() + 1, message, false);
            at<x86b_gptr>(buffer, 0) = result;
        } else {
            if (arg(t, 5) <= message.size()) return fail(t, BufferTooSmall);
            writeString(buffer, arg(t, 5), message, false);
        }
        return message.size();
    }
    return 0;
}

void uuidConvert(uint8_t *output, const uint8_t *input) {
    const uint8_t offsets[]{3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (unsigned i = 0; i < 16; ++i) output[i] = input[offsets[i]];
}

uint32_t rpcApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    const auto a = arg(t, 0), b = api.words > 1 ? arg(t, 1) : 0;
    uuid_t uuid{};
    if (name == "UuidCreate") {
        if (!a) return InvalidParam;
        uuid_generate_random(uuid);
        uuidConvert(guest<uint8_t>(a), uuid);
    } else if (name == "UuidFromStringA") {
        if (!b || (a && uuid_parse(readA(a).c_str(), uuid))) return 1705;
        uuidConvert(guest<uint8_t>(b), uuid);
    } else if (name == "UuidToStringA") {
        if (!b) return InvalidParam;
        if (a) uuidConvert(uuid, guest<uint8_t>(a));
        char result[37];
        uuid_unparse_lower(uuid, result);
        const auto output = heapAlloc(sizeof(result));
        if (!output) return 14;
        memcpy(guest<void>(output), result, sizeof(result));
        at<x86b_gptr>(b, 0) = output;
    } else {
        if (!a || !heapFree(at<x86b_gptr>(a, 0))) return InvalidParam;
        at<x86b_gptr>(a, 0) = 0;
    }
    return 0;
}

uint32_t systemApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    const auto a = api.words > 0 ? arg(t, 0) : 0;
    const auto b = api.words > 1 ? arg(t, 1) : 0;
    const auto c = api.words > 2 ? arg(t, 2) : 0;
    if (name == "AllocConsole" || name == "SetConsoleCtrlHandler") return 1;
    if (name == "SwitchToThread") { std::this_thread::yield(); return 1; }
    if (name == "SetErrorMode") return errorMode.exchange(a);
    if (name == "GetSystemDirectoryA" || name == "GetWindowsDirectoryA")
        return writeString(a, b, name == "GetSystemDirectoryA" ? "C:\\Windows\\System32" : "C:\\Windows", false);
    if (name == "GetLogicalDriveStringsA") {
        constexpr char drives[] = "C:\\\0Z:\\\0";
        if (a < sizeof(drives)) return sizeof(drives);
        if (!b) return fail(t, InvalidParam);
        memcpy(guest<void>(b), drives, sizeof(drives));
        return sizeof(drives) - 1;
    }
    if (name == "GetShortPathNameA" || name == "GetLongPathNameA") {
        const auto input = readA(a);
        std::lock_guard lock(loaderLock);
        const auto path = hostPath(input);
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) return fail(t, 2);
        return writeString(b, c, name == "GetShortPathNameA" ? input : windowsPath(path), false);
    }
    if (name == "GetComputerNameA") {
        if (!b) return fail(t, InvalidParam);
        char hostname[256]{};
        if (gethostname(hostname, sizeof(hostname) - 1)) return fail(t, fileError(errno));
        std::string value(hostname);
        value.resize(std::min({value.size(), value.find('.'), size_t(15)}));
        const auto n = writeString(a, at<uint32_t>(b, 0), value, false);
        at<uint32_t>(b, 0) = n;
        return n == value.size() && a ? 1 : fail(t, 111);
    }
    if (name == "GetVersionExA" || name == "GetVersionExW") {
        const bool w = unicode(api);
        const uint32_t base = w ? 276 : 148;
        if (!a) return fail(t, InvalidParam);
        const auto size = at<uint32_t>(a, 0);
        if (size != base && size != base + 8) return fail(t, InvalidParam);
        memset(guest<void>(a), 0, size);
        const uint32_t version[]{size, 6, 1, 7601, 2};
        memcpy(guest<void>(a), version, sizeof(version));
        writeString(a + 20, 128, "Service Pack 1", w);
        if (size > base) {
            at<uint16_t>(a, base) = 1;
            at<uint8_t>(a, base + 6) = 1;
        }
        return 1;
    }
    if (name.starts_with("GetDiskFreeSpace")) {
        std::filesystem::path path;
        {
            std::lock_guard lock(loaderLock);
            path = a ? hostPath(readA(a)) : currentDirectory;
        }
        struct statfs stats{};
        if (statfs(path.c_str(), &stats)) return fail(t, fileError(errno));
        if (name == "GetDiskFreeSpaceExA") {
            if (b) at<uint64_t>(b, 0) = stats.f_bavail * stats.f_bsize;
            if (c) at<uint64_t>(c, 0) = stats.f_blocks * stats.f_bsize;
            if (arg(t, 3)) at<uint64_t>(arg(t, 3), 0) = stats.f_bfree * stats.f_bsize;
        } else {
            const uint32_t data[]{stats.f_bsize / 512, 512, uint32_t(std::min<uint64_t>(stats.f_bavail, UINT32_MAX)),
                                  uint32_t(std::min<uint64_t>(stats.f_blocks, UINT32_MAX))};
            for (unsigned i = 0; i != 4; ++i)
                if (const auto ptr = arg(t, i + 1)) at<uint32_t>(ptr, 0) = data[i];
        }
        return 1;
    }
    if (name == "GetProcessAffinityMask" || name == "SetProcessAffinityMask" ||
        name == "SetPriorityClass" || name == "GetProcessTimes") {
        {
            std::lock_guard lock(objectLock);
            if (a != Invalid && !getObject(a, Object::Process)) return fail(t, InvalidHandle);
        }
        if (name == "GetProcessAffinityMask") {
            if (!b || !c) return fail(t, InvalidParam);
            at<uint32_t>(b, 0) = cpuMask();
            at<uint32_t>(c, 0) = cpuMask();
        } else if (name == "SetProcessAffinityMask") {
            if (!b || (b & ~cpuMask())) return fail(t, InvalidParam);
        } else if (name == "GetProcessTimes") {
            if (!b || !c || !arg(t, 3) || !arg(t, 4)) return fail(t, InvalidParam);
            struct rusage usage{};
            if (getrusage(RUSAGE_SELF, &usage)) return fail(t, fileError(errno));
            timespec now{};
            clock_gettime(CLOCK_REALTIME, &now);
            at<uint64_t>(b, 0) = filetime(now) - uint64_t(elapsed() * 10000000);
            at<uint64_t>(c, 0) = 0;
            at<uint64_t>(arg(t, 3), 0) = usage.ru_stime.tv_sec * 10000000ULL + usage.ru_stime.tv_usec * 10;
            at<uint64_t>(arg(t, 4), 0) = usage.ru_utime.tv_sec * 10000000ULL + usage.ru_utime.tv_usec * 10;
        }
        return 1;
    }
    if (name == "GlobalAlloc") return heapAlloc(b, a & 0x40);
    if (name == "GlobalFree") return !a || heapFree(a) ? 0 : fail(t, InvalidHandle, a);
    if (name == "GlobalLock") return heapSize(a) != size_t(-1) ? a : fail(t, InvalidHandle);
    if (name == "GlobalSize") {
        const auto size = heapSize(a);
        return size == size_t(-1) ? fail(t, InvalidHandle) : size;
    }
    if (name == "GlobalUnlock") return heapSize(a) != size_t(-1) ? 1 : fail(t, InvalidHandle);
    if (name.starts_with("GlobalMemoryStatus")) {
        const bool ex = name.ends_with("Ex");
        if (!a || (ex && at<uint32_t>(a, 0) != 64)) return fail(t, InvalidParam);
        const uint64_t total = sysconf(_SC_PHYS_PAGES) * uint64_t(sysconf(_SC_PAGESIZE));
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        vm_statistics64_data_t vm{};
        const auto host = mach_host_self();
        const bool valid = host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count)
            == KERN_SUCCESS;
        mach_port_deallocate(mach_task_self(), host);
        const uint64_t available = valid ? vm.free_count * uint64_t(sysconf(_SC_PAGESIZE)) : 0;
        constexpr uint64_t addressSpace = 0xfffe0000;
        const uint64_t data[]{total, available, total, available, addressSpace, addressSpace, 0};
        at<uint32_t>(a, 0) = ex ? 64 : 32;
        at<uint32_t>(a, 4) = total && valid ? (total - std::min(available, total)) * 100 / total : 0;
        for (unsigned i = 0; i < (ex ? 7U : 6U); ++i) {
            if (ex) at<uint64_t>(a, 8 + i * 8) = data[i];
            else at<uint32_t>(a, 8 + i * 4) = std::min<uint64_t>(data[i], UINT32_MAX);
        }
        return 1;
    }
    return fail(t, NotImplemented);
}

uint32_t calendarApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    const auto a = arg(t, 0), b = arg(t, 1);
    if (!a) return fail(t, InvalidParam);
    if (name == "GetLocalTime") {
        timespec time{};
        clock_gettime(CLOCK_REALTIME, &time);
        tm result{};
        localtime_r(&time.tv_sec, &result);
        systemtime(a, result, time.tv_nsec / 1000000);
        return 1;
    }
    if (name == "FileTimeToDosDateTime") {
        const auto value = at<uint64_t>(a, 0);
        const time_t seconds = int64_t(value / 10000000) - int64_t(FileTimeEpoch);
        tm utc{};
        if (!b || !arg(t, 2) || !gmtime_r(&seconds, &utc) || utc.tm_year < 80 || utc.tm_year > 207)
            return fail(t, InvalidParam);
        at<uint16_t>(b, 0) = ((utc.tm_year - 80) << 9) | ((utc.tm_mon + 1) << 5) | utc.tm_mday;
        at<uint16_t>(arg(t, 2), 0) = (utc.tm_hour << 11) | (utc.tm_min << 5) | (utc.tm_sec / 2);
        return 1;
    }
    tm utc{};
    auto output = b;
    unsigned millis = 0;
    if (name == "DosDateTimeToFileTime") {
        utc.tm_year = (a >> 9) + 80;
        utc.tm_mon = ((a >> 5) & 15) - 1;
        utc.tm_mday = a & 31;
        utc.tm_hour = b >> 11;
        utc.tm_min = (b >> 5) & 63;
        utc.tm_sec = (b & 31) * 2;
        output = arg(t, 2);
    } else {
        const auto *value = guest<uint16_t>(a);
        utc.tm_year = value[0] - 1900;
        utc.tm_mon = value[1] - 1;
        utc.tm_mday = value[3];
        utc.tm_hour = value[4];
        utc.tm_min = value[5];
        utc.tm_sec = value[6];
        millis = value[7];
    }
    if (!output || utc.tm_year < -299 || utc.tm_mon < 0 || utc.tm_mon > 11 ||
        utc.tm_mday < 1 || utc.tm_mday > 31 || utc.tm_hour > 23 || utc.tm_min > 59 ||
        utc.tm_sec > 59 || millis > 999) return fail(t, InvalidParam);
    const auto day = utc.tm_mday;
    const auto seconds = timegm(&utc);
    if (utc.tm_mday != day) return fail(t, InvalidParam);
    at<uint64_t>(output, 0) = filetime({seconds, long(millis) * 1000000});
    return 1;
}

uint32_t winmmApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "timeGetTime")
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    if (name == "timeBeginPeriod" || name == "timeEndPeriod")
        return arg(t, 0) >= 1 && arg(t, 0) <= 1000 ? 0 : 97;
    return 0;
}

struct RegistryValue {
    uint32_t type;
    std::vector<uint8_t> data;
};
std::map<std::string, std::map<std::string, RegistryValue>> registry;
std::unordered_map<uint32_t, std::string> registryHandles;
uint32_t nextRegistryHandle = 0x70000000;
uint32_t nextCryptProvider = 0x71000000;
std::unordered_set<uint32_t> cryptProviders;

std::string lower(std::string value) {
    for (auto &ch : value) ch = std::tolower(static_cast<unsigned char>(ch));
    return value;
}

std::vector<std::string> registryChildren(const std::string &key) {
    std::vector<std::string> result;
    const auto prefix = key + "\\";
    for (auto it = registry.lower_bound(prefix); it != registry.end() && it->first.starts_with(prefix); ++it) {
        const auto child = it->first.substr(prefix.size());
        if (child.find('\\') == child.npos) result.push_back(child);
    }
    return result;
}

uint32_t registryApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    const auto handle = arg(t, 0);
    std::lock_guard lock(stateLock);
    const bool predefined = handle >= 0x80000000 && handle <= 0x80000005;
    if (name == "RegCloseKey")
        return predefined || registryHandles.erase(handle) ? 0 : InvalidHandle;
    const auto found = registryHandles.find(handle);
    if (!predefined && found == registryHandles.end()) return InvalidHandle;
    auto key = predefined ? std::to_string(handle) : found->second;
    if (name == "RegCreateKeyExA" || name == "RegOpenKeyExA" || name == "RegOpenKeyA" || name == "SHDeleteKeyA") {
        const bool create = name == "RegCreateKeyExA";
        const auto subkey = lower(readA(arg(t, 1)));
        if (!subkey.empty()) key += "\\" + subkey;
        if (name == "SHDeleteKeyA") {
            if (!registry.erase(key)) return 2;
            const auto prefix = key + "\\";
            auto entry = registry.lower_bound(prefix);
            while (entry != registry.end() && entry->first.starts_with(prefix))
                entry = registry.erase(entry);
            return 0;
        }
        const auto output = arg(t, create ? 7 : api.words - 1);
        if (!output) return InvalidParam;
        at<uint32_t>(output, 0) = 0;
        bool existed = predefined && subkey.empty();
        existed |= registry.contains(key);
        if (!create && !existed) return 2;
        for (size_t pos = key.find('\\'); pos != key.npos; pos = key.find('\\', pos + 1))
            registry.try_emplace(key.substr(0, pos));
        registry.try_emplace(key);
        const auto result = nextRegistryHandle++;
        registryHandles.emplace(result, key);
        at<uint32_t>(output, 0) = result;
        if (create && arg(t, 8)) at<uint32_t>(arg(t, 8), 0) = existed ? 2 : 1;
        return 0;
    }
    if (!predefined && !registry.contains(key)) return 1018;
    auto &values = registry[key];
    if (name == "RegSetValueExA") {
        const auto bytes = arg(t, 5);
        const auto *data = guest<uint8_t>(arg(t, 4));
        if (arg(t, 2) || (bytes && !data)) return InvalidParam;
        RegistryValue value{arg(t, 3), {}};
        if (bytes) value.data.assign(data, data + bytes);
        values.insert_or_assign(lower(readA(arg(t, 1))), std::move(value));
    } else if (name == "RegQueryValueExA") {
        if (arg(t, 2)) return InvalidParam;
        const auto match = values.find(lower(readA(arg(t, 1))));
        if (match == values.end()) return 2;
        const auto type = arg(t, 3), output = arg(t, 4), size = arg(t, 5);
        if (type) at<uint32_t>(type, 0) = match->second.type;
        if (!size) return output ? InvalidParam : 0;
        const auto available = at<uint32_t>(size, 0);
        const auto bytes = match->second.data.size();
        at<uint32_t>(size, 0) = bytes;
        if (output && available < bytes) return 234;
        if (output && bytes) memcpy(guest<void>(output), match->second.data.data(), bytes);
    } else if (name == "RegEnumKeyExA") {
        const auto children = registryChildren(key);
        const auto index = arg(t, 1), output = arg(t, 2), size = arg(t, 3);
        if (!output || !size || arg(t, 4)) return InvalidParam;
        if (index >= children.size()) return 259;
        const auto &child = children[index];
        if (at<uint32_t>(size, 0) <= child.size()) return 234;
        at<uint32_t>(size, 0) = writeString(output, at<uint32_t>(size, 0), child, false);
        if (arg(t, 5) && arg(t, 6) && at<uint32_t>(arg(t, 6), 0)) at<char>(arg(t, 5), 0) = 0;
        if (arg(t, 6)) at<uint32_t>(arg(t, 6), 0) = 0;
        if (arg(t, 7)) at<uint64_t>(arg(t, 7), 0) = 0;
    } else {
        const auto children = registryChildren(key);
        size_t longestChild = 0, longestValue = 0, largestValue = 0;
        for (const auto &child : children) longestChild = std::max(longestChild, child.size());
        for (const auto &[label, value] : values) {
            longestValue = std::max(longestValue, label.size());
            largestValue = std::max(largestValue, value.data.size());
        }
        if (arg(t, 3) || (arg(t, 1) && !arg(t, 2))) return InvalidParam;
        if (arg(t, 1) && at<uint32_t>(arg(t, 2), 0)) at<char>(arg(t, 1), 0) = 0;
        if (arg(t, 2)) at<uint32_t>(arg(t, 2), 0) = 0;
        const uint32_t outputs[]{uint32_t(children.size()), uint32_t(longestChild), 0, uint32_t(values.size()),
                                 uint32_t(longestValue), uint32_t(largestValue), 0};
        for (unsigned i = 0; i < std::size(outputs); ++i)
            if (const auto output = arg(t, i + 4)) at<uint32_t>(output, 0) = outputs[i];
        if (arg(t, 11)) at<uint64_t>(arg(t, 11), 0) = 0;
    }
    return 0;
}

uint32_t securityApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    const auto a = arg(t, 0), b = arg(t, 1);
    if (name == "GetUserNameA") {
        if (!b) return fail(t, InvalidParam);
        const auto *user = getpwuid(getuid());
        const std::string_view value = user ? user->pw_name : "Player";
        const auto n = writeString(a, at<uint32_t>(b, 0), value, false);
        at<uint32_t>(b, 0) = value.size() + 1;
        return a && n == value.size() ? 1 : fail(t, BufferTooSmall);
    }
    if (name == "CryptAcquireContextA") {
        if (!a) return fail(t, InvalidParam);
        at<uint32_t>(a, 0) = 0;
        if (arg(t, 3) != 1 && arg(t, 3) != 24) return fail(t, 0x80090014);
        if ((arg(t, 4) & 0xf0000000U) != 0xf0000000U && b) return fail(t, 0x80090016);
        std::lock_guard lock(stateLock);
        const auto provider = nextCryptProvider++;
        cryptProviders.insert(provider);
        at<uint32_t>(a, 0) = provider;
        return 1;
    }
    {
        std::lock_guard lock(stateLock);
        if (!cryptProviders.contains(a)) return fail(t, 0x80090001);
        if (name == "CryptReleaseContext") {
            if (b) return fail(t, InvalidParam);
            cryptProviders.erase(a);
            return 1;
        }
    }
    const auto buffer = arg(t, 2);
    if (b && !buffer) return fail(t, InvalidParam);
    if (b) arc4random_buf(guest<void>(buffer), b);
    return 1;
}

#include "win32_crt.inl"

bool clipboardOpen;
std::thread::id clipboardOwner;
std::map<uint32_t, x86b_gptr> clipboard;
std::map<std::string, uint32_t> windowMessages;
std::array<int32_t, 2> cursorPosition;
thread_local x86b_gptr currentCursor;
thread_local bool quitPosted;
thread_local uint32_t quitCode;
thread_local unsigned comCount, comMode, oleCount;

uint32_t headlessUi(x86b_thread *t, const Api &api) {
    const auto name = std::string_view(api.name);
    const auto a = api.words > 0 ? arg(t, 0) : 0;
    const auto b = api.words > 1 ? arg(t, 1) : 0;
    if (name == "EnumWindows" || name == "ReleaseCapture") return 1;
    if (name == "GetKeyState") return 0;
    if (name == "GetKeyboardLayout") return 0x04090409;
    if (name == "LoadCursorA") {
        // The system cursor resource IDs are stable within the virtual desktop.
        return !a && b >= 32512 && b < 32768 ? b : fail(t, 1814);
    }
    if (name == "SetCursor") return std::exchange(currentCursor, a);
    if (name == "GetSystemMetrics") {
        switch (a) {
        case 2: case 3: return 17; // Scrollbars
        case 4: return 23; // Caption
        case 5: case 6: return 1; // Border
        case 11: case 12: case 13: case 14: return 32; // Icons / cursors
        case 19: return 1; // Mouse present
        case 43: return 3; // Mouse buttons
        case 75: return 1; // Wheel present
        default: return 0;
        }
    }
    if (name == "PostQuitMessage") {
        quitPosted = true;
        quitCode = a;
        return 0;
    }
    if (name == "PeekMessageA" || name == "GetMessageA") {
        if (!a) return fail(t, InvalidParam, name == "GetMessageA" ? Invalid : 0);
        if (b && b != Invalid) return fail(t, 1400, name == "GetMessageA" ? Invalid : 0);
        if (!quitPosted) return name == "GetMessageA" ? fail(t, NotImplemented, Invalid) : 0;
        memset(guest<void>(a), 0, 28);
        at<uint32_t>(a, 4) = 0x0012; // WM_QUIT
        at<uint32_t>(a, 8) = quitCode;
        if (name == "PeekMessageA") {
            if (arg(t, 4) & 1) quitPosted = false;
            return 1;
        }
        quitPosted = false;
        return 0;
    }
    std::lock_guard lock(stateLock);
    if (name == "GetCursorPos") {
        if (!a) return fail(t, InvalidParam);
        memcpy(guest<void>(a), cursorPosition.data(), sizeof(cursorPosition));
        return 1;
    }
    if (name == "SetCursorPos") {
        cursorPosition = {int32_t(a), int32_t(b)};
        return 1;
    }
    if (name == "RegisterWindowMessageA") {
        const auto label = readA(a);
        if (label.empty()) return fail(t, InvalidParam);
        if (windowMessages.size() >= 0x4000) return fail(t, OutOfMemory);
        return windowMessages.try_emplace(label, 0xc000 + windowMessages.size()).first->second;
    }
    if (name == "OpenClipboard") {
        if (clipboardOpen) return fail(t, 5);
        clipboardOpen = true;
        clipboardOwner = std::this_thread::get_id();
        return 1;
    }
    if (!clipboardOpen || clipboardOwner != std::this_thread::get_id()) return fail(t, 1418);
    if (name == "CloseClipboard") {
        clipboardOpen = false;
        return 1;
    }
    if (name == "EmptyClipboard") {
        for (auto [format, data] : clipboard) heapFree(data);
        clipboard.clear();
        return 1;
    }
    const auto found = clipboard.find(a);
    if (name == "GetClipboardData") return found == clipboard.end() ? 0 : found->second;
    if (!b || heapSize(b) == size_t(-1)) return fail(t, InvalidHandle);
    if (found != clipboard.end() && found->second != b) heapFree(found->second);
    clipboard.insert_or_assign(a, b);
    return b;
}

uint32_t comApi(x86b_thread *t, const Api &api) {
    const auto name = std::string_view(api.name);
    if (name == "CoUninitialize") { if (comCount) --comCount; return 0; }
    if (name == "OleUninitialize") {
        if (oleCount) { --oleCount; --comCount; }
        return 0;
    }
    const auto a = arg(t, 0);
    if (name == "CoInitialize" || name == "OleInitialize" || name == "CoInitializeEx") {
        const auto mode = name == "CoInitializeEx" ? arg(t, 1) : 2;
        if (a || (mode & ~0xeU)) return 0x80070057;
        if (comCount && (comMode & 2) != (mode & 2)) return 0x80010106;
        comMode = mode;
        if (name == "OleInitialize") ++oleCount;
        return comCount++ ? 1 : 0;
    }
    if (name == "CoCreateInstance") {
        const auto output = arg(t, 4);
        if (!output) return 0x80004003;
        at<x86b_gptr>(output, 0) = 0;
        return comCount ? 0x80040154 : 0x800401f0;
    }
    if (name == "CoTaskMemFree") { heapFree(a); return 0; }
    if (name == "CLSIDFromString") {
        const auto output = arg(t, 1);
        if (!output) return 0x80070057;
        memset(guest<void>(output), 0, 16);
        if (!a) return 0;
        auto text = readW(a);
        if (text.size() == 38 && text.front() == '{' && text.back() == '}') text = text.substr(1, 36);
        uuid_t id{};
        if (uuid_parse(text.c_str(), id)) return 0x800401f3;
        uuidConvert(guest<uint8_t>(output), id);
        return 0;
    }
    if (name == "VariantClear" || name == "PropVariantClear") {
        if (!a) return 0x80070057;
        const auto type = at<uint16_t>(a, 0);
        const auto pointer = at<x86b_gptr>(a, 8);
        if (type == 30 || type == 31) {
            heapFree(pointer);
        } else if (type == 8 && pointer) {
            if (!heapFree(pointer - 4)) return 0x80004001;
        } else if ((type & 0xe000) && !(type & 0x4000)) {
            return 0x80004001;
        } else if ((type == 9 || type == 13) && pointer) {
            const auto table = at<x86b_gptr>(pointer, 0);
            call(at<x86b_gptr>(table, 8), X86B_STDCALL, X86B_RET_U32, {pointer});
        }
        memset(guest<void>(a), 0, 16);
        return 0;
    }
    // STGMEDIUM ownership is either delegated or specific to its TYMED.
    if (!a) return 0;
    auto release = at<x86b_gptr>(a, 8);
    const auto medium = at<x86b_gptr>(a, 4);
    const auto type = at<uint32_t>(a, 0);
    if (!release && (type == 4 || type == 8)) release = medium;
    if (release) {
        const auto table = at<x86b_gptr>(release, 0);
        call(at<x86b_gptr>(table, 8), X86B_STDCALL, X86B_RET_U32, {release});
    } else if (type == 1 || type == 2) {
        heapFree(medium);
    }
    memset(guest<void>(a), 0, 12);
    return 0;
}

uint32_t shellFolders(x86b_thread *t, const Api &) {
    const auto output = arg(t, 1);
    const auto folder = arg(t, 2);
    if (!output) return fail(t, InvalidParam);
    at<char>(output, 0) = 0;
    const auto *user = getpwuid(getuid());
    if (!user) return fail(t, 3);
    std::filesystem::path path(user->pw_dir);
    switch (folder) {
    case 0: case 0x10: path /= "Desktop"; break;
    case 5: path /= "Documents"; break;
    case 0x1a: case 0x1c: path /= "Library/Application Support"; break;
    case 0x23: path = "/Library/Application Support"; break;
    default: return fail(t, 3);
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(path, ec)) return fail(t, 3);
    const auto result = writeString(output, 260, windowsPath(path), false);
    return result < 260 ? 1 : fail(t, BufferTooSmall);
}

uint32_t simpleApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "CloseHandle") return closeHandle(arg(t, 0)) ? 1 : fail(t, InvalidHandle);
    if (name == "DisableThreadLibraryCalls") {
        std::lock_guard lock(loaderLock);
        auto *module = find(arg(t, 0));
        if (!module || module->tlsIndex != Invalid) return fail(t, InvalidParam);
        module->disableThreadCalls = true;
        return 1;
    }
    if (name == "GetCurrentPackageId") {
        if (!arg(t, 0)) return InvalidParam;
        at<uint32_t>(arg(t, 0), 0) = 0;
        return 15700; // APPMODEL_ERROR_NO_PACKAGE
    }
    if (name == "AppPolicyGetProcessTerminationMethod") {
        if (!arg(t, 1)) return InvalidParam;
        at<uint32_t>(arg(t, 1), 0) = 0; // AppPolicyProcessTerminationMethod_ExitProcess
        return 0;
    }
    if (name == "FlushProcessWriteBuffers") {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return 0;
    }
    if (name == "LocalFree") return heapFree(arg(t, 0)) ? 0 : arg(t, 0);
    if (name == "EncodePointer" || name == "DecodePointer") return arg(t, 0) ^ 0xba12e719;
    if (name == "UnhandledExceptionFilter") {
        x86b_gptr filter;
        { std::lock_guard lock(stateLock); filter = exceptionFilter; }
        return filter ? call(filter, X86B_STDCALL, X86B_RET_U32, {arg(t, 0)}).u32 : 0;
    }
    if (name == "ExitProcess") exitProcess(arg(t, 0));
    if (name == "TerminateProcess") {
        // Only the emulated process exists, under its pseudo handle.
        if (arg(t, 0) != Invalid) return fail(t, InvalidHandle);
        exitProcess(arg(t, 1));
    }
    return 0;
}
} // namespace

namespace {
void heapNew(x86b_gptr pointer, size_t size, size_t bytes, bool clear) {
    if (auto &debug = heapDebug(); debug.enabled) {
        // Report allocations placed over a tracked freed block.
        for (auto it = debug.history.lower_bound(pointer); it != debug.history.begin();) {
            --it;
            if (it->first + it->second.size <= pointer) break;
            log("heap debug: freed " + std::to_string(it->second.requested) + "-byte block reused by a " +
                std::to_string(bytes) + "-byte allocation");
            it = debug.history.erase(it);
        }
        for (auto it = debug.history.lower_bound(pointer); it != debug.history.end() && it->first < pointer + size;) {
            log("heap debug: freed " + std::to_string(it->second.requested) + "-byte block reused by a " +
                std::to_string(bytes) + "-byte allocation");
            it = debug.history.erase(it);
        }
        if (debug.stacks) debug.allocations[pointer] = HeapDebug::capture();
        if (debug.fill && !clear) memset(guest<void>(pointer), 0xcd, size);
    }
    if (clear) memset(guest<void>(pointer), 0, size);
}
} // namespace

x86b_gptr heapAlloc(size_t bytes, bool clear) {
    if (bytes > 0xfffe0000) return 0;
    // X86BP_HEAP_CLEAR=1: every block starts zeroed (diagnoses reads of uninitialized memory).
    static const bool clearAll = [] { const char *v = getenv("X86BP_HEAP_CLEAR"); return v && *v == '1'; }();
    clear = clear || clearAll;
    auto size = (bytes + BlockSlack + 15) & ~size_t(15);
    std::lock_guard lock(heapLock);
    if (size <= SmallBlockLimit) {
        size = smallClass(size);
        if (auto &bin = smallBins[smallIndex(size)]; !bin.empty()) {
            const auto pointer = bin.front();
            bin.pop_front();
            heapBlocks.emplace(pointer, HeapBlock{bytes, size});
            heapNew(pointer, size, bytes, clear);
            return pointer;
        }
    }
    auto it = freeBlocksBySize.lower_bound({size, 0});
    size_t capacity;
    x86b_gptr pointer;
    if (it == freeBlocksBySize.end()) {
        capacity = std::max<size_t>(1 << 20, (size + HostPage - 1) & ~(HostPage - 1));
        pointer = x86b_map(0, capacity, X86B_PROT_R | X86B_PROT_W);
        if (!pointer) return 0;
        heapRegions.emplace(pointer, capacity);
    } else {
        const auto [blockSize, blockAddress] = *it;
        capacity = blockSize;
        pointer = blockAddress;
        freeBlocksBySize.erase(it);
        freeBlocks.erase(pointer);
    }
    if (const auto remaining = capacity - size) {
        freeBlocks.emplace(pointer + size, remaining);
        freeBlocksBySize.emplace(remaining, pointer + size);
    }
    heapBlocks.emplace(pointer, HeapBlock{bytes, size});
    heapNew(pointer, size, bytes, clear);
    return pointer;
}

namespace {
// Returns a block's range to the free lists: a small block to its size class,
// a large one to the address-ordered list, merged with its neighbours.
void heapRelease(x86b_gptr pointer, size_t size) {
    if (size <= SmallBlockLimit) {
        smallBins[smallIndex(size)].push_back(pointer);
        return;
    }
    auto next = freeBlocks.lower_bound(pointer);
    if (next != freeBlocks.end() && uint64_t(pointer) + size == next->first) {
        freeBlocksBySize.erase({next->second, next->first});
        size += next->second;
        next = freeBlocks.erase(next);
    }
    if (next != freeBlocks.begin()) {
        const auto previous = std::prev(next);
        if (uint64_t(previous->first) + previous->second == pointer) {
            freeBlocksBySize.erase({previous->second, previous->first});
            previous->second += size;
            freeBlocksBySize.emplace(previous->second, previous->first);
            return;
        }
    }
    freeBlocks.emplace(pointer, size);
    freeBlocksBySize.emplace(size, pointer);
}

std::string describeStack(const HeapDebug::Stack &stack) {
    std::string text = " (thread " + std::to_string(stack.thread) + ")";
    for (unsigned i = 0; i < stack.count; ++i) text += "\n      " + describeAddress(stack.pc[i]);
    return text;
}
} // namespace

bool heapFree(x86b_gptr pointer) {
    if (!pointer) return true;
    std::lock_guard lock(heapLock);
    const auto allocation = heapBlocks.find(pointer);
    if (allocation == heapBlocks.end()) return false;
    const size_t size = allocation->second.capacity;
    auto &debug = heapDebug();
    if (debug.enabled) {
        HeapDebug::Freed freed{pointer, size, allocation->second.requested, {}, {}};
        if (debug.stacks) freed.freed = HeapDebug::capture();
        if (const auto found = debug.allocations.find(pointer); found != debug.allocations.end()) {
            freed.allocated = found->second;
            debug.allocations.erase(found);
        }
        heapBlocks.erase(allocation);
        if (debug.poison) memset(guest<void>(pointer), 0xdd, size);
        if (debug.track && freed.requested == debug.track) debug.history[pointer] = freed;
        debug.quarantine.push_back(freed);
        debug.held += size;
        while (debug.held > debug.limit) {
            const auto &oldest = debug.quarantine.front();
            debug.held -= oldest.size;
            heapRelease(oldest.pointer, oldest.size);
            debug.quarantine.pop_front();
        }
        return true;
    }
    heapBlocks.erase(allocation);
    heapRelease(pointer, size);
    return true;
}

std::string heapDescribe(x86b_gptr address) {
    auto &debug = heapDebug();
    if (!debug.enabled) return {};
    // Heap calls never wait on the faulting thread, so this lock is safe to take.
    std::lock_guard lock(heapLock);
    char text[160];
    std::string result;
    for (const auto &[pointer, block] : heapBlocks) {
        if (address < pointer || address >= pointer + block.capacity) continue;
        snprintf(text, sizeof(text), "live heap block 0x%08x+0x%x (%zu bytes), allocated at:", pointer,
                 address - pointer, block.requested);
        const auto found = debug.allocations.find(pointer);
        result = text + (found == debug.allocations.end() ? std::string() : describeStack(found->second));
        break;
    }
    for (auto it = debug.quarantine.rbegin(); result.empty() && it != debug.quarantine.rend(); ++it) {
        if (address < it->pointer || address >= it->pointer + it->size) continue;
        snprintf(text, sizeof(text), "FREED heap block 0x%08x+0x%x (%zu bytes), allocated at:", it->pointer,
                 address - it->pointer, it->requested);
        result = text + describeStack(it->allocated) + "\n    freed at:" + describeStack(it->freed);
    }
    if (auto it = debug.history.upper_bound(address); it != debug.history.begin()) {
        --it;
        if (address < it->first + it->second.size) {
            snprintf(text, sizeof(text), "%stracked block 0x%08x+0x%x (%zu bytes) was allocated at:",
                     result.empty() ? "" : "\n    earlier, ", it->first, address - it->first, it->second.requested);
            result += text + describeStack(it->second.allocated) + "\n    freed at:" + describeStack(it->second.freed);
        }
    }
    return result;
}

size_t heapSize(x86b_gptr pointer) {
    std::lock_guard lock(heapLock);
    const auto it = heapBlocks.find(pointer);
    return it == heapBlocks.end() ? Invalid : it->second.requested;
}

x86b_gptr heapRealloc(x86b_gptr pointer, size_t size, bool clear, bool inPlace) {
    std::lock_guard lock(heapLock);
    if (!pointer) return heapAlloc(size, clear);
    auto it = heapBlocks.find(pointer);
    if (it == heapBlocks.end()) return 0;
    auto &block = it->second;
    const auto old = block.requested;
    if (size + BlockSlack <= block.capacity) {
        if (clear && size > old) memset(guest<void>(pointer + old), 0, size - old);
        block.requested = size;
        return pointer;
    }
    if (inPlace) return 0;
    const auto result = heapAlloc(size, clear);
    if (!result) return 0;
    memcpy(guest<void>(result), guest<void>(pointer), old);
    heapFree(pointer);
    return result;
}

uint32_t createEvent(bool manual, bool signaled) {
    auto event = std::make_shared<Object>(Object::Event);
    event->manual = manual;
    event->ready = signaled;
    std::lock_guard lock(objectLock);
    return addObject(std::move(event));
}

bool setEvent(uint32_t handle, bool signaled) {
    std::lock_guard lock(objectLock);
    auto event = getObject(handle, Object::Event);
    if (!event) return false;
    event->ready = signaled;
    if (signaled) objectChanged.notify_all();
    return true;
}

namespace {
uint32_t waitLocked(std::unique_lock<std::mutex> &lock, const uint32_t *handles, size_t count,
                    bool all, uint32_t timeout) {
    if (!handles || !count || count > 64) return Invalid;
    std::vector<std::shared_ptr<Object>> wait;
    for (size_t i = 0; i < count; ++i) {
        const auto found = objects.find(handles[i]);
        if (found == objects.end() || found->second->type == Object::File ||
            found->second->type == Object::Socket || found->second->type == Object::Search ||
            found->second->type == Object::Mapping ||
            (all && std::find(wait.begin(), wait.end(), found->second) != wait.end()))
            return Invalid;
        wait.push_back(found->second);
    }
    const auto tid = std::this_thread::get_id();
    const auto ready = [tid](const auto &object) {
        if (object->type == Object::Semaphore) return object->count != 0;
        if (object->type == Object::Mutex) return !object->count || object->owner == tid;
        return object->ready;
    };
    const auto consume = [tid](auto &object) {
        if (object->type == Object::Semaphore) --object->count;
        if (object->type == Object::Event && !object->manual) object->ready = false;
        if (object->type != Object::Mutex) return false;
        const auto abandoned = object->abandoned;
        object->abandoned = false;
        object->owner = tid;
        ++object->count;
        return abandoned;
    };
    const auto end = Clock::now() + std::chrono::milliseconds(timeout);
    for (;;) {
        if (all && std::all_of(wait.begin(), wait.end(), ready)) {
            uint32_t result = 0;
            for (size_t i = 0; i < wait.size(); ++i)
                if (consume(wait[i]) && !result) result = 0x80 + i;
            return result;
        }
        if (!all) {
            const auto it = std::find_if(wait.begin(), wait.end(), ready);
            if (it != wait.end()) return it - wait.begin() + (consume(*it) ? 0x80 : 0);
        }
        if (timeout == Invalid) objectChanged.wait(lock);
        else if (Clock::now() >= end) return WaitTimeout;
        else objectChanged.wait_until(lock, end);
    }
}
} // namespace

uint32_t waitObjects(const uint32_t *handles, size_t count, bool all, uint32_t timeout) {
    std::unique_lock lock(objectLock);
    return waitLocked(lock, handles, count, all, timeout);
}

bool closeHandle(uint32_t handle) {
    std::lock_guard lock(objectLock);
    return objects.erase(handle) != 0;
}

void abandonThreadMutexes() {
    std::lock_guard lock(objectLock);
    const auto owner = std::this_thread::get_id();
    for (const auto &[handle, object] : objects) {
        if (object->type != Object::Mutex || object->owner != owner) continue;
        object->owner = {};
        object->count = 0;
        object->abandoned = true;
    }
    objectChanged.notify_all();
}

bool installThreadShim() {
    if (!installFastPaths()) return false;
    threadEntry = allocate(4096);
    const auto capture = x86b_make_host_stub(registerThreadStart, nullptr, "PE thread entry");
    if (!threadEntry || !capture) return false;
    {
        std::lock_guard lock(stateLock);
        environment["SYSTEMROOT"] = environment["WINDIR"] = "C:\\Windows";
        std::error_code error;
        const auto temporary = std::filesystem::temp_directory_path(error);
        if (!error) environment["TEMP"] = environment["TMP"] = windowsPath(temporary);
    }
    // push esp; mov eax, capture; call eax; add esp,4;
    // push [esp+8]; call [esp+8]; ret 8
    uint8_t code[]{0x54, 0xb8, 0, 0, 0, 0, 0xff, 0xd0, 0x83, 0xc4, 0x04,
                   0xff, 0x74, 0x24, 0x08, 0xff, 0x54, 0x24, 0x08, 0xc2, 0x08, 0x00};
    memcpy(code + 2, &capture, sizeof(capture));
    memcpy(guest<void>(threadEntry), code, sizeof(code));
    threadReturn = threadEntry + sizeof(code) - 3;
    return x86b_protect(threadEntry, 4096, X86B_PROT_R | X86B_PROT_X) == 0;
}

uint32_t createGuestThread(x86b_gptr fn, uint32_t parameter, uint32_t flags, x86b_gptr tid) {
    if (!fn) return 0;
    auto worker = std::make_shared<Object>(Object::Thread);
    worker->suspendCount = flags & 4 ? 1 : 0;
    struct Startup {
        bool done = false;
        bool started = false;
        uint64_t id = 0;
    };
    auto startup = std::make_shared<Startup>();
    try {
        // The join thread publishes completion after guest thread detach and stack cleanup.
        std::thread([=] {
            uint32_t status = StillActive;
            try {
                std::thread thread([&] {
                    {
                        std::unique_lock lock(objectLock);
                        uint64_t self = 0;
                        pthread_threadid_np(nullptr, &self);
                        worker->threadId = self;
                        threadHandles[self] = worker;
                        objectChanged.wait(lock, [&] { return !worker->suspendCount; });
                        worker->started = true;
                    }
                    status = call(threadEntry, X86B_STDCALL, X86B_RET_U32, {fn, parameter}).u32;
                });
                uint64_t id = 0;
                pthread_threadid_np(thread.native_handle(), &id);
                {
                    std::lock_guard lock(objectLock);
                    *startup = {true, true, id};
                    worker->threadId = id;
                    threadHandles[worker->threadId] = worker;
                    objectChanged.notify_all();
                }
                thread.join();
            } catch (const std::system_error &) {
                std::lock_guard lock(objectLock);
                startup->done = true;
                objectChanged.notify_all();
                return;
            }
            std::lock_guard lock(objectLock);
            threadHandles.erase(worker->threadId);
            worker->status = status;
            worker->ready = true;
            objectChanged.notify_all();
        }).detach();
    } catch (const std::system_error &) {
        return 0;
    }
    std::unique_lock lock(objectLock);
    objectChanged.wait(lock, [&] { return startup->done; });
    if (!startup->started) return 0;
    if (tid) at<uint32_t>(tid, 0) = startup->id;
    return addObject(std::move(worker));
}

x86b_gptr getUnhandledFilter() {
    std::lock_guard lock(stateLock);
    return exceptionFilter;
}

double elapsed() { return std::chrono::duration<double>(Clock::now() - start).count(); }

std::string guestFormat(x86b_thread *t, unsigned index, bool windowsPrintf) {
    const auto format = readA(arg(t, index++));
    return guestFormatArgs(format, [&] { return arg(t, index++); }, windowsPrintf);
}

void clearShim() {
    {
        std::lock_guard lock(objectLock);
        for (const auto &[base, view] : mappedViews) x86b_unmap(base, view.length);
        mappedViews.clear();
        threadHandles.clear();
        objects.clear(); namedObjects.clear(); srw.clear(); condition.clear(); stdHandles.fill(0);
    }
    {
        std::lock_guard lock(vmLock);
        for (const auto &[base, range] : virtualRegions) x86b_unmap(base, range.pages.size() * 4096);
        virtualRegions.clear();
    }
    {
        std::lock_guard lock(heapLock);
        for (const auto &[base, bytes] : heapRegions) x86b_unmap(base, bytes);
        heapRegions.clear(); heapBlocks.clear(); freeBlocks.clear(); freeBlocksBySize.clear();
        for (auto &bin : smallBins) bin.clear();
    }
    std::lock_guard lock(stateLock);
    commandA = commandW = exceptionFilter = 0;
    environment.clear(); environmentBlocks.clear();
    registry.clear(); registryHandles.clear();
    cryptProviders.clear();
    for (const auto &[address, file] : crtStreams)
        if (file.descriptor > 2) fclose(file.stream);
    crtStreams.clear();
    crtDescriptors.clear();
    crtIob = crtMbCurMax = 0;
    errorMode = 0;
    socketUsers = 0;
    socketError = 0;
    clipboard.clear();
    clipboardOpen = false;
    windowMessages.clear();
    cursorPosition = {};
    currentCursor = 0;
    quitPosted = false;
    comCount = oleCount = 0;
}

} // namespace pe

namespace pe {
namespace {

uint32_t socketFailure(uint32_t error) {
    socketError = error;
    return Invalid;
}
uint32_t socketErrno() {
    switch (errno) {
    case EWOULDBLOCK: return socketFailure(10035);
    case EINTR: return socketFailure(10004);
    case EACCES: return socketFailure(10013);
    case EINVAL: return socketFailure(10022);
    case EBADF: case ENOTSOCK: return socketFailure(10038);
    case EADDRINUSE: return socketFailure(10048);
    case EADDRNOTAVAIL: return socketFailure(10049);
    case ECONNRESET: return socketFailure(10054);
    case ENOTCONN: return socketFailure(10057);
    case ETIMEDOUT: return socketFailure(10060);
    case ECONNREFUSED: return socketFailure(10061);
    default: return socketFailure(10022);
    }
}

uint32_t addSocket(int fd) {
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
    auto object = std::make_shared<Object>(Object::Socket);
    object->fd = fd;
    std::lock_guard lock(objectLock);
    return addObject(std::move(object));
}

bool hostSocketAddress(sockaddr_storage &storage, socklen_t &size, x86b_gptr guestAddress, uint32_t length) {
    if (!guestAddress || length < 2) return false;
    const auto family = at<uint16_t>(guestAddress, 0);
    size = family == 2 ? sizeof(sockaddr_in) : family == 23 ? sizeof(sockaddr_in6) : 0;
    if (!size || length < size) return false;
    memcpy(reinterpret_cast<char *>(&storage) + 2, guest<char>(guestAddress) + 2, size - 2);
    storage.ss_len = size;
    storage.ss_family = family == 2 ? AF_INET : AF_INET6;
    return true;
}

bool guestSocketAddress(x86b_gptr output, x86b_gptr length, const sockaddr_storage &storage, socklen_t size) {
    if (!output) return true;
    if (!length || at<uint32_t>(length, 0) < size ||
        (storage.ss_family != AF_INET && storage.ss_family != AF_INET6)) return false;
    at<uint16_t>(output, 0) = storage.ss_family == AF_INET ? 2 : 23;
    memcpy(guest<char>(output) + 2, reinterpret_cast<const char *>(&storage) + 2, size - 2);
    if (length) at<uint32_t>(length, 0) = size;
    return true;
}

uint32_t socketSelect(x86b_thread *t) {
    std::array<std::vector<uint32_t>, 3> sets;
    std::map<uint32_t, std::shared_ptr<Object>> retained;
    constexpr short events[]{POLLIN, POLLOUT, POLLPRI};
    std::map<uint32_t, short> wanted;
    {
        std::lock_guard lock(objectLock);
        for (unsigned i = 0; i < 3; ++i) {
            const auto *set = guest<uint32_t>(arg(t, i + 1));
            if (!set) continue;
            if (set[0] > 64) return socketFailure(10022);
            sets[i].assign(set + 1, set + 1 + set[0]);
            for (auto handle : sets[i]) {
                auto socket = getObject(handle, Object::Socket);
                if (!socket) return socketFailure(10038);
                retained.try_emplace(handle, std::move(socket));
                wanted[handle] |= events[i];
            }
        }
    }
    if (wanted.empty()) return socketFailure(10022);
    std::vector<pollfd> list;
    std::map<uint32_t, size_t> indices;
    for (auto [handle, flags] : wanted) {
        indices[handle] = list.size();
        list.push_back({retained.at(handle)->fd, flags, 0});
    }
    int timeout = -1;
    if (auto pair = guest<int32_t>(arg(t, 4))) {
        if (pair[0] < 0 || pair[1] < 0) return socketFailure(10022);
        timeout = std::min<int64_t>(INT32_MAX, int64_t(pair[0]) * 1000 + (int64_t(pair[1]) + 999) / 1000);
    }
    if (poll(list.data(), list.size(), timeout) < 0) return socketErrno();
    uint32_t result = 0;
    for (unsigned i = 0; i < 3; ++i) {
        auto *set = guest<uint32_t>(arg(t, i + 1));
        if (!set) continue;
        set[0] = 0;
        for (auto handle : sets[i]) {
            const auto flags = list[indices.at(handle)].revents;
            if (flags & (events[i] | (i == 0 ? POLLHUP | POLLERR : 0)))
                set[++set[0]] = handle;
        }
        result += set[0];
    }
    return result;
}

uint32_t socketLookup(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "freeaddrinfo") {
        heapFree(arg(t, 0));
        return 0;
    }
    if (name == "getaddrinfo") {
        const auto out = arg(t, 3);
        if (!out) return 10014;
        at<uint32_t>(out, 0) = 0;
        addrinfo hints{};
        if (const auto input = arg(t, 2)) {
            const auto flags = at<uint32_t>(input, 0);
            if (flags & ~0x40fU) return 10022;
            if (flags & 1) hints.ai_flags |= AI_PASSIVE;
            if (flags & 2) hints.ai_flags |= AI_CANONNAME;
            if (flags & 4) hints.ai_flags |= AI_NUMERICHOST;
            if (flags & 8) hints.ai_flags |= AI_NUMERICSERV;
            if (flags & 0x400) hints.ai_flags |= AI_ADDRCONFIG;
            const auto family = at<uint32_t>(input, 4);
            if (family && family != 2 && family != 23) return 10047;
            hints.ai_family = family == 23 ? AF_INET6 : family;
            hints.ai_socktype = at<uint32_t>(input, 8);
            hints.ai_protocol = at<uint32_t>(input, 12);
        }
        addrinfo *results = nullptr;
        const auto rc = getaddrinfo(guest<char>(arg(t, 0)), guest<char>(arg(t, 1)), &hints, &results);
        switch (rc) {
        case 0: break;
        case EAI_AGAIN: return 11002;
        case EAI_FAMILY: return 10047;
        case EAI_MEMORY: return 8;
        case EAI_SERVICE: case EAI_SOCKTYPE: return 10109;
        case EAI_NONAME: return 11001;
        default: return 11003;
        }
        std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> release(results, ::freeaddrinfo);
        size_t bytes = 0;
        for (const auto *item = results; item; item = item->ai_next)
            bytes += (32 + item->ai_addrlen + (item->ai_canonname ? strlen(item->ai_canonname) + 1 : 0) + 3) & ~size_t(3);
        const auto head = heapAlloc(bytes, true);
        if (!head) return 8;
        auto node = head;
        for (const auto *item = results; item; item = item->ai_next) {
            const auto address = node + 32;
            const auto family = item->ai_family == AF_INET6 ? 23 : item->ai_family;
            const auto canonical = item->ai_canonname ? address + item->ai_addrlen : 0;
            const auto nameBytes = canonical ? strlen(item->ai_canonname) + 1 : 0;
            const auto next = node + ((32 + item->ai_addrlen + nameBytes + 3) & ~size_t(3));
            const uint32_t translated[]{0, uint32_t(family), uint32_t(item->ai_socktype), uint32_t(item->ai_protocol),
                                        item->ai_addrlen, canonical, address, item->ai_next ? uint32_t(next) : 0};
            memcpy(guest<void>(node), translated, sizeof(translated));
            at<uint16_t>(address, 0) = family;
            memcpy(guest<void>(address + 2), reinterpret_cast<const uint8_t *>(item->ai_addr) + 2,
                   item->ai_addrlen - 2);
            if (canonical) memcpy(guest<void>(canonical), item->ai_canonname, nameBytes);
            node = next;
        }
        at<uint32_t>(out, 0) = head;
        return 0;
    }
    if (name == "gethostname") {
        const auto out = arg(t, 0), length = arg(t, 1);
        if (!out || !length || length > INT32_MAX) return socketFailure(10014);
        char host[256]{};
        if (gethostname(host, sizeof(host) - 1)) return socketErrno();
        if (strlen(host) >= length) return socketFailure(10014);
        memcpy(guest<void>(out), host, strlen(host) + 1);
        return 0;
    }

    auto *thread = static_cast<Thread *>(x86b_thread_user(t));
    if (!thread) return 0;
    if (!thread->socketScratch) thread->socketScratch = allocate(4096);
    const auto base = thread->socketScratch;
    if (!base) { socketFailure(10055); return 0; }
    memset(guest<void>(base), 0, 4096);
    auto cursor = base + 20;
    const auto copy = [&](const void *data, size_t length) -> x86b_gptr {
        if (!data || length > base + 4096 - cursor) return 0;
        const auto address = cursor;
        memcpy(guest<void>(address), data, length);
        cursor = (cursor + length + 3) & ~3U;
        return address;
    };
    const auto copyString = [&](const char *value) { return value ? copy(value, strlen(value) + 1) : 0; };
    const auto copyList = [&](char *const *list, size_t length) {
        std::vector<x86b_gptr> pointers;
        if (list) for (; *list; ++list) {
            const auto item = length ? copy(*list, length) : copyString(*list);
            if (!item) break;
            pointers.push_back(item);
        }
        pointers.push_back(0);
        return copy(pointers.data(), pointers.size() * 4);
    };
    static std::mutex resolverLock;
    std::lock_guard lock(resolverLock);
    if (name.starts_with("gethost")) {
        const hostent *host = nullptr;
        if (name == "gethostbyname" && arg(t, 0)) host = gethostbyname(guest<char>(arg(t, 0)));
        if (name == "gethostbyaddr" && arg(t, 0)) {
            const auto family = arg(t, 2);
            if ((family == 2 && arg(t, 1) == 4) || (family == 23 && arg(t, 1) == 16))
                host = gethostbyaddr(guest<char>(arg(t, 0)), arg(t, 1), family == 23 ? AF_INET6 : AF_INET);
        }
        if (host) {
            at<uint32_t>(base, 0) = copyString(host->h_name);
            at<uint32_t>(base, 4) = copyList(host->h_aliases, 0);
            at<uint16_t>(base, 8) = host->h_addrtype == AF_INET6 ? 23 : host->h_addrtype;
            at<uint16_t>(base, 10) = host->h_length;
            at<uint32_t>(base, 12) = copyList(host->h_addr_list, host->h_length);
            return base;
        }
        socketFailure(h_errno == TRY_AGAIN ? 11002 : h_errno == NO_DATA ? 11004 : 11001);
        return 0;
    }
    const auto port = arg(t, 0);
    const auto *protocol = guest<char>(arg(t, 1));
    const auto *service = name == "getservbyport" ? getservbyport(port, protocol)
        : port ? getservbyname(guest<char>(port), protocol) : nullptr;
    if (!service) { socketFailure(11004); return 0; }
    at<uint32_t>(base, 0) = copyString(service->s_name);
    at<uint32_t>(base, 4) = copyList(service->s_aliases, 0);
    at<uint16_t>(base, 8) = service->s_port;
    at<uint32_t>(base, 12) = copyString(service->s_proto);
    return base;
}

uint32_t socketApi(x86b_thread *t, const Api &api) {
    switch (api.ordinal) {
    case 8: return htonl(arg(t, 0));
    case 9: return htons(arg(t, 0));
    case 11: return arg(t, 0) ? inet_addr(guest<char>(arg(t, 0))) : Invalid;
    case 14: return ntohl(arg(t, 0));
    case 15: return ntohs(arg(t, 0));
    case 12: {
        const auto teb = x86b_get_fs_base(t);
        struct in_addr address{arg(t, 0)};
        return teb && inet_ntop(AF_INET, &address, guest<char>(teb + 0x800), 16) ? teb + 0x800 : 0;
    }
    case 111: return socketError;
    case 112: socketError = arg(t, 0); return 0;
    case 115: {
        const auto output = arg(t, 1);
        if (!output) return 10014;
        const auto version = arg(t, 0) & 0xffff;
        if (!(version & 0xff)) return 10092;
        memset(guest<void>(output), 0, 400);
        at<uint16_t>(output, 0) = (version & 0xff) > 2 || version == 0x302 ? 0x202 : version;
        at<uint16_t>(output, 2) = 0x202;
        memcpy(guest<void>(output + 4), "WinSock 2.2", sizeof("WinSock 2.2"));
        memcpy(guest<void>(output + 261), "Running", sizeof("Running"));
        ++socketUsers;
        return 0;
    }
    case 116: {
        unsigned users = socketUsers;
        while (users && !socketUsers.compare_exchange_weak(users, users - 1)) {}
        if (!users) return socketFailure(10093);
        if (users == 1) {
            std::lock_guard lock(objectLock);
            if (!socketUsers)
                std::erase_if(objects, [](const auto &entry) {
                    if (entry.second->type != Object::Socket) return false;
                    shutdown(entry.second->fd, SHUT_RDWR);
                    return true;
                });
        }
        return 0;
    }
    case 151: {
        const auto address = arg(t, 1);
        if (!address) return 0;
        const auto *set = guest<uint32_t>(address);
        return std::find(set + 1, set + 1 + std::min(set[0], 64U), arg(t, 0)) !=
               set + 1 + std::min(set[0], 64U);
    }
    default: break;
    }
    if (!socketUsers) return socketFailure(10093);
    if (api.ordinal == 23) {
        const auto family = arg(t, 0);
        if (family != 2 && family != 23) return socketFailure(10047);
        const auto fd = socket(family == 2 ? AF_INET : AF_INET6, arg(t, 1), arg(t, 2));
        return fd < 0 ? socketErrno() : addSocket(fd);
    }
    if (api.ordinal == 18) return socketSelect(t);
    if (api.ordinal == 51 || api.ordinal == 52 || api.ordinal == 55 || api.ordinal == 56 ||
        api.ordinal == 57 || !api.ordinal) return socketLookup(t, api);
    std::shared_ptr<Object> object;
    {
        std::lock_guard lock(objectLock);
        object = getObject(arg(t, 0), Object::Socket);
        if (!object) return socketFailure(10038);
        if (api.ordinal == 3) { objects.erase(arg(t, 0)); return 0; }
    }
    const auto fd = object->fd;
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    switch (api.ordinal) {
    case 1: {
        const int accepted = accept(fd, reinterpret_cast<sockaddr *>(&address), &length);
        if (accepted < 0) return socketErrno();
        if (!guestSocketAddress(arg(t, 1), arg(t, 2), address, length)) {
            close(accepted);
            return socketFailure(10014);
        }
        return addSocket(accepted);
    }
    case 2: case 4:
        if (!hostSocketAddress(address, length, arg(t, 1), arg(t, 2))) return socketFailure(10014);
        if (api.ordinal == 2) {
            if (bind(fd, reinterpret_cast<sockaddr *>(&address), length)) return socketErrno();
        } else if (connect(fd, reinterpret_cast<sockaddr *>(&address), length)) return socketErrno();
        return 0;
    case 5: case 6:
        if (!arg(t, 1)) return socketFailure(10014);
        if (api.ordinal == 6 ? getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length)
                            : getpeername(fd, reinterpret_cast<sockaddr *>(&address), &length)) return socketErrno();
        return guestSocketAddress(arg(t, 1), arg(t, 2), address, length) ? 0 : socketFailure(10014);
    case 10: {
        const auto op = arg(t, 1);
        if (op != 0x8004667e && op != 0x4004667f) return socketFailure(10022);
        if (!arg(t, 2)) return socketFailure(10014);
        auto *output = guest<void>(arg(t, 2));
        if (op == 0x4004667f) {
            int kind = 0;
            socklen_t size = sizeof(kind);
            if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &kind, &size)) return socketErrno();
            if (kind == SOCK_DGRAM) {
                size = sizeof(uint32_t);
                return getsockopt(fd, SOL_SOCKET, SO_NREAD, output, &size) ? socketErrno() : 0;
            }
        }
        return ioctl(fd, op == 0x8004667e ? FIONBIO : FIONREAD, output) ? socketErrno() : 0;
    }
    case 13: return listen(fd, arg(t, 1)) ? socketErrno() : 0;
    case 16: case 19: {
        if (arg(t, 2) > INT32_MAX || (arg(t, 2) && !arg(t, 1))) return socketFailure(10014);
        const auto flags = arg(t, 3);
        if (flags & ~3U) return socketFailure(10045);
        const auto transfer = api.ordinal == 16
            ? recv(fd, guest<void>(arg(t, 1)), arg(t, 2), flags)
            : send(fd, guest<void>(arg(t, 1)), arg(t, 2), flags);
        return transfer < 0 ? socketErrno() : transfer;
    }
    case 17: case 20: {
        const auto buffer = arg(t, 1), bytes = arg(t, 2), flags = arg(t, 3);
        if ((!buffer && bytes) || bytes > INT32_MAX || (flags & ~3U)) return socketFailure(10014);
        ssize_t result;
        if (api.ordinal == 17) {
            if (arg(t, 4) && (!arg(t, 5) || at<uint32_t>(arg(t, 5), 0) < 16)) return socketFailure(10014);
            result = recvfrom(fd, guest<void>(buffer), bytes, flags, reinterpret_cast<sockaddr *>(&address), &length);
            if (result >= 0 && !guestSocketAddress(arg(t, 4), arg(t, 5), address, length))
                return socketFailure(10014);
        } else {
            if (arg(t, 4) && !hostSocketAddress(address, length, arg(t, 4), arg(t, 5)))
                return socketFailure(10014);
            result = sendto(fd, guest<void>(buffer), bytes, flags,
                            arg(t, 4) ? reinterpret_cast<sockaddr *>(&address) : nullptr, arg(t, 4) ? length : 0);
        }
        return result < 0 ? socketErrno() : result;
    }
    case 7: case 21: {
        int level = arg(t, 1), option = arg(t, 2);
        if (level == 0xffff) level = SOL_SOCKET;
        if (level == SOL_SOCKET) {
            switch (option) {
            case 0x1001: option = SO_SNDBUF; break;
            case 0x1002: option = SO_RCVBUF; break;
            case 0x1007: option = SO_ERROR; break;
            case 0x1008: option = SO_TYPE; break;
            case 4: option = SO_REUSEADDR; break;
            case 8: option = SO_KEEPALIVE; break;
            case 32: option = SO_BROADCAST; break;
            default: return socketFailure(10042);
            }
        } else if (level != IPPROTO_TCP || option != 1) return socketFailure(10042);
        if (!arg(t, 3)) return socketFailure(10014);
        if (api.ordinal == 21)
            return setsockopt(fd, level, option, guest<void>(arg(t, 3)), arg(t, 4)) ? socketErrno() : 0;
        if (!arg(t, 4)) return socketFailure(10014);
        socklen_t bytes = at<uint32_t>(arg(t, 4), 0);
        if (getsockopt(fd, level, option, guest<void>(arg(t, 3)), &bytes)) return socketErrno();
        at<uint32_t>(arg(t, 4), 0) = bytes;
        return 0;
    }
    case 22: return shutdown(fd, arg(t, 1)) ? socketErrno() : 0;
    default: return socketFailure(10045);
    }
}
constexpr Api kernel[] = {
    {"AppPolicyGetProcessTerminationMethod", 0, 2, X86B_STDCALL, simpleApi},
    {"CreateEventExW", 0, 4, X86B_STDCALL, eventApi},
    {"CreateSemaphoreExW", 0, 6, X86B_STDCALL, eventApi},
    {"CreateSymbolicLinkW", 0, 3, X86B_STDCALL, createSymbolicLink},
    {"DisableThreadLibraryCalls", 0, 1, X86B_STDCALL, simpleApi},
    {"FlushProcessWriteBuffers", 0, 0, X86B_STDCALL, simpleApi},
    {"GetCurrentPackageId", 0, 2, X86B_STDCALL, simpleApi},
    {"GetDateFormatEx", 0, 7, X86B_STDCALL, dateTimeFormat},
    {"GetTimeFormatEx", 0, 6, X86B_STDCALL, dateTimeFormat},
    {"GetLocaleInfoEx", 0, 4, X86B_STDCALL, localeApi},
    {"IsValidLocaleName", 0, 1, X86B_STDCALL, localeApi},
    {"LCIDToLocaleName", 0, 4, X86B_STDCALL, localeApi},
    {"LocaleNameToLCID", 0, 2, X86B_STDCALL, localeApi},
    {"AcquireSRWLockExclusive", 0, 1, X86B_STDCALL, srwApi},
    {"AcquireSRWLockShared", 0, 1, X86B_STDCALL, srwApi},
    {"AreFileApisANSI", 0, 0, X86B_STDCALL, infoApi},
    {"CloseHandle", 0, 1, X86B_STDCALL, simpleApi},
    {"CompareStringEx", 0, 9, X86B_STDCALL, compareApi},
    {"CompareStringW", 0, 6, X86B_STDCALL, compareApi},
    {"CreateEventA", 0, 4, X86B_STDCALL, eventApi},
    {"CreateEventW", 0, 4, X86B_STDCALL, eventApi},
    {"CreateFileA", 0, 7, X86B_STDCALL, fileApi},
    {"CreateFileW", 0, 7, X86B_STDCALL, fileApi},
    {"CreatePipe", 0, 4, X86B_STDCALL, fileApi},
    {"CreateProcessA", 0, 10, X86B_STDCALL, nullptr},
    {"CreateSemaphoreA", 0, 4, X86B_STDCALL, eventApi},
    {"CreateSemaphoreW", 0, 4, X86B_STDCALL, eventApi},
    {"CreateThread", 0, 6, X86B_STDCALL, threadApi},
    {"CreateToolhelp32Snapshot", 0, 2, X86B_STDCALL, processApi},
    {"DecodePointer", 0, 1, X86B_STDCALL, simpleApi},
    {"DeleteCriticalSection", 0, 1, X86B_STDCALL, criticalApi},
    {"EncodePointer", 0, 1, X86B_STDCALL, simpleApi},
    {"EnumSystemLocalesEx", 0, 4, X86B_STDCALL, localeApi},
    {"EnumSystemLocalesW", 0, 2, X86B_STDCALL, localeApi},
    {"ExitProcess", 0, 1, X86B_STDCALL, simpleApi},
    {"FileTimeToLocalFileTime", 0, 2, X86B_STDCALL, timeApi},
    {"FileTimeToSystemTime", 0, 2, X86B_STDCALL, timeApi},
    {"FindClose", 0, 1, X86B_STDCALL, findApi},
    {"FindFirstFileA", 0, 2, X86B_STDCALL, findApi},
    {"FindFirstFileExW", 0, 6, X86B_STDCALL, findApi},
    {"FindFirstFileW", 0, 2, X86B_STDCALL, findApi},
    {"FindNextFileA", 0, 2, X86B_STDCALL, findApi},
    {"FindNextFileW", 0, 2, X86B_STDCALL, findApi},
    {"FlsAlloc", 0, 1, X86B_STDCALL, slots},
    {"FlsFree", 0, 1, X86B_STDCALL, slots},
    {"FlsGetValue", 0, 1, X86B_STDCALL, slots},
    {"FlsGetValue2", 0, 1, X86B_STDCALL, slots},
    {"FlsSetValue", 0, 2, X86B_STDCALL, slots},
    {"FlushFileBuffers", 0, 1, X86B_STDCALL, fileApi},
    {"FormatMessageA", 0, 7, X86B_STDCALL, debugApi},
    {"FreeEnvironmentStringsW", 0, 1, X86B_STDCALL, environmentApi},
    {"FreeLibrary", 0, 1, X86B_STDCALL, freeLibrary},
    {"GetACP", 0, 0, X86B_STDCALL, localeApi},
    {"GetCPInfo", 0, 2, X86B_STDCALL, localeApi},
    {"GetCommandLineA", 0, 0, X86B_STDCALL, environmentApi},
    {"GetCommandLineW", 0, 0, X86B_STDCALL, environmentApi},
    {"GetConsoleCP", 0, 0, X86B_STDCALL, localeApi},
    {"GetConsoleMode", 0, 2, X86B_STDCALL, fileApi},
    {"GetConsoleOutputCP", 0, 0, X86B_STDCALL, localeApi},
    {"GetCurrentDirectoryA", 0, 2, X86B_STDCALL, directoryApi},
    {"GetCurrentDirectoryW", 0, 2, X86B_STDCALL, directoryApi},
    {"GetCurrentProcess", 0, 0, X86B_STDCALL, infoApi},
    {"GetCurrentProcessId", 0, 0, X86B_STDCALL, infoApi},
    {"GetCurrentProcessorNumber", 0, 0, X86B_STDCALL, infoApi},
    {"GetCurrentThread", 0, 0, X86B_STDCALL, infoApi},
    {"GetDriveTypeW", 0, 1, X86B_STDCALL, infoApi},
    {"GetEnvironmentStringsW", 0, 0, X86B_STDCALL, environmentApi},
    {"GetEnvironmentVariableA", 0, 3, X86B_STDCALL, environmentApi},
    {"GetEnvironmentVariableW", 0, 3, X86B_STDCALL, environmentApi},
    {"GetExitCodeProcess", 0, 2, X86B_STDCALL, processApi},
    {"GetExitCodeThread", 0, 2, X86B_STDCALL, threadApi},
    {"GetFileAttributesExA", 0, 3, X86B_STDCALL, fileApi},
    {"GetFileAttributesExW", 0, 3, X86B_STDCALL, fileApi},
    {"GetFileInformationByHandle", 0, 2, X86B_STDCALL, fileApi},
    {"GetFileSizeEx", 0, 2, X86B_STDCALL, fileApi},
    {"GetFileType", 0, 1, X86B_STDCALL, fileApi},
    {"GetFullPathNameA", 0, 4, X86B_STDCALL, directoryApi},
    {"GetFullPathNameW", 0, 4, X86B_STDCALL, directoryApi},
    {"GetLocaleInfoW", 0, 4, X86B_STDCALL, localeApi},
    {"GetLogicalProcessorInformation", 0, 2, X86B_STDCALL, cpuApi},
    {"GetModuleFileNameA", 0, 3, X86B_STDCALL, moduleFilename},
    {"GetModuleFileNameW", 0, 3, X86B_STDCALL, moduleFilename},
    {"GetModuleHandleA", 0, 1, X86B_STDCALL, getModule},
    {"GetModuleHandleExA", 0, 3, X86B_STDCALL, getModuleEx},
    {"GetModuleHandleExW", 0, 3, X86B_STDCALL, getModuleEx},
    {"GetModuleHandleW", 0, 1, X86B_STDCALL, getModule},
    {"GetNativeSystemInfo", 0, 1, X86B_STDCALL, infoApi},
    {"GetOEMCP", 0, 0, X86B_STDCALL, localeApi},
    {"GetProcAddress", 0, 2, X86B_STDCALL, procAddress},
    {"GetProcessHeap", 0, 0, X86B_STDCALL, heapApi},
    {"GetProcessWindowStation", 0, 0, X86B_STDCALL, nullptr},
    {"GetStartupInfoW", 0, 1, X86B_STDCALL, infoApi},
    {"GetStdHandle", 0, 1, X86B_STDCALL, fileApi},
    {"GetStringTypeW", 0, 4, X86B_STDCALL, stringTypeApi},
    {"GetSystemInfo", 0, 1, X86B_STDCALL, infoApi},
    {"GetSystemTime", 0, 1, X86B_STDCALL, timeApi},
    {"GetSystemTimeAsFileTime", 0, 1, X86B_STDCALL, timeApi},
    {"GetSystemTimePreciseAsFileTime", 0, 1, X86B_STDCALL, timeApi},
    {"GetTempPath2W", 0, 2, X86B_STDCALL, directoryApi},
    {"GetTempPathW", 0, 2, X86B_STDCALL, directoryApi},
    {"GetTickCount", 0, 0, X86B_STDCALL, timeApi},
    {"GetTickCount64", 0, 0, X86B_STDCALL, timeApi},
    {"GetTimeZoneInformation", 0, 1, X86B_STDCALL, timeApi},
    {"GetUserDefaultLCID", 0, 0, X86B_STDCALL, localeApi},
    {"GetUserDefaultLocaleName", 0, 2, X86B_STDCALL, localeApi},
    {"GetUserObjectInformationW", 0, 5, X86B_STDCALL, nullptr},
    {"HeapAlloc", 0, 3, X86B_STDCALL, heapApi},
    {"HeapFree", 0, 3, X86B_STDCALL, heapApi},
    {"HeapReAlloc", 0, 4, X86B_STDCALL, heapApi},
    {"HeapSize", 0, 3, X86B_STDCALL, heapApi},
    {"InitializeCriticalSection", 0, 1, X86B_STDCALL, criticalApi},
    {"InitializeCriticalSectionAndSpinCount", 0, 2, X86B_STDCALL, criticalApi},
    {"InitializeCriticalSectionEx", 0, 3, X86B_STDCALL, criticalApi},
    {"InitializeSListHead", 0, 1, X86B_STDCALL, interlocked},
    {"InitializeSRWLock", 0, 1, X86B_STDCALL, srwApi},
    {"InterlockedCompareExchange", 0, 3, X86B_STDCALL, interlocked},
    {"InterlockedDecrement", 0, 1, X86B_STDCALL, interlocked},
    {"InterlockedExchange", 0, 2, X86B_STDCALL, interlocked},
    {"InterlockedExchangeAdd", 0, 2, X86B_STDCALL, interlocked},
    {"InterlockedFlushSList", 0, 1, X86B_STDCALL, interlocked},
    {"InterlockedIncrement", 0, 1, X86B_STDCALL, interlocked},
    {"InterlockedPushEntrySList", 0, 2, X86B_STDCALL, interlocked},
    {"IsDebuggerPresent", 0, 0, X86B_STDCALL, infoApi},
    {"IsProcessorFeaturePresent", 0, 1, X86B_STDCALL, infoApi},
    {"IsValidCodePage", 0, 1, X86B_STDCALL, localeApi},
    {"IsValidLocale", 0, 2, X86B_STDCALL, localeApi},
    {"LCMapStringEx", 0, 9, X86B_STDCALL, mapStringApi},
    {"LCMapStringW", 0, 6, X86B_STDCALL, mapStringApi},
    {"LoadLibraryA", 0, 1, X86B_STDCALL, loadLibrary},
    {"LoadLibraryExA", 0, 3, X86B_STDCALL, loadLibrary},
    {"LoadLibraryExW", 0, 3, X86B_STDCALL, loadLibrary},
    {"LoadLibraryW", 0, 1, X86B_STDCALL, loadLibrary},
    {"LocalFree", 0, 1, X86B_STDCALL, simpleApi},
    {"MapViewOfFile", 0, 5, X86B_STDCALL, mappingApi},
    {"MultiByteToWideChar", 0, 6, X86B_STDCALL, convert},
    {"OpenFileMappingW", 0, 3, X86B_STDCALL, mappingApi},
    {"OpenProcess", 0, 3, X86B_STDCALL, processApi},
    {"OutputDebugStringA", 0, 1, X86B_STDCALL, debugApi},
    {"OutputDebugStringW", 0, 1, X86B_STDCALL, debugApi},
    {"PeekNamedPipe", 0, 6, X86B_STDCALL, fileApi},
    {"Process32First", 0, 2, X86B_STDCALL, processApi},
    {"Process32Next", 0, 2, X86B_STDCALL, processApi},
    {"QueryPerformanceCounter", 0, 1, X86B_STDCALL, timeApi},
    {"QueryPerformanceFrequency", 0, 1, X86B_STDCALL, timeApi},
    {"RaiseException", 0, 4, X86B_STDCALL, raiseException},
    {"ReadConsoleW", 0, 5, X86B_STDCALL, fileApi},
    {"ReadFile", 0, 5, X86B_STDCALL, fileApi},
    {"ReleaseSRWLockExclusive", 0, 1, X86B_STDCALL, srwApi},
    {"ReleaseSRWLockShared", 0, 1, X86B_STDCALL, srwApi},
    {"ReleaseSemaphore", 0, 3, X86B_STDCALL, eventApi},
    {"ResetEvent", 0, 1, X86B_STDCALL, eventApi},
    {"ResumeThread", 0, 1, X86B_STDCALL, threadApi},
    {"RtlUnwind", 0, 4, X86B_STDCALL, rtlUnwind},
    {"SetCurrentDirectoryA", 0, 1, X86B_STDCALL, directoryApi},
    {"SetCurrentDirectoryW", 0, 1, X86B_STDCALL, directoryApi},
    {"SetEnvironmentVariableA", 0, 2, X86B_STDCALL, environmentApi},
    {"SetEnvironmentVariableW", 0, 2, X86B_STDCALL, environmentApi},
    {"SetEvent", 0, 1, X86B_STDCALL, eventApi},
    {"SetFilePointerEx", 0, 5, X86B_STDCALL, fileApi},
    {"SetHandleInformation", 0, 3, X86B_STDCALL, fileApi},
    {"SetPriorityClass", 0, 2, X86B_STDCALL, systemApi},
    {"SetStdHandle", 0, 2, X86B_STDCALL, fileApi},
    {"SetThreadStackGuarantee", 0, 1, X86B_STDCALL, infoApi},
    {"SetUnhandledExceptionFilter", 0, 1, X86B_STDCALL, infoApi},
    {"Sleep", 0, 1, X86B_STDCALL, timeApi},
    {"SleepConditionVariableCS", 0, 3, X86B_STDCALL, srwApi},
    {"SleepConditionVariableSRW", 0, 4, X86B_STDCALL, srwApi},
    {"SystemTimeToTzSpecificLocalTime", 0, 3, X86B_STDCALL, localTimeApi},
    {"TerminateProcess", 0, 2, X86B_STDCALL, simpleApi},
    {"TlsAlloc", 0, 0, X86B_STDCALL, slots},
    {"TlsFree", 0, 1, X86B_STDCALL, slots},
    {"UnhandledExceptionFilter", 0, 1, X86B_STDCALL, simpleApi},
    {"VirtualAlloc", 0, 4, X86B_STDCALL, virtualAlloc},
    {"VirtualFree", 0, 3, X86B_STDCALL, virtualFree},
    {"VirtualProtect", 0, 4, X86B_STDCALL, virtualProtect},
    {"VirtualQuery", 0, 3, X86B_STDCALL, virtualQuery},
    {"WaitForMultipleObjects", 0, 4, X86B_STDCALL, waitApi},
    {"WaitForMultipleObjectsEx", 0, 5, X86B_STDCALL, waitApi},
    {"WaitForSingleObject", 0, 2, X86B_STDCALL, waitApi},
    {"WaitForSingleObjectEx", 0, 3, X86B_STDCALL, waitApi},
    {"WakeAllConditionVariable", 0, 1, X86B_STDCALL, srwApi},
    {"WakeConditionVariable", 0, 1, X86B_STDCALL, srwApi},
    {"WideCharToMultiByte", 0, 8, X86B_STDCALL, convert},
    {"WriteConsoleW", 0, 5, X86B_STDCALL, fileApi},
    {"WriteFile", 0, 5, X86B_STDCALL, fileApi},
    {"AddVectoredExceptionHandler", 0, 2, X86B_STDCALL, vectoredException},
    {"AllocConsole", 0, 0, X86B_STDCALL, systemApi},
    {"CopyFileA", 0, 3, X86B_STDCALL, fileApi},
    {"CreateDirectoryA", 0, 2, X86B_STDCALL, fileApi},
    {"CreateDirectoryW", 0, 2, X86B_STDCALL, fileApi},
    {"CreateFileMappingA", 0, 6, X86B_STDCALL, mappingApi},
    {"CreateMutexA", 0, 3, X86B_STDCALL, eventApi},
    {"DeleteFileA", 0, 1, X86B_STDCALL, fileApi},
    {"DeleteFileW", 0, 1, X86B_STDCALL, fileApi},
    {"DeviceIoControl", 0, 8, X86B_STDCALL, nullptr, 0, 120},
    {"DosDateTimeToFileTime", 0, 3, X86B_STDCALL, calendarApi},
    {"DuplicateHandle", 0, 7, X86B_STDCALL, fileApi},
    {"ExitThread", 0, 1, X86B_STDCALL, exitThread},
    {"FileTimeToDosDateTime", 0, 3, X86B_STDCALL, calendarApi},
    {"GetComputerNameA", 0, 2, X86B_STDCALL, systemApi},
    {"GetDateFormatW", 0, 6, X86B_STDCALL, dateTimeFormat},
    {"GetDiskFreeSpaceA", 0, 5, X86B_STDCALL, systemApi},
    {"GetDiskFreeSpaceExA", 0, 4, X86B_STDCALL, systemApi},
    {"GetFileAttributesA", 0, 1, X86B_STDCALL, fileApi},
    {"GetFileSize", 0, 2, X86B_STDCALL, fileApi},
    {"GetHandleInformation", 0, 2, X86B_STDCALL, fileApi},
    {"GetLocalTime", 0, 1, X86B_STDCALL, calendarApi},
    {"GetLogicalDriveStringsA", 0, 2, X86B_STDCALL, systemApi},
    {"GetLongPathNameA", 0, 3, X86B_STDCALL, systemApi},
    {"GetNumberOfConsoleInputEvents", 0, 2, X86B_STDCALL, fileApi},
    {"GetOverlappedResult", 0, 4, X86B_STDCALL, fileApi},
    {"GetProcessAffinityMask", 0, 3, X86B_STDCALL, systemApi},
    {"GetProcessTimes", 0, 5, X86B_STDCALL, systemApi},
    {"GetShortPathNameA", 0, 3, X86B_STDCALL, systemApi},
    {"GetSystemDirectoryA", 0, 2, X86B_STDCALL, systemApi},
    {"GetTempPathA", 0, 2, X86B_STDCALL, directoryApi},
    {"GetThreadContext", 0, 2, X86B_STDCALL, threadApi},
    {"GetThreadPriority", 0, 1, X86B_STDCALL, threadApi},
    {"GetTimeFormatW", 0, 6, X86B_STDCALL, dateTimeFormat},
    {"GetVersionExA", 0, 1, X86B_STDCALL, systemApi},
    {"GetWindowsDirectoryA", 0, 2, X86B_STDCALL, systemApi},
    {"GlobalAlloc", 0, 2, X86B_STDCALL, systemApi},
    {"GlobalFree", 0, 1, X86B_STDCALL, systemApi},
    {"GlobalLock", 0, 1, X86B_STDCALL, systemApi},
    {"GlobalMemoryStatus", 0, 1, X86B_STDCALL, systemApi},
    {"GlobalMemoryStatusEx", 0, 1, X86B_STDCALL, systemApi},
    {"GlobalSize", 0, 1, X86B_STDCALL, systemApi},
    {"GlobalUnlock", 0, 1, X86B_STDCALL, systemApi},
    {"HeapValidate", 0, 3, X86B_STDCALL, heapApi},
    {"HeapWalk", 0, 2, X86B_STDCALL, heapWalk},
    {"IsDBCSLeadByteEx", 0, 2, X86B_STDCALL, localeApi},
    {"MoveFileExW", 0, 3, X86B_STDCALL, fileApi},
    {"OpenThread", 0, 3, X86B_STDCALL, threadApi},
    {"ReadConsoleInputA", 0, 4, X86B_STDCALL, nullptr, 0, 120},
    {"ReleaseMutex", 0, 1, X86B_STDCALL, eventApi},
    {"RemoveVectoredExceptionHandler", 0, 1, X86B_STDCALL, vectoredException},
    {"SetConsoleCtrlHandler", 0, 2, X86B_STDCALL, systemApi},
    {"SetConsoleMode", 0, 2, X86B_STDCALL, fileApi},
    {"SetEndOfFile", 0, 1, X86B_STDCALL, fileApi},
    {"SetErrorMode", 0, 1, X86B_STDCALL, systemApi},
    {"SetFileAttributesW", 0, 2, X86B_STDCALL, fileApi},
    {"SetFilePointer", 0, 4, X86B_STDCALL, fileApi},
    {"SetFileTime", 0, 4, X86B_STDCALL, fileApi},
    {"SetProcessAffinityMask", 0, 2, X86B_STDCALL, systemApi},
    {"SetThreadAffinityMask", 0, 2, X86B_STDCALL, threadApi},
    {"SetThreadContext", 0, 2, X86B_STDCALL, threadApi},
    {"SetThreadPriority", 0, 2, X86B_STDCALL, threadApi},
    {"SetThreadPriorityBoost", 0, 2, X86B_STDCALL, threadApi},
    {"SuspendThread", 0, 1, X86B_STDCALL, threadApi},
    {"SystemTimeToFileTime", 0, 2, X86B_STDCALL, calendarApi},
    {"TerminateThread", 0, 2, X86B_STDCALL, nullptr, 0, 5},
    {"Thread32First", 0, 2, X86B_STDCALL, processApi},
    {"Thread32Next", 0, 2, X86B_STDCALL, processApi},
    {"UnmapViewOfFile", 0, 1, X86B_STDCALL, mappingApi},
    {"CreateMutexW", 0, 3, X86B_STDCALL, eventApi},
    {"GetFileAttributesW", 0, 1, X86B_STDCALL, fileApi},
    {"GetFileTime", 0, 4, X86B_STDCALL, fileApi},
    {"MoveFileA", 0, 2, X86B_STDCALL, fileApi},
    {"GetVersionExW", 0, 1, X86B_STDCALL, systemApi},
    {"SignalObjectAndWait", 0, 4, X86B_STDCALL, waitApi},
    {"SwitchToThread", 0, 0, X86B_STDCALL, systemApi},
    {"CreateFileMappingW", 0, 6, X86B_STDCALL, mappingApi},
};
constexpr Api rpc[] = {
    {"RpcStringFreeA", 0, 1, X86B_STDCALL, rpcApi},
    {"UuidCreate", 0, 1, X86B_STDCALL, rpcApi},
    {"UuidFromStringA", 0, 2, X86B_STDCALL, rpcApi},
    {"UuidToStringA", 0, 2, X86B_STDCALL, rpcApi},
};
constexpr Api user[] = {
    {"GetSystemMetrics", 0, 1, X86B_STDCALL, headlessUi},
    {"FindWindowA", 0, 2, X86B_STDCALL, nullptr, 0, 0},
    {"LoadImageA", 0, 6, X86B_STDCALL, nullptr},
    {"MessageBoxA", 0, 4, X86B_STDCALL, debugApi},
    {"MessageBoxW", 0, 4, X86B_STDCALL, debugApi},
    {"SendMessageA", 0, 4, X86B_STDCALL, nullptr, 0, 1400},
    {"SystemParametersInfoA", 0, 4, X86B_STDCALL, userSettings},
    {"wsprintfA", 0, 2, X86B_CDECL, debugApi},
    {"BeginPaint", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"ClientToScreen", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"CloseClipboard", 0, 0, X86B_STDCALL, headlessUi},
    {"CopyIcon", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"CreateIconIndirect", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"CreateWindowExA", 0, 12, X86B_STDCALL, nullptr, 0, 1400},
    {"DefWindowProcA", 0, 4, X86B_STDCALL, nullptr, 0, 1400},
    {"DestroyCursor", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"DestroyIcon", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"DestroyWindow", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"DialogBoxParamA", 0, 5, X86B_STDCALL, nullptr, Invalid, 1407},
    {"DispatchMessageA", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"DrawIconEx", 0, 9, X86B_STDCALL, nullptr, 0, 1400},
    {"DrawTextA", 0, 5, X86B_STDCALL, nullptr, 0, 1400},
    {"EmptyClipboard", 0, 0, X86B_STDCALL, headlessUi},
    {"EndDialog", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"EndPaint", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"EnumWindows", 0, 2, X86B_STDCALL, headlessUi},
    {"FlashWindow", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"GetClipboardData", 0, 1, X86B_STDCALL, headlessUi},
    {"GetCursorPos", 0, 1, X86B_STDCALL, headlessUi},
    {"GetDC", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"GetDesktopWindow", 0, 0, X86B_STDCALL, nullptr, 0, 1400},
    {"GetDlgItemInt", 0, 4, X86B_STDCALL, nullptr, 0, 1400},
    {"GetFocus", 0, 0, X86B_STDCALL, nullptr, 0, 1400},
    {"GetGUIThreadInfo", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"GetIconInfo", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"GetKeyState", 0, 1, X86B_STDCALL, headlessUi},
    {"GetKeyboardLayout", 0, 1, X86B_STDCALL, headlessUi},
    {"GetMessageA", 0, 4, X86B_STDCALL, headlessUi},
    {"GetParent", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"GetWindowLongA", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"GetWindowRect", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"GetWindowThreadProcessId", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"InvalidateRect", 0, 3, X86B_STDCALL, nullptr, 0, 1400},
    {"IsIconic", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"IsWindowEnabled", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"IsWindowVisible", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"LoadCursorA", 0, 2, X86B_STDCALL, headlessUi},
    {"LoadCursorFromFileA", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"LoadIconA", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"LoadKeyboardLayoutA", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"MapVirtualKeyExA", 0, 3, X86B_STDCALL, nullptr, 0, 1400},
    {"OpenClipboard", 0, 1, X86B_STDCALL, headlessUi},
    {"PeekMessageA", 0, 5, X86B_STDCALL, headlessUi},
    {"PostMessageA", 0, 4, X86B_STDCALL, nullptr, 0, 1400},
    {"PostQuitMessage", 0, 1, X86B_STDCALL, headlessUi},
    {"RegisterClassA", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"RegisterWindowMessageA", 0, 1, X86B_STDCALL, headlessUi},
    {"ReleaseCapture", 0, 0, X86B_STDCALL, headlessUi},
    {"ReleaseDC", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"ScreenToClient", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"SetActiveWindow", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"SetCapture", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"SetClipboardData", 0, 2, X86B_STDCALL, headlessUi},
    {"SetCursor", 0, 1, X86B_STDCALL, headlessUi},
    {"SetCursorPos", 0, 2, X86B_STDCALL, headlessUi},
    {"SetDlgItemInt", 0, 4, X86B_STDCALL, nullptr, 0, 1400},
    {"SetDlgItemTextA", 0, 3, X86B_STDCALL, nullptr, 0, 1400},
    {"SetFocus", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"SetForegroundWindow", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"SetTimer", 0, 4, X86B_STDCALL, nullptr, 0, 1400},
    {"SetWindowLongA", 0, 3, X86B_STDCALL, nullptr, 0, 1400},
    {"SetWindowPos", 0, 7, X86B_STDCALL, nullptr, 0, 1400},
    {"SetWindowTextA", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"SetWindowTextW", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"ShowWindow", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"TranslateMessage", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"UnregisterClassA", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"UpdateWindow", 0, 1, X86B_STDCALL, nullptr, 0, 1400},
    {"ValidateRect", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
    {"WindowFromPoint", 0, 2, X86B_STDCALL, nullptr, 0, 1400},
};
constexpr Api shell[] = {
    {"ShellExecuteA", 0, 6, X86B_STDCALL, nullptr, 5, 5},
    {"DragQueryFileA", 0, 4, X86B_STDCALL, nullptr, 0, 6},
    {"SHGetFileInfoA", 0, 5, X86B_STDCALL, nullptr, 0, 120},
    {"SHGetFileInfoW", 0, 5, X86B_STDCALL, nullptr, 0, 120},
    {"SHGetSpecialFolderPathA", 0, 4, X86B_STDCALL, shellFolders},
    {"Shell_NotifyIconA", 0, 2, X86B_STDCALL, nullptr, 0, 120},
};
constexpr Api sockets[] = {
    {"accept", 1, 3, X86B_STDCALL, socketApi},
    {"bind", 2, 3, X86B_STDCALL, socketApi},
    {"closesocket", 3, 1, X86B_STDCALL, socketApi},
    {"connect", 4, 3, X86B_STDCALL, socketApi},
    {"getsockname", 6, 3, X86B_STDCALL, socketApi},
    {"htonl", 8, 1, X86B_STDCALL, socketApi},
    {"htons", 9, 1, X86B_STDCALL, socketApi},
    {"ioctlsocket", 10, 3, X86B_STDCALL, socketApi},
    {"inet_ntoa", 12, 1, X86B_STDCALL, socketApi},
    {"listen", 13, 2, X86B_STDCALL, socketApi},
    {"ntohs", 15, 1, X86B_STDCALL, socketApi},
    {"recv", 16, 4, X86B_STDCALL, socketApi},
    {"select", 18, 5, X86B_STDCALL, socketApi},
    {"send", 19, 4, X86B_STDCALL, socketApi},
    {"setsockopt", 21, 5, X86B_STDCALL, socketApi},
    {"shutdown", 22, 2, X86B_STDCALL, socketApi},
    {"socket", 23, 3, X86B_STDCALL, socketApi},
    {"WSAGetLastError", 111, 0, X86B_STDCALL, socketApi},
    {"WSASetLastError", 112, 1, X86B_STDCALL, socketApi},
    {"WSAStartup", 115, 2, X86B_STDCALL, socketApi},
    {"WSACleanup", 116, 0, X86B_STDCALL, socketApi},
    {"__WSAFDIsSet", 151, 2, X86B_STDCALL, socketApi},
    {"getpeername", 5, 3, X86B_STDCALL, socketApi},
    {"getsockopt", 7, 5, X86B_STDCALL, socketApi},
    {"inet_addr", 11, 1, X86B_STDCALL, socketApi},
    {"ntohl", 14, 1, X86B_STDCALL, socketApi},
    {"recvfrom", 17, 6, X86B_STDCALL, socketApi},
    {"sendto", 20, 6, X86B_STDCALL, socketApi},
    {"gethostbyaddr", 51, 3, X86B_STDCALL, socketApi},
    {"gethostbyname", 52, 1, X86B_STDCALL, socketApi},
    {"getservbyport", 55, 2, X86B_STDCALL, socketApi},
    {"getservbyname", 56, 2, X86B_STDCALL, socketApi},
    {"gethostname", 57, 2, X86B_STDCALL, socketApi},
    {"getaddrinfo", 0, 4, X86B_STDCALL, socketApi},
    {"freeaddrinfo", 0, 1, X86B_STDCALL, socketApi},
};
constexpr Api advapi32[] = {
    {"CryptAcquireContextA", 0, 5, X86B_STDCALL, securityApi},
    {"CryptGenRandom", 0, 3, X86B_STDCALL, securityApi},
    {"CryptReleaseContext", 0, 2, X86B_STDCALL, securityApi},
    {"GetUserNameA", 0, 2, X86B_STDCALL, securityApi},
    {"RegCloseKey", 0, 1, X86B_STDCALL, registryApi},
    {"RegCreateKeyExA", 0, 9, X86B_STDCALL, registryApi},
    {"RegEnumKeyExA", 0, 8, X86B_STDCALL, registryApi},
    {"RegOpenKeyExA", 0, 5, X86B_STDCALL, registryApi},
    {"RegQueryInfoKeyA", 0, 12, X86B_STDCALL, registryApi},
    {"RegQueryValueExA", 0, 6, X86B_STDCALL, registryApi},
    {"RegSetValueExA", 0, 6, X86B_STDCALL, registryApi},
    {"RegOpenKeyA", 0, 3, X86B_STDCALL, registryApi},
};
constexpr Api gdi32[] = {
    {"AddFontResourceA", 0, 1, X86B_STDCALL, fontResource},
    {"BitBlt", 0, 9, X86B_STDCALL, nullptr, 0, 6},
    {"CreateBitmap", 0, 5, X86B_STDCALL, nullptr, 0, 6},
    {"CreateCompatibleBitmap", 0, 3, X86B_STDCALL, nullptr, 0, 6},
    {"CreateCompatibleDC", 0, 1, X86B_STDCALL, nullptr, 0, 6},
    {"CreateDIBSection", 0, 6, X86B_STDCALL, nullptr, 0, 6},
    {"CreateFontA", 0, 14, X86B_STDCALL, nullptr, 0, 6},
    {"CreatePen", 0, 3, X86B_STDCALL, nullptr, 0, 6},
    {"CreateRectRgn", 0, 4, X86B_STDCALL, nullptr, 0, 6},
    {"CreateSolidBrush", 0, 1, X86B_STDCALL, nullptr, 0, 6},
    {"DeleteDC", 0, 1, X86B_STDCALL, nullptr, 0, 6},
    {"DeleteObject", 0, 1, X86B_STDCALL, nullptr, 0, 6},
    {"EnumFontFamiliesExA", 0, 5, X86B_STDCALL, nullptr, 0, 6},
    {"ExtTextOutA", 0, 8, X86B_STDCALL, nullptr, 0, 6},
    {"ExtTextOutW", 0, 8, X86B_STDCALL, nullptr, 0, 6},
    {"GetBkColor", 0, 1, X86B_STDCALL, nullptr, Invalid, 6},
    {"GetCharABCWidthsA", 0, 4, X86B_STDCALL, nullptr, 0, 6},
    {"GetCharABCWidthsW", 0, 4, X86B_STDCALL, nullptr, 0, 6},
    {"GetDIBits", 0, 7, X86B_STDCALL, nullptr, 0, 6},
    {"GetDeviceCaps", 0, 2, X86B_STDCALL, nullptr, 0, 6},
    {"GetGlyphOutlineA", 0, 7, X86B_STDCALL, nullptr, Invalid, 6},
    {"GetObjectA", 0, 3, X86B_STDCALL, nullptr, 0, 6},
    {"GetTextColor", 0, 1, X86B_STDCALL, nullptr, Invalid, 6},
    {"GetTextExtentPoint32A", 0, 4, X86B_STDCALL, nullptr, 0, 6},
    {"GetTextMetricsA", 0, 2, X86B_STDCALL, nullptr, 0, 6},
    {"MoveToEx", 0, 4, X86B_STDCALL, nullptr, 0, 6},
    {"Polygon", 0, 3, X86B_STDCALL, nullptr, 0, 6},
    {"Polyline", 0, 3, X86B_STDCALL, nullptr, 0, 6},
    {"Rectangle", 0, 5, X86B_STDCALL, nullptr, 0, 6},
    // Nothing stays registered, so removal reports that none was left.
    {"RemoveFontResourceA", 0, 1, X86B_STDCALL, nullptr, 0, 2},
    {"SelectObject", 0, 2, X86B_STDCALL, nullptr, 0, 6},
    {"SetBkColor", 0, 2, X86B_STDCALL, nullptr, Invalid, 6},
    {"SetBkMode", 0, 2, X86B_STDCALL, nullptr, 0, 6},
    {"SetMapMode", 0, 2, X86B_STDCALL, nullptr, 0, 6},
    {"SetRectRgn", 0, 5, X86B_STDCALL, nullptr, 0, 6},
    {"SetTextAlign", 0, 2, X86B_STDCALL, nullptr, Invalid, 6},
    {"SetTextColor", 0, 2, X86B_STDCALL, nullptr, Invalid, 6},
    {"SetViewportOrgEx", 0, 4, X86B_STDCALL, nullptr, 0, 6},
    {"StretchBlt", 0, 11, X86B_STDCALL, nullptr, 0, 6},
};
constexpr Api msacm32[] = {
    {"acmFormatSuggest", 0, 5, X86B_STDCALL, nullptr, 512, 0},
    {"acmStreamConvert", 0, 3, X86B_STDCALL, nullptr, 5, 0},
    {"acmStreamOpen", 0, 8, X86B_STDCALL, nullptr, 512, 0},
    {"acmStreamPrepareHeader", 0, 3, X86B_STDCALL, nullptr, 5, 0},
    {"acmStreamSize", 0, 4, X86B_STDCALL, nullptr, 5, 0},
    {"acmStreamUnprepareHeader", 0, 3, X86B_STDCALL, nullptr, 5, 0},
};
constexpr Api ole32[] = {
    {"OleUninitialize", 0, 0, X86B_STDCALL, comApi},
    {"CLSIDFromString", 0, 2, X86B_STDCALL, comApi},
    {"CoCreateInstance", 0, 5, X86B_STDCALL, comApi},
    {"CoInitialize", 0, 1, X86B_STDCALL, comApi},
    {"CoInitializeEx", 0, 2, X86B_STDCALL, comApi},
    {"CoTaskMemFree", 0, 1, X86B_STDCALL, comApi},
    {"CoUninitialize", 0, 0, X86B_STDCALL, comApi},
    {"OleInitialize", 0, 1, X86B_STDCALL, comApi},
    {"PropVariantClear", 0, 1, X86B_STDCALL, comApi},
    {"RegisterDragDrop", 0, 2, X86B_STDCALL, nullptr, 0x80004001, 0},
    {"ReleaseStgMedium", 0, 1, X86B_STDCALL, comApi},
    {"RevokeDragDrop", 0, 1, X86B_STDCALL, nullptr, 0x80004001, 0},
};
constexpr Api oleaut32[] = {
    {"VariantClear", 9, 1, X86B_STDCALL, comApi},
};
constexpr Api shlwapi[] = {
    {"SHDeleteKeyA", 0, 2, X86B_STDCALL, registryApi},
};
constexpr Api wininet[] = {
    {"HttpQueryInfoA", 0, 5, X86B_STDCALL, nullptr, 0, 120},
    {"InternetCloseHandle", 0, 1, X86B_STDCALL, nullptr, 0, 120},
    {"InternetCrackUrlA", 0, 4, X86B_STDCALL, nullptr, 0, 120},
    {"InternetOpenA", 0, 5, X86B_STDCALL, nullptr, 0, 120},
    {"InternetOpenUrlA", 0, 6, X86B_STDCALL, nullptr, 0, 12029},
    {"InternetReadFile", 0, 4, X86B_STDCALL, nullptr, 0, 120},
    {"InternetSetStatusCallback", 0, 2, X86B_STDCALL, nullptr, Invalid, 6},
};
constexpr Api winmm[] = {
    {"PlaySoundA", 0, 3, X86B_STDCALL, nullptr, 0, 0},
    {"timeBeginPeriod", 0, 1, X86B_STDCALL, winmmApi},
    {"timeGetTime", 0, 0, X86B_STDCALL, winmmApi},
    {"waveInAddBuffer", 0, 3, X86B_STDCALL, nullptr, 5, 0},
    {"waveInClose", 0, 1, X86B_STDCALL, nullptr, 5, 0},
    {"waveInGetDevCapsW", 0, 3, X86B_STDCALL, nullptr, 6, 0},
    {"waveInGetNumDevs", 0, 0, X86B_STDCALL, winmmApi},
    {"waveInOpen", 0, 6, X86B_STDCALL, nullptr, 6, 0},
    {"waveInPrepareHeader", 0, 3, X86B_STDCALL, nullptr, 5, 0},
    {"waveInReset", 0, 1, X86B_STDCALL, nullptr, 5, 0},
    {"waveInStart", 0, 1, X86B_STDCALL, nullptr, 5, 0},
    {"waveInUnprepareHeader", 0, 3, X86B_STDCALL, nullptr, 5, 0},
    {"waveOutClose", 0, 1, X86B_STDCALL, nullptr, 5, 0},
    {"waveOutGetDevCapsW", 0, 3, X86B_STDCALL, nullptr, 6, 0},
    {"waveOutGetNumDevs", 0, 0, X86B_STDCALL, winmmApi},
    {"waveOutGetPosition", 0, 3, X86B_STDCALL, nullptr, 5, 0},
    {"waveOutOpen", 0, 6, X86B_STDCALL, nullptr, 6, 0},
    {"waveOutPrepareHeader", 0, 3, X86B_STDCALL, nullptr, 5, 0},
    {"waveOutReset", 0, 1, X86B_STDCALL, nullptr, 5, 0},
    {"waveOutUnprepareHeader", 0, 3, X86B_STDCALL, nullptr, 5, 0},
    {"waveOutWrite", 0, 3, X86B_STDCALL, nullptr, 5, 0},
    {"timeEndPeriod", 0, 1, X86B_STDCALL, winmmApi},
};
constexpr Api msvcrt[] = {
    {"__setusermatherr", 0, 1, X86B_CDECL, crtFunctions},
    {"_access", 0, 2, X86B_CDECL, crtPaths},
    {"_amsg_exit", 0, 1, X86B_CDECL, crtFunctions},
    {"_assert", 0, 3, X86B_CDECL, crtFunctions},
    {"_beginthreadex", 0, 6, X86B_CDECL, crtFunctions},
    {"_chmod", 0, 2, X86B_CDECL, crtPaths},
    {"_close", 0, 1, X86B_CDECL, crtDescriptorsApi},
    {"_dup", 0, 1, X86B_CDECL, crtDescriptorsApi},
    {"_endthreadex", 0, 1, X86B_CDECL, crtFunctions},
    {"_errno", 0, 0, X86B_CDECL, crtFunctions},
    {"_fdopen", 0, 2, X86B_CDECL, crtStdio},
    {"_fileno", 0, 1, X86B_CDECL, crtStdio},
    {"_findclose", 0, 1, X86B_CDECL, crtFind},
    {"_findfirst", 0, 2, X86B_CDECL, crtFind},
    {"_findnext", 0, 2, X86B_CDECL, crtFind},
    {"_fullpath", 0, 3, X86B_CDECL, crtPaths},
    {"_get_osfhandle", 0, 1, X86B_CDECL, crtDescriptorsApi},
    {"_getcwd", 0, 2, X86B_CDECL, crtPaths},
    {"_hypot", 0, 4, X86B_CDECL, crtFunctions},
    {"_initterm", 0, 2, X86B_CDECL, crtFunctions},
    {"_lock", 0, 1, X86B_CDECL, crtFunctions},
    {"_locking", 0, 3, X86B_CDECL, crtDescriptorsApi},
    {"_lseeki64", 0, 4, X86B_CDECL, crtDescriptorsApi},
    {"_mbsrchr", 0, 2, X86B_CDECL, crtString},
    {"_mkdir", 0, 1, X86B_CDECL, crtPaths},
    {"_open", 0, 2, X86B_CDECL, crtDescriptorsApi},
    {"_read", 0, 3, X86B_CDECL, crtDescriptorsApi},
    {"_rmdir", 0, 1, X86B_CDECL, crtPaths},
    {"_setjmp3", 0, 2, X86B_CDECL, crtJump},
    {"_sopen", 0, 3, X86B_CDECL, crtDescriptorsApi},
    {"_stat", 0, 2, X86B_CDECL, crtPaths},
    {"_stati64", 0, 2, X86B_CDECL, crtPaths},
    {"_strdup", 0, 1, X86B_CDECL, crtFunctions},
    {"_strtoi64", 0, 3, X86B_CDECL, crtString},
    {"_strtoui64", 0, 3, X86B_CDECL, crtString},
    {"_ultoa", 0, 3, X86B_CDECL, crtString},
    {"_unlink", 0, 1, X86B_CDECL, crtPaths},
    {"_unlock", 0, 1, X86B_CDECL, crtFunctions},
    {"_wfopen", 0, 2, X86B_CDECL, crtStdio},
    {"_wopen", 0, 2, X86B_CDECL, crtDescriptorsApi},
    {"_write", 0, 3, X86B_CDECL, crtDescriptorsApi},
    {"_wstat", 0, 2, X86B_CDECL, crtPaths},
    {"abort", 0, 0, X86B_CDECL, crtFunctions},
    {"atof", 0, 1, X86B_CDECL, crtFunctions},
    {"atoi", 0, 1, X86B_CDECL, crtFunctions},
    {"bsearch", 0, 5, X86B_CDECL, crtFunctions},
    {"calloc", 0, 2, X86B_CDECL, crtFunctions},
    {"exit", 0, 1, X86B_CDECL, crtFunctions},
    {"fclose", 0, 1, X86B_CDECL, crtStdio},
    {"feof", 0, 1, X86B_CDECL, crtStdio},
    {"ferror", 0, 1, X86B_CDECL, crtStdio},
    {"fflush", 0, 1, X86B_CDECL, crtStdio},
    {"fopen", 0, 2, X86B_CDECL, crtStdio},
    {"fprintf", 0, 2, X86B_CDECL, crtStdio},
    {"fputc", 0, 2, X86B_CDECL, crtStdio},
    {"fread", 0, 4, X86B_CDECL, crtStdio},
    {"free", 0, 1, X86B_CDECL, crtFunctions},
    {"fwrite", 0, 4, X86B_CDECL, crtStdio},
    {"getc", 0, 1, X86B_CDECL, crtStdio},
    {"getenv", 0, 1, X86B_CDECL, crtFunctions},
    {"gmtime", 0, 1, X86B_CDECL, crtFunctions},
    {"isalpha", 0, 1, X86B_CDECL, crtFunctions},
    {"isspace", 0, 1, X86B_CDECL, crtFunctions},
    {"isxdigit", 0, 1, X86B_CDECL, crtFunctions},
    {"localeconv", 0, 0, X86B_CDECL, crtFunctions},
    {"log10", 0, 2, X86B_CDECL, crtFunctions},
    {"longjmp", 0, 2, X86B_CDECL, crtJump},
    {"malloc", 0, 1, X86B_CDECL, crtFunctions},
    {"mbstowcs", 0, 3, X86B_CDECL, crtFunctions},
    {"memchr", 0, 3, X86B_CDECL, crtString},
    {"memcmp", 0, 3, X86B_CDECL, crtString},
    {"memcpy", 0, 3, X86B_CDECL, crtString},
    {"memmove", 0, 3, X86B_CDECL, crtString},
    {"memset", 0, 3, X86B_CDECL, crtString},
    {"perror", 0, 1, X86B_CDECL, crtStdio},
    {"printf", 0, 1, X86B_CDECL, crtStdio},
    {"qsort", 0, 4, X86B_CDECL, crtFunctions},
    {"rand", 0, 0, X86B_CDECL, crtFunctions},
    {"realloc", 0, 2, X86B_CDECL, crtFunctions},
    {"remove", 0, 1, X86B_CDECL, crtPaths},
    {"rename", 0, 2, X86B_CDECL, crtPaths},
    {"setlocale", 0, 2, X86B_CDECL, crtFunctions},
    {"sprintf", 0, 2, X86B_CDECL, crtStdio},
    {"srand", 0, 1, X86B_CDECL, crtFunctions},
    {"strcat", 0, 2, X86B_CDECL, crtString},
    {"strchr", 0, 2, X86B_CDECL, crtString},
    {"strcmp", 0, 2, X86B_CDECL, crtString},
    {"strcpy", 0, 2, X86B_CDECL, crtString},
    {"strerror", 0, 1, X86B_CDECL, crtFunctions},
    {"strlen", 0, 1, X86B_CDECL, crtString},
    {"strncat", 0, 3, X86B_CDECL, crtString},
    {"strncmp", 0, 3, X86B_CDECL, crtString},
    {"strncpy", 0, 3, X86B_CDECL, crtString},
    {"strpbrk", 0, 2, X86B_CDECL, crtString},
    {"strrchr", 0, 2, X86B_CDECL, crtString},
    {"strstr", 0, 2, X86B_CDECL, crtString},
    {"strtol", 0, 3, X86B_CDECL, crtString},
    {"strtoul", 0, 3, X86B_CDECL, crtString},
    {"tan", 0, 2, X86B_CDECL, crtFunctions},
    {"time", 0, 1, X86B_CDECL, crtFunctions},
    {"tolower", 0, 1, X86B_CDECL, crtFunctions},
    {"toupper", 0, 1, X86B_CDECL, crtFunctions},
    {"ungetc", 0, 2, X86B_CDECL, crtStdio},
    {"vfprintf", 0, 3, X86B_CDECL, crtStdio},
    {"wcslen", 0, 1, X86B_CDECL, crtString},
    {"wcstombs", 0, 3, X86B_CDECL, crtFunctions},
};
constexpr Api ntdll[] = {
    {"RtlUnwind", 0, 4, X86B_STDCALL, rtlUnwind},
};
} // namespace

x86b_gptr win32Data(std::string_view dll, std::string_view name) {
    if (win32Table(dll).data == kernel)
        if (const auto address = fastExport(name)) return address;
    return crtData(dll, name);
}

ApiTable win32Table(std::string_view dll) {
    if (dll == "kernel32.dll" || dll == "kernelbase.dll" || dll.starts_with("api-ms-win-core-") ||
        dll.starts_with("api-ms-win-appmodel-") || dll.starts_with("api-ms-win-crt-"))
        return {kernel, std::size(kernel)};
    if (dll == "rpcrt4.dll") return {rpc, std::size(rpc)};
    if (dll == "user32.dll") return {user, std::size(user)};
    if (dll == "shell32.dll") return {shell, std::size(shell)};
    if (dll == "ws2_32.dll" || dll == "wsock32.dll") return {sockets, std::size(sockets)};
    if (dll == "advapi32.dll") return {advapi32, std::size(advapi32)};
    if (dll == "gdi32.dll") return {gdi32, std::size(gdi32)};
    if (dll == "msacm32.dll") return {msacm32, std::size(msacm32)};
    if (dll == "ole32.dll") return {ole32, std::size(ole32)};
    if (dll == "oleaut32.dll") return {oleaut32, std::size(oleaut32)};
    if (dll == "shlwapi.dll") return {shlwapi, std::size(shlwapi)};
    if (dll == "wininet.dll") return {wininet, std::size(wininet)};
    if (dll == "winmm.dll") return {winmm, std::size(winmm)};
    if (dll == "msvcrt.dll") return {msvcrt, std::size(msvcrt)};
    if (dll == "ntdll.dll") return {ntdll, std::size(ntdll)};
    return {};
}
} // namespace pe
