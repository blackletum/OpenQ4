# Transparency batching and overdraw capping

Technical reference for `REN-29`. Scheduling and acceptance stay in
`docs/dev/roadmap/modern-rendering.md`.

Both features are off by default and act on BSE particle surfaces only.

| CVar | Default | Meaning |
|---|---|---|
| `r_transparencyBatching` | `0` | sorts particles of all emitters together and merges draws of equal state |
| `r_transparencyOverdrawCap` | `0` | keeps the nearest layers per screen tile and optical stream |
| `r_transparencyMaxLayers` | `8` | layers kept per tile and stream |
| `r_transparencyTileSize` | `64` | tile edge in pixels; the default doubles at 1440p and triples at 4K |
| `r_transparencyMinTileCoverage` | `0.20` | smaller particles are never dropped |
| `r_transparencyOpacityCutoff` | `0.96` | smoke this opaque ends a tile early |
| `r_transparencyCapSkip` | `1` | where the two features run: `1` only in views where the cap repays the CPU time of both, all others are drawn classically; `0` in every view; `2` in none |
| `r_showTransparencyOverdraw` | `0` | `1` draws the tile heat map, `2` prints statistics |

With the defaults, `r_transparencyBatching 1` alone changes nothing: merging
draws never repays its CPU time without the cap (see below). Set
`r_transparencyCapSkip 0` to sort and merge every view. That CVar is not archived,
so a multiplayer game without cheats (`sv_cheats 1`) keeps it at `1`.

`rendererTransparencyStatus [verbose|capture]` prints the last view's numbers.
`capture` writes the next view's primitives to `transparency/quads_<frame>.tbq`
under the save path.

## Files

- `src/renderer/TransparencyBatchCore.h` is the backend-neutral algorithm. It
  knows nothing of the engine and is tested natively.
- `src/renderer/TransparencyBatchSimd.h` holds the four-wide vector types
  (SSE2, NEON and scalar) and the AVX2 runtime check.
- `src/renderer/TransparencyBatch.cpp` reads and rewrites the draw surface list.
  It runs once per view after `R_SortDrawSurfs`, in front of both backends.
- `src/renderer/TransparencyBatchCapture.h` is the capture file format.

## Stages

1. **Gather.** The surfaces are split into quads from their indexes alone.
   Vertices are only read for their positions and opacity.
2. **Project** (`ProjectTransparencyPrims`). Each primitive gets its screen
   outline, depth and tile range. Ranges may run on separate threads.
3. **Estimate** (`EstimateTransparencyCap`). Tile rectangles are added into a
   difference array, whose prefix sum is the layer count of every tile. That
   gives the peak and the expected saving.
4. **Plan** (`PlanTransparencyBatches`). Primitives are radix sorted by depth
   and visited front to back. Every stream keeps one bit per tile for "full" and
   a bit-sliced counter per tile, so a whole row of tiles is updated with a few
   integer operations. A primitive whose tiles are all full is rejected before
   its edges are computed. Then the draw order is made, see the next section.
5. **Emit.** Only survivors are written, straight into frame memory.

Tile coverage, the separating-axis test and corner evaluation have scalar,
four-wide and (for the tile test) AVX2 versions. They perform the same
operations in the same order and use no fused or approximate instructions, so
their output is bit-identical. `openq4-transparency-batch` compares the emitted
streams byte for byte. Keep it that way: a difference would make a demo, a
second eye or a bug report depend on the CPU.

`BatchConfig_t::exactTileStats` counts every layer over every tile. That is only
needed for display and turns the early reject off, so it follows
`r_showTransparencyOverdraw`.

## Draw order

The exact order is back to front over all emitters, by the depth of each
primitive. Smoke blends over what is behind it, so it depends on everything it
overlaps. Additive primitives only depend on smoke, not on each other.

`ScheduleBatches` merges draws without changing that order for any pixel. A
primitive joins an earlier run of its state only when nothing that is drawn after
that run both overlaps it and depends on it. Overlap is tested with the bounds on
a grid of 64 x 36 cells over the view, one 64-bit word per row, for the last
`MERGE_REACH` (16) runs. So a merged picture is the unmerged one, and runs may merge
and split from frame to frame without a visible step.

Smoke lighting (`r_smokeLighting`) needs two more rules, or lit smoke would change
in brightness as draws merge and split:

- It lights a draw as a whole, from the centre and radius of its bounds. So lit
  smoke is drawn with the bounds of its source surface and is not merged with
  other surfaces. They are taken in world space, so an effect that is turned gets a
  somewhat larger radius than in classic drawing.
- It takes a picture of the background before the first lit draw of a view. So
  nothing in front of that draw joins a run behind it (`readsBackground`).

Dense smoke of several materials leaves little to merge in this way. With the cap
that costs next to nothing, because few layers are left. Draws in recorded scenes
at 1280x720:

| Scene | Classic surfaces | Capped, unmerged | Capped, merged | Uncapped, merged |
|---|---|---|---|---|
| effects | 114 | 50 | 15 | 351 |
| hall | 74 | 41 | 15 | 236 |
| combat | 90 | 182 | 63 | 439 |
| distant | 327 | 229 | 57 | 457 |

What still moves in steps is not the merging:

- Two primitives that pass each other in depth change places at once. Where a large
  fire sprite and a large smoke sprite do that near the camera, much of the screen
  changes in one frame, with and without the cap. Classic drawing sorts whole
  emitters, so it has such steps in other frames.
- A primitive at the edge of the cap enters or leaves as a whole.

The change from frame to frame in a moving scene of 18 fires with the camera in the
smoke, as mean of 255 over 47 frames (`--case jumps`), average and largest:

| | Classic | Depth order, uncapped | Depth order, capped |
|---|---|---|---|
| OpenGL | 2.69, 16.2 | 2.45, 12.1 | 3.25, 14.2 |
| Vulkan | 3.15, 11.9 | 2.48, 12.6 | 3.02, 8.8 |

The largest step differs much between runs. In ten runs it was up to 47.6 with the cap,
where the classic picture changed by 1.5 in that frame, and up to 19.4 in classic drawing.

The depth order also looks different from classic drawing: smoke in front hides fire
that the classic order drew over it. In this scene that can be a whole fire.

## Which views are worth it

`r_transparencyCapSkip 1` compares the expected fill saving, priced per pixel by
GPU class (`GpuNanosecondsPerPixel`), with the expected CPU cost
(`EstimateCapCostNs`). Both prices were measured in running games. They only
decide whether a view is worked on, never what is drawn.

- Work starts when the saving is 1.5 times the cost, and stops after 60 frames in
  a row below 0.75 times.
- All other views take the classic path and are exactly the picture without the
  features, so they keep the sort pops of classic drawing too. They are only
  estimated every 8th frame. All frames counted, that raised the CPU time by 2 to 4%
  in two such scenes at 1280x720 on a laptop with an RTX 4060, which is close to the
  noise of the measurement.
- Merging has no share in the decision. A draw costs about 0.15 us in the Vulkan
  back end, and reading, sorting and writing a primitive about as much. The table
  above also shows that an uncapped view does not even get fewer draws. Merging
  without the cap raised the CPU time by 11% in the effects scene, 31% in combat and
  47% in the distant one, and the GPU time by 8 to 12%.

The two pictures differ, so a view that is on screen never changes from one to
the other at once. A fade takes `CAP_FADE_STEPS` (128) frames. What the cap keeps
is the same in every one of them, the last frame is the ordinary capped picture,
and capping stops the same way in reverse. The strength scales vertex alpha or
colour, whichever the material's blend needs. A stage that ignores vertex colour
cannot fade: its primitives leave when their strength passes one half.

The fade also has to lead from the classic draw order to the depth order
(`ScheduleInOrder`). What the cap keeps is drawn first, stronger from frame to
frame, and the whole classic picture follows, weaker by the same share. Nothing
moves to another place in the order, so every primitive changes evenly.
Translucent surfaces that are not batched stay where they are.
`PrimitiveSet_t::breaks` and `BatchRun_t::breaksBefore` tell where that is. A
frame of a fade fills as much as the uncapped picture and what the cap keeps
together, and only merges neighbours in the draw order.

Fire leaves ahead of the smoke. The classic order may hide a fire behind smoke
that is farther away, and dense fire has many layers that the cap drops. If the
smoke went first, the full fire would flash up in between.

A view with no earlier frame, for example after a map load, starts capped.

The second eye and the subviews of a frame follow its first main view. So the
decision also moves in steps while that view has no particles or nothing to drop:
a mirror may still show some.

## Checks

- `openq4-transparency-batch` (Meson test) covers the algorithm, vector parity,
  a direct model of the cap, the estimate, the fade and threaded use. For the draw
  order it checks every pair of overlapping primitives, and draws a moving scene
  frame by frame with and without merging: any difference would come and go as
  runs merge and split.
- `openq4-transparency-batch-benchmark [--iterations N] [capture.tbq ...]` times
  every stage and vector level on synthetic sets and on captures.
- `tools/tests/renderer_transparency_batch.py` runs the live checks. See its
  `--help` for the cases. `off` and `parity` compare whole captures with those of
  another build, `jumps` stops a moving scene in every frame to compare merged
  with unmerged draws, `skip` compares views that are left alone with the features
  off, and `fade` compares every frame of a fade with the frame-to-frame change of
  the same scene in motion and with both ends of the fade, and checks that a mirror
  fades too when the main view stops capping. A run without active Vulkan
  validation or OpenGL debug output fails.

A quad twisted into a bow tie can lie outside its own edges in every tile.
Capping then treats it as off screen, so such a quad disappears while capping
runs.
