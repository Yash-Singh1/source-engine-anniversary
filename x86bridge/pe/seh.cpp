#include "internal.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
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
    static constexpr uint32_t ContextOffset = 128, DispatchOffset = 1024;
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


uint32_t invoke(x86b_thread *thread, const Scratch &scratch, x86b_gptr record, x86b_gptr frame) {
    const HandlerScope handler(frame, x86b_get_reg(thread, X86B_ESP));
    at<x86b_gptr>(scratch.base, Scratch::DispatchOffset) = 0;
    return call(at<x86b_gptr>(frame, 4), X86B_CDECL, X86B_RET_U32,
                {record, frame, scratch.base + Scratch::ContextOffset,
                 scratch.base + Scratch::DispatchOffset}).u32;
}

// Keep dispatch state on the guest stack. The x86 CRT can abandon the
// handler call and jump directly to a catch frame after RtlUnwind returns.
struct Dispatch {
    Record record;
    Context context;
    x86b_gptr frame, nestedFrame, collidedFrame;
    uint32_t nextVectored, vectoredCount;
    enum Phase { Vectored, Chain, Filter } phase;
    x86b_gptr pointers[2];
};
x86b_gptr dispatcher;
struct VectoredHandler {
    uint32_t id;
    x86b_gptr function;
};
std::mutex vectoredLock;
std::vector<VectoredHandler> vectoredHandlers;
uint32_t nextVectoredId = 1;

void prepareHandler(x86b_cpu_context &cpu, x86b_gptr state, x86b_gptr handler,
                    std::initializer_list<uint32_t> args) {
    const auto stack = state - 16;
    std::copy(args.begin(), args.end(), guest<uint32_t>(stack));
    cpu.reg[X86B_ESP] = stack;
    cpu.reg[X86B_EAX] = handler;
    cpu.reg[X86B_ESI] = state;
    cpu.eip = dispatcher;
}

bool advance(x86b_thread *thread, x86b_gptr state, x86b_cpu_context &cpu) {
    auto &dispatch = at<Dispatch>(state, 0);
    const auto teb = x86b_get_fs_base(thread);
    const x86b_gptr pointers = state + offsetof(Dispatch, pointers);
    for (; dispatch.nextVectored < dispatch.vectoredCount;) {
        const auto id = at<uint32_t>(state, sizeof(Dispatch) + 4 * dispatch.nextVectored++);
        std::lock_guard lock(vectoredLock);
        const auto handler = std::find_if(vectoredHandlers.begin(), vectoredHandlers.end(),
                                         [id](const auto &entry) { return entry.id == id; });
        if (handler == vectoredHandlers.end()) continue;
        dispatch.phase = Dispatch::Vectored;
        prepareHandler(cpu, state, handler->function, {pointers});
        return true;
    }
    dispatch.phase = Dispatch::Chain;
    for (auto frame = dispatch.frame; frame != Invalid;) {
        if (!validFrame(teb, frame)) {
            dispatch.record.flags |= InvalidStack;
            break;
        }
        const auto next = at<x86b_gptr>(frame, 0);
        const auto handler = at<x86b_gptr>(frame, 4);
        if (next <= frame || !handler) {
            dispatch.record.flags |= InvalidStack;
            break;
        }
        bool active = false;
        for (auto *scope = HandlerScope::active; scope; scope = scope->previous) {
            if (frame >= scope->stack && frame <= scope->frame) {
                active = true;
                break;
            }
        }
        if (!active) {
            dispatch.frame = frame;
            dispatch.collidedFrame = 0;
            prepareHandler(cpu, state, handler, {state, frame, state + uint32_t(offsetof(Dispatch, context)),
                                                  state + uint32_t(offsetof(Dispatch, collidedFrame))});
            return true;
        }
        frame = next;
    }
    const auto filter = getUnhandledFilter();
    if (!filter) return false;
    dispatch.phase = Dispatch::Filter;
    prepareHandler(cpu, state, filter, {pointers});
    return true;
}

bool beginDispatch(x86b_thread *thread, uint32_t code, uint32_t flags, const uint32_t *parameters,
                   uint32_t count, x86b_cpu_context &cpu, x86b_gptr stack) {
    const auto teb = x86b_get_fs_base(thread);
    if (!teb) return false;
    x86b_gptr state;
    {
        std::lock_guard lock(vectoredLock);
        const auto bytes = sizeof(Dispatch) + 4 * vectoredHandlers.size();
        if (stack < at<x86b_gptr>(teb, 8) + bytes + 64) return false;
        state = (stack - bytes) & ~15U;
        auto &dispatch = at<Dispatch>(state, 0);
        dispatch = {};
        dispatch.vectoredCount = vectoredHandlers.size();
        for (size_t i = 0; i < vectoredHandlers.size(); ++i)
            at<uint32_t>(state, sizeof(Dispatch) + 4 * i) = vectoredHandlers[i].id;
    }
    auto &dispatch = at<Dispatch>(state, 0);
    dispatch.pointers[0] = state;
    dispatch.pointers[1] = state + uint32_t(offsetof(Dispatch, context));
    dispatch.record = {code, flags, 0, cpu.eip, std::min(count, 15U), {}};
    if (dispatch.record.count)
        memcpy(dispatch.record.parameters, parameters, dispatch.record.count * 4);
    save(dispatch.context, cpu);
    dispatch.frame = at<x86b_gptr>(teb, 0);
    // First-chance exceptions, handled or not, for diagnosing guest failures.
    static const bool report = std::getenv("X86BP_TRACE_SEH") != nullptr;
    if (report) {
        char text[96];
        snprintf(text, sizeof(text), "guest exception 0x%08x (%08x %08x) at ", code,
                 dispatch.record.count > 0 ? dispatch.record.parameters[0] : 0,
                 dispatch.record.count > 1 ? dispatch.record.parameters[1] : 0);
        log(text + describeAddress(dispatch.record.address));
        if (code == 0xc0000005) {
            char registers[160];
            snprintf(registers, sizeof(registers),
                     "  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x",
                     cpu.reg[0], cpu.reg[1], cpu.reg[2], cpu.reg[3], cpu.reg[4], cpu.reg[5], cpu.reg[6],
                     cpu.reg[7]);
            log(registers);
            std::string bytes = "  code:";
            for (unsigned i = 0; i < 12; ++i) {
                char hex[8];
                snprintf(hex, sizeof(hex), " %02x", at<uint8_t>(dispatch.record.address, i));
                bytes += hex;
            }
            log(bytes);
            static const char *const names[] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
            for (unsigned i = 0; i < 8; ++i) {
                if (i == 4) continue;
                if (const auto heap = heapDescribe(cpu.reg[i]); !heap.empty())
                    log(std::string("  ") + names[i] + ": " + heap);
            }
            logGuestStack();
        }
    }
    return advance(thread, state, cpu);
}

int faultHook(x86b_thread *thread, uint32_t code, const uint32_t *parameters, uint32_t count,
              x86b_cpu_context *context) {
    return beginDispatch(thread, code, 0, parameters, count, *context, context->reg[X86B_ESP]);
}

x86b_cpu_context callerContext(x86b_thread *thread, unsigned words) {
    x86b_cpu_context context{};
    x86b_get_context(thread, &context);
    context.eip = at<uint32_t>(context.reg[X86B_ESP], 0);
    context.reg[X86B_ESP] += (words + 1) * 4;
    return context;
}

[[noreturn]] void unhandled(const char *source, uint32_t code, uint32_t address) {
    x86b_crash_report();
    char text[160];
    std::unique_lock lock(loaderLock, std::try_to_lock);
    const auto *module = lock ? containing(address) : nullptr;
    if (module) {
        snprintf(text, sizeof(text), "%s: unhandled guest exception 0x%08x at %s+0x%x (%08x)",
                 source, code, module->name.c_str(), address - module->base, address);
    } else {
        snprintf(text, sizeof(text), "%s: unhandled guest exception 0x%08x at 0x%08x", source, code, address);
    }
    log(text);
    logGuestStack();
    std::abort();
}
uint32_t handlerReturned(x86b_thread *thread, void *) {
    const auto result = arg(thread, 0);
    const auto state = arg(thread, 1);
    auto &dispatch = at<Dispatch>(state, 0);
    x86b_cpu_context cpu{};
    if ((dispatch.phase == Dispatch::Chain ? result == 0 : result == Invalid) &&
        !(dispatch.record.flags & Noncontinuable)) {
        restore(cpu, dispatch.context);
    } else {
        if (dispatch.phase == Dispatch::Filter)
            unhandled("SEH dispatch", dispatch.record.code, dispatch.record.address);
        if (dispatch.phase == Dispatch::Chain) {
            if (result != 1 && result != 2)
                unhandled("SEH dispatch", dispatch.record.code, dispatch.record.address);
            if (dispatch.frame == dispatch.nestedFrame) {
                dispatch.nestedFrame = 0;
                dispatch.record.flags &= ~NestedCall;
            }
            if (result == 2) {
                dispatch.nestedFrame = std::max(dispatch.nestedFrame, dispatch.collidedFrame);
                dispatch.record.flags |= NestedCall;
            }
            dispatch.frame = at<x86b_gptr>(dispatch.frame, 0);
        }
        if (!advance(thread, state, cpu)) {
            if (dispatch.record.code == 0xc0000005 && dispatch.record.count >= 2) {
                char report[160];
                snprintf(report, sizeof(report), "guest access violation type %u at %08x (eax=%08x ecx=%08x edx=%08x)",
                         dispatch.record.parameters[0], dispatch.record.parameters[1],
                         dispatch.context.eax, dispatch.context.ecx, dispatch.context.edx);
                log(report);
            }
            unhandled("SEH dispatch", dispatch.record.code, dispatch.record.address);
        }
    }
    x86b_resume(thread, &cpu);
    return 0;
}
} // namespace

bool installSeh() {
    dispatcher = allocate(4096);
    const auto step = x86b_make_host_stub(handlerReturned, nullptr, "PE SEH handler return");
    if (!dispatcher || !step) return false;
    // call eax; push esi; push eax; mov eax, step; call eax; ud2
    uint8_t code[]{0xff, 0xd0, 0x56, 0x50, 0xb8, 0, 0, 0, 0, 0xff, 0xd0, 0x0f, 0x0b};
    memcpy(code + 5, &step, sizeof(step));
    memcpy(guest<void>(dispatcher), code, sizeof(code));
    if (x86b_protect(dispatcher, 4096, X86B_PROT_R | X86B_PROT_X)) return false;
    x86b_set_fault_hook(faultHook);
    return true;
}

void clearSeh() {
    std::lock_guard lock(vectoredLock);
    vectoredHandlers.clear();
    nextVectoredId = 1;
}

uint32_t vectoredException(x86b_thread *thread, const Api &api) {
    std::lock_guard lock(vectoredLock);
    if (std::string_view(api.name).starts_with("Remove"))
        return std::erase_if(vectoredHandlers, [id = arg(thread, 0)](const auto &entry) {
            return entry.id == id;
        }) != 0;
    const auto function = arg(thread, 1);
    if (!function) return 0;
    const VectoredHandler handler{nextVectoredId++, function};
    if (arg(thread, 0)) vectoredHandlers.insert(vectoredHandlers.begin(), handler);
    else vectoredHandlers.push_back(handler);
    return handler.id;
}

uint32_t raiseException(x86b_thread *thread, const Api &api) {
    const uint32_t code = arg(thread, 0);
    auto cpu = callerContext(thread, api.words);
    const auto parameters = guest<uint32_t>(arg(thread, 3));
    if (!beginDispatch(thread, code, arg(thread, 1) & Noncontinuable, parameters,
                       parameters ? arg(thread, 2) : 0, cpu, x86b_get_reg(thread, X86B_ESP)))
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
