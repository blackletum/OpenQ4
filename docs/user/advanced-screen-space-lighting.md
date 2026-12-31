# Advanced screen-space lighting

> This guide matches openQ4 0.16.0. Labels such as **New in 0.16.0** show when something arrived; anything marked **After 0.16.0** is only in development builds for now. See [release status](release-status.md) for what each download includes.

openQ4 has three modern lighting effects you can use on OpenGL and Vulkan:

- **Volumetric lighting:** lamps, spotlights and sunlight light up a thin haze in the air, and their beams stop where something casts a shadow. **New in 0.15.0**: 0.14.1 had a plain haze in its place. **After 0.16.0**: moves to **Settings → Display → Effects** and is set by the **Enhanced** (Low), **Quality** (Medium), **Ultra** (High) and **Maximum** (Ultra) performance presets.
- **Screen-space reflections (SSR):** experimental — surfaces reflect what is on screen.
- **Screen-space global illumination (SSGI):** experimental — a little light bounces off nearby surfaces.

In 0.16.0 all three are off by default, with check boxes on **Settings → Display → Experimental** that no preset touches (in 0.15.0, console settings only). **After 0.16.0**, **Volumetric Lighting** is a preset-backed quality choice (**Off**, **Low**, **Medium**, **High**, **Ultra**) on **Settings → Display → Effects** applied with **Apply Changes**, while **Screen-Space Reflections** and **Screen-Space Bounce Light** stay on the **Experimental** tab. They don't change the installed Quake 4 files. Reflections and bounced light work only from what is already on screen (hence "screen-space"), so they add to the original lighting rather than replace it. The HUD, menus and console are unaffected, and screenshots include the effects.

## Turn them on

In 0.16.0, tick all three on **Settings → Display → Experimental**; they take effect at once. **After 0.16.0**, choose a **Volumetric Lighting** level on **Settings → Display → Effects** (or pick the **Enhanced**, **Quality**, **Ultra** or **Maximum** performance preset) and press **Apply Changes**; the other two keep their check boxes. You can also enter any of these in the console:

```text
set r_rendererFroxelVolumetrics 1
set r_rendererSSR 1
set r_rendererSSGI 1
```

They also need `r_rendererModernQuality 1`, which is the default. Setting `r_rendererModernQuality 0` switches all three off at once, together with openQ4's other experimental lighting features such as [PBR materials](pbr-materials.md) and reflection probes, even if their own settings are still on.

When reflections or bounced light are on, they do their own upscaling, so every [resolution scale mode](display-settings.md#resolution-scale) looks like the smooth one. They are applied before [temporal AA](temporal-presentation.md). Volumetric lighting is drawn into the scene itself, before glass, smoke, fire and other see-through effects, so those stay in front of the haze; it doesn't change how resolution scaling looks.

## Volumetric lighting

**New in 0.15.0.** Each light in view shines through the haze with its own colour, shape and fall-off, so a spotlight draws a cone, a caged lamp throws its pattern into the air and the sun lights the whole sky. Where the light uses a shadow map, its beams are blocked by whatever blocks its light on the walls: a pillar leaves a dark shaft behind it, and a fan or a swinging lamp moves its shafts as it moves.

Shadow maps are on for spotlights and sunlight in **Enhanced** (with **Low** volumetric lighting **after 0.16.0**), and on every light in **Quality** (**Medium**), **Ultra** (**High**) and **Maximum** (**Ultra**). Without shadow maps, every light uses Quake 4's original stencil shadows, which can't block a beam. By default such lights add no glow to the haze at all, so no beam ever shines through a wall; `r_volumetricStencilLights 1` lets them glow anyway, through their shadows. Lights that cast no shadows, such as fire and muzzle flashes, always glow.

Quake 4's own fog and blend lights keep their original look. The haze also dims distant surfaces slightly, as real haze does.

**Fog that catches the light (new in 0.16.0).** Most Quake 4 levels have patches of fog: mist over a floor, a hazy shaft, a smoky room. Volumetric lighting now treats each of them as thicker air. A lamp that shines into fog glows in it and throws its shafts through it, shadows included, tinted by the fog's own colour, and fog between you and the light dims the glow as it would the lamp itself. The fog itself is drawn as before, so a level's fog looks the same wherever no light reaches it. Black fog, which levels use to hide the distance, stays black. `r_volumetricFogVolumes 0` turns this off.

**No more washed-out rooms (new in 0.16.0).** In 0.15.0 a large or bright light could fill a whole room with milky haze. Each light's haze now levels off smoothly instead of adding up without end, and fill lights, the shadowless lights level designers use to fake bounced light, add only a faint lift. Beams and shafts keep their strength; the grey wash is gone.

## Finer reflections and corner shading

**After 0.16.0.** Screen-space reflections draw as whole reflections instead of rows of thin lines, and more of the picture reflects. For a softer look, set `r_screenReflectionIntensity 0.2`.

`r_surfaceBuffer 1` also lets reflections and ambient occlusion see each surface's bumps and material: shiny floors reflect, matte ones stay matte, and corners and cracks shade more finely. It works with `r_rendererSSR 1`, and with GTAO ambient occlusion (`r_ssao 1` and `r_ssaoMethod 2`). It is off by default and costs graphics time. [The surface buffer](../dev/surface-buffer.md) covers its finer settings.

## The room in its windows

**After 0.16.0.** Quake 4's glass reflects a stock picture that has little to do with the room around it. openQ4 can show the real room instead, and this doesn't need screen-space reflections:

1. Load a map in single player, for example with `devmap game/storage1`, and enter `bakeRoomCubes` in the console. The game takes six pictures of every room and keeps them in your save folder. One large level took a few seconds and 7 MB.
2. Set `r_glassRoomCubes 2`.

Bake each map once. The setting is saved, and maps you haven't baked look as before. A window always shows the room you are standing in, also when it belongs to the next one. The pictures don't move, and you are not in them. In some rooms they were taken close to a wall or a bright light, which can put a grey patch or a glare on the glass; set `r_glassRoomCubes 0` if that bothers you.

## Settings

| Setting | Default | What it does |
|---|---:|---|
| `r_rendererFroxelVolumetrics` | `0` | `1` turns on volumetric lighting. |
| `r_froxelVolumetricDensity` | `0.00006` | How thick the haze is (`0.00001` to `0.01`). |
| `r_froxelVolumetricMaxDistance` | `2048` | How far into the scene the haze reaches, in game units (`64` to `8192`). |
| `r_froxelVolumetricSlices` | `12` | Steps taken through the haze for each light (`4` to `16`). More is smoother and slower. |
| `r_volumetricIntensity` | `24` | How brightly the haze glows for its thickness (`0` to `64`). **New in 0.15.0.** |
| `r_volumetricSunIntensity` | `0.24` | Extra scale for sunlight and other far-away lights, whose beams cross the whole view rather than one room (`0` to `4`). **New in 0.15.0.** |
| `r_volumetricAnisotropy` | `0.52` | How much the glow gathers around a light as you look towards it (`0` even, up to `0.9`). **New in 0.15.0.** |
| `r_volumetricResolution` | `2` | `2` draws the haze at half resolution and smooths it up, `1` at full resolution (slower). **New in 0.15.0.** |
| `r_volumetricStencilLights` | `0` | `1` lets lights with stencil shadows glow, unblocked. **New in 0.15.0.** |
| `r_volumetricMaxLights` | `32` | Most lights that glow at once (`0` no limit). **New in 0.15.0.** |
| `r_volumetricSubviews` | `1` | `0` leaves mirrors and security cameras without the haze. **New in 0.15.0.** |
| `r_volumetricLightLimit` | `0.25` | The brightest one light's haze can get, as a share of the light's own colour (`0` to `8`; `0` removes the limit, as in 0.15.0). New in 0.16.0. |
| `r_volumetricFillLimit` | `0.02` | The same limit for lights that cast no shadows, which only lift the whole room (`0` to `8`; `0` removes it). New in 0.16.0. |
| `r_volumetricTotalLimit` | `0.35` | Soft ceiling on total combined haze per pixel across all lights (`0` to `8`; `0` removes it). New in 0.16.0. |
| `r_volumetricFogVolumes` | `1` | `0` stops the level's fog patches from catching the light. New in 0.16.0. |
| `r_volumetricFogIntensity` | `1` | How strongly fog patches glow in the light (`0` to `8`). New in 0.16.0. |
| `r_rendererSSR` | `0` | `1` turns on screen-space reflections. |
| `r_screenReflectionIntensity` | `0.35` | Strongest reflection (`0` to `1`). |
| `r_screenReflectionMaxDistance` | `512` | How far a reflection may reach, in game units (`32` to `2048`). |
| `r_screenReflectionSteps` | `10` | Search steps per reflection (`4` to `16`). More is more accurate and slower. |
| `r_glassRoomCubes` | `0` | Glass shows the room you are in on maps you have [baked](#the-room-in-its-windows). `1` turns it on, `2` also lines the picture up with the room's walls. |
| `r_rendererSSGI` | `0` | `1` turns on screen-space global illumination. |
| `r_screenGIIntensity` | `0.25` | Strongest bounced light (`0` to `1`). |

Values outside each range are clamped to it. Changing any of these settings resets temporal AA's history, so old lighting doesn't blend into the new result.

`rendererVolumetricStatus` (also part of `gfxInfo`) reports whether volumetric lighting is requested and actually drawn on your renderer, how many lights glowed with a shadow map, without one, or not at all and why, and in how many views it drew (mirrors and camera screens are counted as `subviews`). **New in 0.15.0.** From 0.16.0 it also reports how many fog patches caught the light (`fogVolumes`, with black ones under `fogVolumesDark`) and how many lights were held to the fill limit (`fillLights`).

## Limitations

These are approximations, not replacements for the level designers' lighting:

- **Volumetric lighting** fills the air evenly apart from the level's own fog patches: smoke and steam effects don't catch the light. It doesn't run on Apple's OpenGL 2.1 driver, on OpenGL ES (Android and Quest) or with Quake 4's lab-only linear HDR scene; there the scene is drawn without it.
- **Reflections** can only show what is on screen and not hidden behind something else. Without the [surface buffer](#finer-reflections-and-corner-shading) they don't know how glossy a surface is, and where a reflection finds nothing, the surface keeps its normal colour.
- **Bounced light** samples eight nearby points, so it only lightens and tints close surroundings; it isn't a full light simulation.

If the renderer can't run an effect, for example because a shader failed to load, the scene is drawn normally without it.

## Performance and troubleshooting

Each effect adds work to every frame. The reflection search steps and volumetric lighting have the biggest effect on speed. Volumetric lighting costs more for each light in view, so busy rooms cost the most; lower `r_froxelVolumetricSlices` or `r_volumetricMaxLights` if it is slow. Try the effects one at a time first, especially at high resolutions.

If an effect doesn't appear:

1. Check that `r_rendererModernQuality` and the effect's own setting are both `1`.
2. Run `gfxInfo` (or `rendererVolumetricStatus`), and look in `openq4.log` for shader or render errors.
3. Try the default values at full resolution (Resolution Scale 100%).
4. Set `r_rendererModernQuality 0` to compare with the normal picture.
