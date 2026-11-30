#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
llvm=${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}
core=${X86BRIDGE_BUILD:-../build}
mkdir -p out/bench
python3 - <<'PY'
from pathlib import Path
import re
source = Path("../../mathlib/mathlib_base.cpp").read_text()
match = re.search(r"^void ConcatTransforms \(.*?^\}", source, re.M | re.S)
assert match
body = match[0].replace("matrix3x4_t& out)", "matrix3x4_t& out, Bits4 mask)")
body = body.replace("*(fltx4 *)(&g_SIMD_ComponentMask[3])", "(fltx4)mask")
Path("out/bench/concat.inc").write_text("static " + body + "\n")
PY
flags=(-std=c++20 -O3 -ffp-contract=off -fno-stack-protector -Iout/bench)
"$llvm/clang++" -target i686-pc-windows-msvc -msse2 "${flags[@]}" -c kernels.cpp -o out/bench/kernels.obj
if ! "$llvm/llvm-readobj" --relocations out/bench/kernels.obj | awk '/Section .*\.text/{bad=1} END{exit bad}'; then
    echo "Guest code must be relocation-free" >&2
    exit 1
fi
"$llvm/llvm-objcopy" --dump-section .text=out/bench/kernels.bin out/bench/kernels.obj out/bench/copy.obj
symbols=$("$llvm/llvm-nm" --defined-only out/bench/kernels.obj)
matrix=$(awk '$3=="_transform_batch"{print $1}' <<<"$symbols")
walk=$(awk '$3=="_walk_nodes"{print $1}' <<<"$symbols")
test -n "$matrix" && test -n "$walk"
"$llvm/clang++" "${flags[@]}" -arch arm64 -mmacosx-version-min=15.0 -I../include \
    benchmark.cpp kernels.cpp "$core/core/libx86bridge.a" "$core"/fex/FEXCore/Source/lib{FEXCore,FEXCore_Base,JemallocDummy}.a \
    "$core/fex/External/fmt/libfmt.a" "$core/fex/External/xxhash/cmake_unofficial/libxxhash.a" \
    "$core/fex/External/cephes/libcephes_128bit.a" "$core/fex/External/SoftFloat-3e/libsoftfloat_3e.a" \
    -o out/bench/benchmark
out/bench/benchmark out/bench/kernels.bin "$matrix" "$walk"
