    .text
    .globl _DllMain@12
_DllMain@12:
    movl $1, %eax
    retl $12

    .globl _delay_probe
_delay_probe:
    pushl 4(%esp)
    calll *__imp__add42
    addl $4, %esp
    retl

    # The delay-load helper of the MSVC runtime, through the system's resolver:
    # ResolveDelayLoadedAPI(__ImageBase, descriptor, NULL, NULL, IAT entry, 0).
    .globl ___delayLoadHelper2@8
___delayLoadHelper2@8:
    pushl $0
    pushl 12(%esp)
    pushl $0
    pushl $0
    pushl 20(%esp)
    pushl $___ImageBase
    calll *__imp__ResolveDelayLoadedAPI@24
    retl $8

    .globl _raise_probe
_raise_probe:
    pushl $_handler
    pushl %fs:0
    movl %esp, %fs:0
    pushl $0
    pushl $0
    pushl $0
    pushl $0xe1234567
    calll *__imp__RaiseException@16
    popl %fs:0
    addl $4, %esp
    retl

    .globl _fault_probe
_fault_probe:
    pushl $_handler
    pushl %fs:0
    movl %esp, %fs:0
    xorl %eax, %eax
    movl (%eax), %eax
    ud2
.Lfault_continue:
    popl %fs:0
    addl $4, %esp
    retl

    # A read at 0 - 2, which wraps to 0xfffffffe.
    .globl _wrap_probe
_wrap_probe:
    pushl $_handler
    pushl %fs:0
    movl %esp, %fs:0
    xorl %eax, %eax
    movl -2(%eax), %eax
    ud2
.Lwrap_continue:
    popl %fs:0
    addl $4, %esp
    retl

    .globl _unwind_probe
_unwind_probe:
    pushl $_handler
    pushl %fs:0
    movl %esp, %fs:0
    xorl %eax, %eax
    movl %eax, _unwind_observed
    pushl $0x1234
    pushl $0
    pushl $0
    pushl $0
    calll *__imp__RtlUnwind@16
    addl $8, %esp
    cmpl $0x1234, %eax
    jne .Lunwind_failed
    cmpl $0xffffffff, %fs:0
    jne .Lunwind_failed
    movl _unwind_observed, %eax
    retl
.Lunwind_failed:
    xorl %eax, %eax
    retl

_handler:
    movl 4(%esp), %ecx
    movl 12(%esp), %edx
    cmpl $0xe1234567, (%ecx)
    je .Lraise
    cmpl $0xc0000005, (%ecx)
    je .Lfault
    cmpl $0xc0000027, (%ecx)
    jne .Lsearch
    movl 4(%ecx), %eax
    movl %eax, _unwind_observed
.Lsearch:
    movl $1, %eax
    retl
.Lfault:
    cmpl $2, 16(%ecx)
    jne .Lsearch
    cmpl $0, 20(%ecx)
    jne .Lsearch
    cmpl $0xfffffffe, 24(%ecx)
    je .Lwrapped
    cmpl $0, 24(%ecx)
    jne .Lsearch
    movl $.Lfault_continue, 0xb8(%edx)
    jmp .Lraise
.Lwrapped:
    movl $.Lwrap_continue, 0xb8(%edx)
.Lraise:
    movl $0x23232323, 0xb0(%edx)
    xorl %eax, %eax
    retl

    .data
_unwind_observed:
    .long 0

    .text
    .globl _thread_probe@4
_thread_probe@4:
    movl 4(%esp), %eax
    addl $1, %eax
    retl $4
