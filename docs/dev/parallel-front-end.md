# Parallel renderer front end

The front end turns a game view into draw lists: it finds the visible areas,
entities and lights, animates models, builds the triangles each light reaches,
builds stencil shadow volumes, evaluates materials, deforms surfaces and
projects decals. Several of these steps run on the foreground lane of the
[job system](parallel-job-system.md). This document describes the rules they
follow, the stages added last (light interactions, material deforms and decals,
small effects) and how the result is checked.

## Rules

- The serial walk over a view's entities is the only code that decides, links,
  counts, allocates zone memory or hands out vertex cache memory. Workers only
  compute geometry, and write it where they were told to.
- A worker writes to its own frame slab (`idScopedFrameAllocWorker`,
  `src/renderer/FrameMemoryArena.h`). The slabs are emptied with the rest of the
  frame memory, so nothing built by a worker outlives its frame; what must live
  longer is copied by the main thread when it publishes the result. The Vulkan
  render thread takes jobs of a wave while it waits for its own
  (`r_vkRenderThread` 2). A set worker slot therefore always means the slabs of
  the frame being built, also on that thread, which otherwise allocates from the
  frame it draws.
- The main thread publishes in the serial order. Draw surface order, vertex
  cache order and every performance counter are the same with and without
  workers.
- A wave runs only when its estimated cost is worth waking workers. Work below
  that stays on the main thread, through the same code, and what a wave would
  need gathered for it is not gathered either.

## What a wave is worth

A wave costs its caller the time until workers have woken up, 50 to 100
microseconds on the measured machine (a Core i7-13700H), and what the workers
read was last touched by the main thread, so the work takes them about twice as
long. What they write has to come back the same way if the walk reads it again.
So a wave pays when a worker does everything there is to do with a piece of data,
leaves the main thread little to read, and when there is one wave and not two.

A view with animated models has work of two kinds: skinning them, and preparing
the light interactions of all entities, which needs the skinned vertices. As two
waves they made the front end of `combat_airdefense1` 0.1 milliseconds shorter
and that of `hub2` not at all. One wave, in which the worker that has an entity
skins it and then prepares its interactions, gains twice as much there and makes
`hub2` faster too.

`R_FrontEndWave_Run` and `R_FrontEndPrep_Run` hold every wave of the front end
to `r_parallelFrontEndMinCost`, by estimates in nanoseconds that were measured on
the stock maps. The limit goes by the skinning and the interactions of a view
together. What counts is the time the wave takes off the main thread's walk, not
the work in it: all of the skinning and of the shadow volumes, but a third of the
view tests and of selecting light triangles, whose results the walk reads back.
A client in a Horde match has mostly the latter: a wave of 170 to 200
microseconds of work took 100 to 170 off its walk, and cost 175 to 265. The other
waves of a view (portal culling, the scissors of its entities, the preparation of
its lights) are far below the limit: culling all of a large view to its portals
takes 10 to 35 microseconds.

Front end of one frame at 960x540 with the default settings, against
`r_parallelFrontEnd` 0 on neighbouring frames of the same run (`--mode pair`,
500 pairs in each order, medians). The machine's scatter is about 15 microseconds.
The fight was timed with a limit of 200 instead of 150; its waves run in every view
at both.

| Scene | OpenGL | Vulkan |
| --- | --- | --- |
| `airdefense1`, start | 15 us shorter (2 %) | 11 us shorter (2 %) |
| `hub2`, start | 26 us shorter (4 %) | 58 us shorter (8 %) |
| `combat_airdefense1` | 134 us shorter (7 %) | 151 us shorter (8 %) |
| 64 monsters in `airdefense1` | 1350 us shorter (33 %) | 1580 us shorter (36 %) |
| Horde wave 14, 14 to 17 monsters alive | no difference | no difference |

With `r_vkRenderThread` 2 the crowd's whole frame is about 820 microseconds (10 %)
shorter, although the waves write no streams while frames overlap.

Portal culling decides before it collects its pairs, by what the views before
needed, because collecting them costs more than culling a small view.

## Animated models

The animated models of a view are skinned before the walk asks for them: those the
view draws, and those it does not draw but whose shadows reach into it
(`R_EntityWantsUndrawnModel`). In a crowd two of three skinned surfaces belong to
the second kind, which only needs positions.

The main thread plans the poses (`R_PlanMD5Poses`): it runs the entity callbacks,
multiplies the joints and allocates everything. The worker that has the entity
skins its surfaces (`R_SkinPosedEntity`) and goes on with its light interactions.
Then the main thread publishes the results in serial order and adds the overlays,
the wounds on a monster, which are cut from the new vertices (`R_FinishMD5Poses`).
Overlay surfaces are therefore still those of the last pose while the worker
prepares interactions; it leaves them to the walk.

The worker that skins a surface still has its vertices in its cache, so it also
does everything else the walk would do with them (`R_PlanSkinnedSurface`):

- the face planes, where a light will select triangles or cast a volume by them;
- the ambient vertex stream of a drawn surface;
- the shadow vertex stream of a surface that casts a stencil volume.

The streams go straight into the frame's temporary memory of the vertex cache.
The main thread adds up what the wave needs (`FrameStreamLayout.h`), reserves it
in one piece (`idVertexCache::OpenFrameTempBlock`), and afterwards turns each
part into an ordinary cache block, in serial order (`FrameTempInBlock`). The
piece is a range of the persistently mapped upload buffer, a range mapped with
`glMapBufferRange` for the length of the wave where buffers are not mapped
persistently, or a part of the Vulkan back end's client-side arena, which its
upload rings are filled from. Where none of these can be written directly, where
the frame's memory has no room for the whole wave, or where the render thread may
still draw an earlier frame (`r_vkRenderThread` 2 while frames overlap), the
wave runs without streams and the walk fills the cache as it always did.

Shadow vertices of an animated pose live in temporary memory in the serial front
end as well. They used to take a static buffer each, several hundred a frame in a
crowd. `srfTriangles_t::tempShadowCacheFrame` marks such a block, as
`tempAmbientCacheFrame` does for ambient vertices; a surface that is drawn again
in a later frame without a new pose gets a lasting block.

What the walk will want is a guess, and a wrong one costs time and nothing else.
The hard part is stencil volumes: while shadow maps are on, the walk settles late
and light by light which lights still need volumes. A light therefore remembers
the last frame in which something that moves had a volume built for it
(`idRenderLightLocal::castVolumesFrame`), and the waves go by that.

## Light interactions

A wave over the view's entities runs before the walk. The worker that has an
entity skins its model if it is an animated one (above), then goes over the
interactions the walk will visit and computes what each of them will need
(`R_PrepareEntityInteractions`): the view test and scissor of its shadow frustum,
the light triangles of its surfaces, and the stencil volumes of its shadow
casters. The same wave evaluates the registers of the entity's ambient
materials, which otherwise have a wave of their own.

Most of the gain comes from the volumes. Selecting triangles for light alone is a
small part of the walk, and reading the prepared lists from another core costs
most of it again. In the crowd scene the walk builds some 400 volumes a frame, a
third of its time.

The main thread looks at one interaction of each entity to decide whether the
wave is worth it. The walk adds up, for each entity, an estimate of what
preparing its interactions spares it, whoever did it. It keeps one sum for views
that had to build some of them (`idRenderEntityLocal::interactionWork`) and one
for views that found them built (`interactionKeptWork`), which leaves little more
than view tests. The next view takes the first when the entity's newest
interaction is not built yet or its animated model has no pose
(`R_InteractionsAreDue`), and the second otherwise. The difference matters
wherever more frames are drawn than the game has tics, and most of all to a
network client: only one frame in about ten builds everything there. Skinning is
expected only of models without a pose for the same reason. An entity that needs
almost nothing is left to the walk.

The walk then asks for a result where it would have computed one. A result
carries the inputs it was computed from (triangles, material, tangent state,
entity transform, bounds and shadow flags), and the walk computes the value
itself when any of them has changed, for example because an entity callback ran.
A wrong guess about what the walk needs therefore costs a worker's time and
nothing else.

Not prepared, and computed by the walk as before:

- models whose geometry is not settled when the wave starts (an entity callback
  or an animated model that has not been instantiated yet);
- static, exactly clipped shadow volumes (models over 3000 units), and volumes of
  moving things for a light that built none in the last two frames;
- the wounds on a model that is skinned in the same wave, which are not cut from
  the new pose yet;
- packed MD5R geometry.

Shared inputs that are created on first use, such as the face planes of a static
model, are never created by a worker: a surface without them is left to the
walk, which derives them once. An animated model gets its planes with its
skinning. A surface removed by occlusion culling (`occludedSurfaceMask`) is not
prepared for light.

The loops themselves are in `src/renderer/InteractionPrepCore.h`. They take
plain arrays, allocate nothing, and select triangles without a branch each,
since which triangles of a character face a light is close to random.

## Material deforms and decals

A deform or decal surface is added to the draw list at its place in the walk
with its geometry pending. After the walk, workers build the pending geometry
(`R_BuildDeformGeo`, `idRenderModelDecal::BuildDrawPayload`) and the main thread
publishes it in the order the surfaces were added (`R_PublishDeformGeo`,
`PublishDrawPayload`). The serial front end runs the same two steps on one
thread. A decal that turns out to have nothing to draw is taken back out of the
list. A view that a GUI draws from inside another view's walk finishes its own
pending surfaces and leaves the outer ones alone (`idPendingSurfaceScope`).

Deforms that need the main thread report `DEFORM_SERIAL` from the build step and
are built there.

## Effects

The effects system used to hand every effect to a job of its own. Most effects
are a few particles, and a wake costs more than they do. Consecutive effects now
share a job of similar estimated cost, and a view whose effects cost less than
`bse_parallelMinCost` in total is built on the main thread.

## Batches

`src/framework/ParallelBatchPlan.h` cuts an ordered list of items into
consecutive batches of similar estimated cost, none smaller than what is worth a
wake, and no more than three for each thread of the wave. The cut depends only
on the costs, never on timing.

## Controls

| Name | Default | Meaning |
| --- | --- | --- |
| `r_parallelFrontEnd` | 1 | every parallel stage of the front end |
| `r_parallelFrontEndStages` | 3 | 1 = light interactions, 2 = deforms and decals (the numbers add up) |
| `r_parallelFrontEndMinCost` | 150 | microseconds a wave must be expected to take off the main thread, below which that runs the work alone; 0 = always share |
| `r_parallelFrontEndVerify` | 0 | the main thread computes every used light-interaction result again and compares; under Vulkan also every vertex stream a worker wrote (mapped GL memory cannot be read back) |
| `bse_parallelMinCost` | 300 | estimated microseconds of effect geometry in a view, all effects together, below which the main thread builds it alone; 0 = always share |
| `r_showFrontEndDigest` | 0 | prints hashes of each view's draw lists and counters; 2 = also one line for every surface |
| `r_stableViewOrder` | 0 | groups a view's entities by model name instead of model address, so two processes draw in the same order |

`rendererFrontEndPrepStatus [reset]` prints, for each stage, the waves, batches
and items run, the results used, the waves kept serial, the results checked and
found different, the estimated, worker and wall time, and how many batches the
Vulkan render thread took (`onRenderThread`). With
`r_parallelFrontEndVerify` it also prints what the main thread needed for the
same results (`serialUs`). `estimatedUs` is what the waves should have spared the
main thread. The line `skinning` counts the skinning waves, the surfaces they
skinned, those of them of models that only cast shadows, the vertex streams used,
their bytes, and the waves whose streams found no room (`refused`).

## Checking it

`openq4-front-end-prep` tests the batch planner and the interaction loops
against plain reference versions, and runs them from many threads. It also lays
out streams of a wave and has many threads write them side by side. It is part of
the ThreadSanitizer lane. `--bench` prints what a wave and the loops cost on the
machine at hand.

`tools/tests/renderer_parallel_frontend.py` runs the game:

- `--mode toggle` draws a stopped scene serially, in parallel and serially
  again, with every interaction made anew. The captures, the draw lists and the
  counters must be the same. Two moments are captured. A monster that stands still
  is drawn from lasting streams that the main thread made; only the frame that
  poses it draws the streams of the skinning worker, so a wrong stream shows there
  and nowhere else. The stages are forced on; with `--shipped` the default limit
  decides, as it does for players, which also draws views whose shadow casters
  were tested and then left to the serial walk. Making the interactions anew takes
  the decals off the world, so `--case decals` leaves that out.
- `--mode jobs` plays the same fixed-step game with `jobs_enable` 0 and 1 and
  compares the draw lists at stopped moments, and captures of the frame that poses
  the monsters. With `--running` the clock is never stopped, so the monsters are
  in mid step; materials then follow the wall clock and are left out of the
  comparison of the lists.
- `--mode verify` runs one process with the clock going and every result checked.
  With `--case wounds` it shoots monsters whose wounds take light. Stock wounds do
  not, and making the interactions anew takes them off, so no other mode sees one
  in a light.
- `--mode horde` runs a client in a Horde game with every result checked.
- `--mode soak` goes through several maps, `vid_restart`s and window sizes.
- `--mode perf` times the front end against another build.
- `--mode pair` switches between two settings on alternate frames of one run and
  reports the difference between neighbouring frames, which survives the noise
  of a busy machine much better than two separate runs do. It prints how far the
  answer moves from one run to the next. The console buffer holds about 1,000
  frames of it (`--frames`).

An AddressSanitizer build also reports any use of slab memory that does not
belong to an allocation of the current frame.

A view's entities are grouped by the address of their model, as Quake 4 did, so
two processes draw surfaces of equal sort in different orders unless
`r_stableViewOrder` is set. Effects draw their random seeds from the wall clock
and never match between processes. The shadow LOD (`r_lod_shadows`) holds a
shadow for a number of frames that depends on how many the process has drawn, its
loading screens included, so a distant monster may cast in one process and not in
the next; `--mode jobs` turns it off.
