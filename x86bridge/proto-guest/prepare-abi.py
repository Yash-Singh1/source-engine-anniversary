"""Regenerate the copied boundary probes, without changes to either source tree."""
from pathlib import Path
import re
import sys

source, probes, output = map(Path, sys.argv[1:])
prelude = (probes / "guest-prelude.h").read_text()
simd = (source / "public/mathlib/ssemath.h").read_text()
simd = re.sub(r"#ifndef POSIX\n[^\n]*a\.m128_[^\n]*\n#else\n([^\n]*)\n#endif", r"\1", simd)
(output / "ssemath-probe.h").write_text(simd)
(output / "guest-prelude.h").write_text(prelude)
for filename in ("vtables.cpp", "probe.cpp"):
    contents = (probes / filename).read_text()
    if filename == "probe.cpp":
        contents += """
#include "tier0/vprof.h"
#include "vstdlib/random.h"
#include "vstdlib/jobthread.h"
RECORD(CThreadLocalBase)
RECORD(CThreadMutex)
RECORD(CThreadFastMutex)
RECORD(CThreadSyncObject)
RECORD(CThreadSpinRWLock)
RECORD(CThread)
RECORD(CWorkerThread)
RECORD(CVProfNode)
RECORD(CVProfile)
RECORD(CPUInformation)
RECORD(CUniformRandomStream)
RECORD(CGaussianRandomStream)
static_assert(sizeof(wchar_t) == 2 && alignof(wchar_t) == 2, "wchar_t");
static_assert(sizeof(long) == 4 && alignof(long) == 4, "long");
static_assert(sizeof(vgui::VPANEL) == 4 && alignof(vgui::VPANEL) == 4, "VPANEL");
static_assert(sizeof(vgui::HFont) == 4 && alignof(vgui::HFont) == 4, "HFont");
static_assert(sizeof(FileFindHandle_t) == 4 && alignof(FileFindHandle_t) == 4, "FileFindHandle_t");
"""
    else:
        contents += """
#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishaderutil.h"
#include "materialsystem/ishaderapi.h"
"""
        for name in ("CThread", "CWorkerThread", "CUniformRandomStream", "IShaderAPI", "IShaderDevice", "IShaderDeviceMgr", "IShaderUtil", "IShaderInit"):
            contents += f"\nstruct Probe_{name} : {name} {{ Probe_{name}(); }};\n"
            contents += f"Probe_{name}::Probe_{name}() {{}}\n"
    (output / filename).write_text(contents)
