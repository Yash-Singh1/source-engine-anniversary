#include "platform_internal.h"

#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace x86b_platform {
namespace {
constexpr size_t slabSize = 16384;
constexpr int rw = X86B_PROT_R | X86B_PROT_W;
std::mutex storageMutex;
std::vector<std::unique_ptr<GuestBlock>> slabs;
size_t used = slabSize;
std::unordered_map<std::string_view, x86b_gptr> strings;
std::unordered_map<x86b_gptr, std::unique_ptr<GuestBlock>> allocations;

struct Handle {
    char kind;
    const void *value;
};
std::mutex handleMutex;
std::unordered_map<x86b_gptr, Handle> handles;
x86b_gptr nextHandle = 1;
}

GuestBlock::GuestBlock(size_t bytes) : size(bytes) {
    if (size) address = x86b_map(0, size, rw);
}
GuestBlock::~GuestBlock() {
    if (address) x86b_unmap(address, size);
}

x86b_gptr stableString(const char *value) {
    if (!value) return 0;
    const std::string_view text(value);
    std::lock_guard lock(storageMutex);
    if (auto found = strings.find(text); found != strings.end()) return found->second;
    const size_t bytes = text.size() + 1;
    x86b_gptr address;
    if (bytes > slabSize || used + bytes > slabSize) {
        auto block = std::make_unique<GuestBlock>(bytes > slabSize ? bytes : slabSize);
        if (!block->address) return 0;
        address = block->address;
        if (bytes <= slabSize) used = bytes;
        else used = slabSize;
        slabs.push_back(std::move(block));
    } else {
        address = slabs.back()->address + used;
        used += bytes;
    }
    auto *dest = static_cast<char *>(x86b_host(address));
    std::memcpy(dest, value, bytes);
    strings.emplace(std::string_view(dest, text.size()), address);
    return address;
}

x86b_gptr ownedString(const char *text, size_t length) {
    auto block = std::make_unique<GuestBlock>(length + 1);
    const auto address = block->address;
    if (address) {
        std::memcpy(block->data(), text, length);
        static_cast<char *>(block->data())[length] = '\0';
        std::lock_guard lock(storageMutex);
        allocations.emplace(address, std::move(block));
    }
    return address;
}

void freeOwned(x86b_gptr address) {
    std::lock_guard lock(storageMutex);
    allocations.erase(address);
}

void clearGuestStorage() {
    std::lock_guard lock(storageMutex);
    allocations.clear();
    strings.clear();
    slabs.clear();
    used = slabSize;
}

x86b_gptr saveHandle(char kind, const void *handle) {
    if (!handle) return 0;
    std::lock_guard lock(handleMutex);
    for (const auto &[token, entry] : handles) {
        if (entry.kind == kind && entry.value == handle) return token;
    }
    if (!nextHandle) return 0;
    const auto token = nextHandle++;
    handles.emplace(token, Handle{kind, handle});
    return token;
}

void *getHandle(char kind, x86b_gptr token) {
    if (!token) return nullptr;
    std::lock_guard lock(handleMutex);
    auto found = handles.find(token);
    if (found == handles.end() || found->second.kind != kind) return nullptr;
    return const_cast<void *>(found->second.value);
}

void forgetHandle(char kind, x86b_gptr token) {
    std::lock_guard lock(handleMutex);
    auto found = handles.find(token);
    if (found != handles.end() && found->second.kind == kind) handles.erase(found);
}

void clearHandles(const char *kinds) {
    std::lock_guard lock(handleMutex);
    for (auto it = handles.begin(); it != handles.end();) {
        if (std::strchr(kinds, it->second.kind)) it = handles.erase(it);
        else ++it;
    }
    if (handles.empty()) nextHandle = 1;
}
} // namespace x86b_platform
