    .text
    .globl _add42
_add42:
    movl 4(%esp), %eax
    addl $42, %eax
    retl

    .data
    .long _add42
