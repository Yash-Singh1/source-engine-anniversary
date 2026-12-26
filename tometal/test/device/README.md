# Headless Metal device tests

Use a release Waf build tree containing `libtometal`, `libtier0` and `libvstdlib` for
the host architecture. With Clang and `sdl2-config` on the path, run from the
repository root.

```sh
tometal/test/device/run.sh "$BUILD_DIR"
```

The script builds a separate executable in the build tree, enables Metal API
validation and runs the suite twice. The second run uses
`-mtl_emulate_nonapple` to select Mac2 texture, memory and blending paths.
It still uses the physical GPU installed in the Mac.

The test creates an `IDirect3DDevice9` with no launcher or window. It supplies
D3D9 instruction tokens, renders to small targets and checks the returned
pixels, query counts, state and failure codes. It needs no game files. A pixel
failure reports the check number, coordinates and actual and expected ARGB.
The script exits with a nonzero status on failure.

The windowless path commits frames and resolves the backbuffer on Present.
Checking the image on a drawable, display scaling and window transitions
requires a separate engine run.
