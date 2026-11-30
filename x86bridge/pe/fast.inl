// Kernel32 calls the engine makes thousands of times a frame, as guest code: a host
// transition and a shared lock for each was most of the main thread's time. TLS,
// the last error and the thread ID live in the TEB. A critical section is a
// three-state word in LockCount (-1 free, 0 held, 1 held with waiters) beside the
// usual owner and recursion fields; only waiting and waking leave the guest.
//
// Assembled with llvm-mc --triple=i686 from:
//
//   tls_get:
//       mov ecx, [esp+4]
//       mov dword ptr fs:[0x34], 0
//       cmp ecx, 64
//       jae tls_get_high
//       mov eax, fs:[ecx*4+0xE10]
//       ret 4
//   tls_get_high:
//       cmp ecx, 1088
//       jae tls_get_bad
//       mov eax, fs:[0xF94]
//       mov eax, [eax+ecx*4-256]
//       ret 4
//   tls_get_bad:
//       mov dword ptr fs:[0x34], 87
//       xor eax, eax
//       ret 4
//   tls_set:
//       mov ecx, [esp+4]
//       mov edx, [esp+8]
//       cmp ecx, 64
//       jae tls_set_high
//       mov fs:[ecx*4+0xE10], edx
//       mov eax, 1
//       ret 8
//   tls_set_high:
//       cmp ecx, 1088
//       jae tls_set_bad
//       mov eax, fs:[0xF94]
//       mov [eax+ecx*4-256], edx
//       mov eax, 1
//       ret 8
//   tls_set_bad:
//       mov dword ptr fs:[0x34], 87
//       xor eax, eax
//       ret 8
//   last_error:
//       mov eax, fs:[0x34]
//       ret
//   set_last_error:
//       mov eax, [esp+4]
//       mov fs:[0x34], eax
//       ret 4
//   thread_id:
//       mov eax, fs:[0x24]
//       ret
//   enter:
//       mov ecx, [esp+4]
//       mov edx, fs:[0x24]
//       cmp [ecx+12], edx
//       je enter_again
//       mov eax, -1
//       xor edx, edx
//       lock cmpxchg [ecx+4], edx
//       jne enter_wait
//       mov edx, fs:[0x24]
//       mov [ecx+12], edx
//       mov dword ptr [ecx+8], 1
//       ret 4
//   enter_again:
//       inc dword ptr [ecx+8]
//       ret 4
//   enter_wait:
//       mov eax, 0x11111111
//       jmp eax
//   try_enter:
//       mov ecx, [esp+4]
//       mov edx, fs:[0x24]
//       cmp [ecx+12], edx
//       je try_again
//       mov eax, -1
//       xor edx, edx
//       lock cmpxchg [ecx+4], edx
//       jne try_busy
//       mov edx, fs:[0x24]
//       mov [ecx+12], edx
//       mov dword ptr [ecx+8], 1
//       mov eax, 1
//       ret 4
//   try_again:
//       inc dword ptr [ecx+8]
//       mov eax, 1
//       ret 4
//   try_busy:
//       xor eax, eax
//       ret 4
//   leave_section:
//       mov ecx, [esp+4]
//       dec dword ptr [ecx+8]
//       jnz leave_done
//       mov dword ptr [ecx+12], 0
//       mov eax, -1
//       xchg [ecx+4], eax
//       test eax, eax
//       jg leave_wake
//   leave_done:
//       ret 4
//   leave_wake:
//       mov eax, 0x22222222
//       jmp eax

constexpr uint8_t fastCode[] = {
    0x8b, 0x4c, 0x24, 0x04, 0x64, 0xc7, 0x05, 0x34, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x83, 0xf9, 0x40, 0x73, 0x0b, 0x64, 0x8b, 0x04, 0x8d,
    0x10, 0x0e, 0x00, 0x00, 0xc2, 0x04, 0x00, 0x81, 0xf9, 0x40, 0x04, 0x00,
    0x00, 0x73, 0x10, 0x64, 0xa1, 0x94, 0x0f, 0x00, 0x00, 0x8b, 0x84, 0x88,
    0x00, 0xff, 0xff, 0xff, 0xc2, 0x04, 0x00, 0x64, 0xc7, 0x05, 0x34, 0x00,
    0x00, 0x00, 0x57, 0x00, 0x00, 0x00, 0x31, 0xc0, 0xc2, 0x04, 0x00, 0x8b,
    0x4c, 0x24, 0x04, 0x8b, 0x54, 0x24, 0x08, 0x83, 0xf9, 0x40, 0x73, 0x10,
    0x64, 0x89, 0x14, 0x8d, 0x10, 0x0e, 0x00, 0x00, 0xb8, 0x01, 0x00, 0x00,
    0x00, 0xc2, 0x08, 0x00, 0x81, 0xf9, 0x40, 0x04, 0x00, 0x00, 0x73, 0x15,
    0x64, 0xa1, 0x94, 0x0f, 0x00, 0x00, 0x89, 0x94, 0x88, 0x00, 0xff, 0xff,
    0xff, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xc2, 0x08, 0x00, 0x64, 0xc7, 0x05,
    0x34, 0x00, 0x00, 0x00, 0x57, 0x00, 0x00, 0x00, 0x31, 0xc0, 0xc2, 0x08,
    0x00, 0x64, 0xa1, 0x34, 0x00, 0x00, 0x00, 0xc3, 0x8b, 0x44, 0x24, 0x04,
    0x64, 0xa3, 0x34, 0x00, 0x00, 0x00, 0xc2, 0x04, 0x00, 0x64, 0xa1, 0x24,
    0x00, 0x00, 0x00, 0xc3, 0x8b, 0x4c, 0x24, 0x04, 0x64, 0x8b, 0x15, 0x24,
    0x00, 0x00, 0x00, 0x39, 0x51, 0x0c, 0x74, 0x22, 0xb8, 0xff, 0xff, 0xff,
    0xff, 0x31, 0xd2, 0xf0, 0x0f, 0xb1, 0x51, 0x04, 0x75, 0x1a, 0x64, 0x8b,
    0x15, 0x24, 0x00, 0x00, 0x00, 0x89, 0x51, 0x0c, 0xc7, 0x41, 0x08, 0x01,
    0x00, 0x00, 0x00, 0xc2, 0x04, 0x00, 0xff, 0x41, 0x08, 0xc2, 0x04, 0x00,
    0xb8, 0x11, 0x11, 0x11, 0x11, 0xff, 0xe0, 0x8b, 0x4c, 0x24, 0x04, 0x64,
    0x8b, 0x15, 0x24, 0x00, 0x00, 0x00, 0x39, 0x51, 0x0c, 0x74, 0x27, 0xb8,
    0xff, 0xff, 0xff, 0xff, 0x31, 0xd2, 0xf0, 0x0f, 0xb1, 0x51, 0x04, 0x75,
    0x24, 0x64, 0x8b, 0x15, 0x24, 0x00, 0x00, 0x00, 0x89, 0x51, 0x0c, 0xc7,
    0x41, 0x08, 0x01, 0x00, 0x00, 0x00, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xc2,
    0x04, 0x00, 0xff, 0x41, 0x08, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xc2, 0x04,
    0x00, 0x31, 0xc0, 0xc2, 0x04, 0x00, 0x8b, 0x4c, 0x24, 0x04, 0xff, 0x49,
    0x08, 0x75, 0x13, 0xc7, 0x41, 0x0c, 0x00, 0x00, 0x00, 0x00, 0xb8, 0xff,
    0xff, 0xff, 0xff, 0x87, 0x41, 0x04, 0x85, 0xc0, 0x7f, 0x03, 0xc2, 0x04,
    0x00, 0xb8, 0x22, 0x22, 0x22, 0x22, 0xff, 0xe0
};
// Immediate operands patched with the slow-path host stubs.
constexpr size_t FastWaitSlot = 229, FastWakeSlot = 338;
struct FastExport { std::string_view name; uint16_t offset; };
constexpr FastExport fastExports[] = {
    {"TlsGetValue", 0},
    {"TlsSetValue", 71},
    {"GetLastError", 145},
    {"SetLastError", 152},
    {"GetCurrentThreadId", 165},
    {"EnterCriticalSection", 172},
    {"TryEnterCriticalSection", 235},
    {"LeaveCriticalSection", 306},
};
x86b_gptr fastPage;

std::atomic_ref<int32_t> sectionState(x86b_gptr section) {
    return std::atomic_ref<int32_t>(at<int32_t>(section, 4));
}

void acquireSection(x86b_gptr section) {
    auto state = sectionState(section);
    for (unsigned spin = 0; spin < 64; ++spin) {
        int32_t expected = -1;
        if (state.compare_exchange_weak(expected, 0)) return;
    }
    // Mark the section contended so that its owner wakes a waiter.
    while (state.exchange(1) != -1)
        os_sync_wait_on_address(guest<void>(section + 4), 1, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE);
}

void wakeSection(x86b_gptr section) {
    os_sync_wake_by_address_any(guest<void>(section + 4), 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}

// The host side of a critical section, for condition variable waits.
struct SectionLock {
    x86b_gptr section;
    uint32_t thread;
    void lock() {
        acquireSection(section);
        at<uint32_t>(section, 12) = thread;
        at<uint32_t>(section, 8) = 1;
    }
    void unlock() {
        at<uint32_t>(section, 8) = 0;
        at<uint32_t>(section, 12) = 0;
        if (sectionState(section).exchange(-1) > 0) wakeSection(section);
    }
};

uint32_t currentThreadId(x86b_thread *t) { return at<uint32_t>(x86b_get_fs_base(t), 0x24); }

uint32_t sectionWait(x86b_thread *t, void *) {
    SectionLock{x86b_arg(t, 0), currentThreadId(t)}.lock();
    return 4;
}

uint32_t sectionWake(x86b_thread *t, void *) {
    wakeSection(x86b_arg(t, 0));
    return 4;
}

bool installFastPaths() {
    fastPage = allocate(4096);
    const auto wait = x86b_make_host_stub(sectionWait, nullptr, "kernel32.dll!EnterCriticalSection");
    const auto wake = x86b_make_host_stub(sectionWake, nullptr, "kernel32.dll!LeaveCriticalSection");
    if (!fastPage || !wait || !wake) return false;
    memcpy(guest<void>(fastPage), fastCode, sizeof(fastCode));
    memcpy(guest<void>(fastPage + FastWaitSlot), &wait, 4);
    memcpy(guest<void>(fastPage + FastWakeSlot), &wake, 4);
    return x86b_protect(fastPage, 4096, X86B_PROT_R | X86B_PROT_X) == 0;
}

x86b_gptr fastExport(std::string_view name) {
    for (const auto &entry : fastExports)
        if (fastPage && entry.name == name) return fastPage + entry.offset;
    return 0;
}
