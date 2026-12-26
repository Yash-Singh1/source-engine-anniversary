# Metal shader families

Run from the repository root with Python 3.10+, Wine with 32-bit Windows support, MinGW-w64 (i686), and tar with CAB support. Set these environment variables to absolute paths.

* `FXC_WORK` is a writable directory outside the checkout. Setup creates a headless Wine prefix and compiler there.
* `WINE64` selects the Wine executable (default `wine64` in PATH).
* `DX_REDIST` points at the June 2010 DirectX redistributable CAB directory.
* `D3DCOMPILER_47` points at the x86 D3DCompiler_47 DLL.
* `HL2` and `PORTAL` are the installed game roots.

```sh
tools=devtools/shaderfamilies
"$tools/setup.sh"
export SHADER_ARCHIVES="$FXC_WORK/stock"
python3 "$tools/vpkdir.py" "$HL2/hl2/hl2_misc_dir.vpk" "$HL2/episodic/ep1_pak_dir.vpk" \
    "$HL2/ep2/ep2_pak_dir.vpk" "$HL2/hl1/hl1_pak_dir.vpk" \
    "$PORTAL/hl2/hl2_misc_dir.vpk" "$PORTAL/portal/portal_pak_dir.vpk"
python3 "$tools/family.py" check --jobs 6 --sample 640 $(cat "$tools/families.txt")
python3 "$tools/family.py" build tometal/mtlfamilies.h $(cat "$tools/families.txt")
```

The VPK reader rejects conflicting builds of a shader. Use a fresh `SHADER_ARCHIVES` directory to check a different build. The manifest uses VCS names without extensions. `auto:` converts the matching stdshaders source with combo numbering from the generated index classes under `include/`. Use `source` or `asm` with one manifest entry to inspect a conversion.

The program uses D3DX9_42 at model 3 with the original model defines. Checks compile literals at the stock profile using the SDK static compiler or D3DCompiler_47 according to the VCS producer. They compare bytecode, normalized assembly and output dataflow. Sampling draws without replacement from actual VCS members including static aliases. Omit `--sample` for exhaustive comparison.

`@NAME=value` limits membership. The manifest pins Hammer's fixed lighting preview to zero for the three pixel shaders where it changes the output signature. VertexLit uses two pixel programs because the legacy sphere map needs a 2D sampler in the cube map slot. Both bicubic lightmap settings, both shader sRGB settings and all three fog modes are draw-time choices where present.

The last six MtlFamilyInfo fields are unsigned static and dynamic counts, a pointer to sorted uint64 FNV-1a hashes of the original shader bytes, the hash count, the source model and the VCS centroid mask. Only stock shaders matching the counts, pins and hash set are eligible. Other programs retain ordinary translation.
