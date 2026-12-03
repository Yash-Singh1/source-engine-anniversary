#!/bin/bash
# Regenerate pe/steam_abi.inc, the guest Steam interface tables (see docs/guest-steam.md).
#
#   bridge/gen/steam/regen.sh
#
# For each Steamworks header set (sdk2013 = Source SDK 2013's, current = this tree's
# public/steam) abidump compiles the headers for i686-pc-windows-msvc, the ABI the mods were
# built with, and reports every ISteam* interface's vftable and, per method, what clang's own
# code generator does for the call (--calls): stack bytes the callee pops, and whether the
# result comes back in eax, edx:eax, st0 or through a hidden return pointer. steamabi.py then
# keys each interface by its *_INTERFACE_VERSION string and writes the table.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
gen="$(dirname "$here")"
x86b="$(dirname "$(dirname "$gen")")"
root="$(dirname "$x86b")"
llvm="${LLVM_PREFIX:-/opt/homebrew/opt/llvm}"
work="${X86B_GEN_WORK:-$x86b/build/bridge-gen}/steam"
sdk2013="${X86B_STEAM_SDK2013:-/Volumes/Storage/sco/source-sdk-2013/src/public}"
current="$root/public"
mingw="${X86B_MINGW_INCLUDE:-/opt/homebrew/opt/mingw-w64/toolchain-i686/i686-w64-mingw32/include}"
mkdir -p "$work"

tool="$(dirname "$work")/abidump"
if [[ ! -x "$tool" || "$gen/abidump.cpp" -nt "$tool" ]]; then
    echo "building abidump"
    "$llvm/bin/clang++" -O1 -g0 $("$llvm/bin/llvm-config" --cxxflags) -fexceptions \
        "$gen/abidump.cpp" -o "$tool" -L"$llvm/lib" -lclang-cpp -lLLVM -Wl,-rpath,"$llvm/lib"
fi
resource="$("$llvm/bin/clang" -print-resource-dir)"

# As ../regen.sh: MinGW's C headers stand in for MSVC's and need __GNUC__. SDK 2013's
# matchmakingtypes.h calls tier1's Q_snprintf in an inline body.
flags=(-target i686-pc-windows-msvc -fms-extensions -fms-compatibility -D__GNUC__=4 -D__GNUC_MINOR__=2
       -D_X86_ -DWIN32 -D_WINDOWS -DNDEBUG -DQ_snprintf=_snprintf -std=c++14 -Wno-everything -isystem "$mingw")

dump() {
    local set="$1" inc="$2"
    # Roots: every ISteam* class the set's headers define.
    grep -ho '^class ISteam[A-Za-z0-9_]*' "$inc"/steam/*.h | awk '{print $2}' | sort -u > "$work/roots-$set.txt"
    echo "abidump $set ($(wc -l < "$work/roots-$set.txt" | tr -d ' ') interfaces)"
    "$tool" --roots "$work/roots-$set.txt" --depth 0 --calls --out "$work/$set.json" -- \
        -resource-dir "$resource" -x c++ "${flags[@]}" -I"$inc" -I"$inc/steam" "$here/$set.h" \
        2> "$work/$set.err" || { tail -20 "$work/$set.err"; exit 1; }
}
dump sdk2013 "$sdk2013"
dump current "$current"

exec python3 "$here/steamabi.py" --out "$x86b/pe/steam_abi.inc" --overrides "$here/overrides.txt" \
    --set "sdk2013=$work/sdk2013.json=$sdk2013/steam" --set "current=$work/current.json=$current/steam"
