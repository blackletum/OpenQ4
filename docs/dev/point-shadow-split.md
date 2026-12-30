# Two-cube point shadows and per-face cube refreshes (REN-20, REN-21)

Two opt-in refinements of the resident point-shadow cube on OpenGL and Vulkan.
The policy and maths are in `src/renderer/PointShadowSplitCore.h`, covered by
`openq4-point-shadow-split-core-test`.

| CVar | Default | Meaning |
|---|---|---|
| `r_shadowMapPointSplit` | `0` | A light with live casters over a resident cube draws them into a cube of their own. Receivers keep the nearer of the two depths, and the resident cube is neither copied nor written. Needs `r_shadowMapPointCompose 1` (default). |
| `r_shadowMapPointSplitTier` | `0` | Makes the movers cube 0, 1 or 2 power-of-two tiers smaller than the static one, not below 128. |
| `r_shadowMapPointFaceCache` | `0` | When static casters change, draws again only the cube faces whose set of casters changed. |

None is archived. With all three at their defaults nothing below runs.

## The split

A point light whose static casters are cached keeps them in a resident cube.
Without the split, each view with a live caster copies all six faces of that
cube to a scratch cube and draws the live casters over the copy. With it:

1. the resident cube stays in its sampled layout and is bound as it is;
2. the live casters alone are drawn into a cleared scratch cube;
3. receivers look both cubes up.

At the same size the two lookups are combined per filter tap, which gives the
composed cube's result: a tap is lit when both depths pass. A smaller movers
cube has its own kernel, so its filtered visibility multiplies the static
cube's. Its kernel spans the same number of texels as the static one (so twice
or four times the angle), and its receiver depth bias is the one the light's
settings give a cube of that size. The distance fade is applied once.

Up to four cones from the light bound the directions the live casters can
cover, each around the corners of one or more casters' world boxes. Casters
whose cones nearly coincide share one; past four, the two whose merge adds the
fewest directions are joined. A receiver outside every cone, widened by the
filter's reach, runs the filter on the static cube alone and never reads the
movers cube. A box around or beside the light, or one without usable bounds,
covers every direction.

On OpenGL the split receiver is a program with one filter kernel in it, chosen
by `PointShadowSplit_FilterKernel` as the ordinary receiver's uniforms choose
it, and compiled again when a filter setting changes the choice. With every
kernel inlined for each cube, the NVIDIA compiler gave up inlining and the
receiver cost twice as much.

Local and global ownership is kept by construction: each receiver pass has its
own resident cube and draws only its own live chains into its movers cube, so a
`noSelfShadow` caster stays out of its own receivers.

### What reads a point light's cube

| Consumer | With the split |
|---|---|
| Classic and PBR receivers, point filter modes 0 (grid), 1 (Poisson) and 2 (Vogel) | read both cubes |
| Volumetric lighting march (REN-09), both backends | reads both cubes |
| Projected-light PCSS-lite | not a point filter; unaffected |
| Adaptive resolution (REN-18) | chooses the static size; the movers size follows it |
| Layered and per-face submission | either draws the movers cube |
| Debug modes and the shadow overlay | copy, reported as `debugView` |
| Receivers without hardware depth compare (packed colour depth) | copy, `noDepthCompare` |
| Translucent moments | copy, `translucent` |
| Vulkan clustered Forward+ (`r_vkClusteredForwardPlus`) | copy, `clustered` |
| Vulkan shared interaction domain | copy, `sharedDomain` |
| OpenGL shared interaction domain and modern receiver pool | render cubes of their own with every caster; no resident cube is involved |
| Contact shadows | trace scene depth, no cube |
| Ray-traced shadows and hybrids | trace geometry, no cube |
| A split program, pipeline, cube or descriptor that cannot be had | copy, `program` or `resources` |

Every fallback is the existing copy-and-compose path, so the light keeps all
its casters. Emissive fill lights cast no shadow and never reach the choice.

## Per-face refreshes

A resident cube remembers, for each face, the static casters that can reach it.
A caster reaches a face unless it is outside that face's view volume, by the
same test both backends use to leave a caster out of a face's draws, so the key
and the pixels cannot disagree. Faces are exact 90 degree views without a
border: a filter that crosses a seam reads the neighbouring face, which has its
own key. The key is an order-independent sum of caster hashes with a count, so
a caster that crosses faces, leaves one or is removed changes exactly the faces
it reached and the faces it reaches now. A caster whose material deforms it
counts for every face, as its drawn bounds are not the ones the key is built
from.

The front end records the keys, and only while the option is on. A back end on
its own thread (`r_vkRenderThread`) can see the option change after that, so a
light also counts the casters its keys hold: keys that miss any static caster
are neither stored with a cube nor compared with one, and all six faces are
drawn.

When the light's cube misses because its casters changed, the cube it already
has is taken over and only the changed faces are cleared and drawn. Anything
else that identifies the cube (the light's origin, radius, projection or
materials, the size, the format, the pass ownership) leaves no face usable and
draws all six. A refresh that fails part-way invalidates the cube.

A partial refresh is drawn face by face, since a layered attachment clears
every layer. On Vulkan the barriers name the changed layers alone: a kept face
is neither cleared, drawn nor moved to another layout.

Lights with translucent casters are not cached, so moments never reach a
partial refresh.

## Statistics

With `r_shadowMapReport 1` or higher and either option on, one line a report:

```
SM point cubes: split=1 tier=0 faceCache=1 splitPasses=2 moverFaces=12 staticCopies=0 declined=none faceRefreshes=1 facesRendered=2 facesKept=4
Vulkan shadow point cubes: ...the same fields...
```

`declined` lists `reason:passes` for lights that took the copy.

## Cost

GPU frame time, median of 270 frames, option off, on and off again in one
session. RTX 4060 Laptop, Windows, 1280x720, eight lamps over a crate and a
mover each, 29 December 2026. "Together" is lamps that overlap, so most
receivers read both cubes; "apart" is lamps that reach their own mover alone.
Medium and ultra are the cubes and filters of those shadow presets (512 with
nine taps, 1024 with thirteen).

| Scene | OpenGL off / on / off | Vulkan off / on / off |
|---|---|---|
| Together, medium | 4.79 / 4.10 / 4.83 ms | 2.86 / 2.62 / 2.86 ms |
| Together, ultra | 7.26 / 6.55 / 7.39 ms | 7.45 / 6.52 / 7.45 ms |
| Apart, medium | 3.89 / 3.75 / 4.23 ms | 2.30 / 2.08 / 2.16 ms |
| Apart, ultra | 6.53 / 4.83 / 6.69 ms | 4.50 / 3.60 / 4.50 ms |

The saving is the copy, six faces read and written a pass; the receivers pay a
part of it back. Medium cubes with the lamps apart show none beyond the
difference between the two runs without it, on either renderer. A smaller movers cube
(`r_shadowMapPointSplitTier`) saved memory but no further time here. A
hand-set filter of five taps, which no preset gives point lights, cost OpenGL
more than the copy where most receivers read both cubes (seen on a busy
machine only).

Per-face refreshes, eight lamps whose cubes change at once: on Vulkan the
frame that refreshes them costs 0.23 ms more than its neighbours with all six
faces and 0.15 ms with the changed ones. On OpenGL the same frame varies too
much for a verdict: 0.71 and 1.56 ms in two runs with six faces, 0.87 ms with
the changed ones.

## Platforms

OpenGL ES and the Apple OpenGL 2.1 corridor have no point-cube cache with
hardware compare to split and keep their present behavior. The Vulkan variants
use the existing shadow descriptor set layout; bindings 3 and 4, otherwise the
translucent moments, name the movers cube.

## Harnesses

| Harness | Covers |
|---|---|
| `tools/tests/native/PointShadowSplitCoreTest.cpp` | Movers size and bias, the cones against sampled points of every box in many orders, face keys under added, moved, reordered and removed casters. |
| `tools/tests/renderer_point_shadow_split.py` | Doors, a character, a projectile and a `noSelfShadow` crate through one lamp, split against fresh renders, with classic and native PBR receivers, and with automatic PBR switched on live; every filter kernel, volumetrics and each named fallback; that the split moves the two backends no further apart; per-face refreshes against six-face renders; resize, `vid_restart`, a map change and back, and the Vulkan render threads, with every option switched each frame while casters come and go; defaults against another runtime; GPU cost with the shadow presets' cubes and filters. |
| `tools/tests/renderer_shadow_motion_qualification.py --cases split` | The outdoor motion tour with both options on: warm frames against fresh ones at every pose. |

```text
python tools/tests/renderer_point_shadow_split.py --case split faces combined lifetime
python tools/tests/renderer_point_shadow_split.py --case baseline --baseline <other>/openQ4-client_x64.exe
python tools/tests/renderer_point_shadow_split.py --case timing
python tools/tests/renderer_shadow_motion_qualification.py --cases split --hidden
```
