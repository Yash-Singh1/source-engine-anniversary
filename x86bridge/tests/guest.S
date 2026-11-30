.intel_syntax noprefix
.text
blob:
.long cdecl_func - blob, stdcall_func - blob, thiscall_func - blob, fastcall_func - blob
.long u64_func - blob, float_func - blob, double_func - blob, sse2_func - blob
.long stdcall_stub - blob, nested_func - blob, thread_func - blob, fault_func - blob
.long fault_resume - blob, stub_resume - blob, stub_resume_target - blob, callback_float - blob
.long fs_reload - blob, callback_rounding - blob, round_nearest - blob, pressure_func - blob

cdecl_func:
    mov eax, [esp + 4]
    imul eax, eax, 10
    add eax, [esp + 8]
    ret

stdcall_func:
    mov eax, [esp + 4]
    xor eax, [esp + 8]
    ret 8

thiscall_func:
    mov eax, [ecx]
    add eax, [esp + 4]
    ret 4

fastcall_func:
    lea eax, [ecx + 2 * edx]
    add eax, [esp + 4]
    ret 4

u64_func:
    mov eax, [esp + 4]
    mov edx, [esp + 8]
    ret

float_func:
    fld DWORD PTR [esp + 4]
    fmul DWORD PTR [esp + 8]
    ret

double_func:
    fld QWORD PTR [esp + 4]
    fadd QWORD PTR [esp + 12]
    ret

sse2_func:
    movsd xmm0, QWORD PTR [esp + 4]
    mulsd xmm0, QWORD PTR [esp + 12]
    sub esp, 8
    movsd QWORD PTR [esp], xmm0
    fld QWORD PTR [esp]
    add esp, 8
    ret

stdcall_stub:
    mov edx, [esp + 4]
    push 23
    push 19
    call edx
    # If the host popped 8 bytes this RET reads our original return address.
    ret

nested_func:
    mov eax, [esp + 8]
    test eax, eax
    jz nested_done
    mov ecx, eax
    dec eax
    mov edx, [esp + 4]
    push eax
    call edx
    add esp, 4
    add eax, ecx
nested_done:
    ret

thread_func:
    mov eax, [esp + 4]
    call eax
    mov edx, esp
    mov eax, fs:[0x14]
    ret

fault_func:
    mov ecx, 0x12345678
    xor eax, eax
    mov eax, [eax]
fault_resume:
    ret

stub_resume:
    mov eax, [esp + 4]
    call eax
    int3
stub_resume_target:
    ret

callback_float:
    fld1
    mov eax, [esp + 4]
    call eax
    faddp
    ret

fs_reload:
    mov ax, fs
    mov fs, ax
    mov eax, fs:[0x14]
    ret

callback_rounding:
    sub esp, 4
    mov DWORD PTR [esp], 0x3f80
    ldmxcsr [esp]
    movsd xmm0, QWORD PTR [esp + 12]
    call DWORD PTR [esp + 8]
    cvtsd2si eax, xmm0
    mov DWORD PTR [esp], 0x1f80
    ldmxcsr [esp]
    add esp, 4
    ret

# A long block with many absolute operands and stack accesses. It makes the JIT's
# register allocator use its whole pool, which once overlapped the guest base register.
pressure_func:
    sub esp, 0x20
    pxor xmm0, xmm0
.irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23
    paddd xmm0, [0x50000000 + \i * 16]
.endr
    movdqu [esp], xmm0
.irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23
    paddd xmm0, [0x50000000 + \i * 16]
    movdqu [esp + 16], xmm0
.endr
    movd eax, xmm0
    add esp, 0x20
    ret

round_nearest:
    sub esp, 4
    mov DWORD PTR [esp], 0x1f80
    ldmxcsr [esp]
    add esp, 4
    ret
