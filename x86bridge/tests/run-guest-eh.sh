#!/bin/bash
set -euo pipefail
ulimit -c 0

root="$(cd "$(dirname "$0")/.." && pwd)"
scratch="${RTBR_SCRATCH:-/Volumes/Storage/sco/mods/rtbr-scratch}"
mkdir -p "$scratch"
export TMPDIR="$(mktemp -d "$scratch/guest-eh.XXXXXXXX")"
trap 'rm -rf "$TMPDIR"' EXIT

llvm="${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}"
link="${LLD_LINK:-/opt/homebrew/opt/lld/bin/lld-link}"
vs="${BYTEMATCH_MSVC2013:-$HOME/.cache/source-bytematch/toolchain/win32/vs2013u5}"
sdk="$vs/sdk71a/Lib"
for dll in throw catch; do
    defines=()
    dependencies=()
    if [[ "$dll" == throw ]]; then
        defines=(-DTHROW_DLL)
    else
        dependencies=("$TMPDIR/throw.lib")
    fi
    "$llvm/clang++" --target=i686-pc-windows-msvc -fms-compatibility-version=18.00.40629 \
        -fexceptions -fcxx-exceptions -fno-stack-protector ${defines[@]+"${defines[@]}"} \
        -idirafter "$vs/VC/include" -idirafter "$vs/sdk71a/Include" -Wno-everything \
        -c "$root/tests/pe_guest_eh.cpp" -o "$TMPDIR/$dll.obj"
    "$link" /dll /machine:x86 /safeseh:no /manifest:no "/out:$TMPDIR/$dll.dll" \
        "/libpath:$vs/VC/lib" "/libpath:$sdk" "$root/guest-build/out/obj/dllcrt0.obj" \
        "$TMPDIR/$dll.obj" ${dependencies[@]+"${dependencies[@]}"} libcmt.lib oldnames.lib kernel32.lib
done
X86BP_TEST_SOURCE="$root/tests/pe_guest_eh_host.cpp" "$root/pe/run-tests.sh" --real "$TMPDIR"
