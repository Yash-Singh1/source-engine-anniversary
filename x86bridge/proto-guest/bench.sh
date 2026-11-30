#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
core=${X86BRIDGE_BUILD:-../build}
cmake --build "$core" --target x86b_kernel_bench
exec "$core/tests/x86b_kernel_bench" "$core/tests/kernel-bench/kernels.bin" "$@"
