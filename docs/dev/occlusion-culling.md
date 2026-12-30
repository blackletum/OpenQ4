# Occlusion culling (REN-16)

`r_occlusionCulling` leaves out of a view what the world hides. It is off by
default and never changes the picture: every test may only say "hidden" when
that is proved, and says "visible" in every doubtful case. The plan entry is
REN-16 in the [roadmap](roadmap.md#modern-rendering-engine).

| Value | Meaning |
|---|---|
| `0` | Off. Nothing below runs; the picture is the same bytes as before. |
| `1` | Auto. Each stage runs only where it saves more than it costs. |
| `2` | Every stage in every view, for tests and measurements. |

There are two independent stages. `r_occlusionSoftware` works in the front end
and saves CPU time; `r_occlusionGpuDriven` works in the depth, clustered and
shadow passes of the back end. `rendererOcclusionStatus` prints what they did.

## The software stage

`src/renderer/OcclusionCullingCore.h` holds the proof,
`src/renderer/OcclusionCulling.cpp` its use. There is no depth buffer.

**The occluders.** When a map loads, the opaque triangles of the static world
are welded on identical positions into one oriented mesh whose edges know the
triangles on their other side. A material takes part only if its depth is
certain: opaque, no alpha test, no deform, no polygon offset, and a stage that
is on by a constant.

**The proof.** A query is an oriented box and the screen rectangle the object
can be drawn in. Together they give a cone of directions from the eye.

1. One ray along a direction inside the cone finds a triangle in front of the
   box. The triangle that hid the object last time is tried first.
2. From there the query floods across every edge that may cross the cone.
3. If an edge without a partner crosses the cone, or a triangle is not drawn in
   this view, the object counts as visible.
4. Otherwise the number of sheets over the cone, front-facing minus back-facing,
   is the same in every direction. It is counted along one direction. One or
   more proves that each direction meets a front-facing triangle, and each
   triangle of the flood was checked to lie in front of the box.

A gap of any width between two occluders has open edges along it, so there is no
resolution at which a gap can be missed. The box is grown by one unit plus 0.3%
of its distance before the test.

**Where an occluder is drawn.** An area is drawn only inside its scissor
rectangle: the portals it was seen through, cut down to the outline of its
bounds, or nothing at all when it is too small for `r_lod_entities_percent`. The
outline is rounded in a way that can leave out the last row or column of the
area's own pixels, so the picture without culling has hairline gaps at the seam
between two areas. `R_EntityDrawnScissor` gives the stage the same rectangle, and
`TriangleDrawnWithin` holds every occluding triangle to it: one with a pixel
outside does not count as drawn, and what shows through the gap stays.

**What is asked.** Entities, bounded lights and the static surfaces of the world.
An object found visible is asked again after 1, 2, 4 up to 16 frames and a few
more that differ per object; a hidden one is asked every frame. Each view asks
for at most 32 new occluders in auto mode. What the materials of an entity allow
is noted when a view has built its model (`R_Occlusion_ModelsBuilt`), because the
model of a character that moves is gone again before the next question. So a
character is drawn once before it can be culled.

**Jobs.** The front end collects the questions of a view, answers them and then
applies the answers in the order of the questions, lights before all else. With
64 questions or more, up to eight frame jobs share the middle step, each with
working storage of its own. An answer does not depend on the job that gives it.

**What hidden things still do.** An object can be out of sight and still have a
part in the picture. These rules keep it:

- *Shadows.* A culled entity still casts them, built from its full model and
  with the shadow detail that its place on the screen gives it.
- *Volumetric haze* shows a light in the air while the surfaces that it lights
  are out of sight, and draws at most `r_volumetricMaxLights` lights. With haze
  on, an object stays if a light that may scatter reaches it, and such a light
  stays when there are more of them than the budget. Lights with a prelight
  stencil volume do not scatter unless `r_volumetricStencilLights` is on.
- *Shadow maps* share an atlas, a cube pool and an update budget. The stage
  leaves a view alone unless its lights all fit at the size each would have by
  itself (`R_ShadowMapViewHasRoom`). It also leaves it alone while shadow detail
  adapts to the view or to the frame time, and on Vulkan while split point
  shadows use smaller cubes (`r_shadowMapPointSplitTier`), because those cubes
  share a budget in bytes. On Vulkan an entity that can hold a light to
  stencil shadows stays (`R_ShadowMapReceiverIsPlain`).
- *Polygon offset.* A mark is drawn a little nearer than it is: at 2000 units,
  the usual offset shows it through a wall up to 47 units in front of it. The
  box of an object with such a material is moved towards the eye by twice that
  (`PullBox`), and so is the box of every light, which may light such a mark.
- *Weapons in hand* are drawn before the walls they reach through. A light whose
  volume touches one stays, and so for every model with a depth hack.
- *Outlines.* A player with an outline stays, because it can show through walls.
  With cel outlines on, every entity stays: the line is outside the bounds.
- *GUIs and films* run only while they are drawn. An object with either stays, so
  that it shows the right moment when it comes into sight.
- *Refraction and heat haze* show a copy of the scene. All such surfaces of a view
  share one, made when the first of them is drawn, so each of them stays.
- *Motion.* Temporal anti-aliasing and motion blur take the motion of an entity
  from the frame before, so with either on no entity is culled.

**Views it leaves alone.** Mirrors, portal skies, x-ray, editor and independent
views and oblique near planes. Every view, too, while a feature is on that
chooses among all the lights or surfaces of a view: traced light, emissive fill
lights, lit smoke, decal surface response, the transparency layer cap,
transparency batching where it runs without the cap (`r_transparencyCapSkip 0`
or the heat map), clustered decals, clustered forward lighting, the modern
OpenGL executor, the linear PBR scene and translucent PBR materials. A new
feature of this kind belongs in `R_Occ_FeaturesShareTheView`.

**Views it culls in.** The main view, both eyes of flat stereo and of a headset,
and the view of a camera that a screen shows. Each is a view of its own: it has its
own eye, its own frustum planes and its own answers. The answers of the frame
before only choose which triangle a query tries first, so a view that takes over
the memory of another one loses time but cannot get a wrong answer.

**Auto mode.** `OcclusionGovernor_t` compares what the stage costs with what
the objects that it removed would have cost. Both are estimates fitted to
measured times on one machine: a view costs 20 us, a question 0.35 us and a
triangle of a flood 0.045 us (`OCC_COST_*`); a hidden surface saves about 4 us
on OpenGL and 1 us on Vulkan, a hidden light with a shadow 40 to 55 us
(`OCC_SAVED_*`). The clock has no part in it: a slow or busy processor takes
longer over both, and a measured cost against a fixed saving would put the
stage to rest where it gains most. The governor looks at 32 frames after 16 to
settle, starts at a profit of 1.5 and stops below 1.0, then rests 256 frames
and twice as long after each failed trial, up to 2048. The same history always
gives the same decisions. Views that the portals already hold to a room or two
(`r_occlusionMinEntities`, `r_occlusionMinSurfaces`) are left out before that.

**Instruction sets.** Only the test of a point against the cone's planes is
vectorised, with SSE2, NEON and scalar code that give the same bits. There is no
AVX2 version: the test is three vectors of four planes, which eight lanes would
make two. `openq4-occlusion-culling-core-test` prints a digest of all its
verdicts, which is the same for every compiler and instruction set.

## The GPU stage

`src/renderer/Vulkan/vk_GpuDriven.cpp` and
`src/renderer/OpenGL/gl_GpuDriven.cpp` share the layout, the query and the
constants in `src/renderer/Vulkan/VulkanGpuDrivenMath.h` and the two compute
shaders `hiz_downsample.comp` and `gpu_cull.comp`.

- **Draws** are put together into multi-draw indirect calls. This is where most
  of the CPU time is saved, and it needs no depth pyramid.
- **The pyramid** holds the farthest depth of blocks of 8, 16, 32, 64 and 128
  pixels. One dispatch builds all five levels, reading the depth buffer in place
  where the device can. No query reads a finer level, so none is made.
- **A query** takes the finest level on which the object's rectangle covers at
  most four by four blocks. On the last level it may cover eight by eight; a
  larger one counts as visible.
- **Two phases** (`r_occlusionTwoPhase`): the first tests against the pyramid of
  the previous frame and draws what passes; the second builds the new pyramid and
  tests everything the first rejected. What the first rejects is always looked at
  again, so an old pyramid can only cost time.
- **Without a pyramid** the CPU writes the indirect commands: no compute
  dispatch, no barrier and no break in the render pass. Auto mode does this when
  the triangles of the view cannot pay for a pyramid, and while its governor has
  found that they do not.

Devices without the needed features decline the stage and draw as before. That
includes OpenGL ES and the OpenGL 2.1 path on macOS.

## Where it gains

It gains where walls of the world hide much: the heavy view of q4dm1 takes a
quarter to a third less time, in flat stereo 32 to 40%. Open maps gain little.
Half to two thirds of their draws leave no pixel, but at 2560x1440 the graphics card is the limit, and
a culler that dropped all of them for free would win less than 2% on airdefense1
and convoy1. At 1280x720 it could win more, but only a third (airdefense1)
or a sixth (convoy1) of the draws has its box behind static geometry; the rest is
behind models that move, such as the dropship of convoy1. Auto mode rests on both
maps. It runs in the trenches of `m01_stranarus_trench1` on OpenGL, where hidden
lights and surfaces cost more than on Vulkan.

## Tests

- `openq4-occlusion-culling-core-test`: meshes, folds, gaps, scissor
  rectangles, cones, polygon offsets, random scenes against ray casts, threads,
  the schedule and the governor.
- `openq4-gpu-driven-visibility-test`: the pyramid and its queries against every
  pixel they stand for, frustum planes and the two phases.
- `tools/tests/renderer_occlusion_culling.py`: live runs of the staged game. Its
  cases are `parity`, `sweep`, `live`, `rollback`, `lifetime`, `timing` and
  `phases`; the head of the file says what each proves. The scene
  `q4dm1_camera` stands before a screen that shows a camera in another room and
  fails unless something is culled in the camera's view; `q4dm1_characters` has a
  monster in every room and fails unless one of them is culled. They hold one pose
  in `parity` and `sweep` and move between the pictures of `live`. `--haze 8` and
  `--shadow-maps` turn on the features that share a budget, which the harness
  otherwise keeps off whatever preset the machine would get. `--multiplayer
  --bots 6` watches the outlines of team mates through walls, and `--set
  r_offsetunits=-6000` makes ten times more of what a polygon offset does.
  `rollback` lets both builds load one save with the clock stopped. Two launches
  of one build can still differ by a rounding step where glows overlap, because
  entities are sorted by the address of their model; a picture has to be the
  bytes of one that the baseline drew in up to twelve launches.
- `tools/tests/openxr_vr_occlusion_smoke.py`: both eyes of a headset, which look
  through off-axis frustums, on the OpenXR test runtime. Every eye picture has to
  be the bytes of the one without culling.
- Times of a busy machine say little. `--case timing --rounds 6 --leg 500` takes
  short legs off, on, on, off and compares within each round.
