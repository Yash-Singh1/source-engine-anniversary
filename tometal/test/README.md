# Offline macOS shader checks

Use a Waf build directory containing tier0, tier1 and vstdlib for the current
architecture. The build uses Apple's Clang, the system Metal framework and
`sdl2-config`. The reader uses Python 3 and its standard library.

Run from the repository root. Choose a binary path outside the game directory.

```sh
nice -n 10 tometal/test/build.sh "$BUILD_DIR" "$CHECKER"
MTL_DEBUG_LAYER=1 nice -n 10 "$CHECKER" --numeric
MTL_DEBUG_LAYER=1 nice -n 10 python3 tometal/test/corpus.py --runner "$CHECKER" --pairs-only "$GAME"
nice -n 10 python3 tometal/test/corpus.py --runner "$CHECKER" --sample 1 --mount "$BASE_GAME" "$MOD"
```

The default run translates and compiles every unique shader and builds every
pipeline in the supplied `glshaders.cfg` files. The scanner walks directories,
loose VCS files and VPKs. It reads VCS versions 5 and 6 and reports the file
counts for other versions. It expands static aliases for pair lookup. Jobs are
deduplicated by bytecode SHA-256 and the pixel shader's centroid mask. The
reported combo number is the static base plus the dynamic index of the first
matching program. A compilation error names that representative.

- `--sample N` selects up to N combos from each shader file plus every listed
  pair. Use 1 for a quick check. Cold Metal caches can make this take longer.
- `--pairs-only` selects just the programs referenced by the pair lists.
- `--translate-only` stops after MSL generation. It still checks that the
  programs named by each pair exist.
- `--mount PATH` adds fallback content for unresolved pairs. Repeat as needed.
  List primary roots in search order and check mods with conflicting shader
  names separately when testing a particular game's mount order.

Run one GPU check at a time. The runner limits Metal compilation to two workers.
It specializes the default vertex layout and an opaque pixel shader with no
depth textures bound, as for an unbound pair during preload. The numeric
checks separately exercise depth and colour bindings, projected sampling,
shader model combinations, vertex formats, clip distances, point sizes and blending.
The scanner only reads game data. It stages jobs in a temporary file.
