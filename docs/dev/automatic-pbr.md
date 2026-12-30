# Automatic PBR materials and sidecar maps (REN-28)

Stock Quake 4 materials lit as PBR from a rule table and from `_orm`, `_rmao`
and `_ao` maps found beside their diffuse map, on OpenGL and Vulkan. Default
off (`r_pbrInferFromLegacyMaterials 0`, `r_pbrSidecarMaps 0`), with exact
rollback. The player and author guide is
[PBR materials: automatic PBR](../user/pbr-materials.md#automatic-pbr-for-stock-materials);
the plan entry is REN-28 in the [roadmap](roadmap.md#modern-rendering-engine).

## Where things are

| File | Holds |
| --- | --- |
| `src/renderer/AutoPBRCore.h` | Everything decidable without the engine: eligibility, rule matching and resolution, the rule parser with its bounds, sidecar names, the decision and its signature. Shared by both backends and the native test. |
| `src/renderer/AutoPBRDefaults.h` | The built-in rule table, in the text format of the rules file |
| `src/renderer/AutoPBRShading.h` | The two extra shading terms, one text for C++, OpenGL GLSL and the Vulkan shaders |
| `src/renderer/AutoPBR.cpp` | CVar state, the rules file, the sidecar cache, the refresh at frame start, `pbrAuto` |
| `idMaterial::ResolveAutoPBR` | Fills `pbrInfo` of an eligible material at the end of its parse |

## Contract

**Off is the unmodified renderer.** With both switches off nothing is probed,
no image is loaded, the OpenGL programs are compiled without the automatic
branches (`OPENQ4_PBR_AUTO` is not defined) and the Vulkan shaders never see
flag 8192. A live switch back parses the affected materials again, so their
classic stages and images are the ones a fresh start has.

**Authored PBR wins.** A material whose text has a `pbr` block is declined
before any rule is read. `idMaterial::HasPBR()` answers for either kind of
block; `HasAuthoredPBR()` only for declared ones. Code that owns a native
per-light PBR draw asks the first. Code that describes a material to something
else (the material resource table, scene packets, the modern OpenGL corridor,
ray tracing, HDR admission, the packed MD5R choice, the split SSAO capture) asks
the second and keeps the classic description, because those consumers work from
the declared inputs and would otherwise change what they admit when a switch
moves.

**Eligibility comes from the parsed stages**, never from the name. A material
takes part when it is opaque or a plain cutout, sorts as opaque, and has exactly
one bump and one diffuse stage and at most one specular stage, all
unconditional, with explicit untransformed texture coordinates, no vertex
colour and real images. Everything else is declined with a reason that
`pbrAuto show` and `pbrAuto status` print: custom programs, GUIs, skies,
translucency, scene captures, deforms, decals, cinematics and render maps,
opaque ambient (fullbright) stages, layered blends, texgens. Additive glow
stages stay and draw as before. Most Strogg are among the declined: the guide
`corpseBurnEffect` adds an opaque ambient stage to their materials, which counts
although it draws only once they are dead. Eligibility is recorded even while
the feature is off, so switching it on does not parse every material again.

A forced solid model colour and a cel-shaded surface keep their classic look per
surface (`R_PBRNative_AutomaticSurfaceAllowed`), since those are chosen per
entity and not per material.

**Rules** are tried layer by layer: live ones, the file
`materials/autopbr.rules`, the built-in table. The first match decides whether
the material takes part and later matches fill only the values it left open. The
parser takes at most 64 KiB, 512 rules, 16 patterns of 127 characters per
selector kind and 128 live rules, rejects a value outside 0 to 1, a repeated
key, an unknown word and a non-text byte, and refuses a file as a whole. The
size is checked before the file is read. After `pbrAuto reload` the rules in
force stay; a start, a level load or a change of the lock state keeps nothing
from before, which may have come from a search path that is no longer allowed.
Matching is linear in pattern length times name length.

**Sidecars.** The stem is the diffuse image's name without extension and `_d`;
an image program (`addnormals( ... )`) and an intrinsic image have none. Whether
a file exists is asked of the image loader itself, so `dds/` replacements,
every image format and the file system's own rules count as they do when the
image loads. The answer is kept per stem, found or not. It is forgotten at the
start of a level load, by `reloadImages`, `pbrAuto reload`, a change of the
file system's lock state, when `r_pbrSidecarMaps` is switched on, and for one
material by `reloadDecls` and `reloadSurface`. A level load purges every
declaration to its default definition, so a material first used during play
parses then; `idMaterial::parsedOwnText` tells that from a reload, which also
drops the world's interactions. `_orm` is used as it is, `_rmao` through the image program
`packRMAO`, and `_ao` alone or with one of them through `packAO`, so the shaders
only ever see the ORM layout. A program longer than an image name (255
characters) is refused with a warning, because the image manager answers one
with a fatal error. Beyond that a sidecar is an ordinary image: any size loads,
and a damaged TGA raises the loader's error, which names the file and ends the
level.

**Lock.** Materials may be parsed off the main thread, so the rules and the
cache have a mutex. Nothing under it reads a file or prints: during a level load
either can redraw the loading screen, and that frame runs `R_CheckAutoPBR` and
parses materials on the same thread.

**Pure servers.** The lookup goes through the file system, which on a pure
server answers only from packs on the server's list, for sidecars and the rules
file alike. Entering or leaving that state (`locked` in the status line: the
pure list has a pak on it, or `fs_restrict` is set) drops the cache, so an
answer from one state never serves the other. A listen server settles its list
only after its own level has loaded (`idAsyncServer::ExecuteMapChange`), so its
materials are parsed while any file still counts. At the next frame start the
lock drops the loose rules and maps, and `R_AutoPBR_RereadMaps` compares the
source stamps of the maps that remain and reads those again for which a loose
file stood in. The others are not loaded a second time.
A pak whose maps the host used is on its list like any other pak it read from,
so the players who join need it too. The two switches
are the player's own display setting and are not restricted by the server: they
change shading, not visibility.

**Refresh.** `R_CheckAutoPBR` runs at the start of a frame beside the material
quality check, when no draw surface refers to a material stage. It compares each
parsed material's stored decision signature with a new decision and parses only
the ones that differ, through the same in-place path as a change of
`image_ignoreHighQuality` (`R_ReparseMaterials`). World interactions are freed
when a material changed, since they hold light triangles chosen for it. The
level-load cache key contains the switches only while they are on
([loading cache](loading-cache-modernization.md)).

## Shading

An automatic material goes through the native PBR kernel (`PBRMath.h`) with
these differences:

- Its albedo is the stock diffuse image as stored. It is uploaded without an
  sRGB format, so the shader decodes it.
- Its normal map is the stock bump map, in Quake 4's own channel layout.
- `reflect` scales the environment and ambient-light specular terms, and adds
  `AutoPBRSurroundings` to every direct light. Stock maps have no probes and
  their lights do not bounce, so a conductor would show a highlight on black.
  The irradiance `E` that reaches the surface is read as a uniform environment
  of radiance `E / pi`, which the metal reflects through the usual
  split-sum approximation and specular occlusion. The term never exceeds what
  a uniform environment of that radiance gives, so it adds no energy beyond it.
  With a baked light grid the same term reads the grid, and the larger of it and
  the probe reflection is used, never both.
- With an `_ao` map, `AutoPBRMicroShadow` multiplies direct light by
  `saturate( N.L + 2 ao^2 - 1 )`: the occlusion is read as a cone of visible
  directions, so skimming light leaves the crevices first. It is exactly 1 for
  an unoccluded texel. The occlusion channel of `_orm` and `_rmao` acts on
  indirect light only, like that of an authored material.
- Screen-space ambient occlusion keeps its classic composite over the finished
  surface, because the surface stands in for a stock one and stock surfaces
  lose direct light to it as well.

The built-in table is a set of estimates, not measurements. Most of the game's
metal is painted, scuffed or grimy and its diffuse maps already carry that, so
metalness stays partial except for bare parts: the painted share keeps its
diffuse light.

Rooms become somewhat brighter. The kernel works in linear light, where a wall
that light skims keeps more of it than Quake 4's own product of display values
does. The mean of the qualified views moves by between -3% and +59%, most where
a baked light grid covers large walls; no lit surface turns black and the share
of clipped pixels stays within 0.12 points.

## Frame time

Whole frames at 1920x1080 on a GeForce RTX 4060 Laptop GPU with the `enhanced`
preset, uncapped and with the game clock running, 29 December 2026 (milliseconds,
off to on, from the `timing` case):

| View | OpenGL mean | OpenGL p99 | Vulkan mean | Vulkan p99 |
| --- | --- | --- | --- | --- |
| `game/hangar1` | 2.14 to 2.70 (+26%) | 3.36 to 3.69 | 1.56 to 1.96 (+25%) | 2.10 to 3.13 |
| `game/waste` | 3.19 to 5.58 (+75%) | 4.50 to 6.99 | 2.26 to 4.04 (+79%) | 3.09 to 6.25 |
| `mp/q4dm1`, listen server | 2.51 to 5.35 (+113%) | 4.03 to 7.40 | 2.00 to 3.44 (+72%) | 2.54 to 5.26 |

With `r_pbrSidecarMaps`, looking for the maps of the 169 to 270 diffuse maps of
these levels takes 239 to 386 ms, once per level.

## Where it does not apply

| Path | What happens |
| --- | --- |
| OpenGL ES, OpenGL without GLSL 1.30 (macOS OpenGL 2.1) | No native PBR owner exists. The switches are refused by name, once, and `gfxInfo` repeats the reason; no material changes. |
| Vulkan clustered lighting (`r_vkClusteredForwardPlus`) | The clustered shader has no automatic branch. Automatic surfaces go to the per-light pass, as two-layer blends do. |
| Modern OpenGL path (`r_rendererModernVisible`) | Leaves a view with an automatic surface to ARB2, whose PBR owners draw it. `gfxInfo` names the material, for the corridor in `decline=automatic-pbr:<material>` and for the forward pass in `Modern material proof:` |
| Shared classic domains | Off while either switch is on, so the native owners draw the surfaces |
| Ray-traced reflections, global illumination and path tracing | See the classic material description |

## Diagnostics

`gfxInfo` and `pbrAuto status` print one line with the switches, whether the
feature is in effect, how many parsed materials are classified, packed or
AO-only, the size of each rule layer and the lock state. `pbrAuto status` adds
the lookup cost and the number of materials per decline reason, and `pbrAuto
show` explains one material.

## Tests

- `tools/tests/native/AutoPBRCoreTest.cpp` (Meson test `openq4-auto-pbr-core`):
  eligibility, resolution order, names, parser bounds and 40,000 mutated rule
  files, the built-in table, the shading terms' limits.
- `tools/tests/renderer_auto_pbr.py`: the live qualification on both backends.
  Its cases are `off`, `scenes`, `modern`, `sidecars`, `reload`, `rules`,
  `views`, `live`, `pure` and `host`, and on request `timing`.
  `off` compares bytes with an unmodified build (`--baseline-binary`) with
  effects switched off, since they are rate-limited by the wall clock and one
  build does not draw them alike twice. A few views still have a thin edge that
  falls either way; there both builds run again until they share a picture.
