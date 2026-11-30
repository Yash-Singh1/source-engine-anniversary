#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"

out=$1
guest_clang=$2
objcopy=$3
llvm_nm=$4
readobj=$5
mkdir -p "$out"

python3 - "$out/concat.inc" <<'PY'
from pathlib import Path
import re
import sys

source = Path("../../mathlib/mathlib_base.cpp").read_text()
match = re.search(r"^void ConcatTransforms \(.*?^\}", source, re.M | re.S)
assert match
body = match[0].replace("matrix3x4_t& out)", "matrix3x4_t& out, Bits4 mask)")
body = body.replace("*(fltx4 *)(&g_SIMD_ComponentMask[3])", "(fltx4)mask")
Path(sys.argv[1]).write_text("static " + body + "\n")
PY

"$guest_clang" -target i686-pc-windows-msvc -msse2 -std=c++20 -O3 -ffp-contract=off -fno-slp-vectorize \
    -fno-stack-protector -I"$out" -c kernels.cpp -o "$out/kernels.obj"
"$readobj" --relocations "$out/kernels.obj" |
    awk '/IMAGE_REL_I386_/ { print "Unexpected guest relocation: " $0 > "/dev/stderr"; bad=1 } END { exit bad }'
"$objcopy" --dump-section ".text=$out/kernels.bin" "$out/kernels.obj" "$out/copy.obj"

symbols=$("$llvm_nm" --defined-only "$out/kernels.obj")
for name in transform_batch walk_nodes transform_points copy_clear; do
    offset=$(awk -v symbol="_$name" '$2 == "T" && $3 == symbol { print $1 }' <<<"$symbols")
    test -n "$offset"
    printf 'constexpr Word %s_offset = 0x%s;\n' "$name" "$offset"
done > "$out/kernel_offsets.h"
