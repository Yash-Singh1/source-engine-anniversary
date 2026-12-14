/*
 * The 64-bit ntdll pieces that the WoW64 thunks use when they run as Unix code in the
 * host process (libx86bwine.dylib). The rest come from ntdll.so and from Wine's
 * dlls/ntdll/{alpc,exception,process}.c, built alongside.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winnt.h"
#include "winternl.h"
#include "wine/unixlib.h"
#include "wine/embed.h"

struct _KUSER_SHARED_DATA *user_shared_data;
extern void *user_callbacks[];  /* dlls/wow64win/user.c */

/* What the 64-bit ntdll and wow64win's DllMain would set up. */
void x86bwine_process_init(void)
{
    user_shared_data = (struct _KUSER_SHARED_DATA *)(wine_wow64_base + 0x7ffe0000);
    NtCurrentTeb()->Peb->KernelCallbackTable = (void *)user_callbacks;
}

void * WINAPI RtlAllocateHeap( HANDLE heap, ULONG flags, SIZE_T size )
{
    return (flags & HEAP_ZERO_MEMORY) ? calloc( 1, size ? size : 1 ) : malloc( size ? size : 1 );
}

BOOLEAN WINAPI RtlFreeHeap( HANDLE heap, ULONG flags, void *ptr )
{
    free( ptr );
    return TRUE;
}

void * WINAPI RtlEncodePointer( void *ptr )
{
    return ptr;
}

NTSTATUS WINAPI RtlEnterCriticalSection( RTL_CRITICAL_SECTION *crit )
{
    abort();  /* only vectored handler lists use it; there are none */
}

NTSTATUS WINAPI RtlLeaveCriticalSection( RTL_CRITICAL_SECTION *crit )
{
    abort();
}

ULONG WINAPI RtlWalkFrameChain( void **buffer, ULONG count, ULONG flags )
{
    return 0;
}

void WINAPI DbgUiRemoteBreakin( void *arg )
{
}

PRTL_USER_PROCESS_PARAMETERS WINAPI RtlNormalizeProcessParams( RTL_USER_PROCESS_PARAMETERS *params )
{
    return params;
}

/* Process creation is not supported in an embedded process. */
NTSTATUS WINAPI RtlCreateProcessParametersEx( RTL_USER_PROCESS_PARAMETERS **result,
                                              const UNICODE_STRING *image, const UNICODE_STRING *dllpath,
                                              const UNICODE_STRING *curdir, const UNICODE_STRING *cmdline,
                                              PWSTR env, const UNICODE_STRING *title,
                                              const UNICODE_STRING *desktop, const UNICODE_STRING *shellinfo,
                                              const UNICODE_STRING *runtime, ULONG flags )
{
    *result = NULL;
    return STATUS_NOT_SUPPORTED;
}

void WINAPI RtlDestroyProcessParameters( RTL_USER_PROCESS_PARAMETERS *params )
{
}

NTSTATUS WINAPI LdrDisableThreadCalloutsForDll( HMODULE module )
{
    return STATUS_SUCCESS;
}

void WINAPI RtlRaiseException( EXCEPTION_RECORD *rec )
{
    if (rec->ExceptionCode == EXCEPTION_WINE_STUB && rec->NumberParameters >= 2)
        fprintf( stderr, "wine: unimplemented function %s.%s\n",
                 (const char *)rec->ExceptionInformation[0], (const char *)rec->ExceptionInformation[1] );
    else
        fprintf( stderr, "wine: exception %08x in WoW64 code\n", (int)rec->ExceptionCode );
    abort();
}

/* Exports of a PE image mapped in the window, 32- or 64-bit. */
void * WINAPI RtlFindExportedRoutineByName( HMODULE module, const char *name )
{
    const char *base = (const char *)module;
    const IMAGE_NT_HEADERS32 *nt = (const IMAGE_NT_HEADERS32 *)(base + ((const IMAGE_DOS_HEADER *)base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY *dir;
    const IMAGE_EXPORT_DIRECTORY *exports;
    const DWORD *names, *functions;
    const WORD *ordinals;
    int min = 0, max;

    if (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC)
        dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    else
        dir = &((const IMAGE_NT_HEADERS64 *)nt)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir->VirtualAddress || dir->Size < sizeof(*exports)) return NULL;
    exports = (const IMAGE_EXPORT_DIRECTORY *)(base + dir->VirtualAddress);
    names = (const DWORD *)(base + exports->AddressOfNames);
    ordinals = (const WORD *)(base + exports->AddressOfNameOrdinals);
    functions = (const DWORD *)(base + exports->AddressOfFunctions);
    max = exports->NumberOfNames - 1;
    while (min <= max)
    {
        int pos = (min + max) / 2, res = strcmp( base + names[pos], name );
        if (!res)
        {
            DWORD rva = ordinals[pos] < exports->NumberOfFunctions ? functions[ordinals[pos]] : 0;
            /* no forwarders */
            if (!rva || (rva >= dir->VirtualAddress && rva < dir->VirtualAddress + dir->Size)) return NULL;
            return (void *)(base + rva);
        }
        if (res > 0) max = pos - 1;
        else min = pos + 1;
    }
    return NULL;
}

DWORD WINAPI RtlRunOnceExecuteOnce( RTL_RUN_ONCE *once, PRTL_RUN_ONCE_INIT_FN func, void *param, void **context )
{
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    DWORD ret = STATUS_SUCCESS;

    pthread_mutex_lock( &mutex );
    if (!once->Ptr)
    {
        if (func( once, param, context )) once->Ptr = (void *)1;
        else ret = STATUS_UNSUCCESSFUL;
    }
    pthread_mutex_unlock( &mutex );
    return ret;
}
