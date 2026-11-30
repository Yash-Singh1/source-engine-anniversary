#include "internal.h"

#include <algorithm>
#include <cstdio>
#include <cstring>


namespace pe {
namespace {
struct Record {
    uint32_t code, flags, nested, address, count;
    uint32_t parameters[15];
};
struct Context {
    uint32_t flags, debug[6];
    uint8_t floatingSave[112];
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebx, edx, ecx, eax, ebp, eip, cs, eflags, esp, ss;
    uint8_t extended[512];
};
static_assert(sizeof(Context) == 716 && offsetof(Context, eip) == 0xb8);

constexpr uint32_t Noncontinuable = 1, Unwinding = 2, ExitUnwind = 4;
constexpr uint32_t InvalidStack = 8, NestedCall = 0x10;
constexpr uint32_t UnwindStatus = 0xc0000027;

struct Scratch {
    x86b_gptr base = allocate(4096);
    static constexpr uint32_t ContextOffset = 128, DispatchOffset = 1024, PointersOffset = 1032;
    ~Scratch() { release(base); }
    Record &record() const { return at<Record>(base, 0); }
    Context &context() const { return at<Context>(base, ContextOffset); }
};

void save(Context &out, const x86b_cpu_context &cpu) {
    out.flags = 0x10003; // CONTEXT_CONTROL | CONTEXT_INTEGER
    out.edi = cpu.reg[X86B_EDI];
    out.esi = cpu.reg[X86B_ESI];
    out.ebx = cpu.reg[X86B_EBX];
    out.edx = cpu.reg[X86B_EDX];
    out.ecx = cpu.reg[X86B_ECX];
    out.eax = cpu.reg[X86B_EAX];
    out.ebp = cpu.reg[X86B_EBP];
    out.esp = cpu.reg[X86B_ESP];
    out.eip = cpu.eip;
    out.eflags = cpu.eflags;
}

void restore(x86b_cpu_context &cpu, const Context &in) {
    cpu.reg[X86B_EDI] = in.edi;
    cpu.reg[X86B_ESI] = in.esi;
    cpu.reg[X86B_EBX] = in.ebx;
    cpu.reg[X86B_EDX] = in.edx;
    cpu.reg[X86B_ECX] = in.ecx;
    cpu.reg[X86B_EAX] = in.eax;
    cpu.reg[X86B_EBP] = in.ebp;
    cpu.reg[X86B_ESP] = in.esp;
    cpu.eip = in.eip;
    cpu.eflags = in.eflags;
}

bool validFrame(x86b_gptr teb, x86b_gptr frame) {
    const auto low = at<x86b_gptr>(teb, 8);
    const auto high = at<x86b_gptr>(teb, 4);
    return !(frame & 3) && frame >= low && frame < high && high - frame >= 8;
}

struct HandlerScope {
    x86b_gptr frame, stack;
    const HandlerScope *previous;
    static thread_local const HandlerScope *active;
    HandlerScope(x86b_gptr frame, x86b_gptr stack) : frame(frame), stack(stack), previous(active) {
        active = this;
    }
    ~HandlerScope() { active = previous; }
};
thread_local const HandlerScope *HandlerScope::active = nullptr;
thread_local bool runningFilter;

uint32_t invoke(x86b_thread *thread, const Scratch &scratch, x86b_gptr record, x86b_gptr frame) {
    const HandlerScope handler(frame, x86b_get_reg(thread, X86B_ESP));
    at<x86b_gptr>(scratch.base, Scratch::DispatchOffset) = 0;
    return call(at<x86b_gptr>(frame, 4), X86B_CDECL, X86B_RET_U32,
                {record, frame, scratch.base + Scratch::ContextOffset,
                 scratch.base + Scratch::DispatchOffset}).u32;
}

bool dispatch(x86b_thread *thread, uint32_t code, uint32_t flags, const uint32_t *parameters,
              uint32_t count, x86b_cpu_context &cpu) {
    const auto teb = x86b_get_fs_base(thread);
    if (!teb) return false;
    Scratch scratch;
    if (!scratch.base) return false;
    auto &record = scratch.record();
    record = {code, flags, 0, cpu.eip, std::min(count, 15U), {}};
    if (record.count) memcpy(record.parameters, parameters, record.count * 4);
    save(scratch.context(), cpu);
    x86b_gptr nestedFrame = 0;
    for (auto frame = at<x86b_gptr>(teb, 0); frame != Invalid;) {
        if (!validFrame(teb, frame)) {
            record.flags |= InvalidStack;
            break;
        }
        const auto next = at<x86b_gptr>(frame, 0);
        if (next <= frame || !at<x86b_gptr>(frame, 4)) {
            record.flags |= InvalidStack;
            break;
        }
        bool insideHandler = false;
        for (auto *scope = HandlerScope::active; scope; scope = scope->previous) {
            if (frame >= scope->stack && frame <= scope->frame) {
                insideHandler = true;
                break;
            }
        }
        if (insideHandler) {
            frame = next;
            continue;
        }
        const auto disposition = invoke(thread, scratch, scratch.base, frame);
        if (frame == nestedFrame) {
            nestedFrame = 0;
            record.flags &= ~NestedCall;
        }
        if (disposition == 2) {
            nestedFrame = std::max(nestedFrame, at<x86b_gptr>(scratch.base, Scratch::DispatchOffset));
            record.flags |= NestedCall;
        }
        if (disposition == 0 && !(record.flags & Noncontinuable)) {
            restore(cpu, scratch.context());
            return true;
        }
        if (disposition != 1 && disposition != 2) break;
        frame = next;
    }
    const auto filter = getUnhandledFilter();
    if (filter && !runningFilter) {
        at<x86b_gptr>(scratch.base, Scratch::PointersOffset) = scratch.base;
        at<x86b_gptr>(scratch.base, Scratch::PointersOffset + 4) = scratch.base + Scratch::ContextOffset;
        runningFilter = true;
        const auto disposition = call(filter, X86B_STDCALL, X86B_RET_U32,
                                      {scratch.base + Scratch::PointersOffset}).u32;
        runningFilter = false;
        if (disposition == Invalid && !(record.flags & Noncontinuable)) {
            restore(cpu, scratch.context());
            return true;
        }
    }
    return false;
}

int faultHook(x86b_thread *thread, uint32_t code, const uint32_t *parameters, uint32_t count,
              x86b_cpu_context *context) {
    return dispatch(thread, code, 0, parameters, count, *context);
}

x86b_cpu_context callerContext(x86b_thread *thread, unsigned words) {
    x86b_cpu_context context{};
    x86b_get_context(thread, &context);
    context.eip = at<uint32_t>(context.reg[X86B_ESP], 0);
    context.reg[X86B_ESP] += (words + 1) * 4;
    return context;
}

[[noreturn]] void unhandled(const char *source, uint32_t code, uint32_t address) {
    char text[96];
    snprintf(text, sizeof(text), "%s: unhandled guest exception 0x%08x at 0x%08x", source, code, address);
    log(text);
    std::abort();
}
} // namespace

void installSeh() {
    x86b_set_fault_hook(faultHook);
}

uint32_t raiseException(x86b_thread *thread, const Api &api) {
    const uint32_t code = arg(thread, 0);
    auto cpu = callerContext(thread, api.words);
    const auto parameters = guest<uint32_t>(arg(thread, 3));
    if (!dispatch(thread, code, arg(thread, 1) & Noncontinuable, parameters,
                  parameters ? arg(thread, 2) : 0, cpu))
        unhandled("RaiseException", code, cpu.eip);
    x86b_resume(thread, &cpu);
    return 0;
}

uint32_t rtlUnwind(x86b_thread *thread, const Api &api) {
    const auto target = arg(thread, 0);
    const auto ip = arg(thread, 1);
    auto record = arg(thread, 2);
    const auto value = arg(thread, 3);
    const auto teb = x86b_get_fs_base(thread);
    auto cpu = callerContext(thread, api.words);
    if (!teb) unhandled("RtlUnwind", UnwindStatus, ip);
    Scratch scratch;
    if (!scratch.base) unhandled("RtlUnwind", UnwindStatus, ip);
    if (!record) {
        scratch.record() = {UnwindStatus, 0, 0, cpu.eip, 0, {}};
        record = scratch.base;
    }
    auto &exception = at<Record>(record, 0);
    exception.flags |= Unwinding | (target ? 0 : ExitUnwind);
    // i386 resumes at the call site. MSVC uses ordinary guest code to
    // transfer to the catch frame after this unwind returns.
    cpu.reg[X86B_EAX] = value;
    save(scratch.context(), cpu);
    auto &head = at<x86b_gptr>(teb, 0);
    while (head != Invalid && head != target) {
        const auto frame = head;
        if (!validFrame(teb, frame) || (target && frame > target))
            unhandled("RtlUnwind", UnwindStatus, ip);
        const auto next = at<x86b_gptr>(frame, 0);
        if (next <= frame || !at<x86b_gptr>(frame, 4))
            unhandled("RtlUnwind", UnwindStatus, ip);
        const auto disposition = invoke(thread, scratch, record, frame);
        if (disposition == 1) {
            head = next;
        } else if (disposition == 3) {
            const auto collided = at<x86b_gptr>(scratch.base, Scratch::DispatchOffset);
            if (collided < frame || !validFrame(teb, collided))
                unhandled("RtlUnwind", UnwindStatus, ip);
            const auto after = at<x86b_gptr>(collided, 0);
            if (after <= collided) unhandled("RtlUnwind", UnwindStatus, ip);
            head = after;
        } else {
            unhandled("RtlUnwind", UnwindStatus, ip);
        }
    }
    if (target && head != target) unhandled("RtlUnwind", UnwindStatus, ip);
    restore(cpu, scratch.context());
    x86b_resume(thread, &cpu);
    return value;
}
} // namespace pe
