/* MSVC x86 ABI used by the SDK's static D3DX9 shader compiler. */
#define _CRT_RAND_S
#include <stdlib.h>

unsigned int cookie __asm__("___security_cookie");

static void __attribute__((constructor)) initialize_cookie(void)
{
    if (rand_s(&cookie) || !cookie)
        abort();
}

void __attribute__((fastcall)) check_cookie(unsigned int value) __asm__("@__security_check_cookie@4");
void __attribute__((fastcall)) check_cookie(unsigned int value)
{
    if (cookie != value)
        abort();
}

/* The x86 stack probe in libgcc adjusts ESP just like MSVC's _chkstk. */
__asm__(".text\n.globl __chkstk, __alloca_probe\n__chkstk:\n__alloca_probe:\njmp ___chkstk");
