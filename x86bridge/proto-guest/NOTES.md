# Guest engine prototypes

Run these from this directory. Outputs and compiler logs go into `out/`. The checked-in [evidence](evidence) contains the summary tables and one PE inspection snapshot.

```sh
python3 guest-build.py
python3 imports.py
bash abi.sh
python3 abi-diff.py
python3 render-probe.py
bash bench.sh
bash pe-inspect.sh
```

- The G1 tier build uses the retail Windows manifest, Clang and LLD, the locally installed VS2013 Update 5 headers and static libraries, and SDK 7.1A. Set `LLVM_BIN`, `LLD_LINK`, or `BYTEMATCH_MSVC2013` to override locations. `SOURCE_WIN32_BUILD` defaults to the sibling `win32-games2-build` for an existing generated ETW header, optional assert dialog resource, and the earlier MSVC export comparator. The script builds every present C/C++ translation unit in this manifest. It omits the old XP pointer override in favor of Kernel32 imports, and links the repository's existing disabled RAD Telemetry loader. It reuses the resource from the earlier build when present. It does not fetch toolchains.
- The ABI probes reuse the boundary inputs under the sibling `ref/abi-probes`. Set `SOURCE_REFERENCES` to point to another reference directory. The outputs include raw Clang dumps, per-interface and per-record summaries, and exact declaration and offset diffs. The probes disable Telemetry and use the boundary shims for inline SIMD accessors and a mismatched C++ `RESTRICT` declaration. No probe changes a measured declaration or record field.
- The renderer probe compiles selected Windows SDL/togl and D3D9 translation units. It leaves the SDL DLL, GL calls and renderer linking for integration. The benchmark extracts the tree's math kernel and runs it alongside scalar SSE, pointer-walk, and copy-and-clear workloads. It builds through CMake and also runs under CTest. Point `X86BRIDGE_BUILD` at a different configured core build if needed. Pass `--shared-code-page` to model code and writable data on the same 16 KiB host page.
- The PE inspector compiles against the current PE sources read-only. It maps the two prototype DLLs under alternate names because the current loader reserves `tier0.dll` and `vstdlib.dll` for its built-ins. Consequently, the vstdlib inspection binds to the built-in tier0. The tier0 attach probe fails at import resolution on this PE snapshot. The measurements don't require a game launch.
