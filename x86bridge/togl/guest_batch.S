#include "guest_layout.h"

.intel_syntax noprefix
.text

// The first instruction is patched to jump to the synchronous host stub.
// The remaining header words locate the recorders in command order.
.Lblob:
.Lhost:
    .byte 0xe9
    .long 0
    .p2align 2
#define TOGL_COMMAND(name, ...) .long .L##name - .Lblob
#define TOGL_SAMPLERS TOGL_COMMAND
#include "commands.inc"
#undef TOGL_SAMPLERS
#undef TOGL_COMMAND

// The stack bounds let the current GL owner record commands. Other callers
// and a full queue take the original synchronous path, which drains first.
.set opcode, 0
.macro recorder name, stdcall, argc, vector_words
.L\name:
    .if \stdcall
        mov edx, [esp + 4]
    .else
        mov edx, ecx
    .endif
    mov eax, [edx + TOGL_PROXY_BATCH]
    test eax, eax
    jz .Lslow\@
    mov edx, esp
    sub edx, [eax + TOGL_BATCH_STACK_LOW]
    cmp edx, [eax + TOGL_BATCH_STACK_SIZE]
    jae .Lslow\@
    mov edx, [eax + TOGL_BATCH_CURSOR]
    cmp edx, TOGL_BATCH_SIZE - TOGL_BATCH_MAX_RECORD
    ja .Lslow\@

    .if \vector_words
        // Snapshot the caller's constant data. The pointer may be reused or
        // go out of scope before replay. The native call handles larger uploads.
        cmp dword ptr [esp + 16], TOGL_BATCH_MAX_CONSTANTS
        ja .Lslow\@
        cmp dword ptr [esp + 12], 0
        je .Lslow\@
        // XMM0 is caller-saved. A single float vector fits in one load and store.
        .if \vector_words == 4
            cmp dword ptr [esp + 16], 1
            jne .Lcopy\@
            mov ecx, [esp + 12]
            movups xmm0, [ecx]
            movups [eax + edx + 12], xmm0
            mov dword ptr [eax + edx], opcode
            mov ecx, [esp + 8]
            mov [eax + edx + 4], ecx
            mov dword ptr [eax + edx + 8], 1
            add edx, 28
            mov [eax + TOGL_BATCH_CURSOR], edx
            xor eax, eax
            ret 16
.Lcopy\@:
        .endif
        push esi
        push edi
        lea edi, [eax + edx]
        mov dword ptr [edi], opcode
        mov edx, [esp + 16]
        mov [edi + 4], edx
        mov ecx, [esp + 24]
        mov [edi + 8], ecx
        .if \vector_words == 4
            shl ecx, 2
        .endif
        mov esi, [esp + 20]
        add edi, 12
        rep movsd
        sub edi, eax
        mov [eax + TOGL_BATCH_CURSOR], edi
        pop edi
        pop esi
    .else
        mov dword ptr [eax + edx], opcode
        .set param, 0
        .rept \argc / 4
            movups xmm0, [esp + 4 * (1 + \stdcall + param)]
            movups [eax + edx + 4 * (1 + param)], xmm0
            .set param, param + 4
        .endr
        .if (\argc - param) >= 2
            movq xmm0, [esp + 4 * (1 + \stdcall + param)]
            movq [eax + edx + 4 * (1 + param)], xmm0
            .set param, param + 2
        .endif
        .if \argc > param
            mov ecx, [esp + 4 * (1 + \stdcall + param)]
            mov [eax + edx + 4 * (1 + param)], ecx
        .endif
        add edx, 4 * (1 + \argc)
        mov [eax + TOGL_BATCH_CURSOR], edx
    .endif
    xor eax, eax
    ret 4 * (\argc + \stdcall)

.Lslow\@:
    mov eax, opcode
    jmp .Lhost
    .set opcode, opcode + 1
.endm

#define TOGL_COMMAND(name, stdcall, argc, vector_words) recorder name, stdcall, argc, vector_words
#define TOGL_SAMPLERS TOGL_COMMAND
#include "commands.inc"
