#!/bin/bash
set -euo pipefail

tests="$(cd "$(dirname "$0")" && pwd)"
root="$(dirname "$tests")"
build="${X86B_CORE_BUILD:-$root/build}"
pe="${X86BP_SOURCE_DIR:-$root/pe}"
fex="$build/fex"
llvm="${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}"
link="${LLD_LINK:-/opt/homebrew/opt/lld/bin/lld-link}"
sdl="${SDL2_COMPAT_ROOT:-$(brew --prefix sdl2-compat)}"
sdl3="${SDL3_ROOT:-$(brew --prefix sdl3)}"
fixture="$(mktemp -d "${TMPDIR:-/tmp}/x86b-platform.XXXXXXXX")"
trap 'rm -rf "$fixture"' EXIT

{
    printf 'LIBRARY SDL2.dll\nEXPORTS\n'
    sed -nE 's/^SDL_IMPORT\([^,]+, (SDL_[A-Za-z0-9_]+),.*/    \1/p' "$tests/platform_guest.c"
} > "$fixture/sdl.def"
"$llvm/llvm-dlltool" -m i386 -d "$fixture/sdl.def" -l "$fixture/sdl.lib"
"$llvm/clang" --target=i686-pc-windows-msvc -O2 -ffreestanding -fno-stack-protector \
    -c "$tests/platform_guest.c" -o "$fixture/platform_guest.obj"
"$link" /dll /noentry /machine:x86 /safeseh:no /nodefaultlib \
    "/out:$fixture/platform_guest.dll" "$fixture/platform_guest.obj" "$fixture/sdl.lib"

"${CXX:-clang++}" -arch arm64 -std=c++20 -O2 -Wall -Wextra -Wno-deprecated-declarations \
    -I"$root/include" -I"$pe" -I"$root/platform" -I"$sdl/include/SDL2" -I"$sdl3/include" \
    "$tests/platform_host.cpp" "$tests/platform_native_drop.cpp" "$pe/"{image,loader,seh,source,win32}.cpp \
    "$root/platform/"{sdl,events,audio,gl,storage}.cpp \
    "$build/core/libx86bridge.a" \
    "$fex/FEXCore/Source/"{libFEXCore,libFEXCore_Base,libJemallocDummy}.a \
    "$fex/External/fmt/libfmt.a" "$fex/External/xxhash/cmake_unofficial/libxxhash.a" \
    "$fex/External/cephes/libcephes_128bit.a" "$fex/External/SoftFloat-3e/libsoftfloat_3e.a" \
    "$sdl/lib/libSDL2.dylib" -framework CoreFoundation -framework OpenGL -liconv \
    -o "$fixture/platform_host"

SDL_VIDEODRIVER=offscreen SDL_AUDIODRIVER=dummy X86B_TEST_SDL3="$sdl3/lib/libSDL3.dylib" \
    "$fixture/platform_host" "$fixture" "$root/guest-build/out/platform-imports.txt"
