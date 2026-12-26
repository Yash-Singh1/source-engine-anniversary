#!/bin/sh
# Build the x86 compile server using the DirectX June 2010 redistributable.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${FXC_WORK:?set FXC_WORK}
REDIST=${DX_REDIST:?set DX_REDIST}
mkdir -p "$WORK/bin" "$WORK/redist"
for cab in Aug2009_d3dx9_42_x86 Aug2009_D3DCompiler_42_x86; do
    mkdir -p "$WORK/redist/$cab"
    tar -xf "$REDIST/$cab.cab" -C "$WORK/redist/$cab"
done
cp "$WORK/redist/Aug2009_d3dx9_42_x86/d3dx9_42.dll" \
   "$WORK/redist/Aug2009_D3DCompiler_42_x86/D3DCompiler_42.dll" "$WORK/bin/"
cp "${D3DCOMPILER_47:?set D3DCOMPILER_47 to the x86 DLL}" "$WORK/bin/d3dcompiler_47.dll"
i686-w64-mingw32-gcc -O2 -Wall -static -o "$WORK/bin/fxcserver.exe" \
    "$HERE/fxcserver.c" "$HERE/legacycrt.c" "$HERE/../../dx9sdk/lib/x86/d3dx9dt.lib" \
    -lmsvcr100 -lwinmm -lole32 -luuid -lgdi32 -ladvapi32 -luser32 -lversion
PYTHONPATH="$HERE" python3 -B - <<'PY'
import subprocess
import fxcclient
subprocess.run([fxcclient.WINE, "wineboot", "-i"], env=fxcclient.wine_env(), check=True)
PY
