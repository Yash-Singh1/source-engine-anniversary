#!/bin/bash
set -euo pipefail
ulimit -c 0

root="$(cd "$(dirname "$0")/.." && pwd)"
source="$(dirname "$root")"
scratch="${RTBR_SCRATCH:-/Volumes/Storage/sco/mods/rtbr-scratch}"
mod="${RTBR_ROOT:-/Volumes/Storage/sco/mods/rtbr/RaisingTheBarRedux_Release}"
guest="${X86BP_ENGINE_BUILD:-$root/guest-build/out}"
mkdir -p "$scratch"
export TMPDIR="$(mktemp -d "$scratch/guest-engine.XXXXXXXX")"
trap 'rm -rf "$TMPDIR"' EXIT

llvm="${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}"
link="${LLD_LINK:-/opt/homebrew/opt/lld/bin/lld-link}"
vs="${BYTEMATCH_MSVC2013:-$HOME/.cache/source-bytematch/toolchain/win32/vs2013u5}"
sdk="$vs/sdk71a/Lib"
build="${X86B_CORE_BUILD:-$root/build}"
fex="$build/fex"
sdl="${SDL2_COMPAT_ROOT:-$(brew --prefix sdl2-compat)}"

"$llvm/clang++" --target=i686-pc-windows-msvc -fms-compatibility-version=18.00.40629 \
    -DWIN32 -D_WIN32 -DCOMPILER_MSVC -DCOMPILER_MSVC32 -DNO_X360_XDK -D__PRFCHWINTRIN_H \
    -fno-stack-protector -fno-sized-deallocation -Wno-everything \
    -I"$guest/overlay/sdk-overrides" -I"$source/public" -I"$source/public/tier0" -I"$source/public/tier1" \
    -idirafter "$vs/VC/include" -idirafter "$vs/sdk71a/Include" \
    -c "$root/tests/pe_guest_engine.cpp" -o "$TMPDIR/probe.obj"

"$link" /dll /machine:x86 /safeseh:no /manifest:no "/out:$TMPDIR/probe.dll" \
    "/libpath:$vs/VC/lib" "/libpath:$sdk" "$guest/obj/dllcrt0.obj" "$TMPDIR/probe.obj" \
    "$guest/lib/"{tier0,vstdlib}.lib libcmt.lib oldnames.lib kernel32.lib ws2_32.lib advapi32.lib

"${CXX:-clang++}" -arch arm64 -std=c++20 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations \
    -I"$root/include" -I"$root/pe" -I"$root/platform" -I"$sdl/include/SDL2" \
    "$root/tests/pe_guest_engine_host.cpp" "$root/pe/"{image,loader,seh,source,win32}.cpp \
    "$root/platform/"{sdl,events,audio,gl,storage}.cpp "$build/core/libx86bridge.a" \
    "$fex/FEXCore/Source/"{libFEXCore,libFEXCore_Base,libJemallocDummy}.a \
    "$fex/External/fmt/libfmt.a" "$fex/External/xxhash/cmake_unofficial/libxxhash.a" \
    "$fex/External/cephes/libcephes_128bit.a" "$fex/External/SoftFloat-3e/libsoftfloat_3e.a" \
    "$sdl/lib/libSDL2.dylib" -framework CoreFoundation -framework OpenGL -liconv -o "$TMPDIR/run"

export SDL_VIDEODRIVER=offscreen SDL_AUDIODRIVER=dummy
cd "$TMPDIR"
args=("$mod/bin" "$guest/bin" "$TMPDIR/probe.dll" "$guest/hl2.exe"
      "$mod/mapbase/mapbase_shared/shared_content_v7_0_dir.vpk")
if [[ "${1:-}" == --combined ]]; then
    # Crypto++'s DLL self test (module MAC and known-answer tests) must report "passed" (2).
    checks=()
    for module in filesystem_stdio GameUI; do
        address="$(awk '/g_powerUpSelfTestStatus@CryptoPP/ {print $3}' "$guest/map/$module.map")"
        [[ -n "$address" ]] || { echo "no Crypto++ status symbol for $module" >&2; exit 1; }
        checks+=("$address" 2)
    done
    "$TMPDIR/run" "${args[@]}" --combined "${checks[@]}"
elif [[ "${1:-}" == --all ]]; then
    status=0
    for dll in "$guest/bin/"*.dll; do
        "$TMPDIR/run" "${args[@]}" --module "${dll##*/}" || status=1
    done
    exit "$status"
elif [[ "${1:-}" == --coverage ]]; then
    "$TMPDIR/run" "${args[@]}" --coverage "$guest/win32-imports-needed.txt"
elif [[ $# == 0 ]]; then
    "$TMPDIR/run" "${args[@]}" --probes
else
    "$TMPDIR/run" "${args[@]}" "$@"
fi
