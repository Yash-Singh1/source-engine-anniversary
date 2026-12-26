# Metal shader families

Run from the repository root with Python 3.10+, Wine with 32-bit Windows support, MinGW-w64 (i686), and tar with CAB support. Set these environment variables to absolute paths.

* `FXC_WORK` is a writable directory outside the checkout. Setup creates a headless Wine prefix and compiler there.
* `WINE64` selects the Wine executable (default `wine64` in PATH).
* `DX_REDIST` points at the June 2010 DirectX redistributable CAB directory.
* `D3DCOMPILER_47` points at the x86 D3DCompiler_47 DLL.
* `SHADER_ARCHIVES` points at the extracted stock shaders/fxc directory.

```sh
tools=devtools/shaderfamilies
"$tools/setup.sh"
python3 "$tools/vpkdir.py" extract "$HL2/hl2/hl2_misc_dir.vpk" "$FXC_WORK/stock" '^shaders/fxc/.*\.vcs$'
export SHADER_ARCHIVES="$FXC_WORK/stock/shaders/fxc"
python3 "$tools/family.py" check --jobs 6 --sample 320 $(cat "$tools/families.txt")
python3 "$tools/family.py" build tometal/mtlfamilies.h $(cat "$tools/families.txt")
```

The manifest names VCS files without extensions. `auto:` converts the matching stdshaders source and `@NAME=value` limits membership. Use `source` or `asm` with one manifest entry to inspect the conversion. The runtime program uses D3DX9_42 at model 3 with the original model defines. Checks compile literals at the stock profile using the SDK static compiler or D3DCompiler_47 according to the VCS producer. They compare bytecode, normalized assembly and output dataflow. A sample is drawn without replacement from actual VCS members including static aliases. Omit `--sample` for exhaustive comparison.

The last six MtlFamilyInfo fields are unsigned static and dynamic counts, a pointer to sorted uint64 FNV-1a hashes of the original shader bytes, the hash count, the source model and the VCS centroid mask. Only stock shaders matching the counts, pins and hash set are eligible. Other programs retain ordinary translation.
