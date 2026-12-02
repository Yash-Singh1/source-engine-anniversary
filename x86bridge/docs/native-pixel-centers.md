# Pixel alignment on native macOS arm64

ToGL emulates D3D9's integer pixel centers by adding half a viewport pixel
to each translated vertex position after flipping Y. Several macOS drawing
paths supplied coordinates for OpenGL pixel edges, so ToGL moved their
geometry half a pixel too far. At 1:1 scale, linear filtering then blended
neighboring texels. The retail full-screen quad and view fade also inset
their UVs by half a texel.

Native macOS arm64 now supplies D3D9 pixel edges for screen rectangles,
full-screen quads, view fades and the VGUI orthographic projection. The
full-screen quad and view fade use the full UV range. The native video
panels use `DrawScreenSpaceRectangle` with the decoded image dimensions and
the backing texture dimensions so padding stays outside the visible image.
The conversion to OpenGL pixel centers still happens in ToGL.

## Verification

A 1024 × 512 black-and-white one-pixel checkerboard with two asymmetric
markers went through four engine draw paths. RGB comparison against the
source included every pixel in each engine TGA screenshot.

| Draw path | Different pixels before | Different pixels after |
| --- | ---: | ---: |
| `DrawScreenSpaceRectangle` | 524,099 | 0 |
| `DrawScreenSpaceQuad` | 524,072 | 0 |
| VGUI `DrawTexturedRect` | 524,099 | 0 |
| `ViewDrawFade` | 524,072 | 0 |

The corrected rectangle also matched every pixel when split into 4 × 3
tiles. A full-screen quad matched every texel in a 512 × 256 viewport at
(97, 41) and left the clear color outside the viewport.

All eight RTBR startup video captures matched the 1920 × 1080 FFmpeg decode
byte for byte, one capture per second starting at zero. Both letterbox
bars stayed black. At 2 seconds, the old capture matched at 39.75 dB directly
and 53.20 dB after a half-pixel shift on both axes. The HL2 `playvideo` panel
and `VideoPlayerPanel` produced identical captures of a one-pixel checker
encoded as H.264. The old `playvideo` capture had a uniform gray center.
Both corrected captures alternated between 0 and 254 there.

In HL2's `d1_trainstation_02`, the stairwell, weapon and HUD rendered
normally. Bloom made the ceiling light glow, a test lookup inverted the
world colors, and a scripted turn showed motion blur on the world while
the HUD stayed sharp. The checks used `run_native.py --muted-sound`.
The standard Waf build and install passed. The installed binaries repeated
the eight exact Bink frame matches and the HL2 effects checks. The checker
tests used a scratch client linked with Waf's existing objects.

The captures, logs, fixture and comparison scripts are in
`/Volumes/Storage/sco/scratch-native-abi/pixel-center/`.
