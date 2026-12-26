#!/bin/sh
# Usage: build.sh <waf build directory> <output binary>
set -eu
build=$(cd "$1" && pwd)
root=$(cd "$(dirname "$0")/../.." && pwd)
clang++ -std=c++11 -O2 -fno-strict-aliasing -fobjc-arc -Wno-deprecated-declarations \
	-Wno-writable-strings -Wno-invalid-offsetof -DNDEBUG -DOSX -D_OSX -DPOSIX -D_POSIX -DPLATFORM_POSIX \
	-DGNUC -DPLATFORM_64BITS -DNO_HOOK_MALLOC -DNO_MEMOVERRIDE_NEW_DELETE -DUSE_SDL=1 -DHAVE_SDL2 \
	-DDX_TO_GL_ABSTRACTION -DDX_TO_METAL_ABSTRACTION -DGL_GLEXT_PROTOTYPES -DTOGL_DLL_EXPORT \
	-I"$root/public" -I"$root/public/tier0" -I"$root/public/tier1" -I"$root/common" $(sdl2-config --cflags) \
	"$root/togl/linuxwin/dx9asmtogl2.cpp" "$root/tometal/mtldebug.cpp" "$root/tometal/glsltomsl.cpp" "$root/tometal/test/check.mm" \
	"$build/tier1/libtier1.a" "$build/tier0/libtier0.dylib" "$build/vstdlib/libvstdlib.dylib" \
	-Wl,-rpath,"$build/tier0" -Wl,-rpath,"$build/vstdlib" -liconv -framework Foundation -framework Metal -o "$2"
