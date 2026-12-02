# Decal depth bias on Apple Silicon

The red graffiti in the recording is in the train station forecourt in
`rtbr_d1_terminal`. Its material is `decals/decalgraffiti010a`, applied by
`infodecal` 507442 at `-6769.94 5589.73 -70.6186` on the sloped front of the
right-hand column base. RTBR's Mapbase shader and the stock shaders select
`SHADER_POLYOFFSET_DECAL` for these materials. The same state is used for
world overlays with decal materials.

## Renderer change

`ApplyZBias` takes the reciprocal of the decal cvars. ToGL sends those values
straight to `glPolygonOffset`. The old constant `-1/262144` was expressed in
normalized depth and reached OpenGL as only `-0.0000038147` depth units. The
slope factor is `-2`, which contributes little on nearly flat surfaces. Both
the direct and queued material paths use the same shader state transition.

Apple Silicon ToGL now defaults `mat_depthbias_decal` to `-0.125`, which
requests `-8` GL depth units. The cvar still uses its existing reciprocal
convention. Prior runs on this Mac report `Apple M5 Pro 2.1 Metal - 90.5`.
ToGL requests `GL_DEPTH24_STENCIL8_EXT` for D24S8. Apple lists
[32-bit float depth with stencil as the supported Metal format on Apple Silicon](https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf).
OpenGL exposes its own attachment format and implementation-dependent
[polygon offset units](https://registry.khronos.org/OpenGL/specs/gl/glspec46.core.pdf#page=503).

## Verification

The locked arm64 build passed. The baseline and candidate installs use the same
binaries except for `libmaterialsystem.dylib`. The live Steam game is still
running, so the unattended runner is waiting before it can render either
version. The effective depth attachment format, clip planes, queue modes,
native HL2 reproduction and close-up decal checks remain to be verified at
runtime. The RTBR map specifies a far plane of 10000. Native HL2's build uses a
near plane of 7 and computes a far plane of about 28378 for
`d1_trainstation_02` under the default map extents and fog settings.

In the supplied recording, frames 7–16 have a mean consecutive-frame RGB
difference of 2.79 out of 255 in the 59 × 23 pixel graffiti region. A mean of
3.06% of pixels per pair changed by more than 12 in at least one channel.
These figures use integer alignment on the stone trim above the tag. They
include residual camera motion and video compression.

The comparison uses 16 quality-100 engine JPEGs per mode at
1920 × 1200. It moves the camera by 0.075 Source units between captures.
The RTBR view starts at `setpos -5375 5340 -80; setang 6.5 180 0`.
The native HL2 comparison uses `d1_trainstation_02`. Each run also takes
close-up views after firing a bullet and placing blood on the test wall.
The engine's JPEG command drains the material queue for readback. The
scratch GL trace checks decal draw state and thread IDs on intervening frames.

- Recording at `/Volumes/Storage/sco/scratch-native-abi/rec2/full16.png`
- Scripts and test logs at `/Volumes/Storage/sco/scratch-native-abi/decal-depth/`
