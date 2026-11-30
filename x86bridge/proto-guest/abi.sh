#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
root=$(cd ../.. && pwd)
ref=${SOURCE_REFERENCES:-$(dirname "$root")/ref}
probes=$ref/abi-probes
clang=${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}/clang++
vs=${BYTEMATCH_MSVC2013:-$HOME/.cache/source-bytematch/toolchain/win32/vs2013u5}
common=(-target i686-pc-windows-msvc -std=c++14 -fms-extensions -fms-compatibility
    -fms-compatibility-version=18.00.40629 -D_X86_ -DWIN32 -D_WINDOWS -DNDEBUG
    -DCOMPILER_MSVC -DCOMPILER_MSVC32 -DMSVC -D_CRT_SECURE_NO_WARNINGS -isystem "$vs/VC/include" -isystem "$vs/sdk71a/Include")
if [[ $# == 0 ]]; then set -- aug sdk mapbase aug-gl aug-retail aug-retail-gl; fi
for side in "$@"; do
    case "$side" in
        aug) src=$root; extra=(-DENGINE_DLL -DVERSION_SAFE_STEAM_API_INTERFACES);;
        aug-retail) src=$root; extra=(-DENGINE_DLL -DVERSION_SAFE_STEAM_API_INTERFACES -DBYTEMATCH_RETAIL);;
        aug-retail-gl) src=$root; extra=(-DENGINE_DLL -DVERSION_SAFE_STEAM_API_INTERFACES -DBYTEMATCH_RETAIL -DDX_TO_GL_ABSTRACTION -DGL_GLEXT_PROTOTYPES -DUSE_SDL);;
        aug-gl) src=$root; extra=(-DENGINE_DLL -DVERSION_SAFE_STEAM_API_INTERFACES -DDX_TO_GL_ABSTRACTION -DGL_GLEXT_PROTOTYPES);;
        sdk) src=$ref/source-sdk-2013/src; extra=();;
        mapbase) src=$ref/mapbase-v7.0/sp/src; extra=(-DMAPBASE -DMAPBASE_VSCRIPT);;
        *) exit 2;;
    esac
    work=$PWD/out/$side
    mkdir -p "$work/overlay"
    python3 prepare-abi.py "$src" "$probes" "$work"
    headers=(-I"$work/overlay" -I"$src/public" -I"$src/common" -I"$src/public/tier0" -I"$src/public/tier1"
        -I"$src/game/shared" -I"$src/game/client" -I"$src/game/server" -I"$src/public/game/client"
        -I"$src/public/game/server" -I"$src/thirdparty/SDL" -I"$src/dx9sdk/include" -I"$probes")
    for flavor in records hl2 vtables; do
        if [[ $flavor == vtables ]]; then
            option=-fdump-vtable-layouts; unit=vtables.cpp; variant=(-DRAD_TELEMETRY_DISABLED)
        else
            option=-fdump-record-layouts; unit=probe.cpp; variant=()
            if [[ $flavor == hl2 ]]; then variant=(-DHL2_DLL); fi
        fi
        "$clang" "${common[@]}" "${extra[@]}" "${headers[@]}" "${variant[@]}" -DRAD_TELEMETRY_DISABLED -Wno-everything \
            '-DRECORDS_FILE="records.h"' -include "$work/guest-prelude.h" -Xclang "$option" \
            -c "$work/$unit" -o "$work/$flavor.obj" >"$work/$flavor.txt" 2>"$work/$flavor.err" || {
            cat "$work/$flavor.err"; exit 1;
        }
    done
done
