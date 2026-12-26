# Metal shader programs

A D3D9 shader handle represents one static and dynamic combo. A family groups
combos with compatible program interfaces. The device translates and compiles
each family program on workers at startup. Members share its lifetime and
pipeline serial. The name, shader model, combo limits, fixed choices and stock
bytecode hash must match the generated table. Other shaders keep their own
translation and compile when requested. Use `-mtl_nofamily` to disable all
families or `-mtl_nofamily name1,name2` to disable specific shaders.

## Draw state

The label supplies the static base and dynamic index. Their sum selects the
combo values in mixed-radix order. Both stages read floats from `fc` in their
state block, with bool expressions and loop counts in the corresponding
registers. The member's bytecode determines constant upload length, active
samplers and colour outputs. Inactive samplers get typed dummy resources.

The original model controls COLOR saturation on each side of interpolation.
Texture coordinates use the stock centroid mask. Material fog calculations,
sRGB views and depth comparisons follow the same path as ordinary shaders.
Function constants 96 through 119 remove fragment inputs missing from the
vertex stage. Constant 120 selects depth samplers.

## Pipelines

Material snapshots select the program pairs. General pipelines cover the
window, single-sample views, HDR, shadow maps and flashlight samplers. The
loading screen waits for the general queue. Recorded pairs supplement this
set for ordinary shaders and additional render states.

General pipelines fetch the vertex layout at draw time. On Apple GPUs they
also evaluate blending, alpha testing and write masks in the fragment shader,
except for alpha-to-coverage. A background queue specialises layouts, output
state and each stage's combo using function constants 32 through 95. Draws
use the general pipeline while that work runs. A missing general pipeline
requires a synchronous build. The first such build for a pair logs its
formats and duration, and the session summary counts builds and unique pairs.
