# Native togl for the PE32 engine

Build the native Source tier0, tier1, tier2, vstdlib and mathlib targets, then
point the x86bridge build at their arm64 waf output. Rebuild the guest togl and
shader API so the i386 imports include the proxy reference helpers.

```sh
cmake -S x86bridge -B x86bridge/build -G Ninja -DX86B_NATIVE_SOURCE_BUILD="$PWD/build-arm64"
cmake --build x86bridge/build
python3 x86bridge/guest-build/build.py togl shaderapidx9
ctest --test-dir x86bridge/build --output-on-failure
```

`X86B_TOGL=native` enables the host renderer in `x86bridge-run`. The default
and `X86B_TOGL=guest` use the PE32 renderer.

The loader replaces selected togl exports with i386 host stubs. The Source
togl interfaces in this build are concrete C++ classes with an MSVC
scalar-deleting destructor slot. Most methods use stdcall and some use
thiscall. The proxy has that destructor slot, and the loader supplies the
appropriate stack cleanup for each imported method. Guest inline render-state
and shader methods detect a native proxy and call the existing out-of-line
exports. Reference operations use the same proxy check. Guest objects for
native resources keep their identity while the guest holds a reference.
The native object implements reference counting and deletion.

The existing PE32 DLL supplies the guest launcher's GL entry table and
CPU-only D3DX functions. The arm64 build uses the same macOS togl source
files as the native engine and the native renderer display database.
The platform layer owns the SDL window and GL context. The native device's
thread ownership calls transfer that same context between the main and
queued material threads. Native Present uses the platform swap and frame
statistics.

Native togl records state setters and shader-constant uploads in a per-device
guest command buffer on the thread that owns the CGL context. Uploads copy
their input when recorded. All synchronous D3D9 adapters replay pending
commands in order before running, including draws that can fail, locks,
queries, reference operations, Present and thread ownership transfers. A
record that does not fit takes the same synchronous path. Direct guest GL
calls also drain the queue before touching the shared context. Set
`X86B_TOGL_BATCH=0` to run the synchronous adapters for every call.

The bridge widens presentation parameters and translates SDL window tokens,
resource pointers, object outputs and locked records. Native textures
allocate backing in the 4 GiB guest window, so texture locks and readback
share the backing directly. Vertex and index buffer locks use reusable
guest shadows and hand the written range to native togl at unlock. Plain
D3D records and shader bytecode use the existing guest memory in place.
Native vertex declarations read the guest's packed D3DCOLOR as BGRA.

The bridge expects a single SDL window and unshared D3D resources. Native
renderer ConVars use their host defaults. GLM program-cache file writes
require a native Source filesystem.
`X86B_FRAME_STATS` reports host-stub, GL and D3D9 calls per frame from the
thread that presents.
