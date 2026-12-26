#!/bin/sh
# Run against the release build tree passed as $1. No launcher or game content is needed.
set -eu
cd "$(dirname "$0")/../../.."
build=$(cd "${1:-build}" && pwd)
out="$build/tometal/device-test"
clang++ -std=c++11 -fno-strict-aliasing -fobjc-arc -Wno-deprecated-declarations -Wno-nontrivial-memcall \
    -Ipublic -Ipublic/tier0 -Ipublic/tier1 -Icommon $(sdl2-config --cflags) \
    -DDX_TO_GL_ABSTRACTION -DDX_TO_METAL_ABSTRACTION -DGL_GLEXT_PROTOTYPES \
    -DUSE_SDL=1 -DPLATFORM_64BITS=1 -DOSX=1 -D_OSX=1 -DPOSIX=1 -D_POSIX=1 \
    -DPLATFORM_POSIX=1 -DGNUC -DNO_HOOK_MALLOC -DNO_MEMOVERRIDE_NEW_DELETE=1 -DNDEBUG \
    tometal/test/device/main.mm -o "$out" -framework Foundation \
    -L"$build/tometal" -L"$build/tier0" -ltometal -ltier0 \
    -Wl,-rpath,"$build/tometal" -Wl,-rpath,"$build/tier0" -Wl,-rpath,"$build/vstdlib"
export MTL_DEBUG_LAYER=1
"$out" -mtl_xlat_threads 2
"$out" -mtl_emulate_nonapple -mtl_xlat_threads 2
