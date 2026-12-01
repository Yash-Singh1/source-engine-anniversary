#!/usr/bin/env python3
"""Write a copy of the guest SDK's ssemath.h that uses the pointer-based bodies of the SIMD
accessors (MSVC's __m128 member names do not parse with clang). See docs/boundary.md."""
import re
import sys
from pathlib import Path

s = (Path(sys.argv[1]) / "public/mathlib/ssemath.h").read_text()
s = re.sub(r"#ifndef POSIX\n[^\n]*a\.m128_[^\n]*\n#else\n([^\n]*)\n#endif", r"\1", s)
out = Path(sys.argv[2])
if not out.exists() or out.read_text() != s:
    out.write_text(s)
