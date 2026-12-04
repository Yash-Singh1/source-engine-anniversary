#include "internal.h"

#include <CoreFoundation/CoreFoundation.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>


namespace pe {
std::recursive_mutex loaderLock;
std::vector<std::unique_ptr<Module>> modules;
std::vector<Thread *> threads;
std::array<Slot, SlotCount> tlsSlots, flsSlots;
std::string binDirectory, executable, commandLine;
std::filesystem::path currentDirectory;
x86b_gptr peb, mainModule;
bool inspectOnly;
static std::filesystem::path guestBinDirectory;

namespace {
x86bp_config config{};
x86b_thread *initialThread;
thread_local std::string message;
std::unordered_map<x86b_gptr, size_t> allocations;
std::vector<x86b_gptr> attachOrder;
std::unordered_set<x86b_gptr> retiring;

struct Stub {
    const Api *api;
    std::string qualified;
    x86b_gptr address;
    std::once_flag warning;
};
// Core stub contexts stay valid until the core shuts down.
std::vector<std::unique_ptr<Stub>> stubs;

uint32_t dispatch(x86b_thread *thread, void *data) {
    const auto &stub = *static_cast<Stub *>(data);
    const auto &api = *stub.api;
    static const bool trace = std::getenv("X86BP_TRACE") != nullptr;
    if (trace) {
        fprintf(stderr, "call %s", stub.qualified.c_str());
        for (uint8_t i = 0; i < api.words; ++i) fprintf(stderr, " %08x", arg(thread, i));
        fputc('\n', stderr);
    }
    uint32_t result = api.failure;
    if (api.handler) {
        result = api.handler(thread, api);
    } else {
        std::call_once(static_cast<Stub *>(data)->warning, [&] { log("unsupported: " + stub.qualified); });
        if (api.error) lastError(thread, api.error);
        if (api.result == X86B_RET_FLOAT || api.result == X86B_RET_DOUBLE) x86b_set_st0(thread, 0);
    }
    if (trace) fprintf(stderr, "ret  %s %08x\n", stub.qualified.c_str(), result);
    if (api.result != X86B_RET_NONE) x86b_set_reg(thread, X86B_EAX, result);
    return api.convention == X86B_CDECL ? 0 : api.words * 4;
}

bool installTls(Thread &thread, const Module &module) {
    if (module.tlsIndex == Invalid) return true;
    const auto storage = allocate(std::max<size_t>(1, size_t(module.tlsBytes) + module.tlsZero));
    if (!storage) return false;
    if (module.tlsBytes) memcpy(guest<void>(storage), guest<void>(module.tlsTemplate), module.tlsBytes);
    at<x86b_gptr>(thread.staticTls, module.tlsIndex * 4) = storage;
    return true;
}

void removeTls(Thread &thread, const Module &module) {
    if (module.tlsIndex == Invalid) return;
    auto &slot = at<x86b_gptr>(thread.staticTls, module.tlsIndex * 4);
    release(slot);
    slot = 0;
}

bool notify(Module &module, uint32_t reason) {
    if (inspectOnly || module.builtin || (reason >= 2 && module.disableThreadCalls)) return true;
    for (auto callback : module.callbacks)
        call(callback, X86B_STDCALL, X86B_RET_NONE, {module.base, reason, 0});
    // An executable's entry point is its process startup, never a DllMain.
    if (!module.entry || module.executable) return true;
    const auto result = call(module.entry, X86B_STDCALL, X86B_RET_U32, {module.base, reason, 0}).u32;
    return reason != 1 || result != 0;
}

void threadHook(x86b_thread *core, int attach) {
    std::lock_guard lock(loaderLock);
    if (attach) {
        auto thread = std::make_unique<Thread>();
        thread->core = core;
        thread->teb = allocate(4096);
        thread->staticTls = allocate(SlotCount * 4);
        thread->tlsExpansion = allocate((SlotCount - 64) * 4);
        if (!thread->teb || !thread->staticTls || !thread->tlsExpansion) std::abort();
        const auto teb = thread->teb;
        x86b_gptr low = 0, high = 0;
        x86b_stack_bounds(core, &low, &high);
        uint64_t tid = 0;
        pthread_threadid_np(nullptr, &tid);
        at<uint32_t>(teb, 0) = Invalid;
        at<x86b_gptr>(teb, 4) = high;
        at<x86b_gptr>(teb, 8) = low;
        at<x86b_gptr>(teb, 0x18) = teb;
        at<uint32_t>(teb, 0x20) = getpid();
        at<uint32_t>(teb, 0x24) = static_cast<uint32_t>(tid);
        at<x86b_gptr>(teb, 0x2c) = thread->staticTls;
        at<x86b_gptr>(teb, 0x30) = peb;
        at<x86b_gptr>(teb, 0xf94) = thread->tlsExpansion;
        x86b_set_thread_user(core, thread.get());
        x86b_set_fs_base(core, teb);
        threads.push_back(thread.get());
        thread.release();
        if (!initialThread) initialThread = core;
        for (const auto &module : modules)
            if (!installTls(*threads.back(), *module)) std::abort();
        if (initialThread == core) return;
        for (auto base : std::vector(attachOrder))
            if (auto *module = find(base); module && module->attached) notify(*module, 2);
        return;
    }
    auto *thread = static_cast<Thread *>(x86b_thread_user(core));
    if (!thread) return;
    const auto order = attachOrder;
    for (auto it = order.rbegin(); it != order.rend(); ++it)
        if (auto *module = find(*it); module && module->attached) notify(*module, 3);
    if (!inspectOnly) {
        for (size_t i = 0; i < flsSlots.size(); ++i) {
            const auto callback = flsSlots[i].destructor;
            const auto value = thread->fls[i];
            if (callback && value) {
                thread->fls[i] = 0;
                call(callback, X86B_STDCALL, X86B_RET_NONE, {value});
            }
        }
    }
    abandonThreadMutexes();
    for (const auto &module : modules) removeTls(*thread, *module);
    std::erase(threads, thread);
    x86b_set_fs_base(core, 0);
    x86b_set_thread_user(core, nullptr);
    release(thread->teb);
    release(thread->staticTls);
    release(thread->tlsExpansion);
    release(thread->socketScratch);
    heapFree(thread->crtScratch);
    if (core == initialThread) initialThread = nullptr;
    delete thread;
}

int symbolize(x86b_gptr address, char *out, size_t length) {
    // A diagnostic may arrive while another thread owns the loader lock.
    std::unique_lock lock(loaderLock, std::try_to_lock);
    if (!lock) return 0;
    for (const auto &stub : stubs) {
        if (stub->address == address) {
            snprintf(out, length, "%s", stub->qualified.c_str());
            return 1;
        }
    }
    auto *module = containing(address);
    if (!module) return 0;
    const Symbol *closest = nullptr;
    for (const auto &symbol : module->exports) {
        if (!symbol.name.empty() && symbol.address && symbol.address <= address &&
            (!closest || symbol.address > closest->address)) closest = &symbol;
    }
    if (closest) {
        snprintf(out, length, "%s+0x%x (%s+0x%x)", module->name.c_str(), address - module->base,
                 closest->name.c_str(), address - closest->address);
    } else {
        snprintf(out, length, "%s+0x%x", module->name.c_str(), address - module->base);
    }
    return 1;
}

std::string fromWide(const char16_t *source, size_t count) {
    auto s = CFStringCreateWithCharacters(nullptr, reinterpret_cast<const UniChar *>(source), count);
    if (!s) return {};
    std::string result(CFStringGetMaximumSizeForEncoding(count, kCFStringEncodingUTF8) + 1, '\0');
    CFIndex bytes = 0;
    CFStringGetBytes(s, CFRangeMake(0, count), kCFStringEncodingUTF8, '?', false,
                     reinterpret_cast<UInt8 *>(result.data()), result.size(), &bytes);
    CFRelease(s);
    result.resize(bytes);
    return result;
}

bool addDependency(Module &module, Module &dependency) {
    if (dependency.base == module.base) return false;
    if (std::find(module.dependencies.begin(), module.dependencies.end(), dependency.base) !=
        module.dependencies.end()) return false;
    module.dependencies.push_back(dependency.base);
    return true;
}
} // namespace

void log(const std::string &value) {
    if (config.log) config.log(value.c_str());
    else fprintf(stderr, "x86bridge PE: %s\n", value.c_str());
    x86b_crash_log_line(value.c_str());
}

void error(const std::string &value) { message = value; }

std::string describeAddress(x86b_gptr address) {
    char text[192];
    if (symbolize(address, text, sizeof(text))) return text;
    snprintf(text, sizeof(text), "0x%08x", address);
    return text;
}

namespace {
// A word that follows a call instruction inside an executable page of a loaded image.
bool returnAddress(uint32_t address) {
    const auto *module = containing(address);
    if (!module || module->builtin || address - module->base < 4096 + 7) return false;
    const auto index = (address - module->base) / 4096;
    // pages holds each page's Windows protection; keep executable ones.
    if (index >= module->pages.size() || !(module->pages[index] & 0xf0)) return false;
    const auto *code = guest<uint8_t>(address);
    // E8 rel32, or the FF /2 encodings.
    const auto indirect = [&](int back) { return code[-back] == 0xff && (code[1 - back] & 0x38) == 0x10; };
    return code[-5] == 0xe8 || indirect(2) || indirect(3) || indirect(6) || indirect(7);
}

// Return addresses on the calling thread's guest stack: every word that
// passes returnAddress().
template <class Visit> void walkGuestStack(Visit &&visit) {
    auto *thread = x86b_current_thread();
    x86b_gptr low = 0, high = 0;
    if (!thread || x86b_stack_bounds(thread, &low, &high)) return;
    x86b_cpu_context context{};
    x86b_get_context(thread, &context);
    std::unique_lock lock(loaderLock, std::try_to_lock);
    if (!lock) return;
    for (uint64_t slot = context.reg[X86B_ESP]; slot >= low && slot + 4 <= high; slot += 4) {
        const auto address = at<uint32_t>(static_cast<x86b_gptr>(slot), 0);
        if (returnAddress(address) && !visit(address)) return;
    }
}
} // namespace

unsigned captureGuestStack(uint32_t *out, unsigned max) {
    // Follow EBP frames. Modules built without frame pointers break the chain;
    // there, take the next return address on the stack and look above it for
    // the next frame record ([ebp] = older frame, [ebp+4] = return address).
    // A plain scan also reports stale return addresses left in locals.
    auto *thread = x86b_current_thread();
    x86b_gptr low = 0, high = 0;
    if (!max || !thread || x86b_stack_bounds(thread, &low, &high)) return 0;
    x86b_cpu_context context{};
    x86b_get_context(thread, &context);
    std::unique_lock lock(loaderLock, std::try_to_lock);
    if (!lock) return 0;
    const auto word = [](uint64_t slot) { return at<uint32_t>(static_cast<x86b_gptr>(slot), 0); };
    const auto frameAt = [&](uint64_t frame, uint64_t floor) {
        return frame >= floor && frame >= low && frame + 8 <= high && word(frame) > frame &&
               word(frame) + 8 <= high && returnAddress(word(frame + 4));
    };
    unsigned found = 0;
    uint64_t position = context.reg[X86B_ESP], frame = context.reg[X86B_EBP];
    if (position < low || position + 4 > high) return 0;
    // The current call's own return address.
    if (returnAddress(word(position))) out[found++] = word(position);
    position += 4;
    while (found < max) {
        if (frameAt(frame, position)) {
            out[found++] = word(frame + 4);
            position = frame + 8;
            frame = word(frame);
            continue;
        }
        uint64_t slot = position;
        while (slot + 4 <= high && slot < position + 4096 && !returnAddress(word(slot))) slot += 4;
        if (slot + 4 > high || slot >= position + 4096) break;
        out[found++] = word(slot);
        position = slot + 4;
        frame = position;
        while (frame + 8 <= high && frame < position + 4096 && !frameAt(frame, position)) frame += 4;
    }
    return found;
}

void logGuestStack() {
    unsigned found = 0;
    walkGuestStack([&](uint32_t address) {
        char text[192];
        if (symbolize(address, text, sizeof(text))) {
            log("  guest stack " + std::string(text));
            ++found;
        }
        return found < 32;
    });
}

void exitProcess(uint32_t code) {
    if (code) x86b_crash_report();
    log("guest ended the process with code " + std::to_string(code));
    if (code) logGuestStack();
    if (config.exit_process) config.exit_process(code, config.user);
    std::abort();
}

x86b_gptr mapAligned(size_t size, int protection) {
    constexpr size_t granularity = 65536, page = 4096;
    if (!size || size > uint64_t(UINT32_MAX) + 1 - granularity * 2) return 0;
    const auto bytes = (size + page - 1) & ~(page - 1);
    const auto reserved = bytes + granularity - page;
    const auto raw = x86b_map(0, reserved, protection);
    if (!raw) return 0;
    const uint64_t aligned = (uint64_t(raw) + granularity - 1) & ~(granularity - 1);
    const size_t before = aligned - raw, after = reserved - before - bytes;
    if (before && x86b_unmap(raw, before)) {
        x86b_unmap(raw, reserved);
        return 0;
    }
    if (after && x86b_unmap(aligned + bytes, after)) {
        x86b_unmap(aligned, reserved - before);
        return 0;
    }
    return aligned;
}

x86b_gptr allocate(size_t bytes) {
    if (!bytes || bytes > 0xffff0000) return 0;
    std::lock_guard lock(loaderLock);
    const auto pointer = x86b_map(0, bytes, X86B_PROT_R | X86B_PROT_W);
    if (pointer) allocations.emplace(pointer, bytes);
    return pointer;
}

void release(x86b_gptr pointer) {
    std::lock_guard lock(loaderLock);
    auto entry = allocations.find(pointer);
    if (entry == allocations.end()) return;
    x86b_unmap(entry->first, entry->second);
    allocations.erase(entry);
}

std::string moduleName(std::string_view name) {
    const auto split = name.find_last_of("/\\");
    if (split != name.npos) name.remove_prefix(split + 1);
    std::string key(name);
    for (char &c : key) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (!key.empty() && key.find('.') == key.npos) key += ".dll";
    return key;
}

std::filesystem::path hostPath(std::string_view name) {
    std::string path(name);
    std::replace(path.begin(), path.end(), '\\', '/');
    if (path.starts_with("//?/")) path.erase(0, 4);
    std::filesystem::path root;
    if (path.size() >= 2 && path[1] == ':') {
        const char drive = path[0] | 0x20;
        if (drive == 'z') root = "/";
        else if (drive == 'c') root = std::filesystem::path(binDirectory).parent_path();
        else return {};
        path.erase(0, 2);
        while (!path.empty() && path.front() == '/') path.erase(0, 1);
    } else if (!path.empty() && path.front() == '/') {
        root = "/";
    } else {
        root = currentDirectory;
    }
    const auto relative = std::filesystem::path(path).relative_path();
    if (relative.empty()) return root.lexically_normal();
    const auto full = root / relative;
    std::error_code ec;
    if (std::filesystem::exists(full, ec) ||
        pathconf(full.parent_path().c_str(), _PC_CASE_SENSITIVE) == 0) {
        return full.lexically_normal();
    }

    for (const auto &part : relative) {
        const auto exact = root / part;
        if (part == "." || part == ".." || std::filesystem::exists(exact, ec) ||
            pathconf(root.c_str(), _PC_CASE_SENSITIVE) == 0) {
            root = exact;
            continue;
        }
        auto chosen = part;
        for (std::filesystem::directory_iterator it(root, ec), end; it != end && !ec; it.increment(ec)) {
            const auto candidate = it->path().filename();
            if (!strcasecmp(candidate.c_str(), part.c_str())) {
                chosen = candidate;
                break;
            }
        }
        root /= chosen;
    }
    return root.lexically_normal();
}

std::string windowsPath(const std::filesystem::path &path) {
    std::string result = "Z:" + path.string();
    std::replace(result.begin(), result.end(), '/', '\\');
    return result;
}

std::string readA(x86b_gptr address) {
    if (!address) return {};
    const auto *s = guest<char>(address);
    return {s, strnlen(s, std::min<uint64_t>(32768, (1ULL << 32) - address))};
}

std::string readW(x86b_gptr address) {
    if (!address) return {};
    const auto *s = guest<char16_t>(address);
    size_t count = 0, limit = std::min<uint64_t>(32768, ((1ULL << 32) - address) / 2);
    while (count < limit && s[count]) ++count;
    return fromWide(s, count);
}

std::u16string wide(std::string_view value) {
    if (value.empty()) return {};
    auto s = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8 *>(value.data()),
                                     value.size(), kCFStringEncodingUTF8, false);
    if (!s) return {};
    std::u16string result(CFStringGetLength(s), u'\0');
    CFStringGetCharacters(s, CFRangeMake(0, result.size()), reinterpret_cast<UniChar *>(result.data()));
    CFRelease(s);
    return result;
}

x86b_gptr copyA(std::string_view value) {
    auto address = allocate(value.size() + 1);
    if (address && !value.empty()) memcpy(guest<void>(address), value.data(), value.size());
    return address;
}

x86b_gptr copyW(std::string_view value) {
    auto string = wide(value);
    auto address = allocate((string.size() + 1) * 2);
    if (address) memcpy(guest<void>(address), string.c_str(), (string.size() + 1) * 2);
    return address;
}

uint32_t lastError(x86b_thread *thread) {
    const auto teb = x86b_get_fs_base(thread);
    return teb ? at<uint32_t>(teb, 0x34) : 0;
}

void lastError(x86b_thread *thread, uint32_t code) {
    const auto teb = x86b_get_fs_base(thread);
    if (teb) at<uint32_t>(teb, 0x34) = code;
}

uint32_t slotAlloc(bool fls, x86b_gptr destructor) {
    std::lock_guard lock(loaderLock);
    auto &slots = fls ? flsSlots : tlsSlots;
    for (uint32_t i = 0; i < slots.size(); ++i) {
        if (!slots[i].used) {
            slots[i] = {true, destructor};
            return i;
        }
    }
    return Invalid;
}

bool slotFree(bool fls, uint32_t index) {
    std::lock_guard lock(loaderLock);
    auto &slots = fls ? flsSlots : tlsSlots;
    if (index >= slots.size() || !slots[index].used) return false;
    const auto callback = slots[index].destructor;
    slots[index] = {};
    for (auto *thread : threads) {
        if (fls) {
            const auto value = thread->fls[index];
            thread->fls[index] = 0;
            if (callback && value && !inspectOnly) call(callback, X86B_STDCALL, X86B_RET_NONE, {value});
        } else if (index < 64) {
            at<x86b_gptr>(thread->teb, 0xe10 + index * 4) = 0;
        } else {
            at<x86b_gptr>(thread->tlsExpansion, (index - 64) * 4) = 0;
        }
    }
    return true;
}

bool slotSet(x86b_thread *core, bool fls, uint32_t index, x86b_gptr value) {
    std::lock_guard lock(loaderLock);
    auto *thread = static_cast<Thread *>(x86b_thread_user(core));
    const auto &slots = fls ? flsSlots : tlsSlots;
    if (!thread || index >= slots.size() || !slots[index].used) return false;
    if (fls) thread->fls[index] = value;
    else if (index < 64) at<x86b_gptr>(thread->teb, 0xe10 + index * 4) = value;
    else at<x86b_gptr>(thread->tlsExpansion, (index - 64) * 4) = value;
    return true;
}

bool slotGet(x86b_thread *core, bool fls, uint32_t index, x86b_gptr &value) {
    std::lock_guard lock(loaderLock);
    const auto *thread = static_cast<Thread *>(x86b_thread_user(core));
    const auto &slots = fls ? flsSlots : tlsSlots;
    if (!thread || index >= slots.size() || !slots[index].used) return false;
    if (fls) value = thread->fls[index];
    else if (index < 64) value = at<x86b_gptr>(thread->teb, 0xe10 + index * 4);
    else value = at<x86b_gptr>(thread->tlsExpansion, (index - 64) * 4);
    return true;
}

Module *find(x86b_gptr base) {
    for (const auto &module : modules) if (module->base == base) return module.get();
    return nullptr;
}

Module *find(std::string_view name) {
    const auto key = moduleName(name);
    for (const auto &module : modules) if (module->name == key) return module.get();
    return nullptr;
}

Module *containing(x86b_gptr address) {
    for (const auto &module : modules)
        if (address >= module->base && address - module->base < module->size) return module.get();
    for (const auto &stub : stubs) {
        if (stub->address != address) continue;
        return find(stub->qualified.substr(0, stub->qualified.find('!')));
    }
    return nullptr;
}

void rebuildLists() {
    const auto ldr = at<x86b_gptr>(peb, 0x0c);
    for (unsigned list = 0; list < 3; ++list) {
        const auto head = ldr + 0x0c + list * 8;
        x86b_gptr prev = head;
        for (auto &module : modules) {
            if (!module->ldr || (module->executable && list == 2)) continue;
            const auto link = module->ldr + list * 8;
            at<x86b_gptr>(prev, 0) = link;
            at<x86b_gptr>(link, 4) = prev;
            prev = link;
        }
        at<x86b_gptr>(prev, 0) = head;
        at<x86b_gptr>(head, 4) = prev;
    }
}

bool createLdrEntry(Module &module) {
    constexpr uint32_t entrySize = 0x80;
    const auto path = wide(windowsPath(module.path));
    const auto name = wide(module.name);
    const auto bytes = entrySize + (path.size() + name.size() + 2) * 2;
    auto entry = allocate(bytes);
    if (!entry) return false;
    module.ldr = entry;
    at<x86b_gptr>(entry, 0x18) = module.base;
    at<x86b_gptr>(entry, 0x1c) = module.entry;
    at<uint32_t>(entry, 0x20) = static_cast<uint32_t>(module.size);
    const auto writeString = [&](size_t offset, x86b_gptr address, const std::u16string &value) {
        at<uint16_t>(entry, offset) = value.size() * 2;
        at<uint16_t>(entry, offset + 2) = (value.size() + 1) * 2;
        at<x86b_gptr>(entry, offset + 4) = address;
        memcpy(guest<void>(address), value.c_str(), (value.size() + 1) * 2);
    };
    writeString(0x24, entry + entrySize, path);
    writeString(0x2c, entry + entrySize + (path.size() + 1) * 2, name);
    rebuildLists();
    return true;
}

bool builtin(std::string_view dll) {
    return dll == "ntdll.dll" || dll == "kernelbase.dll" || win32Table(dll).size || sourceTable(dll).size;
}

bool createStubImage(Module &module) {
    module.size = HostPage;
    module.base = mapAligned(module.size, X86B_PROT_R | X86B_PROT_W);
    if (!module.base) return false;
    // Minimal PE headers let CRT image probes recognize the module handle.
    at<uint16_t>(module.base, 0) = 0x5a4d;
    at<uint32_t>(module.base, 0x3c) = 0x80;
    at<uint32_t>(module.base, 0x80) = 0x4550;
    at<uint16_t>(module.base, 0x84) = 0x14c;
    at<uint16_t>(module.base, 0x94) = 224;
    at<uint16_t>(module.base, 0x96) = module.executable ? 0x102 : 0x2102;
    at<uint16_t>(module.base, 0x98) = 0x10b;
    at<uint32_t>(module.base, 0xb4) = module.base;
    at<uint32_t>(module.base, 0xb8) = 4096;
    at<uint32_t>(module.base, 0xd0) = module.size;
    at<uint32_t>(module.base, 0xd4) = 4096;
    at<uint32_t>(module.base, 0xf4) = 16;
    return x86b_protect(module.base, module.size, X86B_PROT_R) == 0;
}

x86b_gptr exportAddress(Module &module, const char *name, unsigned ordinal,
                       x86bp_binding &binding, unsigned depth) {
    const std::string_view key = name ? name : "";
    if (depth > 32) return 0;
    if (config.resolve) {
        if (auto address = config.resolve(module.name.c_str(), name, ordinal, config.user)) {
            binding = X86BP_RESOLVED;
            return address;
        }
    }
    if (module.builtin) {
        if (name) {
            if (auto address = win32Data(module.name, key)) {
                binding = X86BP_RESOLVED;
                return address;
            }
            if (auto address = sourceData(module.name, key)) {
                binding = key == "g_pThreadPool" || key == "g_Telemetry" || key == "vtune" ||
                          key == "g_pSteamClientGameServer" ? X86BP_STUBBED : X86BP_RESOLVED;
                return address;
            }
        }
        for (const auto &stub : stubs) {
            if (stub->address && stub->qualified.starts_with(module.name + "!") &&
                (name ? (stub->api->name && key == stub->api->name) : ordinal == stub->api->ordinal)) {
                binding = stub->api->handler ? X86BP_RESOLVED : X86BP_STUBBED;
                return stub->address;
            }
        }
        for (auto table : {win32Table(module.name), sourceTable(module.name)}) {
            for (size_t i = 0; i < table.size; ++i) {
                const auto &api = table.data[i];
                if (name ? (!api.name || key != api.name) : (!ordinal || ordinal != api.ordinal)) continue;
                auto stub = std::make_unique<Stub>();
                stub->api = &api;
                stub->qualified = module.name + "!" + (api.name ? api.name : "#" + std::to_string(ordinal));
                stub->address = x86b_make_host_stub(dispatch, stub.get(), stub->qualified.c_str());
                if (!stub->address) return 0;
                binding = api.handler ? X86BP_RESOLVED : X86BP_STUBBED;
                const auto address = stub->address;
                stubs.push_back(std::move(stub));
                return address;
            }
        }
        return 0;
    }
    for (const auto &symbol : module.exports) {
        if (name ? symbol.name != key : ordinal != symbol.ordinal) continue;
        if (symbol.address) {
            binding = X86BP_RESOLVED;
            return symbol.address;
        }
        const auto split = symbol.forwarder.rfind('.');
        if (split == std::string::npos || split + 1 == symbol.forwarder.size()) return 0;
        const auto dll = symbol.forwarder.substr(0, split);
        const auto target = symbol.forwarder.substr(split + 1);
        unsigned number = 0;
        if (target.front() == '#') {
            const auto end = target.data() + target.size();
            const auto parse = std::from_chars(target.data() + 1, end, number);
            if (parse.ec != std::errc() || parse.ptr != end || !number || number > 65535) return 0;
        }
        auto *dependency = acquire(dll);
        if (!dependency) return 0;
        const auto address = exportAddress(*dependency, number ? nullptr : target.c_str(), number, binding, depth + 1);
        if (!address || !addDependency(module, *dependency)) unload(*dependency);
        return address;
    }
    return 0;
}

namespace {
struct DelayStub {
    x86b_gptr owner;
    size_t index;
    x86b_gptr target = 0;
    std::string qualified;
};
std::vector<std::unique_ptr<DelayStub>> delayStubs;

uint32_t delayDispatch(x86b_thread *thread, void *context) {
    std::lock_guard lock(loaderLock);
    auto &stub = *static_cast<DelayStub *>(context);
    auto *owner = stub.owner ? find(stub.owner) : nullptr;
    if (!owner) {
        log("delay call after unload: " + stub.qualified);
        std::abort();
    }
    if (!stub.target) {
        auto &import = owner->imports[stub.index];
        auto *dependency = acquire(import.dll);
        const auto &symbol = import.symbol;
        const char *name = symbol.name.empty() ? nullptr : symbol.name.c_str();
        import.binding = X86BP_MISSING;
        if (dependency) {
            stub.target = exportAddress(*dependency, name, symbol.ordinal, import.binding);
            if (!stub.target || !addDependency(*owner, *dependency)) unload(*dependency);
        }
        if (!stub.target) {
            log("unresolved delay import: " + stub.qualified);
            // Windows uses 0xc06d007e or 0xc06d007f here. This path currently
            // treats failure as fatal because it cannot produce DelayLoadInfo.
            std::abort();
        }
        if (import.delayModule) at<x86b_gptr>(import.delayModule, 0) = dependency->base;
    }
    x86b_cpu_context saved{};
    x86b_get_context(thread, &saved);
    saved.eip = stub.target;
    x86b_resume(thread, &saved);
    return 0;
}

bool bindDelay(Module &module, size_t index) {
    auto &import = module.imports[index];
    auto stub = std::make_unique<DelayStub>();
    stub->owner = module.base;
    stub->index = index;
    const auto &symbol = import.symbol;
    stub->qualified = module.name + " delay import " + import.dll + "!" +
        (symbol.name.empty() ? "#" + std::to_string(symbol.ordinal) : symbol.name);
    const auto address = x86b_make_host_stub(delayDispatch, stub.get(), stub->qualified.c_str());
    if (!address) return false;
    at<x86b_gptr>(symbol.address, 0) = address;
    import.binding = X86BP_STUBBED;
    delayStubs.push_back(std::move(stub));
    return true;
}
} // namespace

// The directory of the module whose imports are being bound: Source loads game DLLs with
// LOAD_WITH_ALTERED_SEARCH_PATH, so Windows finds their own dependencies (Entropy : Zero 2's
// discord-rpc.dll beside client.dll) in that directory first.
static std::vector<std::filesystem::path> importerDirectories;

bool bindImports(Module &module) {
    std::unordered_map<std::string, Module *> dependencies;
    importerDirectories.push_back(std::filesystem::path(module.path).parent_path());
    struct Pop { ~Pop() { importerDirectories.pop_back(); } } pop;
    for (size_t index = 0; index < module.imports.size(); ++index) {
        auto &import = module.imports[index];
        if (import.delayed && !inspectOnly) {
            if (!bindDelay(module, index)) {
                error(module.name + ": cannot create delay-import stub");
                return false;
            }
            continue;
        }
        const auto dll = moduleName(import.dll);
        const auto [position, inserted] = dependencies.emplace(dll, nullptr);
        if (inserted) {
            position->second = acquire(dll);
            if (position->second && !addDependency(module, *position->second)) unload(*position->second);
        }
        const auto &symbol = import.symbol;
        const char *name = symbol.name.empty() ? nullptr : symbol.name.c_str();
        auto *dependency = position->second;
        x86b_gptr address = 0;
        if (dependency) address = exportAddress(*dependency, name, symbol.ordinal, import.binding);
        else if (config.resolve) {
            address = config.resolve(dll.c_str(), name, symbol.ordinal, config.user);
            if (address) import.binding = X86BP_RESOLVED;
        }
        if (!address && !inspectOnly) {
            error(module.name + ": missing " + dll + "!" + (name ? name : "#" + std::to_string(symbol.ordinal)));
            return false;
        }
        at<x86b_gptr>(symbol.address, 0) = address;
    }
    return true;
}

Module *acquire(std::string_view name) {
    const auto key = moduleName(name);
    if (key.empty()) return nullptr;
    if (auto *module = find(key)) {
        if (retiring.contains(module->base)) return nullptr;
        ++module->refs;
        return module;
    }
    auto module = std::make_unique<Module>();
    auto &m = *module;
    m.name = key;
    const bool explicitPath = name.find_first_of("/\\:") != name.npos;
    const bool sourceShim = sourceTable(key).size != 0;
    const auto search = [&](const std::filesystem::path &directory) {
        return hostPath(windowsPath(directory / key));
    };
    std::error_code ec;
    const bool system = key.starts_with("api-ms-win-") || key.starts_with("ext-ms-win-") ||
                        (builtin(key) && !sourceShim);
    if (explicitPath) {
        m.path = hostPath(name);
    } else if (!system && !sourceShim && !importerDirectories.empty() &&
               std::filesystem::is_regular_file(search(importerDirectories.back()), ec)) {
        m.path = search(importerDirectories.back());
    } else if (!guestBinDirectory.empty()) {
        m.path = search(guestBinDirectory);
        if (!std::filesystem::is_regular_file(m.path, ec))
            m.path = search(binDirectory);
    } else {
        m.path = search(binDirectory);
    }
    const bool disk = !system && (!sourceShim || !guestBinDirectory.empty()) &&
                      std::filesystem::is_regular_file(m.path, ec);
    if (!disk) {
        if (!system && !sourceShim &&
            (!config.has_module || !config.has_module(key.c_str(), config.user))) {
            error("module not found: " + std::string(name));
            return nullptr;
        }
        m.builtin = true;
        m.pinned = system || sourceShim;
        m.path = std::filesystem::path("/Windows/System32") / key;
    }
    m.loading = true;
    if (!(m.builtin ? createStubImage(m) : loadImage(m))) {
        if (m.base) x86b_unmap(m.base, m.size);
        return nullptr;
    }
    modules.push_back(std::move(module));
    const auto init = [&] {
        if (!createLdrEntry(m)) { error(m.name + ": cannot allocate loader entry"); return false; }
        if (!m.builtin && !bindImports(m)) return false;
        if (!m.builtin && !protectImage(m)) { error(m.name + ": cannot protect image sections"); return false; }
        for (auto *thread : threads) {
            if (installTls(*thread, m)) continue;
            error(m.name + ": cannot allocate static TLS");
            return false;
        }
        if (!notify(m, 1)) {
            notify(m, 0);
            error(m.name + ": DLL_PROCESS_ATTACH returned FALSE");
            return false;
        }
        m.attached = true;
        attachOrder.push_back(m.base);
        return true;
    };
    if (!init()) {
        const auto reason = message;
        m.pinned = false;
        m.refs = 1;
        unload(m);
        error(reason);
        return nullptr;
    }
    m.loading = false;
    return &m;
}

bool unload(Module &module) {
    if (module.pinned) {
        if (module.refs > 1) --module.refs;
        return true;
    }
    if (retiring.contains(module.base)) return false;
    if (--module.refs) return true;
    const auto base = module.base;
    retiring.insert(base);
    if (module.attached) {
        module.attached = false;
        notify(module, 0);
    }
    for (auto *thread : threads) removeTls(*thread, module);
    auto dependencies = std::move(module.dependencies);
    for (auto &stub : delayStubs) if (stub->owner == base) stub->owner = 0;
    release(module.ldr);
    x86b_unmap(module.base, module.size);
    std::erase(attachOrder, base);
    std::erase_if(modules, [&](const auto &entry) { return entry->base == base; });
    rebuildLists();
    for (auto it = dependencies.rbegin(); it != dependencies.rend(); ++it)
        if (auto *dependency = find(*it)) unload(*dependency);
    retiring.erase(base);
    return true;
}

x86b_value call(x86b_gptr fn, x86b_conv conv, x86b_ret result,
                std::initializer_list<uint32_t> words, x86b_gptr self) {
    const x86b_call_desc description{conv, result, self, 0, 0, words.begin(),
                                      static_cast<uint32_t>(words.size())};
    return x86b_call(fn, &description);
}
} // namespace pe

using namespace pe;
int x86bp_init(const x86bp_config *options) {
    std::lock_guard lock(loaderLock);
    if (peb || !options || !options->bin_directory) return -1;
    config = *options;
    inspectOnly = config.inspect_only;
    binDirectory = std::filesystem::absolute(config.bin_directory).lexically_normal().string();
    guestBinDirectory = config.guest_bin_directory
        ? std::filesystem::absolute(config.guest_bin_directory).lexically_normal()
        : std::filesystem::path{};
    currentDirectory = config.current_directory
        ? std::filesystem::absolute(config.current_directory).lexically_normal()
        : std::filesystem::path(binDirectory).parent_path();
    executable = config.executable ? config.executable : (currentDirectory / "hl2.exe").string();
    commandLine = config.command_line ? config.command_line : '"' + windowsPath(executable) + '"';
    peb = allocate(4096);
    const auto ldr = allocate(4096);
    const auto params = allocate(4096);
    auto image = std::make_unique<Module>();
    image->builtin = image->pinned = image->executable = true;
    image->name = moduleName(executable);
    image->path = executable;
    if (!peb || !ldr || !params || !createStubImage(*image)) {
        if (image->base) x86b_unmap(image->base, image->size);
        x86bp_shutdown();
        return -1;
    }
    mainModule = image->base;
    at<x86b_gptr>(peb, 8) = mainModule;
    at<x86b_gptr>(peb, 0x0c) = ldr;
    at<x86b_gptr>(peb, 0x10) = params;
    at<x86b_gptr>(peb, 0x18) = 0x100; // GetProcessHeap pseudo-handle
    at<uint32_t>(peb, 0xa4) = 6;
    at<uint32_t>(peb, 0xa8) = 1;
    at<uint16_t>(peb, 0xac) = 7601;
    at<uint16_t>(peb, 0xae) = 0x100;
    at<uint32_t>(peb, 0xb0) = 2;
    at<uint32_t>(ldr, 0) = 0x30;
    at<uint8_t>(ldr, 4) = 1;
    for (const auto &[offset, value] : std::array<std::pair<size_t, std::string>, 2>{
             {{0x38, windowsPath(executable)}, {0x40, commandLine}}}) {
        const auto address = copyW(value);
        if (!address) {
            x86b_unmap(image->base, image->size);
            x86bp_shutdown();
            return -1;
        }
        const auto count = pe::wide(value).size() * 2;
        at<uint16_t>(params, offset) = static_cast<uint16_t>(count);
        at<uint16_t>(params, offset + 2) = static_cast<uint16_t>(count + 2);
        at<x86b_gptr>(params, offset + 4) = address;
    }
    modules.push_back(std::move(image));
    if (!createLdrEntry(*modules.back())) {
        x86bp_shutdown();
        return -1;
    }
    x86b_set_symbolizer(symbolize);
    x86b_set_thread_hook(threadHook);
    if (!installSeh() || !installThreadShim() || !x86b_current_thread()) {
        x86bp_shutdown();
        return -1;
    }
    // Also support a core thread created by the embedding application before PE init.
    auto *core = x86b_current_thread();
    if (!x86b_thread_user(core)) threadHook(core, 1);
    return 0;
}

void x86bp_shutdown(void) {
    std::lock_guard lock(loaderLock);
    const auto order = attachOrder;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        if (auto *module = find(*it); module && module->attached) {
            module->attached = false;
            notify(*module, 0);
        }
    }
    x86b_set_thread_hook(nullptr);
    x86b_set_symbolizer(nullptr);
    x86b_set_fault_hook(nullptr);
    while (!threads.empty()) threadHook(threads.back()->core, 0);
    for (const auto &module : modules) x86b_unmap(module->base, module->size);
    modules.clear();
    attachOrder.clear();
    clearSeh();
    clearShim();
    clearSource();
    while (!allocations.empty()) release(allocations.begin()->first);
    for (auto &stub : stubs) stub->address = 0;
    for (auto &stub : delayStubs) stub->owner = 0;
    tlsSlots.fill({});
    flsSlots.fill({});
    peb = mainModule = 0;
    initialThread = nullptr;
}

x86b_gptr x86bp_load_executable(void) {
    std::lock_guard lock(loaderLock);
    message.clear();
    auto *stub = peb ? find(mainModule) : nullptr;
    if (!stub || !stub->builtin || modules.size() != 1) {
        error("the executable must be loaded once, before any DLL");
        return 0;
    }
    auto module = std::make_unique<Module>();
    auto &m = *module;
    m.executable = m.pinned = m.loading = true;
    m.name = stub->name;
    m.path = hostPath(executable);
    if (!loadImage(m)) {
        if (m.base) x86b_unmap(m.base, m.size);
        return 0;
    }
    release(stub->ldr);
    x86b_unmap(stub->base, stub->size);
    modules.clear();
    modules.push_back(std::move(module));
    mainModule = m.base;
    at<x86b_gptr>(peb, 8) = mainModule;
    if (!createLdrEntry(m) || !bindImports(m) || !protectImage(m)) {
        if (message.empty()) error(m.name + ": cannot prepare the executable");
        return 0;
    }
    for (auto *thread : threads) {
        if (installTls(*thread, m)) continue;
        error(m.name + ": cannot allocate static TLS");
        return 0;
    }
    m.attached = true;
    m.loading = false;
    return m.entry;
}

x86b_gptr x86bp_load(const char *path) {
    std::lock_guard lock(loaderLock);
    message.clear();
    auto *module = peb && path ? acquire(path) : nullptr;
    if (module) message.clear();
    return module ? module->base : 0;
}

int x86bp_free(x86b_gptr handle) {
    std::lock_guard lock(loaderLock);
    auto *module = find(handle);
    return module && unload(*module);
}

x86b_gptr x86bp_proc(x86b_gptr handle, const char *name, unsigned ordinal) {
    std::lock_guard lock(loaderLock);
    auto *module = find(handle);
    x86bp_binding binding = X86BP_MISSING;
    return module && (name || ordinal) ? exportAddress(*module, name, ordinal, binding) : 0;
}

x86b_gptr x86bp_module(const char *name) {
    std::lock_guard lock(loaderLock);
    auto *module = name ? find(name) : find(mainModule);
    return module ? module->base : 0;
}

const char *x86bp_error(void) { return message.c_str(); }

void x86bp_imports(x86b_gptr handle, x86bp_import_visitor visit, void *user) {
    if (!visit) return;
    std::vector<std::pair<Import, x86b_gptr>> entries;
    {
        std::lock_guard lock(loaderLock);
        auto *module = find(handle);
        if (!module) return;
        entries.reserve(module->imports.size());
        for (const auto &import : module->imports)
            entries.emplace_back(import, at<x86b_gptr>(import.symbol.address, 0));
    }
    for (const auto &[import, address] : entries) {
        visit(import.dll.c_str(), import.symbol.name.empty() ? nullptr : import.symbol.name.c_str(),
              import.symbol.ordinal, import.binding, address, user);
    }
}
