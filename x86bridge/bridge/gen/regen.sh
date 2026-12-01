#!/bin/bash
# Regenerate the bridge adapters.
#
#   bridge/gen/regen.sh            SDK interfaces  -> bridge/generated/
#   bridge/gen/regen.sh test       test interfaces -> bridge/tests/generated/
#
# 1. builds abidump (a clang tool, needs Homebrew LLVM) into x86bridge/build/bridge-gen,
# 2. parses the interface headers twice: guest = Mapbase v7.0 SDK headers compiled for
#    i686-pc-windows-msvc (the ABI RTBR was built with), host = this tree's Anniversary
#    headers compiled for arm64-apple-macos with the engine's defines,
# 3. runs generate.py on the two JSON dumps plus annotations.txt.
set -euo pipefail

gen="$(cd "$(dirname "$0")" && pwd)"
bridge="$(dirname "$gen")"
x86b="$(dirname "$bridge")"
root="$(dirname "$x86b")"
llvm="${LLVM_PREFIX:-/opt/homebrew/opt/llvm}"
work="${X86B_GEN_WORK:-$x86b/build/bridge-gen}"
guest_src="${X86B_GUEST_SDK:-/Volumes/Storage/sco/ref/mapbase-v7.0/sp/src}"
mingw="${X86B_MINGW_INCLUDE:-/opt/homebrew/opt/mingw-w64/toolchain-i686/i686-w64-mingw32/include}"
mkdir -p "$work"

tool="$work/abidump"
if [[ ! -x "$tool" || "$gen/abidump.cpp" -nt "$tool" ]]; then
    echo "building abidump"
    "$llvm/bin/clang++" -O1 -g0 $("$llvm/bin/llvm-config" --cxxflags) -fexceptions \
        "$gen/abidump.cpp" -o "$tool" -L"$llvm/lib" -lclang-cpp -lLLVM -Wl,-rpath,"$llvm/lib"
fi
resource="$("$llvm/bin/clang" -print-resource-dir)"

mode="${1:-sdk}"
if [[ "$mode" == test ]]; then
    tu="$bridge/tests/bridgetest.h"
    roots="$bridge/tests/bridgetest-interfaces.tsv"
    out="$bridge/tests/generated"
    guest_inc=() host_inc=()
    guest_extra=() host_extra=()
    annotations="$bridge/tests/bridgetest-annotations.txt"
    include="bridgetest.h"
    namespace="xbtest"
    extra_include=()
else
    annotations="$gen/annotations.txt"
    include="sdk_headers.h"
    namespace="xbgen"
    extra_include=(--extra-include sdk_conv.h)
    tu="$gen/sdk_headers.h"
    roots="$gen/interfaces.tsv"
    out="$bridge/generated"
    # SSE accessors: use the pointer-based bodies (see docs/boundary.md, probe shims).
    python3 "$gen/ssemath_fix.py" "$guest_src" "$work/ssemath-probe.h"
    sdk_inc() {
        local src="$1"
        for d in public common public/tier0 public/tier1 game/shared game/client game/server \
                 public/game/client public/game/server; do
            echo "-I$src/$d"
        done
    }
    guest_inc=($(sdk_inc "$guest_src") -I"$work")
    host_inc=($(sdk_inc "$root"))
    guest_extra=(-I"$gen/compat" -include "$gen/guest-prelude.h" -isystem "$mingw")
    host_extra=(-I/opt/homebrew/include -I/opt/homebrew/include/SDL2)
fi
mkdir -p "$out"
grep -v '^#' "$roots" | awk 'NF {print $1}' > "$work/roots-$mode.txt"

# Mapbase's game DLLs also define ASW_PROJECTED_TEXTURES, DYNAMIC_RTT_SHADOWS and GLOWS_ENABLE
# (client_mapbase.vpc, server_mapbase.vpc); of the public headers only FlashlightState_t changes.
guest_flags=(-target i686-pc-windows-msvc -fms-extensions -fms-compatibility -D__GNUC__=4
    -D__GNUC_MINOR__=2 -D_X86_ -DWIN32 -D_WINDOWS -DNDEBUG -DCOMPILER_MSVC -DMAPBASE
    -DMAPBASE_VSCRIPT -DASW_PROJECTED_TEXTURES -DDYNAMIC_RTT_SHADOWS -DGLOWS_ENABLE
    -DRAD_TELEMETRY_DISABLED -D_CRT_SECURE_NO_WARNINGS -std=c++14 -Wno-everything)
host_flags=(-target arm64-apple-macos -isysroot "$(xcrun --show-sdk-path)" -fms-extensions
    -fsigned-char -DDX_TO_GL_ABSTRACTION -DGL_GLEXT_PROTOTYPES -DOSX=1 -D_OSX=1 -DPOSIX=1
    -D_POSIX=1 -DPLATFORM_POSIX=1 -DPLATFORM_64BITS=1 -DGNUC -DNO_HOOK_MALLOC
    -DNO_MEMOVERRIDE_NEW_DELETE=1 -DNDEBUG -DBYTEMATCH_RETAIL=1 -DUSE_SDL=1
    -DVERSION_SAFE_STEAM_API_INTERFACES -std=c++14 -Wno-everything)

dump() {
    local side="$1"; shift
    echo "abidump $side"
    "$tool" --roots "$work/roots-$mode.txt" --stop "$gen/stop.txt" --depth "${X86B_GEN_DEPTH:-2}" \
        --out "$work/$mode-$side.json" -- -resource-dir "$resource" -x c++ "$@" "$tu" \
        2> "$work/$mode-$side.err" || { tail -20 "$work/$mode-$side.err"; exit 1; }
}
dump guest "${guest_flags[@]}" ${guest_extra[@]+"${guest_extra[@]}"} ${guest_inc[@]+"${guest_inc[@]}"}
dump host "${host_flags[@]}" ${host_extra[@]+"${host_extra[@]}"} ${host_inc[@]+"${host_inc[@]}"}

python3 "$gen/generate.py" --mode "$mode" --guest "$work/$mode-guest.json" --host "$work/$mode-host.json" \
    --interfaces "$roots" --annotations "$annotations" --out "$out" --include "$include" --namespace "$namespace" \
    ${extra_include[@]+"${extra_include[@]}"}
