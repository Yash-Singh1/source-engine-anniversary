#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
core=${X86BRIDGE_BUILD:-../build}
llvm=${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}
mkdir -p out/pe
# The current PE lane reserves the production tier0/vstdlib names for its built-ins.
ln -sfn ../dll/tier0/tier0.dll out/pe/g1-tier0.dll
ln -sfn ../dll/vstdlib/vstdlib.dll out/pe/g1-vstdlib.dll
"$llvm/clang++" -std=c++20 -O2 -arch arm64 -mmacosx-version-min=15.0 -I../include -I../pe \
    pe-inspect.cpp ../pe/{image,loader,seh,source,win32}.cpp "$core/core/libx86bridge.a" \
    "$core"/fex/FEXCore/Source/lib{FEXCore,FEXCore_Base,JemallocDummy}.a \
    "$core/fex/External/fmt/libfmt.a" "$core/fex/External/xxhash/cmake_unofficial/libxxhash.a" \
    "$core/fex/External/cephes/libcephes_128bit.a" "$core/fex/External/SoftFloat-3e/libsoftfloat_3e.a" \
    -framework CoreFoundation -liconv -o out/pe/inspect
out/pe/inspect "$PWD/out/pe" "${1:-g1-tier0.dll}" "${2:---inspect}"
