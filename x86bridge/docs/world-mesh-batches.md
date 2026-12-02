# Missing world brushes in RTBR's outer canals

The ABI guard's vehicle run logged 23 instances of `Too many vertex format
changes in frame, whole world not rendered` as the player entered the map's
airboat on `rtbr_d2_outercanals01`. The console log is
`abiguard/run4/sessions/ag-vehicles-1796207174.console.log` under
`/Volumes/Storage/sco/scratch-native-abi`.

`Shader_DrawChainsStatic` in `engine/gl_rsurf.cpp` collects visible brushes
into material and lightmap batches. The batches arrive in visibility traversal
order. Each switch to a different static mesh buffer starts another run in
the list, including switches back to a buffer the pass already used. The old
list accepted 127 runs per draw call. After it filled, the renderer warned and
skipped batches whose buffer differed from the last accepted buffer.

The list now grows beyond its 128 inline slots. The renderer sorts the runs by
buffer and keeps the original batch order within each buffer. Each batch retains
its material, lightmap page and index range. The existing index-buffer budget
still determines when the renderer submits a chunk. The fix is engine-side
and applies to native maps and bridged mods.

## Verification

The muted arm64 ToGL runs used 1920×1200 with the user's config, queued
materials, and vsync off. The direct airboat run stayed below the old limit,
including a second JPEG burst with the visibility set expanded. To reproduce
the overflow on demand, the limit test set
`mat_max_worldmesh_vertices 1024` at map load and `r_novis 1` before entering
the boat. The old build logged 58 warnings. The fixed build logged zero, and
one above-water draw used **214 runs of 75 buffers and five vertex formats**.
The draw held 244 material/lightmap batches across 15 lightmap pages and used
23,385 of 32,768 available indices. Repeated buffer switches exhausted the
old run list while there was still room in the index buffer.

The fixed build rendered the world in all 225 JPEG frames from the direct run
and all 131 frames from the overflow test. Comparable two-second windows in
the uncapped segment without capture measured 6.19 ms before and 5.97 ms
after at the median, and 7.70 ms before and 7.61 ms after at p95. Native HL2
drew `d2_coast_03` at three later viewpoints with zero warnings on both
builds. The fixed build also drew the opening tunnel.

Console logs, engine JPEGs and test cfgs are under
`/Volumes/Storage/sco/scratch-native-abi/world-batches`. See
`rtbr-repro-before` and `rtbr-fixed` for timings,
`rtbr-overflow-before` and `rtbr-overflow-fixed` for the limit test,
and `hl2-open-before` and `hl2-open-fixed` for the later coastal viewpoints.
