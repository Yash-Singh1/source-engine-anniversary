#!/bin/bash
set -euo pipefail

pe="$(cd "$(dirname "$0")" && pwd)"
root="$(dirname "$pe")"
test_sources="$root/tests"
binary=$(mktemp "${TMPDIR:-/tmp}/x86bridge-pe-test.XXXXXXXX")
trap 'rm -f "$binary"' EXIT

args=(-std=c++20 -g -O1 -Wall -Wextra -Werror -I"$root/include" -I"$pe"
      "${X86BP_TEST_SOURCE:-$test_sources/pe_mod_tests.cpp}" "$pe"/{image,loader,seh,source,steam,win32}.cpp
      -framework CoreFoundation -liconv)

if [[ "${1:-}" == --real ]]; then
    shift
    core_build="${X86B_CORE_BUILD:-$root/build}"
    fex="$core_build/fex"
    args+=("$core_build/core/libx86bridge.a"
           "$fex/FEXCore/Source/"{libFEXCore,libFEXCore_Base,libJemallocDummy}.a
           "$fex/External/fmt/libfmt.a"
           "$fex/External/xxhash/cmake_unofficial/libxxhash.a"
           "$fex/External/cephes/libcephes_128bit.a"
           "$fex/External/SoftFloat-3e/libsoftfloat_3e.a")
else
    args+=("$test_sources/pe_fake_core.cpp")
fi
"${CXX:-clang++}" "${args[@]}" -o "$binary"
"$binary" "$@"
