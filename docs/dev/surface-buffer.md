# The surface buffer (REN-23)

`r_surfaceBuffer 1` draws the bump normal, roughness and metalness of the main
view's opaque surfaces into one texture right after the depth prepass, on
OpenGL and Vulkan. It is off by default and has no menu row. While it is off,
or on with no effect using it, nothing is allocated and no pass runs.

Two effects use it:

- GTAO (`r_ssao 1`, `r_ssaoMethod 2`) and its brute-force reference (`3`)
  follow real surface detail instead of normals rebuilt from depth, and baked
  and environment ambient light can follow the direction the occlusion leaves
  open.
- Screen-space reflections (`r_rendererSSR 1`) follow each pixel's bump normal,
  spread with its roughness, take its Fresnel reflectance and leave matte
  surfaces alone.

A view the buffer does not cover draws both exactly as it does without it: the
old passes and shaders are unchanged, and the owner falls back to them whenever
it returns false.

## Controls

| CVar | Default | Meaning |
| --- | --- | --- |
| `r_surfaceBuffer` | `0` | allow the buffer; archived |
| `r_surfaceBufferMerge` | `1` | join passes: Vulkan fills the buffer inside the depth prepass where the view allows it, OpenGL builds the depth levels in one compute dispatch where the driver has it; `0` keeps every pass on its own |
| `r_gtaoDepthMips` | `1` | distant GTAO samples read prefiltered depth; `0` reads full-size depth for every sample |
| `r_gtaoBentNormals` | `1` | how far ambient lookups follow the bent normal, 0 to 1; archived |
| `r_gtaoTemporal` | `0` | accumulate GTAO over up to eight frames; archived |
| `r_screenReflectionResolution` | `2` | one reflection ray per 2x2 pixels; `1` traces one per pixel; archived |
| `r_screenReflectionMaxRoughness` | `0.6` | surfaces this rough or rougher reflect nothing; reflections fade out from three fifths of it; archived |
| `r_screenReflectionTemporal` | `1` | accumulate reflections over up to eight frames; archived |
| `r_screenReflectionRoomCubes` | `1` | fall back on the room's baked cube map where a map has one; archived |
| `r_glassRoomCubes` | `0` | show the room's baked cube map on glass, also without the buffer or reflections: `1` by direction, `2` lined up with the room; archived ([Glass on its own](#glass-on-its-own)) |
| `r_surfaceBufferDebug` | `0` | 1 normals, 2 roughness, 3 metalness, 4 kind, 5 bent normals, 6 occlusion, 7-11 depth levels, 12 reflections alone |

`surfaceBufferInfo` prints whether the last main view had the buffer, or the
name of the reason it did not, with its size, passes, surfaces and histories.
`bakeRoomCubes [size] [here]` captures the room cube maps
([Room cubes](#room-cubes)). `r_screenReflectionIntensity`,
`r_screenReflectionMaxDistance` and `r_screenReflectionSteps` keep their
meaning; one of the last is four steps of this march. The `r_ssao*` controls keep
their meaning. `r_ssaoIntensity` and `r_ssaoPower`
do not apply to GTAO, with or without the buffer.

## The texel

RGBA16F at the size of the scene target, one sample per pixel.

| Channel | Content |
| --- | --- |
| x, y | bump normal, octahedral, in OpenGL eye space: +X right, +Y up, the viewer on +Z |
| z | perceptual roughness, 0.045 to 1 |
| w | kind + 0.5 * metalness, 0 where no surface was drawn |

The kind says how far a pixel can be reprojected:

| Kind | Value | Meaning |
| --- | --- | --- |
| none | 0 | sky, GUIs, subview surfaces, effects, nothing |
| still | 1 | the world, and models that did not move since the last frame: the camera alone reprojects them |
| moving | 2 | moved, skinned or deformed |
| weapon | 3 | drawn in the view weapon's or a depth hack's range; its depth is not a scene depth |

`src/renderer/SurfaceBufferCore.h` holds the encoding, the depth filter, the
occlusion arithmetic and the uniform blocks, without engine types.
`surface_ao.glsl` has the same functions for shaders (`DecodeOctahedral`,
`SurfaceKind`, `ViewPosition`), `tools/tests/native/SurfaceBufferCoreTest.cpp`
checks them against numeric integration, and
`tools/tests/renderer_surface_buffer_contract.py` keeps the OpenGL and Vulkan
shader text identical.

## What fills it

The buffer holds what the depth prepass drew, tested for equal depth:

- Classic materials: the first bump, diffuse and specular stages in effect,
  with their texture matrices. Two groups weighted by the vertex color and its
  inverse are blended the same way. Roughness and metalness come from the
  surface type and the specular map with the numbers the ray-traced G-buffer
  uses, so a surface reflects alike in both.
- Native PBR materials, where the backend lights them natively: their normal
  map in any of its encodings, packed or separate roughness and metalness, and
  their factors. A native-PBR surface with parallax reads its maps at the flat
  texture coordinate.
- Skinned and deformed models, alpha-tested surfaces (with the prepass's own
  coverage, stage by stage), two-sided surfaces (the normal faces the viewer),
  polygon-offset surfaces and the view weapon.
- Decals do not write depth, so they are not in it: the surface below them is.

On Vulkan the prepass writes the buffer as a second attachment when
`r_surfaceBufferMerge` is on and the view is single-sampled, has no mirror
surface, and neither GPU-driven draws nor the overdraw view replace the
prepass's pipelines. Otherwise, and always on OpenGL, it is a pass of its own
over the finished depth. The two give the same pixels.

With MSAA the scene's depth cannot sit beside a single-sample image, so the
buffer uses a depth of its own, with the prepass's surfaces and coverage.
Dynamic resolution changes the view inside the same target, and every size is
taken per view.

## Depth levels

The world's depth, without the view weapon, becomes view depth in an R32F
image with four smaller levels. Each texel averages the reciprocal depth of the
four below it, which is exact for a plane, over those that belong to the
nearest surface: the weight falls to zero at the occlusion radius from it.
Without that weight a silhouette turned into a slope that darkened both sides.
One compute dispatch builds all five images: `surface_depth.comp` on Vulkan, and
on OpenGL 4.3 the program in `draw_surfacebuffer.cpp`. Below OpenGL 4.3, or with
`r_surfaceBufferMerge 0`, OpenGL draws them one by one. Both ways store the same
bytes there on the tested NVIDIA driver, also at sizes whose levels are odd.
`surfaceBufferInfo` prints which one ran. At such sizes Vulkan fills the last
texel of a level from the repeated last pixel, OpenGL from the repeated last
texel of the finer level; that is one row or column at the edge of the view.

A sample reads the level whose texels are a sixth to an eleventh of its
distance wide. One level coarser doubled the silhouette darkening in storage2
(1.8 levels against 0.8), which is more than GTAO over full-size depth has.

OpenGL needs immutable texture storage (OpenGL 4.2 or `ARB_texture_storage`)
for a dispatch into the levels, or to draw one while sampling another. Without
it there are no smaller levels and every sample reads full-size depth.

## Occlusion

GTAO's march, sample budget, pattern and radius are those of
[Ground-truth ambient occlusion](presentation-owners.md#ground-truth-ambient-occlusion-ren-10-21-november-2026).
Three things differ.

A horizon starts at the surface's own plane, whatever its bump normal: a
direction below the plane leads into the surface. A tilted bump normal on an
open plane therefore gets `(1 + cos) / 2`, what the plane hides from it, and no
more.

A sample stands on a texel centre beside its slice, not on it. It is moved into
the slice along the surface's plane, so every sample of a tilted plane gives
the plane's own horizon. Without this step the rounding read as occlusion and
doubled the silhouette darkening.

An occlusion texel does not hold a visibility. It holds what occluders take
away from the open half space over the texel's plane, as a first-order fit:
the change of the mean visible direction, and what is left of the visibility.
The fit is exact for the normal the texel was drawn with and zero over an open
plane. It is linear, so the filter and the half-resolution resolve average
texels without looking at their normals, and each screen pixel then reads the
average with its own bump normal at full resolution. Filtering visibilities
instead smeared the bump detail across the filter's width. For another normal
the error is under 0.06 for each quarter radian between the two.

The same fit gives the bent normal: the cosine-weighted mean of the open
directions. `r_gtaoBentNormals` bends two lookups toward it: the native PBR
environment and light grid terms, and the classic baked light grid. Direct
light never sees it. The stock game ships no baked light grids and no PBR
materials, so in stock scenes it changes nothing.

[Automatic PBR materials](automatic-pbr.md) count as native PBR here: the buffer
holds the roughness and metalness they are lit with, and their ambient light
follows the bent normals. Only their occlusion stays with the finished frame,
like a stock surface's.

`r_gtaoTemporal` averages up to eight frames. Each turns the slices by a golden
fraction of all sixteen patterns, so a texel sees directions far apart. A texel
keeps its history only while all of this holds:

- its surface is of the still kind;
- the reprojected depth agrees with the stored one within the surface's own
  slope and one percent;
- the two planes face within 60 degrees of each other;
- the value stays within 1.5 deviations of the texels around it, or is pulled
  back to that range, so an occluder that moved away leaves no shadow.

The whole history restarts after a cut, a changed target or setting, a missed
frame, or a capture drawn in tiles. Each VR eye keeps its own. Splitscreen
players have none: they would share the textures.

The brute-force reference (`r_ssaoMethod 3`) also uses the bump normal. A ray
of its hemisphere that starts below the surface's plane counts as blocked. The
depth test alone would miss it: its tolerance lets such a ray out again beside a
silhouette. With normals rebuilt from depth the case cannot occur.

## Reflections

The passes run over the lit opaque scene of the main view, decals included, and
before volumetric light, fog and translucent surfaces. The presentation tail
then leaves out the depth-only reflections of `r_rendererSSR` for that frame.

1. Trace. One mirror ray per texel leaves the pixel along its bump normal. Its
   steps grow with distance and read the depth level as wide as they are; a
   crossing is halved down on full-size depth. A ray does not hit its own
   plane, the view weapon, a surface that faces away or one it passes behind
   by more than its thickness. Trust falls off at the screen edge, at the end
   of the distance and for rays that come back toward the viewer. On Vulkan a
   texel without a reflector (sky, weapon, too rough) ends with
   `terminateInvocation`, which every Vulkan 1.3 device has; OpenGL uses `discard`.
2. History. The point a mirror shows lies behind the surface, so the texel is
   reprojected through that point and kept only where the plane agrees. The
   color is clamped to its neighbours. Eight frames at most.
3. Filter. Two passes, as wide as the roughness spreads what the ray found at
   its distance, over neighbours of the same plane and roughness.
4. Composite. At full size each pixel reads the four texels around it weighted
   by plane and roughness and applies its own Fresnel reflectance, gloss and
   facing, and what a wet or burnt decal over it does. A pixel at or past
   `r_screenReflectionMaxRoughness` is not written.

### Room cubes

Where a ray finds nothing on screen, the reflection reads the room's cube map,
at the level its roughness asks for. Classic materials get one from
`bakeRoomCubes`, which captures every portal area of the map from its most open
point into `env/rooms/<map>/area<N>_px.tga` to `_nz.tga` under the save path;
`here` captures only the room the view is in. The stock maps ship none, so
without a bake such a pixel keeps the picture it has. A view that sees a light
with an authored specular probe (`r_rendererReflectionProbes`) never uses a
room cube. In a view with the buffer and a cube, material stages with a cube map
and `texgen reflect` draw the room's cube instead of their own: windows, and the
few items and characters that have such a stage.

A cube has one viewpoint, and reflections look it up by direction alone: it
gives a room its colors, not the exact place of its lamps. A room's cube loads when a view first
stands in it and stays loaded until the map changes.

#### Glass on its own

`r_glassRoomCubes` puts the room's cube on the same `texgen reflect` stages
without `r_surfaceBuffer` or `r_rendererSSR`. It follows the main view rules of
the table below and leaves views with an authored specular probe alone. It
needs `r_rendererModernQuality 1` (the default) and a bake.

- `1` looks the cube up by the reflection's direction, as the reflections do.
- `2` follows the reflection to the wall of the area's bounds and looks at that
  point from where the cube was captured, so what a pane shows stays in place as
  the player walks past. A room that is not a plain box is still treated as one.
  OpenGL uses two built-in fragment programs behind the stock vertex programs
  (`ARB2_ROOM_CUBE_LOOKUP`) and falls back on the stock lookup if a driver
  refuses them; Vulkan uses `room_environment.vert` and `.frag`.

The capture point is chosen from the area's shape alone. In `core1` area 18 it lies
against a wall, which covers much of a pane, and in `process2` area 49 beside a
blue beam that glares.

Only glass is corrected. Reflections that fall back on the cube still look it up
by direction. A view has one cube, the one of the room it stands in, so a pane
seen through a doorway shows the player's room and not its own. Materials that
bring their own reflection program (`bumpyEnvironment.vfp` as a stage) take the
cube but not the correction, and so do packed MD5R models on OpenGL. The OpenGL ES renderer has no room cubes.

`tools/tests/room_cubemap_contract.py` runs both OpenGL programs and the Vulkan
lookup on the same rays and compares them with the geometry.

## Where it does not apply

The view falls back to the renderer without the buffer, and
`surfaceBufferInfo` names why:

| Name | Reason |
| --- | --- |
| `off`, `no-consumer`, `ssao-method` | not asked for |
| `subview`, `portal-sky`, `xray`, `oblique-near-plane` | mirrors, remote cameras, the sky's own view and x-ray views draw as before; the main view around them has the buffer |
| `no-world-view`, `projection` | 2D views, and projections without a view depth |
| `glsl130-unavailable` | Apple's OpenGL 2.1 and other GLSL 1.20 drivers |
| `core-profile-unsupported`, `modern-visible-path`, `apple-gl21-corridor` | OpenGL contexts and paths that do not draw the classic depth prepass |
| `ray-traced-ao` | Vulkan ray-traced ambient occlusion owns the term |
| `target-format`, `allocation`, `program` | the target has no color or depth to stand over, an image could not be made, or a shader did not build |

The OpenGL ES module does not contain the passes: `r_surfaceBuffer` has no
effect there and `surfaceBufferInfo` prints `opengl-es-module`.

## Adding a user

1. Add the test for the effect to `R_SurfaceBuffer_Consumers`
   (`SurfaceBuffer.cpp`), with its bit in `surfaceConsumer_t`. This
   alone makes the buffer and the depth levels appear; occlusion runs only for
   its own bit.
2. On OpenGL call `RB_SurfaceBuffer_Get( viewDef, view )` and
   `RB_SurfaceBuffer_LinearDepth( viewDef, levels )`; on Vulkan
   `VK_SurfaceBuffer_Get( viewDef, view )`. They answer from the end of the
   view's depth prepass until the next view, and return false whenever the view
   had no buffer: draw without it then.
3. The view starts at `originX, originY` of the surface image, counted from the
   bottom row. On Vulkan `topDown` tells that the bottom row is the image's
   last one. The depth levels always start at texel 0, 0 with the view's bottom
   row, on both backends.
4. The normal's axes do not depend on the row order.
5. Skip kinds `none` and `weapon` before using depth, and reproject only
   `still` pixels with the camera.

On Vulkan the images stay in `SHADER_READ_ONLY_OPTIMAL`. `linearDepth` is a set
of `VK_Exec_SingleImageSetLayout` that is good for the frame; the view and
sampler are there for a set of your own.

## Qualification, 28 and 29 December 2026

`tools/tests/renderer_surface_buffer.py --case quality`, 1280x800, the three
stock poses of `renderer_ao_reference.py`, OpenGL and Vulkan on an RTX 4060
Laptop GPU. Mean absolute difference in 8-bit levels from the reference that
uses the bump normals, over the pixels any method occludes. "Halo" is the mean
darkening beyond a method's own reference within four pixels of a silhouette:
the depth-normal reference for GTAO without the buffer.

| Pose | Tier | GTAO error | with the buffer | full-size depth | GTAO halo | with the buffer | full-size depth |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| storage2 | Quality | 8.95 | 3.66 |  | 1.0-1.5 | 0.7-0.8 |  |
| storage2 | Ultra | 8.32 | 2.73 | 2.96 | 0.9-1.3 | 0.8-0.9 | 0.4-0.5 |
| hub2 | Quality | 9.28-9.30 | 3.17-3.18 |  | 1.2 | 0.4 |  |
| hub2 | Ultra | 8.87-8.88 | 2.44-2.45 | 2.74-2.75 | 1.0 | 0.4-0.5 | 0.4 |
| hub2, looking down | Quality | 6.77 | 2.38 |  | 0.7 | 0.3 |  |
| hub2, looking down | Ultra | 6.49 | 1.93 | 2.06 | 0.7 | 0.3 | 0.3 |

The halo of storage2 differs that much between launches of one build, so its
Ultra row shows little gain. The depth levels lower the error and raise the
halo. OpenGL and Vulkan pictures differ by 0.0001 to 0.026 levels on average, as
much as GTAO's do without the buffer. Filling the buffer inside the depth
prepass or in a pass of its own gives the same pixels. The buffer's error is
mostly on the light side: thin gaps behind cables that few steps find.

### Reflections

`--case reflections`, 1280x800, stock materials, game time stopped; mean change
in 8-bit levels, OpenGL / Vulkan.

| | storage2 | hub2 |
| --- | ---: | ---: |
| nothing smooth enough to reflect, against no reflections | 0 / 0 pixels changed | 0 / 0 pixels changed |
| only the smoothest surfaces reflect: the others | 0 / 0 of 50,800 changed | 0 / 0 of 157,810 changed |
| glossy surfaces, against no reflections | 0.91 / 0.91 | 1.11 / 1.10 |
| the same, depth-only reflections without the buffer | 0.06 / 0.05 | 0.11 / 0.08 |
| one ray per pixel against one per 2x2 | 0.25 / 0.25 | 0.34 / 0.34 |
| one frame against history | 0.09 / 0.10 | 0.12 / 0.13 |
| first frame after a camera step | 0.17 / 0.17 | 0.18 / 0.18 |
| settled after it | 0.10 / 0.10 | 0.13 / 0.13 |
| with a room cube against without | 2.53 / 2.53 | 1.73 / 1.73 |
| of that, glass alone | 2.15 / 2.15 | no such glass in view |

In storage2 the backends' pictures differ by 0.112 levels without reflections,
0.135 with them and 0.168 with a room cube. In hub2 they differ by 3.7 with and
without, because moving lights stop at another phase in each launch.

### A running game

`--case motion`, Air Defense 1 with 64 animated monsters, `r_smokeLighting` and
`r_useShadowMap` on, both histories on. The game runs four steps a frame and
stops, and the next frame is captured: the occlusion alone and the reflections
alone, with every surface allowed to reflect. Mean distance in 8-bit levels from
the settled frame, on still surfaces 3 to 12 pixels beside a monster, in the two
views:

| | OpenGL | Vulkan, `r_vkRenderThread 2` |
| --- | ---: | ---: |
| occlusion with history | 0.04, 0.05 | 0.04, 0.05 |
| occlusion of one frame without | 0.16, 0.21 | 0.16, 0.21 |
| reflections with history | 0.27, 0.35 | 0.41, 0.19 |
| reflections of one frame without | 0.46, 0.64 | 0.52, 0.37 |

So history leaves less behind the monsters than one frame has in noise. With its
checks taken out of the shaders the case fails: the reflections then stand at
0.62 against 0.32, and the occlusion on the monsters themselves moves by 2.7
levels, not 1.5. Without the clamp to the frame's own range alone it is 0.77
against 0.35. Taking out only the check for moving surfaces, or only those of
depth and normal, stays below what the case can see.

In the stopped scene joined and separate passes draw the same bytes, and so does
the frame without the buffer before and after it was on. `--case levels` repeats
that at 1366x790, where two levels have an odd size, for each depth level, the
occlusion and the reflections.

### GPU cost

`--case cost`, 2560x1440, RTX 4060 Laptop GPU, 29 December 2026, run alone on
the machine with the client at full processor speed; median GPU frame time in
milliseconds, median of three rounds. Rounds agree within 1%, except one round
of half-resolution GTAO on OpenGL (2.4%). There the frames without the buffer
and without occlusion wait for the processor, so the GPU clock moves them.
Ultra samples at full resolution unless noted. The backends come from two runs.

| | storage2, OpenGL | storage2, Vulkan | hub2, OpenGL | hub2, Vulkan |
| --- | ---: | ---: | ---: | ---: |
| no ambient occlusion, no reflections | 0.91 | 1.04 | 0.94 | 1.37 |
| GTAO | 2.74 | 2.66 | 2.67 | 2.31 |
| GTAO with the buffer | 3.59 | 3.59 | 3.33 | 3.21 |
| the same, full-size depth only (`r_gtaoDepthMips 0`) | 3.63 | 3.78 | 3.34 | 3.27 |
| the same, separate passes (`r_surfaceBufferMerge 0`) | 3.67 | 3.54 | 3.40 | 3.22 |
| the same, with history | 4.02 | 4.03 | 3.62 | 3.50 |
| GTAO, Quality at half resolution | 1.63 | 1.53 | 1.92 | 1.65 |
| with the buffer, Quality at half resolution | 2.24 | 2.23 | 2.45 | 2.35 |
| reflections without the buffer | 0.77 | 1.69 | 1.15 | 2.06 |
| with the buffer, one ray per 2x2 pixels | 3.23 | 3.30 | 3.53 | 3.49 |
| with the buffer, one ray per pixel | 6.26 | 6.12 | 6.36 | 6.15 |
| the buffer, half-resolution GTAO and reflections | 4.03 | 4.11 | 4.19 | 4.16 |

Reading the levels saves 0.19 ms of the Ultra frame in storage2 and 0.05 ms in
hub2 on Vulkan, 0.036 and 0.011 ms on OpenGL. That is what the horizon search
gains less what the four smaller levels cost: 0.02 ms on Vulkan. The OpenGL
gain is 1.0 and 0.3 % of the frame, as small as the spread of the rounds, but
the levels were faster in every pair of rounds of both runs made.

On OpenGL the one dispatch decides the sign. When all levels were drawn one by
one, they made the frame 0.03 to 0.04 ms slower than drawn full-size depth. A
pyramid that costs nothing, full size included, would save 0.20 ms of the drawn
frame (3.69 to 3.49 ms in storage2, 3.41 to 3.21 ms in hub2); the dispatch saves
0.08 ms of it.

On Vulkan the reflections take 1.74 ms, or 4.56 ms with a ray per pixel, the
depth levels 0.14 ms and the buffer in a pass of its own 0.19 ms. A pass of its
own is as fast as filling the buffer inside the prepass, which shades hidden
surfaces too; the joined pass stays the default because it submits the geometry
once.

With everything on at 1280x800 the images take 42 MB. The size grows with the
target; stereo keeps a history per eye.

### PBR laboratory

`renderer_pbr_laboratory.py`, camera `overview`, 1280x800. `reflections-off`
and `reflections-on` compare spheres that differ only in roughness: the mean
change over each sphere is 29, 34, 30, 7, 0 and 0 levels from the smoothest
metal to the roughest, and 0.9, 0.9, 0.8, 0.1, 0 and 0 for dielectrics, on
OpenGL and Vulkan alike. `lightgrid-surface-bent` moves the baked light grid's
ambient light by up to 27 levels on 22,575 pixels on OpenGL and 20,371 on
Vulkan.
