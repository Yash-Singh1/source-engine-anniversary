#include "internal.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace pe {
namespace {
std::recursive_mutex sourceLock;
std::unordered_map<std::string, x86b_gptr> data;
std::unordered_map<x86b_gptr, std::shared_ptr<std::shared_mutex>> rwlocks;
// A CThread's Win32 thread handle; a CWorkerThread also has its call channel (manual-reset
// events, as tier0 makes them) and the call's parameter, functor and reply.
struct ThreadState {
    uint32_t handle = 0, send = 0, complete = 0, param = 0, functor = 0;
    int32_t reply = 0;
    x86b_gptr callHandle = 0;
};
std::unordered_map<x86b_gptr, ThreadState> workers;
struct UniformStream {
    static constexpr uint32_t Modulus = 2147483647;
    std::array<uint32_t, 32> shuffle{};
    uint32_t state = 1, sample = 0;

    void seed(int32_t value) {
        state = std::max<int64_t>(1, std::abs(int64_t(value))) % Modulus;
        if (!state) state = 1;
        sample = 0;
    }
    uint32_t step() {
        const auto next = [&] { return (state = uint64_t(state) * 16807 % Modulus); };
        if (!sample) {
            for (unsigned n = shuffle.size() + 8; n--;) {
                next();
                if (n < shuffle.size()) shuffle[n] = state;
            }
            sample = shuffle[0];
        }
        const auto index = sample / (1 + (Modulus - 1) / shuffle.size());
        sample = shuffle[index];
        shuffle[index] = next();
        return sample;
    }
    float unit() { return std::min(float(double(step()) / Modulus), float(1.0 - 1.2e-7)); }
};
std::unordered_map<x86b_gptr, UniformStream> streams;
std::unordered_map<std::string, uint32_t> keyIds;
std::vector<x86b_gptr> keyNames;
std::unordered_map<std::string, x86b_gptr> counters;
std::vector<x86b_gptr> commandWords;
x86b_gptr memAlloc, commandObject, keyObject, commandText, randomTable, threadTable,
          workerTable, workerEntry, cpuInfo, noThreadedLoader;
std::atomic<bool> benchmark;
std::atomic<uint32_t> lastFailed;
uint64_t mainId;
thread_local std::vector<x86b_gptr> scratch;
constexpr uint64_t guestClock = 1000000000;

uint64_t threadId() {
    uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    return tid;
}

x86b_gptr self(x86b_thread *thread) { return x86b_get_reg(thread, X86B_ECX); }

// The guest's printf format in argument `index` applied to the arguments after it, by the
// guest's msvcrt.
std::string guestFormat(x86b_thread *t, unsigned index) {
    const auto format = arg(t, index);
    const auto count = win32("msvcrt.dll", "_vscprintf"), print = win32("msvcrt.dll", "_vsnprintf");
    if (!format || !count || !print) return readA(format);
    const auto args = x86b_get_reg(t, X86B_ESP) + 4 * (index + 2);
    const auto length = int32_t(call(count, X86B_CDECL, X86B_RET_U32, {format, args}).u32);
    if (length <= 0) return {};
    const auto buffer = heapAlloc(size_t(length) + 1);
    if (!buffer) return {};
    call(print, X86B_CDECL, X86B_RET_U32, {buffer, uint32_t(length) + 1, format, args});
    std::string text(guest<const char>(buffer), size_t(length));
    heapFree(buffer);
    return text;
}

// A word that follows a call instruction in a loaded module's code.
bool returnAddress(uint32_t address) {
    uint32_t size = 0;
    const auto base = moduleOf(address, &size);
    if (!base || address - base < 0x1000 + 7) return false;
    const auto *code = guest<uint8_t>(address);
    // E8 rel32, or the FF /2 encodings.
    const auto indirect = [&](int back) { return code[-back] == 0xff && (code[1 - back] & 0x38) == 0x10; };
    return code[-5] == 0xe8 || indirect(2) || indirect(3) || indirect(6) || indirect(7);
}

// Up to `max` return addresses from the calling thread's guest stack. Follows EBP frames;
// where a module has no frame pointers, takes the next return address on the stack and looks
// above it for the next frame record ([ebp] = older frame, [ebp+4] = return address).
unsigned captureGuestStack(uint32_t *out, unsigned max) {
    auto *thread = x86b_current_thread();
    x86b_gptr low = 0, high = 0;
    if (!max || !thread || x86b_stack_bounds(thread, &low, &high)) return 0;
    x86b_cpu_context context{};
    x86b_get_context(thread, &context);
    const auto word = [](uint64_t slot) { return at<uint32_t>(static_cast<x86b_gptr>(slot), 0); };
    const auto frameAt = [&](uint64_t frame, uint64_t floor) {
        return frame >= floor && frame >= low && frame + 8 <= high && word(frame) > frame &&
               word(frame) + 8 <= high && returnAddress(word(frame + 4));
    };
    unsigned found = 0;
    uint64_t position = context.reg[X86B_ESP], frame = context.reg[X86B_EBP];
    if (position < low || position + 4 > high) return 0;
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
uint32_t returnTime(x86b_thread *t, double value) { x86b_set_st0(t, value); return 0; }
uint32_t returnWide(x86b_thread *t, uint64_t value) {
    x86b_set_reg(t, X86B_EDX, value >> 32);
    return value;
}
template<class T> T native(const char *name) {
    return reinterpret_cast<T>(dlsym(RTLD_DEFAULT, name));
}

struct Method {
    const char *name;
    uint8_t words;
    Handler handler;
    uint32_t failure = 0;
    x86b_ret result = X86B_RET_U32;
    x86b_conv conv = X86B_THISCALL;
};

uint32_t methodStub(x86b_thread *t, void *context) {
    const auto &method = *static_cast<const Method *>(context);
    if (std::getenv("X86BP_TRACE")) {
        fprintf(stderr, "method %s self=%08x", method.name, self(t));
        for (uint8_t i = 0; i < method.words; ++i) fprintf(stderr, " %08x", arg(t, i));
        fputc('\n', stderr);
    }
    auto result = method.failure;
    if (method.handler) {
        const Api api{method.name, 0, method.words, method.conv, method.handler};
        result = method.handler(t, api);
    } else {
        static std::mutex warningsLock;
        static std::unordered_set<const Method *> warnings;
        {
            std::lock_guard lock(warningsLock);
            if (warnings.insert(&method).second) log(std::string("unsupported guest method: ") + method.name);
        }
        if (method.result == X86B_RET_DOUBLE || method.result == X86B_RET_FLOAT) x86b_set_st0(t, 0);
    }
    if (method.result != X86B_RET_NONE) x86b_set_reg(t, X86B_EAX, result);
    return method.conv == X86B_CDECL ? 0 : method.words * 4;
}

x86b_gptr table(const Method *methods, size_t count) {
    const auto address = heapAlloc(count * 4);
    if (!address) return 0;
    for (size_t i = 0; i < count; ++i) {
        const auto fn = x86b_make_host_stub(methodStub, const_cast<Method *>(methods + i), methods[i].name);
        if (!fn) { heapFree(address); return 0; }
        at<x86b_gptr>(address, i * 4) = fn;
    }
    return address;
}

template<size_t N> x86b_gptr object(const Method (&methods)[N]) {
    auto vtable = table(methods, N);
    if (!vtable) return 0;
    auto address = heapAlloc(4);
    if (!address) { heapFree(vtable); return 0; }
    at<x86b_gptr>(address, 0) = vtable;
    return address;
}

uint32_t memApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "GetSize") return arg(t, 0) ? heapSize(arg(t, 0)) : 0;
    if (name == "MemoryAllocFailed") return lastFailed;
    if (name == "CrtIsValidHeapPointer" || name == "CrtIsValidPointer") return heapSize(arg(t, 0)) != Invalid;
    if (name.starts_with("Free")) { heapFree(arg(t, 0)); return 0; }
    if (name == "GetVersion" || name == "CrtCheckMemory") return 1;
    if (name == "heapchk") return -2; // _HEAPOK
    if (name == "Alloc" || name == "Realloc") {
        const auto size = arg(t, name == "Alloc" ? 0 : 1);
        const auto pointer = name == "Alloc" ? heapAlloc(size) : heapRealloc(arg(t, 0), size);
        if (!pointer) lastFailed = size;
        return pointer;
    }
    return 0;
}

constexpr Method memMethods[] = {
    // The shipped MSVC binaries interleave overloads, with debug overloads first.
    {"Alloc", 3, memApi}, {"Alloc", 1, memApi},
    {"Realloc", 4, memApi}, {"Realloc", 2, memApi},
    {"Free", 3, memApi}, {"Free", 1, memApi},
    {"Expand_NoLongerSupported", 4, nullptr}, {"Expand_NoLongerSupported", 2, nullptr},
    {"GetSize", 1, memApi},
    {"PushAllocDbgInfo", 2, nullptr}, {"PopAllocDbgInfo", 0, nullptr},
    {"CrtSetBreakAlloc", 1, nullptr}, {"CrtSetReportMode", 2, nullptr},
    {"CrtIsValidHeapPointer", 1, memApi}, {"CrtIsValidPointer", 3, memApi},
    {"CrtCheckMemory", 0, memApi}, {"CrtSetDbgFlag", 1, nullptr},
    {"CrtMemCheckpoint", 1, nullptr}, {"DumpStats", 0, nullptr},
    {"DumpStatsFileBase", 1, nullptr}, {"CrtSetReportFile", 2, nullptr},
    {"CrtSetReportHook", 1, nullptr}, {"CrtDbgReport", 5, nullptr},
    {"heapchk", 0, memApi}, {"IsDebugHeap", 0, nullptr},
    {"GetActualDbgInfo", 2, nullptr}, {"RegisterAllocation", 5, nullptr},
    {"RegisterDeallocation", 5, nullptr}, {"GetVersion", 0, memApi},
    {"CompactHeap", 0, nullptr}, {"SetAllocFailHandler", 1, nullptr},
    {"DumpBlockStats", 1, nullptr}, {"MemoryAllocFailed", 0, memApi},
    {"GetDebugInfoSize", 0, nullptr}, {"SaveDebugInfo", 1, nullptr},
    {"RestoreDebugInfo", 1, nullptr}, {"InitDebugInfo", 3, nullptr},
    {"GlobalMemoryStatus", 2, nullptr},
};

x86b_gptr guestString(std::string_view value) {
    const auto result = heapAlloc(value.size() + 1);
    if (result) {
        if (!value.empty()) memcpy(guest<void>(result), value.data(), value.size());
        at<char>(result, value.size()) = 0;
    }
    return result;
}

std::string lower(std::string value) {
    for (auto &c : value) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return value;
}

void parseCommand(std::string_view text) {
    commandText = guestString(text);
    commandWords.clear();
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        if (i == text.size()) break;
        std::string word;
        bool quoted = false;
        while (i < text.size() && (quoted || (text[i] != ' ' && text[i] != '\t'))) {
            size_t slashes = 0;
            while (i < text.size() && text[i] == '\\') { ++slashes; ++i; }
            if (i < text.size() && text[i] == '"') {
                word.append(slashes / 2, '\\');
                if (slashes & 1) word += '"';
                else quoted = !quoted;
                ++i;
            } else {
                word.append(slashes, '\\');
                if (i < text.size() && (quoted || (text[i] != ' ' && text[i] != '\t')))
                    word += text[i++];
            }
        }
        commandWords.push_back(guestString(word));
    }
}

void rebuildCommand() {
    std::string result;
    for (auto word : commandWords) {
        if (!result.empty()) result += ' ';
        const auto text = readA(word);
        if (text.find_first_of(" \t") != text.npos) result += '"' + text + '"';
        else result += text;
    }
    commandText = guestString(result);
}

uint32_t cmdApi(x86b_thread *t, const Api &api) {
    std::lock_guard lock(sourceLock);
    const std::string_view name(api.name);
    if (name == "CreateCmdLine") { parseCommand(readA(arg(t, 0))); return 0; }
    if (name == "CreateCmdLineArgv") {
        commandWords.clear();
        if (!arg(t, 1) || arg(t, 0) > 16384) return 0;
        for (uint32_t i = 0; i < arg(t, 0); ++i)
            commandWords.push_back(guestString(readA(at<x86b_gptr>(arg(t, 1), i * 4))));
        rebuildCommand();
        return 0;
    }
    if (!commandText) parseCommand(readA(kernel32("GetCommandLineA", {})));
    if (name == "GetCmdLine") return commandText;
    if (name == "ParmCount") return commandWords.size();
    if (name == "GetParm" || name == "SetParm") {
        const auto index = arg(t, 0);
        if (index >= commandWords.size()) return 0;
        if (name == "GetParm") return commandWords[index];
        commandWords[index] = guestString(readA(arg(t, 1)));
        rebuildCommand();
        return 0;
    }
    auto key = lower(readA(arg(t, 0)));
    size_t i = 1;
    for (; i < commandWords.size(); ++i) if (lower(readA(commandWords[i])) == key) break;
    const bool matched = i < commandWords.size();
    const auto value = matched && i + 1 < commandWords.size() ? commandWords[i + 1] : 0;
    const auto text = readA(value);
    const bool hasValue = value && !text.starts_with('-') && !text.starts_with('+');
    if (name == "FindParm") return matched ? i : 0;
    if (name == "CheckParm") {
        if (arg(t, 1)) at<x86b_gptr>(arg(t, 1), 0) = hasValue ? value : 0;
        return matched ? commandWords[i] : 0;
    }
    if (name == "ParmValue") return hasValue ? value : arg(t, 1);
    if (name == "ParmValueInt") return hasValue ? strtol(text.c_str(), nullptr, 10) : arg(t, 1);
    if (name == "ParmValueFloat") return returnTime(t, hasValue ? strtof(text.c_str(), nullptr) :
                                                     std::bit_cast<float>(arg(t, 1)));
    if (matched) commandWords.erase(commandWords.begin() + i, commandWords.begin() + i + 1 + hasValue);
    if (name == "AppendParm") {
        commandWords.push_back(guestString(readA(arg(t, 0))));
        if (arg(t, 1)) commandWords.push_back(guestString(readA(arg(t, 1))));
    }
    rebuildCommand();
    return 0;
}

constexpr Method cmdMethods[] = {
    {"CreateCmdLineArgv", 2, cmdApi}, {"CreateCmdLine", 1, cmdApi}, {"GetCmdLine", 0, cmdApi},
    {"CheckParm", 2, cmdApi}, {"RemoveParm", 1, cmdApi}, {"AppendParm", 2, cmdApi},
    {"ParmValueFloat", 2, cmdApi}, {"ParmValueInt", 2, cmdApi}, {"ParmValue", 2, cmdApi},
    {"ParmCount", 0, cmdApi}, {"FindParm", 1, cmdApi}, {"GetParm", 1, cmdApi}, {"SetParm", 2, cmdApi},
};

uint32_t keysApi(x86b_thread *t, const Api &api) {
    std::lock_guard lock(sourceLock);
    const std::string_view name(api.name);
    if (name == "AllocKeyValuesMemory") return heapAlloc(arg(t, 0), true);
    if (name == "FreeKeyValuesMemory") { heapFree(arg(t, 0)); return 0; }
    if (name == "GetStringForSymbol") {
        const auto id = arg(t, 0);
        return id < keyNames.size() ? keyNames[id] : 0;
    }
    if (name != "GetSymbolForString") return 0;
    if (!arg(t, 0)) return Invalid;
    const auto value = readA(arg(t, 0));
    const auto key = lower(value);
    auto found = keyIds.find(key);
    if (found != keyIds.end()) return found->second;
    if (!arg(t, 1)) return Invalid;
    const auto string = guestString(value);
    if (!string) return Invalid;
    const auto id = keyNames.size();
    keyNames.push_back(string);
    keyIds.emplace(key, id);
    return id;
}

constexpr Method keyMethods[] = {
    {"RegisterSizeofKeyValues", 1, keysApi}, {"AllocKeyValuesMemory", 1, keysApi},
    {"FreeKeyValuesMemory", 1, keysApi}, {"GetSymbolForString", 2, keysApi},
    {"GetStringForSymbol", 1, keysApi}, {"AddKeyValuesToMemoryLeakList", 2, keysApi},
    {"RemoveKeyValuesFromMemoryLeakList", 1, keysApi},
};

// IsSpewActive(group, level): Mapbase's console groups (CGMsg, which VScript's print uses)
// print nothing unless it says yes.
bool spewActive(const char *group, int level) {
    if (auto fn = native<bool (*)(const char *, int)>("IsSpewActive")) return fn(group, level);
    return level <= 0;
}

uint32_t spewApi(x86b_thread *t, const Api &) {
    const auto group = arg(t, 0) ? readA(arg(t, 0)) : std::string("developer");
    return spewActive(group.c_str(), int(arg(t, 1))) ? 1 : 0;
}

uint32_t logApi(x86b_thread *t, const Api &api) {
    std::string_view name(api.name);
    unsigned format = 0;
    const char *host = api.name;
    if (name == "DevMsg" || name == "DevWarning") format = 1;
    if (name == "ConColorMsg") format = 2;
    if (name.starts_with("?")) {
        const auto separator = name.find('@');
        name = name.substr(1, separator - 1);
        if (name == "ConColorMsg") format = 1;
        host = name == "DevWarning" || name == "Warning" ? "Warning" : "Msg";
    }
    if (name == "_SpewInfo") return 0;
    if (name == "CallAssertFailedNotifyFunc") {
        log(readA(arg(t, 0)) + ":" + std::to_string(arg(t, 1)) + ": " + readA(arg(t, 2)));
        return 0;
    }
    // ConColorMsg(level, color, ...) prints only at that developer level, as tier0's does.
    if (format == 2 && !spewActive("developer", int(arg(t, 0)))) return 0;
    const auto text = guestFormat(t, format);
    // X86B_STACK_ON_MSG=<text>: log the guest stack under every message containing <text>
    // (which guest code printed it).
    static const char *const stackOn = getenv("X86B_STACK_ON_MSG");
    if (stackOn && *stackOn && text.find(stackOn) != std::string::npos) {
        uint32_t stack[24];
        const auto count = captureGuestStack(stack, 24);
        log("guest stack under: " + text.substr(0, text.find('\n')));
        for (unsigned i = 0; i < count; ++i) log("  guest stack " + describeAddress(stack[i]));
        // What the callee-saved registers point at, two levels deep (the caller's objects).
        const auto words = [](x86b_gptr g, uint32_t *out, unsigned n) {
            mach_vm_size_t got = 0;
            return g >= 0x10000 && mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(uintptr_t(x86b_host(g))),
                                                          4 * n, mach_vm_address_t(uintptr_t(out)), &got) == KERN_SUCCESS &&
                   got == 4 * n;
        };
        const auto dump = [&](const char *label, x86b_gptr g) {
            uint32_t w[8];
            if (!words(g, w, 8)) return false;
            char line[160];
            std::snprintf(line, sizeof(line), "  %s 0x%08x: %08x %08x %08x %08x %08x %08x %08x %08x", label, g, w[0], w[1],
                          w[2], w[3], w[4], w[5], w[6], w[7]);
            log(line);
            return true;
        };
        static const char *const regs[] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
        for (unsigned r = 0; r < 8; ++r) {
            if (r == X86B_ESP) continue;
            const uint32_t value = x86b_get_reg(t, x86b_reg(r));
            uint32_t w[8];
            if (!dump(regs[r], value) || !words(value, w, 8)) continue;
            for (unsigned i = 0; i < 8; ++i) dump("    ->", w[i]);
        }
    }
    if (format == 1 && api.name[0] != '?' && (name == "DevMsg" || name == "DevWarning")) {
        if (auto fn = native<void (*)(int, const char *, ...)>(host)) {
            fn(arg(t, 0), "%s", text.c_str());
            return 0;
        }
        host = name == "DevWarning" ? "Warning" : "Msg";
    }
    if (name == "ConColorMsg") host = "Msg";
    if (auto fn = native<void (*)(const char *, ...)>(host); fn && name != "_SpewMessage")
        fn("%s", text.c_str());
    else log(text);
    if (name == "Error") std::abort();
    return 0;
}

// Game DLLs call WriteMiniDump from their own _purecall and invalid-parameter
// handlers ("PureClass", "InvalidParameterHandler" in SDK 2013 code) and then
// TerminateProcess(..., 0): no exception and a zero exit code. Say why and where.
uint32_t miniDumpApi(x86b_thread *t, const Api &) {
    const auto name = arg(t, 0) ? readA(arg(t, 0)) : std::string();
    x86b_crash_report();
    log("guest WriteMiniDump(\"" + name + "\"): the game DLL's crash handler is ending the process");
    uint32_t stack[32];
    const auto count = captureGuestStack(stack, 32);
    for (unsigned i = 0; i < count; ++i) log("  guest stack " + describeAddress(stack[i]));
    // The host frames show which engine call the guest code ran under.
    void *frames[48];
    const int depth = backtrace(frames, 48);
    if (char **names = backtrace_symbols(frames, depth)) {
        for (int i = 1; i < depth; ++i) log(std::string("  host ") + names[i]);
        free(names);
    }
    // Callee-saved registers often still hold the object whose vftable sent a pure call
    // here: name the class behind each one (MSVC RTTI: vftable[-1] -> locator -> type).
    const auto read = [](x86b_gptr g, uint32_t &out) {
        mach_vm_size_t got = 0;
        return g && mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(uintptr_t(x86b_host(g))), 4,
                                           mach_vm_address_t(uintptr_t(&out)), &got) == KERN_SUCCESS && got == 4;
    };
    static const char *const names[] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    for (unsigned r = 0; r < 8; ++r) {
        if (r == X86B_ESP || r == X86B_EBP) continue;
        const uint32_t value = x86b_get_reg(t, x86b_reg(r));
        uint32_t vtable = 0, locator = 0, type = 0;
        if (!read(value, vtable) || !vtable) continue;
        const auto where = describeAddress(vtable);
        if (where.find(".dll") == std::string::npos) continue;
        std::string name = "?";
        if (read(vtable - 4, locator) && read(locator + 12, type) && type) {
            char text[128] = {};
            mach_vm_size_t got = 0;
            if (mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(uintptr_t(x86b_host(type + 8))), sizeof(text) - 1,
                                       mach_vm_address_t(uintptr_t(text)), &got) == KERN_SUCCESS)
                name = text;
        }
        char line[256];
        snprintf(line, sizeof(line), "  %s=0x%08x: vftable %s, class %s", names[r], value, where.c_str(), name.c_str());
        log(line);
    }
    return 0;
}

uint32_t threadLock(x86b_thread *t, const Api &api) {
    const auto address = self(t);
    const std::string_view name(api.name);
    if (name.find("CThreadFastMutex") != name.npos) {
        std::atomic_ref owner(at<uint32_t>(address, 0));
        const auto id = arg(t, 0);
        const auto delay = arg(t, 1);
        for (;;) {
            uint32_t expected = 0;
            if (owner.load() == id || owner.compare_exchange_weak(expected, id)) break;
            if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            else std::this_thread::yield();
        }
        ++at<uint32_t>(address, 4);
        return 0;
    }
    if (name.find("CThreadMutex") != name.npos) {
        // The CRITICAL_SECTION at the start of the object, as tier0 keeps it: the SDK's Win32
        // headers inline Lock and Unlock as EnterCriticalSection and LeaveCriticalSection on it,
        // so a module mixes those with these exports on the same mutex. Tracing fields follow.
        if (name.starts_with("??0")) {
            kernel32("InitializeCriticalSectionAndSpinCount", {address, 4000});
            at<uint32_t>(address, 24) = 0;
            at<uint32_t>(address, 28) = 0;
            return address;
        }
        if (name.starts_with("??1")) kernel32("DeleteCriticalSection", {address});
        else if (name.starts_with("?Lock")) kernel32("EnterCriticalSection", {address});
        else if (name.starts_with("?Unlock")) kernel32("LeaveCriticalSection", {address});
        else if (name.starts_with("?TryLock")) return kernel32("TryEnterCriticalSection", {address}) != 0;
        return address;
    }
    std::shared_ptr<std::shared_mutex> lock;
    {
        std::lock_guard guard(sourceLock);
        auto &value = rwlocks[address];
        if (!value || name.starts_with("??0")) value = std::make_shared<std::shared_mutex>();
        lock = value;
    }
    if (name.starts_with("??0")) memset(guest<void>(address), 0, 16);
    else if (name.starts_with("?LockForRead")) lock->lock_shared();
    else if (name.starts_with("?LockForWrite")) lock->lock();
    else if (name.starts_with("?UnlockRead")) lock->unlock_shared();
    else if (name.starts_with("?UnlockWrite")) lock->unlock();
    return address;
}

uint32_t threadLocal(x86b_thread *t, const Api &api) {
    const auto address = self(t);
    const std::string_view name(api.name);
    auto &index = at<uint32_t>(address, 0);
    if (name.starts_with("??0")) { index = kernel32("TlsAlloc", {}); return address; }
    if (name.starts_with("??1")) { kernel32("TlsFree", {index}); return 0; }
    if (name.starts_with("?Set")) { kernel32("TlsSetValue", {index, arg(t, 0)}); return 0; }
    return kernel32("TlsGetValue", {index});
}

uint32_t threadEvent(x86b_thread *t, const Api &api) {
    const auto address = self(t);
    const std::string_view name(api.name);
    auto &handle = at<uint32_t>(address, 0);
    if (name.starts_with("??0")) {
        handle = kernel32("CreateEventA", {0, arg(t, 0) & 0xff, 0, 0});
        at<uint8_t>(address, 4) = 1;
        return address;
    }
    if (name.starts_with("??1")) {
        if (at<uint8_t>(address, 4)) kernel32("CloseHandle", {handle});
        at<uint8_t>(address, 4) = 0;
        handle = 0;
        return 0;
    }
    if (name.starts_with("?Set")) return kernel32("SetEvent", {handle});
    return kernel32("WaitForSingleObject", {handle, arg(t, 0)}) == 0;
}

uint32_t threadClass(x86b_thread *t, const Api &api);
uint32_t threadStart(x86b_thread *t, const Api &) {
    const auto address = arg(t, 0);
    const auto vtable = at<x86b_gptr>(address, 0);
    const auto run = at<x86b_gptr>(vtable, 12);
    const auto exit = at<x86b_gptr>(vtable, 16);
    const auto count = call(run, X86B_THISCALL, X86B_RET_U32, {}, address).u32;
    if (exit) call(exit, X86B_THISCALL, X86B_RET_NONE, {}, address);
    return count;
}
constexpr Method workerProc{"CThread::ThreadProc", 1, threadStart, 0, X86B_RET_U32, X86B_STDCALL};
constexpr Method threadMethods[] = {
    {"??1CThread@@UAE@XZ", 1, threadClass}, {"?Start@CThread@@UAE_NI@Z", 1, threadClass},
    {"?Init@CThread@@MAE_NXZ", 0, threadClass}, {"CThread::Run", 0, nullptr},
    {"?OnExit@CThread@@MAEXXZ", 0, threadClass}, {"?GetThreadProc@CThread@@MAEP6GIPAX@ZXZ", 0, threadClass},
    {"?IsThreadRunning@CThread@@MAE_NXZ", 0, threadClass},
};

uint32_t threadClass(x86b_thread *t, const Api &api) {
    const auto address = self(t);
    const std::string_view name(api.name);
    if (name.starts_with("??0")) {
        const bool worker = name.find("CWorkerThread") != name.npos;
        ThreadState state;
        if (worker) {
            state.send = kernel32("CreateEventA", {0, 1, 0, 0});
            state.complete = kernel32("CreateEventA", {0, 1, 0, 0});
        }
        std::lock_guard lock(sourceLock);
        auto &slots = worker ? workerTable : threadTable;
        if (!slots) slots = table(threadMethods, std::size(threadMethods));
        at<uint32_t>(address, 0) = slots;
        workers[address] = state;
        return address;
    }
    if (name.starts_with("?Init")) return 1;
    if (name.starts_with("?OnExit") || name.starts_with("?SetName")) return 0;
    ThreadState state;
    {
        std::lock_guard lock(sourceLock);
        auto entry = workers.find(address);
        if (entry == workers.end()) return 0;
        state = entry->second;
        if (name.starts_with("??1")) workers.erase(entry);
    }
    const auto alive = [&] { return state.handle && kernel32("WaitForSingleObject", {state.handle, 0}) == 258; };
    const auto update = [&](auto &&change) {
        std::lock_guard lock(sourceLock);
        if (auto entry = workers.find(address); entry != workers.end()) change(entry->second);
    };
    const auto current = [&] {
        std::lock_guard lock(sourceLock);
        const auto entry = workers.find(address);
        return entry == workers.end() ? ThreadState{} : entry->second;
    };
    if (name.starts_with("??1")) {
        for (const auto handle : {state.handle, state.send, state.complete})
            if (handle) kernel32("CloseHandle", {handle});
        if (state.callHandle) heapFree(state.callHandle);
    } else if (name.starts_with("?GetThreadProc")) {
        std::lock_guard lock(sourceLock);
        if (!workerEntry) workerEntry = x86b_make_host_stub(methodStub, const_cast<Method *>(&workerProc), workerProc.name);
        return workerEntry;
    } else if (name.starts_with("?GetThreadHandle")) {
        return state.handle;
    } else if (name.starts_with("?IsAlive") || name.starts_with("?IsThreadRunning")) {
        return alive();
    } else if (name.starts_with("?Start")) {
        if (alive()) return 0;
        const auto vtable = at<x86b_gptr>(address, 0);
        if (!call(at<x86b_gptr>(vtable, 8), X86B_THISCALL, X86B_RET_U32, {}, address).u32) return 0;
        const auto proc = call(at<x86b_gptr>(vtable, 20), X86B_THISCALL, X86B_RET_U32, {}, address).u32;
        if (!proc) return 0;
        const auto handle = kernel32("CreateThread", {0, 0, proc, address, 0, 0});
        if (state.handle) kernel32("CloseHandle", {state.handle});
        update([&](ThreadState &s) { s.handle = handle; });
        return handle != 0;
    } else if (name.starts_with("?Terminate")) {
        // Windows stops a terminated thread wherever it is. Wine ends it at its next system
        // call, so a thread running only its own code would run on past the unload of its
        // module. Suspending it first takes it into Wine (the server suspends no thread it
        // has ended), where the termination ends it.
        if (!alive()) return 0;
        kernel32("SuspendThread", {state.handle});
        if (!kernel32("TerminateThread", {state.handle, arg(t, 0)})) return 0;
        kernel32("WaitForSingleObject", {state.handle, 5000});
        kernel32("CloseHandle", {state.handle});
        update([&](ThreadState &s) { s.handle = 0; });
        return 1;
    } else if (name.starts_with("?Stop")) {
        // tier0 stops only the calling thread (it throws to ThreadProc); from another thread
        // it does nothing.
        if (!alive() || kernel32("GetThreadId", {state.handle}) != kernel32("GetCurrentThreadId", {})) return 0;
        const auto exit = at<x86b_gptr>(at<x86b_gptr>(address, 0), 16);
        if (exit) call(exit, X86B_THISCALL, X86B_RET_NONE, {}, address);
        kernel32("ExitThread", {arg(t, 0)});
        return 0;
    } else if (!state.send) {
        return 0;
    } else if (name.starts_with("?CallWorker") || name.starts_with("?CallMaster") || name.starts_with("?WaitForReply")) {
        constexpr uint32_t Infinite = UINT32_MAX, Timeout = 258;
        constexpr int32_t Fail = -1, TimedOut = -2, Gone = -3;
        const bool calling = !name.starts_with("?WaitForReply");
        const auto timeout = arg(t, calling ? 1 : 0);
        if (calling) {
            if (!alive()) return uint32_t(Fail);
            const auto functor = name.starts_with("?CallWorker") ? arg(t, 3) : 0;
            update([&](ThreadState &s) { s.param = arg(t, 0); s.functor = functor; });
            kernel32("ResetEvent", {state.complete});
            kernel32("SetEvent", {state.send});
        }
        // Wait for the reply or the worker's end, as tier0's WaitForReply does: an infinite
        // wait gives up after 30 s.
        const auto handles = heapAlloc(8);
        if (!handles) return uint32_t(Fail);
        at<uint32_t>(handles, 0) = state.handle;
        at<uint32_t>(handles, 4) = state.complete;
        const auto result = state.handle
            ? kernel32("WaitForMultipleObjects", {2, handles, 0, timeout == Infinite ? 30000 : timeout})
            : 1;
        heapFree(handles);
        if (result == 1) return uint32_t(current().reply);
        if (result != Timeout) kernel32("ResetEvent", {state.send});
        const auto reply = result == Timeout || result == 0 ? TimedOut : Gone;
        update([&](ThreadState &s) { s.reply = reply; });
        return uint32_t(reply);
    } else if (name.starts_with("?WaitForCall")) {
        const bool timed = api.words == 2;
        const auto signalled = kernel32("WaitForSingleObject", {state.send, timed ? arg(t, 0) : UINT32_MAX}) == 0;
        if (const auto result = arg(t, timed ? 1 : 0)) at<uint32_t>(result, 0) = current().param;
        return signalled;
    } else if (name.starts_with("?PeekCall")) {
        if (kernel32("WaitForSingleObject", {state.send, 0}) != 0) return 0;
        const auto call = current();
        if (arg(t, 0)) at<uint32_t>(arg(t, 0), 0) = call.param;
        if (arg(t, 1)) at<uint32_t>(arg(t, 1), 0) = call.functor;
        return 1;
    } else if (name.starts_with("?GetCallParam")) {
        const auto call = current();
        if (arg(t, 0)) at<uint32_t>(arg(t, 0), 0) = call.functor;
        return call.param;
    } else if (name.starts_with("?Reply")) {
        update([&](ThreadState &s) { s.param = 0; s.reply = int32_t(arg(t, 0)); });
        kernel32("ResetEvent", {state.send});
        kernel32("SetEvent", {state.complete});
    } else if (name.starts_with("?GetCallHandle")) {
        // A CThreadEvent (handle, then whether it owns it) naming the call event.
        if (state.callHandle) return state.callHandle;
        const auto event = heapAlloc(8, true);
        if (!event) return 0;
        at<uint32_t>(event, 0) = state.send;
        update([&](ThreadState &s) { s.callHandle = event; });
        return event;
    }
    return 0;
}

uint32_t randomApi(x86b_thread *t, const Api &api);
constexpr Method randomMethods[] = {
    {"?SetSeed@CUniformRandomStream@@UAEXH@Z", 1, randomApi},
    {"?RandomFloat@CUniformRandomStream@@UAEMMM@Z", 2, randomApi},
    {"RandomInt", 2, randomApi}, {"RandomFloatExp", 3, randomApi},
};

uint32_t randomApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    const auto address = api.convention == X86B_THISCALL ? self(t) : 0;
    const auto vf = [&](unsigned i) { return std::bit_cast<float>(arg(t, i)); };
    if (!address) {
        if (name == "RandomSeed") {
            if (auto fn = native<void (*)(int)>("RandomSeed")) { fn(arg(t, 0)); return 0; }
        }
        if (name == "RandomFloat") {
            if (auto fn = native<float (*)(float, float)>("RandomFloat")) return returnTime(t, fn(vf(0), vf(1)));
        }
        if (name == "RandomInt") {
            if (auto fn = native<int (*)(int, int)>("RandomInt")) return fn(arg(t, 0), arg(t, 1));
        }
    }

    std::lock_guard lock(sourceLock);
    if (name.starts_with("??0CUniform")) {
        if (!randomTable) randomTable = table(randomMethods, std::size(randomMethods));
        at<x86b_gptr>(address, 0) = randomTable;
        streams.insert_or_assign(address, UniformStream{});
        return address;
    }
    if (name.starts_with("??0CGaussian") || name.starts_with("?AttachToStream")) {
        at<x86b_gptr>(address, 0) = arg(t, 0);
        at<uint8_t>(address, 4) = 0;
        return address;
    }
    if (name.starts_with("?RandomFloat@CGaussian")) {
        auto &hasSample = at<uint8_t>(address, 4);
        auto &sample = at<float>(address, 8);
        const auto source = at<x86b_gptr>(address, 0);
        if (hasSample) {
            hasSample = false;
            return returnTime(t, vf(0) + vf(1) * sample);
        }
        const auto unit = [&] {
            if (source) {
                const auto method = at<x86b_gptr>(at<x86b_gptr>(source, 0), 4);
                return call(method, X86B_THISCALL, X86B_RET_FLOAT, {0, 0x3f800000}, source).f;
            }
            if (auto fn = native<float (*)(float, float)>("RandomFloat")) return fn(0, 1);
            return streams[0].unit();
        };
        float first, second, radius;
        do {
            first = 2 * unit() - 1;
            second = 2 * unit() - 1;
            radius = first * first + second * second;
        } while (radius <= 0 || radius > 1);
        const auto scale = std::sqrt(-2 * std::log(radius) / radius);
        sample = first * scale;
        hasSample = true;
        return returnTime(t, vf(0) + vf(1) * second * scale);
    }
    auto &generator = streams[address];
    if (name == "RandomSeed" || name.starts_with("?SetSeed")) {
        generator.seed(arg(t, 0));
    } else if (name == "RandomInt") {
        const int a = arg(t, 0), b = arg(t, 1);
        constexpr uint64_t maxRandom = INT32_MAX;
        const auto range = int64_t(b) - a + 1;
        if (range <= 1 || uint64_t(range - 1) > maxRandom) return a;
        const auto limit = maxRandom - (maxRandom + 1) % range;
        uint32_t value;
        do { value = generator.step(); } while (value > limit);
        return int64_t(a) + value % range;
    } else {
        auto value = generator.unit();
        if (name == "RandomFloatExp") value = std::pow(value, vf(2));
        return returnTime(t, vf(0) + (vf(1) - vf(0)) * value);
    }
    return 0;
}

uint32_t profileApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name.starts_with("?FindOrCreateCounter")) {
            std::lock_guard lock(sourceLock);
        auto &counter = counters[readA(arg(t, 0))];
        if (!counter) counter = heapAlloc(4, true);
        return counter;
    }
    return 0;
}

uint32_t platformApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "Plat_FloatTime") {
        if (auto fn = native<double (*)()>("Plat_FloatTime")) return returnTime(t, fn());
        return returnTime(t, elapsed());
    }
    if (name == "Plat_MSTime") {
        if (auto fn = native<unsigned long (*)()>("Plat_MSTime")) return fn();
        return static_cast<uint32_t>(elapsed() * 1000);
    }
    if (name == "GetCPUUsage") return returnTime(t, 0);
    if (name.starts_with("ETW")) return returnWide(t, 0);
    if (name == "Plat_IsInBenchmarkMode") return benchmark;
    if (name == "Plat_SetBenchmarkMode") { benchmark = arg(t, 0); return 0; }
    if (name == "ThreadInMainThread") return threadId() == mainId;
    if (name == "ThreadSleep" || name.starts_with("?Sleep"))
        std::this_thread::sleep_for(std::chrono::milliseconds(arg(t, 0)));
    if (name == "ThreadWaitForObjects")
        return kernel32("WaitForMultipleObjects", {arg(t, 0), arg(t, 1), arg(t, 2) & 0xff, arg(t, 3)});
    if (name == "ThreadInterlockedAssignIf64") {
        const auto value = uint64_t(arg(t, 1)) | uint64_t(arg(t, 2)) << 32;
        auto compare = uint64_t(arg(t, 3)) | uint64_t(arg(t, 4)) << 32;
        return std::atomic_ref(at<uint64_t>(arg(t, 0), 0)).compare_exchange_strong(compare, value);
    }
    if (name == "ReleaseThreadHandle") return kernel32("CloseHandle", {arg(t, 0)});
    if (name == "MemAllocScratch") {
        const auto pointer = heapAlloc(arg(t, 0));
        if (pointer) scratch.push_back(pointer);
        return pointer;
    }
    if (name == "MemFreeScratch") {
        if (!scratch.empty()) { heapFree(scratch.back()); scratch.pop_back(); }
        return 0;
    }
    if (name == "CreateSimpleThread") {
        // Valve's ThreadFunc_t is cdecl. A guest bridge performs the right call.
        static const Method thunk{"CreateSimpleThread callback", 1, [](x86b_thread *worker, const Api &) -> uint32_t {
            const auto data = arg(worker, 0);
            const auto fn = at<x86b_gptr>(data, 0);
            const auto parameter = at<uint32_t>(data, 4);
            heapFree(data);
            return call(fn, X86B_CDECL, X86B_RET_U32, {parameter}).u32;
        }, 0, X86B_RET_U32, X86B_STDCALL};
        const auto context = heapAlloc(8);
        if (!context) return 0;
        at<x86b_gptr>(context, 0) = arg(t, 0);
        at<uint32_t>(context, 4) = arg(t, 1);
        const auto fn = x86b_make_host_stub(methodStub, const_cast<Method *>(&thunk), thunk.name);
        const auto thread = fn ? kernel32("CreateThread", {0, 0, fn, context, 0, 0}) : 0;
        if (!thread) heapFree(context);
        return thread;
    }
    std::lock_guard lock(sourceLock);
    if (name == "CommandLine_Tier0") {
        if (!commandObject) commandObject = object(cmdMethods);
        return commandObject;
    }
    if (name == "KeyValuesSystem") {
        if (!keyObject) keyObject = object(keyMethods);
        return keyObject;
    }
    if (name == "Plat_GetCommandLineA") {
        if (!commandText) parseCommand(readA(kernel32("GetCommandLineA", {})));
        return commandText;
    }
    if (name == "GetThreadedLoadLibraryFunc") {
        static const Method noLoader{"ThreadedLoadLibraryFunc", 0, nullptr, 0, X86B_RET_U32, X86B_CDECL};
        if (!noThreadedLoader) noThreadedLoader = x86b_make_host_stub(methodStub, const_cast<Method *>(&noLoader), noLoader.name);
        return noThreadedLoader;
    }
    if (name == "GetCPUInformation") {
        if (!cpuInfo) {
            cpuInfo = heapAlloc(24, true);
            if (!cpuInfo) return 0;
            at<uint32_t>(cpuInfo, 0) = 24;
            at<uint8_t>(cpuInfo, 4) = 0x5f;
            at<uint8_t>(cpuInfo, 5) = at<uint8_t>(cpuInfo, 6) = std::clamp(std::thread::hardware_concurrency(), 1U, 32U);
            at<uint8_t>(cpuInfo, 7) = 0x1b;
            at<uint64_t>(cpuInfo, 8) = guestClock;
            at<x86b_gptr>(cpuInfo, 16) = copyA("GenuineIntel");
        }
        return cpuInfo;
    }
    return 0;
}

constexpr Api tier[] = {
    {"??0CThread@@QAE@XZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"??0CThreadEvent@@QAE@_N@Z", 0, 1, X86B_THISCALL, threadEvent, 0, 0},
    {"??0CThreadLocalBase@@QAE@XZ", 0, 0, X86B_THISCALL, threadLocal, 0, 0},
    {"??0CThreadMutex@@QAE@XZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"??0CThreadSpinRWLock@@QAE@XZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"??0CWorkerThread@@QAE@XZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"??1CThread@@UAE@XZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"??1CThreadEvent@@QAE@XZ", 0, 0, X86B_THISCALL, threadEvent, 0, 0},
    {"??1CThreadLocalBase@@QAE@XZ", 0, 0, X86B_THISCALL, threadLocal, 0, 0},
    {"??1CThreadMutex@@QAE@XZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"??1CThreadSyncObject@@QAE@XZ", 0, 0, X86B_THISCALL, threadEvent, 0, 0},
    {"??1CWorkerThread@@UAE@XZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"?BoostPriority@CWorkerThread@@QAEHXZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"?BudgetGroupNameToBudgetGroupID@CVProfile@@QAEHPBD@Z", 0, 1, X86B_THISCALL, profileApi, 0, 0},
    {"?CallMaster@CWorkerThread@@QAEHII@Z", 0, 2, X86B_THISCALL, threadClass, 0, 0},
    {"?CallWorker@CWorkerThread@@QAEHII_NPAVCFunctor@@@Z", 0, 4, X86B_THISCALL, threadClass, 0, 0},
    {"?ConColorMsg@@YAXABVColor@@PBDZZ", 0, 3, X86B_CDECL, logApi, 0, 0},
    {"?ConMsg@@YAXPBDZZ", 0, 2, X86B_CDECL, logApi, 0, 0},
    {"?DevMsg@@YAXPBDZZ", 0, 2, X86B_CDECL, logApi, 0, 0},
    {"?DevWarning@@YAXPBDZZ", 0, 2, X86B_CDECL, logApi, 0, 0},
    {"?EnterScope@CVProfNode@@QAEXXZ", 0, 0, X86B_THISCALL, profileApi, 0, 0},
    {"?EnterScope@CVProfile@@QAEXPBDH0_NH@Z", 0, 5, X86B_THISCALL, profileApi, 0, 0},
    {"?ExitScope@CVProfile@@QAEXXZ", 0, 0, X86B_THISCALL, profileApi, 0, 0},
    {"?FindOrCreateCounter@CVProfile@@QAEPAHPBDW4CounterGroup_t@@@Z", 0, 2, X86B_THISCALL, profileApi, 0, 0},
    {"?Get@CThreadLocalBase@@QBEPAXXZ", 0, 0, X86B_THISCALL, threadLocal, 0, 0},
    {"?GetCallHandle@CWorkerThread@@QAEAAVCThreadEvent@@XZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"?GetCallParam@CWorkerThread@@QBEIPAPAVCFunctor@@@Z", 0, 1, X86B_THISCALL, threadClass, 0, 0},
    {"?GetThreadHandle@CThread@@QAEPAXXZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"?GetThreadProc@CThread@@MAEP6GIPAX@ZXZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"?Init@CThread@@MAE_NXZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"?IsAlive@CThread@@QAE_NXZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"?IsThreadRunning@CThread@@MAE_NXZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"?Lock@CThreadFastMutex@@ACEXII@Z", 0, 2, X86B_THISCALL, threadLock, 0, 0},
    {"?Lock@CThreadMutex@@QAEXXZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"?LockForRead@CThreadSpinRWLock@@QAEXXZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"?LockForWrite@CThreadSpinRWLock@@QAEXXZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"?MarkFrame@CVProfile@@QAEXXZ", 0, 0, X86B_THISCALL, profileApi, 0, 0},
    {"?OnExit@CThread@@MAEXXZ", 0, 0, X86B_THISCALL, threadClass, 0, 0},
    {"?OutputReport@CVProfile@@QAEXHPBDH@Z", 0, 3, X86B_THISCALL, profileApi, 0, 0},
    {"?Pause@CVProfile@@QAEXXZ", 0, 0, X86B_THISCALL, profileApi, 0, 0},
    {"?PeekCall@CWorkerThread@@QAE_NPAIPAPAVCFunctor@@@Z", 0, 2, X86B_THISCALL, threadClass, 0, 0},
    {"?Reply@CWorkerThread@@QAEXI@Z", 0, 1, X86B_THISCALL, threadClass, 0, 0},
    {"?Reset@CVProfNode@@QAEXXZ", 0, 0, X86B_THISCALL, profileApi, 0, 0},
    {"?Resume@CVProfNode@@QAEXXZ", 0, 0, X86B_THISCALL, profileApi, 0, 0},
    {"?Set@CThreadEvent@@QAE_NXZ", 0, 0, X86B_THISCALL, threadEvent, 0, 0},
    {"?Set@CThreadLocalBase@@QAEXPAX@Z", 0, 1, X86B_THISCALL, threadLocal, 0, 0},
    {"?SetName@CThread@@QAEXPBD@Z", 0, 1, X86B_THISCALL, threadClass, 0, 0},
    {"?Sleep@CThread@@SAXI@Z", 0, 1, X86B_CDECL, platformApi, 0, 0},
    {"?Start@CThread@@UAE_NI@Z", 0, 1, X86B_THISCALL, threadClass, 0, 0},
    {"?Stop@CThread@@QAEXH@Z", 0, 1, X86B_THISCALL, threadClass, 0, 0},
    {"?Terminate@CThread@@QAE_NH@Z", 0, 1, X86B_THISCALL, threadClass, 0, 0},
    {"?TryLock@CThreadMutex@@QAE_NXZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"?Unlock@CThreadMutex@@QAEXXZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"?UnlockRead@CThreadSpinRWLock@@QAEXXZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"?UnlockWrite@CThreadSpinRWLock@@QAEXXZ", 0, 0, X86B_THISCALL, threadLock, 0, 0},
    {"?Wait@CThreadEvent@@QAE_NI@Z", 0, 1, X86B_THISCALL, threadEvent, 0, 0},
    {"?WaitForCall@CWorkerThread@@QAE_NIPAI@Z", 0, 2, X86B_THISCALL, threadClass, 0, 0},
    {"?WaitForCall@CWorkerThread@@QAE_NPAI@Z", 0, 1, X86B_THISCALL, threadClass, 0, 0},
    {"?WaitForReply@CWorkerThread@@QAEHI@Z", 0, 1, X86B_THISCALL, threadClass, 0, 0},
    {"COM_TimestampedLog", 0, 1, X86B_CDECL, logApi, 0, 0},
    {"CallAssertFailedNotifyFunc", 0, 3, X86B_CDECL, logApi, 0, 0},
    {"CommandLine_Tier0", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"ConColorMsg", 0, 3, X86B_CDECL, logApi, 0, 0},
    {"CreateSimpleThread", 0, 3, X86B_CDECL, platformApi, 0, 0},
    {"DevMsg", 0, 2, X86B_CDECL, logApi, 0, 0},
    {"DevWarning", 0, 2, X86B_CDECL, logApi, 0, 0},
    {"DoNewAssertDialog", 0, 3, X86B_CDECL, nullptr, 0, 0},
    {"ETWBegin", 0, 1, X86B_CDECL, platformApi, 0, 0},
    {"ETWEnd", 0, 3, X86B_CDECL, platformApi, 0, 0},
    {"Error", 0, 1, X86B_CDECL, logApi, 0, 0},
    {"GetCPUInformation", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"GetCPUUsage", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"GetThreadedLoadLibraryFunc", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"IsSpewActive", 0, 2, X86B_CDECL, spewApi, 0, 0},
    {"Log", 0, 1, X86B_CDECL, logApi, 0, 0},
    {"MemAllocScratch", 0, 1, X86B_CDECL, platformApi, 0, 0},
    {"MemFreeScratch", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"Msg", 0, 1, X86B_CDECL, logApi, 0, 0},
    {"Plat_FloatTime", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"Plat_GetCommandLineA", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"Plat_IsInBenchmarkMode", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"Plat_IsInDebugSession", 0, 0, X86B_CDECL, nullptr, 0, 0},
    {"Plat_MSTime", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"Plat_SetBenchmarkMode", 0, 1, X86B_CDECL, platformApi, 0, 0},
    {"ReleaseThreadHandle", 0, 1, X86B_CDECL, platformApi, 0, 0},
    {"ShouldUseNewAssertDialog", 0, 0, X86B_CDECL, nullptr, 0, 0},
    {"ThreadInMainThread", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"ThreadInterlockedAssignIf64", 0, 5, X86B_CDECL, platformApi, 0, 0},
    {"ThreadSleep", 0, 1, X86B_CDECL, platformApi, 0, 0},
    {"ThreadWaitForObjects", 0, 4, X86B_CDECL, platformApi, 0, 0},
    {"Warning", 0, 1, X86B_CDECL, logApi, 0, 0},
    {"WriteMiniDump", 0, 1, X86B_CDECL, miniDumpApi, 0, 0},
    {"_ExitOnFatalAssert", 0, 2, X86B_CDECL, nullptr, 0, 0},
    {"_SpewInfo", 0, 3, X86B_CDECL, logApi, 0, 0},
    {"_SpewMessage", 0, 1, X86B_CDECL, logApi, 0, 0},
};
constexpr Api vstdlib[] = {
    {"??0CGaussianRandomStream@@QAE@PAVIUniformRandomStream@@@Z", 0, 1, X86B_THISCALL, randomApi, 0, 0},
    {"??0CUniformRandomStream@@QAE@XZ", 0, 0, X86B_THISCALL, randomApi, 0, 0},
    {"?AttachToStream@CGaussianRandomStream@@QAEXPAVIUniformRandomStream@@@Z", 0, 1, X86B_THISCALL, randomApi, 0, 0},
    {"?RandomFloat@CGaussianRandomStream@@QAEMMM@Z", 0, 2, X86B_THISCALL, randomApi, 0, 0},
    {"?RandomFloat@CUniformRandomStream@@UAEMMM@Z", 0, 2, X86B_THISCALL, randomApi, 0, 0},
    {"?SetSeed@CUniformRandomStream@@UAEXH@Z", 0, 1, X86B_THISCALL, randomApi, 0, 0},
    {"DestroyThreadPool", 0, 1, X86B_CDECL, nullptr, 0, 0},
    {"KeyValuesSystem", 0, 0, X86B_CDECL, platformApi, 0, 0},
    {"RandomFloat", 0, 2, X86B_CDECL, randomApi, 0, 0},
    {"RandomInt", 0, 2, X86B_CDECL, randomApi, 0, 0},
    {"RandomSeed", 0, 1, X86B_CDECL, randomApi, 0, 0},
};
uint32_t quiet(x86b_thread *, const Api &) { return 0; }

// Discord Rich Presence (Entropy : Zero 2's client.dll): no Discord IPC from the guest.
constexpr Api discord[] = {
    {"Discord_ClearPresence", 0, 0, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
    {"Discord_Initialize", 0, 4, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
    {"Discord_Register", 0, 2, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
    {"Discord_RegisterSteamGame", 0, 2, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
    {"Discord_Respond", 0, 2, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
    {"Discord_RunCallbacks", 0, 0, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
    {"Discord_Shutdown", 0, 0, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
    {"Discord_UpdateConnection", 0, 0, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
    {"Discord_UpdateHandlers", 0, 1, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
    {"Discord_UpdatePresence", 0, 1, X86B_CDECL, quiet, 0, 0, X86B_RET_NONE},
};

uint32_t vcrApi(x86b_thread *t, const Api &api) {
    const std::string_view name(api.name);
    if (name == "Hook_Sys_FloatTime") {
        const auto value = uint64_t(arg(t, 0)) | uint64_t(arg(t, 1)) << 32;
        return returnTime(t, std::bit_cast<double>(value));
    }
    if (name == "Hook_Time") {
        if (arg(t, 0)) at<int32_t>(arg(t, 0), 0) = time(nullptr);
        return 0;
    }
    if (name == "Hook_CreateThread")
        return kernel32("CreateThread", {arg(t, 0), arg(t, 1), arg(t, 2), arg(t, 3), arg(t, 4), arg(t, 5)});
    if (name == "Hook_WaitForSingleObject") return kernel32("WaitForSingleObject", {arg(t, 0), arg(t, 1)});
    if (name == "Hook_WaitForMultipleObjects")
        return kernel32("WaitForMultipleObjects", {arg(t, 0), arg(t, 1), arg(t, 2) & 0xff, arg(t, 3)});
    if (name == "Hook_GetCommandLine") {
        const Api get{"Plat_GetCommandLineA", 0, 0, X86B_CDECL, platformApi};
        return platformApi(t, get);
    }
    if (name == "Hook_EnterCriticalSection") kernel32("EnterCriticalSection", {arg(t, 0)});
    return 0;
}

#define VCR(name, words, fn) {#name, words, fn, 0, X86B_RET_U32, X86B_CDECL}
constexpr Method vcrMethods[] = {
    VCR(Start, 3, nullptr), VCR(End, 0, nullptr), VCR(GetVCRTraceInterface, 0, nullptr),
    VCR(GetMode, 0, nullptr), VCR(SetEnabled, 1, nullptr), VCR(SyncToken, 1, nullptr),
    VCR(Hook_Sys_FloatTime, 2, vcrApi), VCR(Hook_PeekMessage, 5, nullptr),
    VCR(Hook_RecordGameMsg, 1, nullptr), VCR(Hook_RecordEndGameMsg, 0, nullptr),
    VCR(Hook_PlaybackGameMsg, 1, nullptr), VCR(Hook_recvfrom, 6, nullptr),
    VCR(Hook_GetCursorPos, 1, nullptr), VCR(Hook_ScreenToClient, 2, nullptr),
    VCR(Hook_Cmd_Exec, 1, nullptr), VCR(Hook_GetCommandLine, 0, vcrApi),
    VCR(Hook_RegOpenKeyEx, 5, nullptr), VCR(Hook_RegSetValueEx, 6, nullptr),
    VCR(Hook_RegQueryValueEx, 6, nullptr), VCR(Hook_RegCreateKeyEx, 9, nullptr),
    VCR(Hook_RegCloseKey, 1, nullptr), VCR(Hook_GetNumberOfConsoleInputEvents, 2, nullptr),
    VCR(Hook_ReadConsoleInput, 4, nullptr), VCR(Hook_LocalTime, 1, nullptr),
    VCR(Hook_GetKeyState, 1, nullptr), VCR(Hook_recv, 4, nullptr), VCR(Hook_send, 4, nullptr),
    VCR(GenericRecord, 3, nullptr), VCR(GenericPlayback, 4, nullptr), VCR(GenericValue, 3, nullptr),
    {"GetPercentCompleted", 0, nullptr, 0, X86B_RET_DOUBLE, X86B_CDECL},
    VCR(Hook_CreateThread, 6, vcrApi), VCR(Hook_WaitForSingleObject, 2, vcrApi),
    VCR(Hook_EnterCriticalSection, 1, vcrApi), VCR(Hook_Time, 1, vcrApi),
    VCR(GenericString, 2, nullptr), VCR(GenericValueVerify, 3, nullptr),
    VCR(Hook_WaitForMultipleObjects, 4, vcrApi),
};
#undef VCR

constexpr Method poolMethods[] = {
    {"AddRef", 0, nullptr, 1}, {"Release", 0, nullptr, 1}, {"Destroy", 1, nullptr},
    {"Start", 1, nullptr}, {"Stop", 1, nullptr, 1}, {"GetJobCount", 0, nullptr},
    {"NumThreads", 0, nullptr}, {"NumIdleThreads", 0, nullptr},
    {"SuspendExecution", 0, nullptr}, {"ResumeExecution", 0, nullptr},
    {"YieldWaitEvents", 4, nullptr, 258}, {"YieldWaitJobs", 4, nullptr, 258},
    {"Yield", 1, nullptr}, {"AddJob", 1, nullptr}, {"ExecuteHighPriorityFunctor", 1, nullptr},
    {"AddFunctor", 4, nullptr}, {"ChangePriority", 2, nullptr}, {"ExecuteToPriority", 2, nullptr},
    {"AbortAll", 0, nullptr}, {"Reserved1", 0, nullptr}, {"AddFunctorInternal", 4, nullptr},
    {"GetDummyJob", 0, nullptr}, {"Distribute", 2, nullptr}, {"StartNamed", 2, nullptr},
};
} // namespace

ApiTable sourceTable(std::string_view dll) {
    if (dll == "tier0.dll") return {tier, std::size(tier)};
    if (dll == "vstdlib.dll") return {vstdlib, std::size(vstdlib)};
    if (dll == "steam_api.dll") return steamTable();
    if (dll == "discord-rpc.dll") return {discord, std::size(discord)};
    return {};
}

std::vector<const char *> sourceData(std::string_view dll) {
    if (dll == "tier0.dll")
        return {"g_pMemAlloc", "g_ClockSpeed", "g_ClockSpeedMillisecondsMultiplier", "g_ClockSpeedSecondsMultiplier",
                "g_Telemetry", "g_VProfCurrentProfile", "g_pVCR", "vtune"};
    if (dll == "vstdlib.dll") return {"g_pThreadPool"};
    if (dll == "steam_api.dll") return {"g_pSteamClientGameServer"};
    return {};
}

bool initSourceData(std::string_view name, x86b_gptr value) {
    std::lock_guard lock(sourceLock);
    if (!mainId) mainId = threadId();
    if (name == "g_pMemAlloc") {
        if (!memAlloc) memAlloc = object(memMethods);
        at<x86b_gptr>(value, 0) = memAlloc;
        return memAlloc != 0;
    }
    if (name == "g_ClockSpeed") at<uint64_t>(value, 0) = guestClock;
    else if (name == "g_ClockSpeedMillisecondsMultiplier") at<double>(value, 0) = 1000.0 / guestClock;
    else if (name == "g_ClockSpeedSecondsMultiplier") at<double>(value, 0) = 1.0 / guestClock;
    else if (name == "g_pVCR") return (at<x86b_gptr>(value, 0) = table(vcrMethods, std::size(vcrMethods))) != 0;
    else if (name == "g_pThreadPool") return (at<x86b_gptr>(value, 0) = object(poolMethods)) != 0;
    return true;
}
} // namespace pe

int x86bp_keyvalues_symbol(const char *name, int create) {
    using namespace pe;
    if (!name) return -1;
    std::lock_guard lock(sourceLock);
    const auto key = lower(name);
    auto found = keyIds.find(key);
    if (found != keyIds.end()) return int(found->second);
    if (!create) return -1;
    const auto string = guestString(name);
    if (!string) return -1;
    const auto id = keyNames.size();
    keyNames.push_back(string);
    keyIds.emplace(key, uint32_t(id));
    return int(id);
}

x86b_gptr x86bp_keyvalues_name(int symbol) {
    using namespace pe;
    std::lock_guard lock(sourceLock);
    return symbol >= 0 && size_t(symbol) < keyNames.size() ? keyNames[size_t(symbol)] : 0;
}
