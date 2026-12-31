#!/usr/bin/env python3
"""Qualify photometric light profiles (REN-30) in rooms whose lighting is known.

  --prepare              write the laboratory below --work and dmap it
  --mode NAME [...]      capture every room of a mode, in one client per mode
  --compare NAME [...]   compare the captures of two modes, NAME being a pair
                         of COMPARISONS
  --stock API [...]      with --baseline: views of stock maps must be the same
                         to the byte as those of a runtime without profiles
  --report               summarise every result below --work

A room is a plain white box with one or more lights and a block that casts a
shadow. What each pixel of a wall must show follows from the profile's file,
the light's volume and the angle of incidence, so every capture is checked
against a prediction made from the file by light_profile_reference.py, which
shares no code with the engine. One brightness factor per room is fitted; the
shape, the orientation, the edge of the light and the shadow are not.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import time
import zipfile
from dataclasses import dataclass, field
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "validation"))
sys.path.insert(0, str(ROOT / "tools" / "tests"))
import generate_pbr_fixture as fixture  # noqa: E402
import generate_pbr_validation_map as pbr_lab  # noqa: E402
import light_profile_reference as reference  # noqa: E402
import renderer_pbr_laboratory as runner  # noqa: E402

MAP = "maps/tools/openq4_light_profile_lab"
PREFIX = "textures/openq4/light_profile_lab"
MATERIALS = "materials/openq4_light_profile_lab.mtr"
LIGHTS = "lights/openq4/light_profile_lab"
IES = "lights/openq4/ies"
PACK = "light-profile-lab.pk4"
# A second map, with more different lights than there are image slots.
CROWD = "maps/tools/openq4_light_profile_crowd"
SLOTS, TABLE_VALUES = 64, 2 * 1024 * 1024
WIDTH, HEIGHT = 1280, 800
FOCAL = HEIGHT * 2.0 / 3.0  # g_fov 90 across a 4:3 screen

# A room spans x -HALF..HALF about its centre, y 0..DEEP and z 0..TALL.
HALF, DEEP, TALL, SPACING = 248, 512, 384, 544
CAMERA = (0.0, 64.0, 192.0)


@dataclass(frozen=True)
class Lamp:
    """One light: a point light with radii, or a projected one with its frame."""
    kind: str
    material: str
    origin: tuple
    profile: str = ""  # the file its image is made of; "" for a plain white light
    rotate: float = 0.0
    intensity: float = 1.0
    candela: float = 0.0
    radii: tuple = (240, 240, 240)
    target: tuple = (0, 240, 0)
    right: tuple = (200, 0, 0)
    up: tuple = (0, 0, 200)
    color: float = 0.9
    # The light's own X, Y and Z axes in the room.
    axes: tuple = ((1, 0, 0), (0, 1, 0), (0, 0, 1))


@dataclass(frozen=True)
class Room:
    name: str
    lamps: tuple
    block: tuple = ((60, 440, 100), (84, 456, 130))  # the shadow caster
    surface: str = "white"
    mirror: bool = False
    turned: bool = False  # the far wall is an entity's model, turned half around


POINT = (0, 416, 192)
SPOT = (0, 312, 192)


def axes(pitch: float, yaw: float, roll: float) -> tuple:
    """X, Y and Z turned by roll about X, then pitch about Y, then yaw about Z."""
    (sp, cp), (sy, cy), (sr, cr) = ((math.sin(math.radians(a)), math.cos(math.radians(a))) for a in (pitch, yaw, roll))
    return ((cy * cp, sy * cp, -sp), (cy * sp * sr - sy * cr, sy * sp * sr + cy * cr, cp * sr),
            (cy * sp * cr + sy * sr, sy * sp * cr - cy * sr, cp * cr))


ROOMS = (
    Room("point-symmetric", (Lamp("point", "symmetric", POINT, "symmetric"),)),
    Room("point-quadrant", (Lamp("point", "quadrant", POINT, "quadrant", radii=(250, 180, 220)),)),
    Room("point-bilateral", (Lamp("point", "bilateral", POINT, "bilateral"),)),
    Room("point-asymmetric", (Lamp("point", "asymmetric_turned", POINT, "asymmetric", rotate=70.0),)),
    Room("spot-symmetric", (Lamp("spot", "symmetric", SPOT, "symmetric"),)),
    Room("spot-quadrant", (Lamp("spot", "quadrant", SPOT, "quadrant", right=(300, 0, 0)),)),
    Room("spot-bilateral", (Lamp("spot", "bilateral90", SPOT, "bilateral90"),)),
    Room("spot-asymmetric", (Lamp("spot", "asymmetric_turned", SPOT, "asymmetric", rotate=70.0,
                                  target=(78, 299, -52), right=(260, 0, 0), up=(0, 0, 260)),)),
    # Three at once: the clustered paths look each up in its own way.
    Room("mixed", (Lamp("point", "quadrant", (-120, 416, 192), "quadrant", radii=(200, 200, 200), color=0.4),
                   Lamp("spot", "symmetric", (110, 312, 200), "symmetric", color=0.4),
                   Lamp("point", "plain", (0, 330, 80), radii=(300, 250, 200), color=0.1))),
    Room("absolute", (Lamp("point", "absolute", POINT, "asymmetric", intensity=0.5, candela=700.0),)),
    Room("pbr-point", (Lamp("point", "bilateral", POINT, "bilateral"),), surface="pbr"),
    Room("pbr-spot", (Lamp("spot", "asymmetric", SPOT, "asymmetric"),), surface="pbr"),
    Room("mirror", (Lamp("point", "asymmetric", POINT, "asymmetric"),), mirror=True),
    # Lamps that are turned themselves, and a wall whose own axes are not the world's.
    Room("point-tilted", (Lamp("point", "quadrant", POINT, "quadrant", radii=(250, 180, 220), axes=axes(35, 50, 20)),)),
    # Its white falloff image does not end it at its target, so that lies beyond the room.
    Room("spot-tilted", (Lamp("spot", "asymmetric", SPOT, "asymmetric", target=(0, 480, 0), right=(400, 0, 0), up=(0, 0, 400),
                              axes=axes(20, 25, 65)),)),
    Room("point-turned-wall", (Lamp("point", "asymmetric_turned", POINT, "asymmetric", rotate=70.0),), turned=True),
    Room("spot-turned-wall", (Lamp("spot", "asymmetric_turned", SPOT, "asymmetric", rotate=70.0,
                                   target=(78, 299, -52), right=(260, 0, 0), up=(0, 0, 260)),), turned=True),
    # Profiles that cannot be used: the light keeps the image its material names.
    Room("missing", (Lamp("point", "missing", POINT),)),
    Room("broken", (Lamp("spot", "broken", SPOT),)),
    Room("unsound", (Lamp("point", "unsound", POINT),)),
)
ROOM = {room.name: (index, room) for index, room in enumerate(ROOMS)}
FALLBACK_ROOMS = ("missing", "broken", "unsound")
# Two kinds of light, each at its own angle. After as many as there are slots the
# kinds change places, so a slot is given to the other kind.
CROWD_ROOMS = tuple(
    Room(f"crowd-{i}", (Lamp(kind, f"crowd{i}", POINT if kind == "point" else SPOT, "asymmetric", rotate=4.0 * i),))
    for i, kind in ((i, ("point", "spot")[(i + i // SLOTS) % 2]) for i in range(SLOTS + 6)))
# Large files of the same contents: all of them share one image, so that nothing
# but the limit itself makes room for their tables.
LARGE_FILES, LARGE_ROWS, LARGE_COLUMNS = 10, 361, 721
LARGE_ROOM = Room("large", tuple(Lamp("point", f"large{i}", POINT, f"large{i}", color=0.05) for i in range(LARGE_FILES)))

GL = {**runner.GL_NATIVE_OVERRIDES, "r_renderApi": "gl"}
VK = {**runner.GL_NATIVE_OVERRIDES, "r_renderApi": "vulkan", "r_vkValidation": "1"}
STENCIL = {"r_shadows": "1", "r_useShadowMap": "0"}
MAPPED = {"r_shadows": "1", "r_useShadowMap": "1", "r_shadowMapPointLights": "1", "r_shadowMapStaticCache": "0"}
# The laboratory's own runs leave part of the modern path out; this is all of it.
MODERN = {**{name: runner.BASE[name] for name in runner.GL_NATIVE_OVERRIDES if name in runner.BASE},
          "r_rendererModernClassicShapes": "1023"}
HAZE = {"r_rendererFroxelVolumetrics": "1", "r_froxelVolumetricDensity": "0.0004", "r_volumetricMaxLights": "32",
        "r_volumetricLightLimit": "4", "r_volumetricFillLimit": "4", "r_volumetricTotalLimit": "4"}
TRACED = {"r_rtDeterministic": "1", "r_rtAO": "0", "r_rtReflections": "0", "r_rtGI": "0", "r_rtLightRadius": "0"}
PROFILE = {**runner.BASE, **runner.PRODUCTION_OVERRIDES, "r_pbrAnalyticEnvironment": "0", "r_lightScale": "1",
           "r_lightProfiles": "1", "r_vkClusteredForwardPlus": "0", "r_rayTracing": "0",
           "r_rendererFroxelVolumetrics": "0", "r_shadowMapSize": "2048", "r_shadowMapPointSize": "1024",
           "r_vkRenderThread": "0"}


@dataclass(frozen=True)
class Mode:
    cvars: dict
    # Largest mean and 99th percentile difference from the prediction, in
    # 8-bit levels, over the pixels that no shadow or lit edge crosses.
    limits: tuple | None = (1.5, 5.0)
    rooms: tuple = tuple(ROOM)
    settle: int = 20
    tokens: tuple = ()
    room_tokens: dict = field(default_factory=dict)
    # The walls' specular image. With another one than _black they leave the
    # plain diffuse class, which the modern OpenGL path draws by itself.
    specular: str = "_black"
    # Their diffuse image. Automatic PBR passes over a built-in one.
    diffuse: str = "_white"
    # How many levels a pixel may change by when its light's image is made again.
    remade: int = 0


NAMES = tuple(ROOM)
CLASSIC_ROOMS = tuple(name for name in ROOM if name != "mirror" and ROOM[name][1].surface == "white")
# The accumulator draws one light at a time; the rest share a single pass.
ACCUMULATED = r"Modern classic lighting: ready=1 executed=1 primitives=[1-9]\d* \S+ lights=1 .* singlePass=0/0\(none\)"
STENCILLED = r"Modern classic lighting: ready=1 executed=1 primitives=[1-9]\d* \S+ lights=\d stencilLights=[1-9]"
SHADOW_MAPPED = r"Modern classic lighting: ready=1 executed=1 .* shadowMapped=[1-9]"
# The backend-neutral interaction stream describes a light by planes. It has to
# leave a view with any other light to the backend's own path.
BY_PLANES = ("spot", *FALLBACK_ROOMS)


def shared(api: str) -> dict:
    return {name: rf"Renderer shared interaction:.* {api}={'[1-9]' if name.startswith(BY_PLANES) else '0/'}" for name in CLASSIC_ROOMS}


MODES = {
    "gl-stencil": Mode({**GL, **STENCIL}),
    "gl-mapped": Mode({**GL, **MAPPED}),
    # The modern visible path draws a mirror surface black, with any light, so
    # that room says nothing about profiles here. An image made again gets
    # another cell of the light image atlas, where filtering rounds otherwise.
    "gl-modern": Mode({**GL, **MODERN, "r_shadows": "0"}, tokens=(r"Modern visible frame:.*exec=1",),
                      rooms=tuple(name for name in ROOM if name != "mirror"), remade=1),
    # With automatic PBR on, the same plain diffuse walls have a PBR material.
    # The modern path knows only their classic one and has to leave the view.
    "gl-modern-automatic": Mode({**GL, **MODERN, "r_shadows": "0", "r_pbrInferFromLegacyMaterials": "1"}, limits=None,
                                rooms=CLASSIC_ROOMS, diffuse=f"{PREFIX}/plain", room_tokens={
        name: r"Modern visible frame:.* exec=0 " for name in CLASSIC_ROOMS}),
    # The other two ways it draws a classic surface: a single pass over the
    # lights that are looked up by their planes, and the accumulator.
    "gl-modern-pass": Mode({**GL, **MODERN, "r_shadows": "0"}, rooms=CLASSIC_ROOMS, specular=f"{PREFIX}/black", room_tokens={
        name: r" singlePass=1/2\(none\)" if name == "mixed" else
        ACCUMULATED if name.startswith(("point", "absolute")) else r" singlePass=1/1\(none\)" for name in CLASSIC_ROOMS}),
    # Nothing casts a shadow in the light of spot-tilted, so the single pass draws that.
    "gl-modern-stencil": Mode({**GL, **MODERN, **STENCIL}, rooms=CLASSIC_ROOMS, specular=f"{PREFIX}/black", room_tokens={
        name: r" singlePass=1/1\(none\)" if name == "spot-tilted" else STENCILLED for name in CLASSIC_ROOMS}),
    "gl-modern-mapped": Mode({**GL, **MODERN, **MAPPED}, rooms=CLASSIC_ROOMS, specular=f"{PREFIX}/black",
                             room_tokens={name: SHADOW_MAPPED for name in CLASSIC_ROOMS if name.startswith(("point", "absolute"))}),
    "gl-shared": Mode({**GL, **STENCIL, "r_rendererSharedWorldInteraction": "1"}, rooms=CLASSIC_ROOMS, room_tokens=shared("GL")),
    "gl-haze": Mode({**GL, **MAPPED, **HAZE}, limits=None),
    "gl-off": Mode({**GL, **STENCIL, "r_lightProfiles": "0"}, limits=None),
    "vk-stencil": Mode({**VK, **STENCIL}),
    "vk-mapped": Mode({**VK, **MAPPED}),
    "vk-clustered": Mode({**VK, **MAPPED, "r_vkClusteredForwardPlus": "2"}, tokens=(r"Clustered Forward\+ active",)),
    "vk-shared": Mode({**VK, **STENCIL, "r_rendererSharedWorldInteraction": "1"}, rooms=CLASSIC_ROOMS, room_tokens=shared("VK")),
    "vk-haze": Mode({**VK, **MAPPED, **HAZE}, limits=None),
    "vk-off": Mode({**VK, **STENCIL, "r_lightProfiles": "0"}, limits=None),
    "vk-hybrid": Mode({**VK, **MAPPED, **TRACED, "r_rayTracing": "1"}, settle=60,
                      tokens=(r"Vulkan RT: available=1 requested=1 active=1",)),
    # Denoised and accumulated over frames, so its edges are softer.
    "vk-traced": Mode({**VK, **MAPPED, **TRACED, "r_rayTracing": "2", "r_rtIndirectScale": "0"}, settle=120,
                      limits=(1.5, 8.0), tokens=(r"Vulkan RT: available=1 requested=2 active=2",)),
    "vk-thread1": Mode({**VK, **MAPPED, "r_vkRenderThread": "1"}),
    "vk-thread2": Mode({**VK, **MAPPED, "r_vkRenderThread": "2"}),
}

# a, b, rooms, largest mean and 99th percentile difference in 8-bit levels
COMPARISONS = {
    "stencil": ("gl-stencil", "vk-stencil", NAMES, 0.5, 3),
    "mapped": ("gl-mapped", "vk-mapped", NAMES, 0.5, 4),
    "haze": ("gl-haze", "vk-haze", NAMES, 1.0, 4),
    "off": ("gl-off", "vk-off", NAMES, 0.5, 3),
    "fallback-gl": ("gl-stencil", "gl-off", FALLBACK_ROOMS, 0, 0),
    "fallback-vk": ("vk-stencil", "vk-off", FALLBACK_ROOMS, 0, 0),
    "thread1": ("vk-mapped", "vk-thread1", NAMES, 0, 0),
    "thread2": ("vk-mapped", "vk-thread2", NAMES, 0, 0),
}

DIAGNOSTIC = re.compile(r"(WARNING:|ERROR:|VUID-|GL_INVALID|Unknown command|shader compile failed|"
                        r"GL debug.*type=(?:error|undefined))", re.I)
EXPECTED_WARNINGS = (
    f"light profile '{IES}/missing.ies' was not found",
    f"light profile '{IES}/broken.ies'",
    f"openQ4LightProfile in material '{LIGHTS}/unsound': ies expects a file name",
)


# ---------------------------------------------------------------- laboratory

def light_material(lamp: Lamp) -> str:
    lines = [f"{LIGHTS}/{lamp.material}", "{"]
    file = {"missing": "missing", "broken": "broken"}.get(lamp.material, lamp.profile)
    if file:
        lines += ["openQ4LightProfile {", f'ies "{IES}/{file}.ies"']
        if lamp.rotate:
            lines += [f"rotate {lamp.rotate:g}"]
        if lamp.intensity != 1.0:
            lines += [f"intensity {lamp.intensity:g}"]
        if lamp.candela:
            lines += [f"candela {lamp.candela:g}"]
        lines += ["}"]
    elif lamp.material == "unsound":
        # A mistake that brings braces of its own.
        lines += [f'openQ4LightProfile {{ ies {{ "{IES}/quadrant.ies" }} }}']
    # The image a light without a usable profile shows: white with a black rim,
    # as every stock light image has, since nothing else ends a light there.
    lines += [f"lightFalloffImage {'_white' if lamp.profile else LIGHTS + '/plain'}", "{", "forceHighQuality",
              f"map {LIGHTS}/plain", "colored", "zeroClamp", "}", "}", ""]
    return "\n".join(lines)


def room_text(index: int, room: Room) -> str:
    cx = index * SPACING
    x0, x1, wall = cx - HALF, cx + HALF, 20
    # The world closes the room behind a wall that belongs to an entity.
    far = DEEP + (wall if room.turned else 0)
    surface = f"{PREFIX}/{room.surface}"
    boxes = [((x0 - wall, -wall, -wall), (x1 + wall, far + wall, 0), surface),
             ((x0 - wall, -wall, TALL), (x1 + wall, far + wall, TALL + wall), surface),
             ((x0 - wall, -wall, 0), (x0, far + wall, TALL), surface),
             ((x1, -wall, 0), (x1 + wall, far + wall, TALL), f"{PREFIX}/mirror" if room.mirror else surface),
             ((x0, -wall, 0), (x1, 0, TALL), surface),
             ((x0, far, 0), (x1, far + wall, TALL), surface)]
    lo, hi = room.block
    boxes += [((cx + lo[0], lo[1], lo[2]), (cx + hi[0], hi[1], hi[2]), surface)]
    return "".join(pbr_lab.brush(*box) for box in boxes)


def turned_wall(index: int, room: Room) -> str:
    """The far wall about its own middle, so that half a turn leaves it where it was."""
    size = (HALF, 10, TALL // 2)
    slab = pbr_lab.brush(tuple(-v for v in size), size, f"{PREFIX}/{room.surface}")
    keys = {"classname": "func_static", "name": f"wall_{index}", "model": f"wall_{index}",
            "origin": f"{index * SPACING} {DEEP + 10} {TALL // 2}", "rotation": "-1 0 0 0 -1 0 0 0 1"}
    return pbr_lab.entity(**keys).rstrip("}\n") + "\n" + slab + "}\n"


def lamp_entity(index: int, number: int, lamp: Lamp) -> str:
    def text(v) -> str:
        return " ".join(f"{x:g}" for x in v)
    keys = {"classname": "light", "name": f"lamp_{index}_{number}",
            "origin": text((lamp.origin[0] + index * SPACING, *lamp.origin[1:])),
            "texture": f"{LIGHTS}/{lamp.material}", "_color": text((lamp.color,) * 3)}
    if lamp.axes != Lamp.axes:
        keys["rotation"] = " ".join(f"{x:.9g}" for row in lamp.axes for x in row)
    if lamp.kind == "point":
        keys["light_radius"] = text(lamp.radii)
    else:
        keys.update(light_target=text(lamp.target), light_right=text(lamp.right), light_up=text(lamp.up))
    return pbr_lab.entity(**keys)


def level_text(rooms) -> bytes:
    level = 'Version 3\n{\n"classname" "worldspawn"\n'
    level += "".join(room_text(i, room) for i, room in enumerate(rooms)) + "}\n"
    level += pbr_lab.entity(classname="info_player_start", name="start", origin="0 64 8", angle="90")
    level += pbr_lab.entity(classname="info_player_deathmatch", name="start_mp", origin="0 128 8", angle="90")
    for i, room in enumerate(rooms):
        level += "".join(lamp_entity(i, n, lamp) for n, lamp in enumerate(room.lamps))
        level += turned_wall(i, room) if room.turned else ""
    return level.encode()


def large_profile() -> bytes:
    """Near the limit for one table: every half degree of a full turn."""
    lines = ["IESNA:LM-63-2002", "[TEST] synthetic", "TILT=NONE",
             f"1 1000 1 {LARGE_ROWS} {LARGE_COLUMNS} 1 1 0 0 0", "1 1 100",
             " ".join(f"{i / 2:g}" for i in range(LARGE_ROWS)), " ".join(f"{i / 2:g}" for i in range(LARGE_COLUMNS))]
    for column in range(LARGE_COLUMNS):
        turn = 600 + 300 * math.cos(math.radians(column / 2.0))
        lines.append(" ".join(f"{turn * (1.0 - row / LARGE_ROWS):.0f}" for row in range(LARGE_ROWS)))
    return ("\n".join(lines) + "\n").encode()


def content() -> dict[str, bytes]:
    data = {f"{IES}/{path.name}": path.read_bytes() for path in sorted(reference.PROFILES.glob("*.ies"))}
    # A file cut off in the middle of its table.
    whole = data[f"{IES}/quadrant.ies"]
    data[f"{IES}/broken.ies"] = whole[:len(whole) // 2]
    large = large_profile()
    data.update({f"{IES}/{lamp.profile}.ies": large for lamp in LARGE_ROOM.lamps})
    white, black = (255, 255, 255), (0, 0, 0)
    data[f"{LIGHTS}/plain.tga"] = fixture.tga_bytes(64, 64, [
        black if 0 in (x, y) or 63 in (x, y) else white for y in range(64) for x in range(64)])
    data[f"{PREFIX}/plain.tga"] = fixture.tga_bytes(8, 8, [white] * 64)
    data[f"{PREFIX}/black.tga"] = fixture.tga_bytes(8, 8, [black] * 64)
    data[f"{PREFIX}/normal.tga"] = fixture.tga_bytes(8, 8, [(128, 128, 255)] * 64)
    materials = {lamp.material: light_material(lamp) for room in (*ROOMS, *CROWD_ROOMS, LARGE_ROOM) for lamp in room.lamps}
    data[MATERIALS] = "\n".join([
        f"{PREFIX}/white\n{{\nbumpmap _flat\ndiffusemap _white\nspecularmap _black\n}}\n",
        f"{PREFIX}/pbr\n{{\nbumpmap _flat\ndiffusemap _white\nspecularmap _black\n"
        f"pbr {{\nworkflow metallicRoughness\nalbedoMap {PREFIX}/plain\nnormalMap {PREFIX}/normal\n"
        "normalFormat tangentXYZ\nroughness 1\nmetallic 0\n}\n}\n",
        f"{PREFIX}/mirror\n{{\nnoshadows\nmirror\n{{\nmap _black\nblend add\n}}\n}}\n",
        *materials.values()]).encode()
    data[MAP + ".map"] = level_text(ROOMS)
    data[CROWD + ".map"] = level_text((*CROWD_ROOMS, LARGE_ROOM))
    return data


def write_tree(root: Path, data: dict[str, bytes]) -> None:
    for name, payload in data.items():
        (root / name).parent.mkdir(parents=True, exist_ok=True)
        (root / name).write_bytes(payload)


def executable(runtime: Path, kind: str) -> Path:
    found = [p for p in runtime.glob(f"openQ4-{kind}_*") if p.suffix in (".exe", "") or p.name.endswith("x64")]
    if not found:
        raise FileNotFoundError(f"no openQ4-{kind} in {runtime}")
    return sorted(found)[0]


def prepare(args: argparse.Namespace) -> None:
    lab = args.work / "lab"
    shutil.rmtree(lab, ignore_errors=True)
    data = content()
    write_tree(lab / "baseoq4", data)
    cvars = {**runner.BASE, "fs_game": "baseoq4", "fs_basepath": str(args.basepath), "fs_savepath": str(lab),
             "fs_devpath": str(lab), "r_renderApi": "gl"}
    command = [str(executable(args.runtime, "ded")), *runner.startup_args(cvars, lab), "+dmap", MAP, "+dmap", CROWD, "+quit"]
    code, seconds = runner.run(command, args.runtime, lab / "process.log", args.timeout)
    log = (lab / "baseoq4/logs/openq4.log").read_text(errors="replace")
    # dmap writes part of its output into the installation it runs from.
    for level in (MAP, CROWD):
        for made in (args.runtime / "baseoq4" / level).parent.glob(f"{Path(level).name}.*"):
            shutil.move(made, lab / "baseoq4" / Path(level).parent / made.name)
    if code or not all((lab / "baseoq4" / f"{level}.proc").is_file() for level in (MAP, CROWD)) or re.search(r"(?i)\b(leaked|fatal error|ERROR:)", log):
        raise RuntimeError(f"the laboratory did not compile; see {lab}")
    pack = args.work / PACK
    with zipfile.ZipFile(pack, "w", zipfile.ZIP_DEFLATED) as archive:
        for path in sorted((lab / "baseoq4").rglob("*")):
            name = path.relative_to(lab / "baseoq4").as_posix()
            if path.is_file() and name.split("/")[0] in ("maps", "materials", "lights", "textures"):
                archive.write(path, name)
    print(f"laboratory: {len(ROOMS)} rooms and {len(CROWD_ROOMS) + 1} in the second map, {pack.stat().st_size} bytes, compiled in {seconds:.0f} s")


# ---------------------------------------------------------------- prediction

def add(a, b):
    return tuple(x + y for x, y in zip(a, b))


def sub(a, b):
    return tuple(x - y for x, y in zip(a, b))


def scale(a, s):
    return tuple(x * s for x in a)


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def solve(rows, value):
    """The x with rows[i] . x = value[i], by Cramer's rule."""
    def det(m):
        return (m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]))
    whole = det(rows)
    return tuple(det([[value[i] if k == j else rows[i][k] for k in range(3)] for i in range(3)]) / whole
                 for j in range(3))


class Light:
    """The light image and volume of a lamp at a point of the room."""

    def __init__(self, lamp: Lamp) -> None:
        self.lamp = lamp
        self.profile = reference.Profile(reference.PROFILES / f"{lamp.profile}.ies") if lamp.profile else None
        if self.profile:
            self.scale = lamp.intensity / (lamp.candela or self.profile.peak)
        if lamp.kind == "spot":
            nadir = reference.unit(lamp.target)
            along = dot(lamp.right, nadir)
            self.nadir = nadir
            self.east = reference.unit([r - along * n for r, n in zip(lamp.right, nadir)])
            self.north = [self.east[1] * nadir[2] - self.east[2] * nadir[1],
                          self.east[2] * nadir[0] - self.east[0] * nadir[2],
                          self.east[0] * nadir[1] - self.east[1] * nadir[0]]
        else:
            self.nadir, self.east, self.north = (0, 0, -1), (1, 0, 0), (0, 1, 0)

    def value(self, point) -> tuple[float, float]:
        """The light's image there, 0 to 1, and how far inside the light's volume it is (< 0 outside)."""
        lamp = self.lamp
        d = sub(point, lamp.origin)
        d = tuple(dot(d, axis) for axis in lamp.axes)
        if lamp.kind == "point":
            box = [x / r for x, r in zip(d, lamp.radii)]
            inside = 1.0 - (math.sqrt(dot(box, box)) if self.profile else max(map(abs, box)))
        else:
            a, b, along = solve([[v[i] for v in (lamp.right, lamp.up, lamp.target)] for i in range(3)], d)
            if along <= 0.0:
                return 0.0, -1.0
            inside = min(1.0 - abs(a / along), 1.0 - abs(b / along), 1.0 - along)
        if inside <= 0.0:
            return 0.0, inside
        if not self.profile:
            return 1.0, inside
        return (min(1.0, reference.look(self.profile, d, self.nadir, self.east, self.north, lamp.rotate) * self.scale),
                inside)


def blocked(start, end, lo, hi, grow: float) -> bool:
    """Whether the block, grown by some units, lies between two points."""
    near, far = 0.0, 1.0
    for axis in range(3):
        delta = end[axis] - start[axis]
        a, b = lo[axis] - grow - start[axis], hi[axis] + grow - start[axis]
        if abs(delta) < 1e-9:
            if a > 0 or b < 0:
                return False
            continue
        a, b = sorted((a / delta, b / delta))
        near, far = max(near, a), min(far, b)
    return near < far


def trace(room: Room, start, direction):
    """The room surface a view ray ends on: its point, normal and distance from an edge."""
    lo, hi = (-HALF, 0.0, 0.0), (HALF, DEEP, TALL)
    best, axis = min((((hi[i] if direction[i] > 0 else lo[i]) - start[i]) / direction[i], i)
                     for i in range(3) if abs(direction[i]) > 1e-9)
    point = add(start, scale(direction, best))
    normal = [0.0, 0.0, 0.0]
    normal[axis] = -1.0 if direction[axis] > 0 else 1.0
    edge = min(min(point[i] - lo[i], hi[i] - point[i]) for i in range(3) if i != axis)
    return point, tuple(normal), edge


def predict(room: Room, shadows: bool, step: int = 8) -> dict[tuple[int, int], float]:
    """What the diffuse walls show, at every step-th pixel that no shadow edge, corner or light edge is near."""
    lights = [Light(lamp) for lamp in room.lamps]
    lo, hi = room.block
    out = {}
    for y in range(step // 2, HEIGHT, step):
        for x in range(step // 2, WIDTH, step):
            ray = ((x + 0.5 - WIDTH / 2) / FOCAL, 1.0, (HEIGHT / 2 - y - 0.5) / FOCAL)
            start = CAMERA
            point, normal, edge = trace(room, start, ray)
            if blocked(start, point, lo, hi, 3.0) or edge < 4.0:
                continue
            if room.mirror and normal == (-1.0, 0.0, 0.0):
                start, ray = point, (-ray[0], ray[1], ray[2])
                point, normal, edge = trace(room, start, ray)
                if blocked(start, point, lo, hi, 3.0) or edge < 4.0:
                    continue
                # the mirror itself, seen in no mirror, is black
                if normal == (-1.0, 0.0, 0.0):
                    continue
            total, clean = 0.0, True
            for light in lights:
                d = sub(light.lamp.origin, point)
                distance = math.sqrt(dot(d, d))
                facing = dot(d, normal) / distance
                value, inside = light.value(point)
                # The black rim of a plain light is one texel of 64, blended with the next.
                if -0.02 < inside < (0.02 if light.profile else 0.06):
                    clean = False
                    break
                if value <= 0.0:
                    continue
                if shadows:
                    if blocked(point, light.lamp.origin, lo, hi, -2.5):
                        continue
                    if blocked(point, light.lamp.origin, lo, hi, 4.0):
                        clean = False
                        break
                total += value * facing * light.lamp.color
            if clean:
                out[(x, y)] = total
    return out


def check_prediction(room: Room, rgb: bytes, shadows: bool) -> dict:
    expected = predict(room, shadows)
    pairs = []
    for (x, y), value in expected.items():
        at = (y * WIDTH + x) * 3
        pairs.append((value, rgb[at + 1], max(rgb[at:at + 3]) - min(rgb[at:at + 3]), (x, y)))
    # Saturated pixels say nothing about the shape.
    fit = [(v, g) for v, g, _, _ in pairs if g < 254]
    weight = sum(v * v for v, _ in fit)
    factor = sum(v * g for v, g in fit) / weight if weight > 0 else 0.0
    errors = sorted((abs(min(255.0, v * factor) - g), at) for v, g, _, at in pairs)
    values = [e for e, _ in errors]
    lit = sum(v * factor > 8 for v, _, _, _ in pairs)
    mean_v = sum(v for v, _ in fit) / max(1, len(fit))
    mean_g = sum(g for _, g in fit) / max(1, len(fit))
    spread = math.sqrt(sum((v - mean_v) ** 2 for v, _ in fit) * sum((g - mean_g) ** 2 for _, g in fit))
    return {"pixels": len(pairs), "lit": lit, "factor": round(factor, 3),
            "mean": round(sum(values) / len(values), 3), "p99": round(values[int(len(values) * 0.99)], 3),
            "largest": round(values[-1], 3), "worstAt": errors[-1][1],
            "correlation": round(sum((v - mean_v) * (g - mean_g) for v, g in fit) / spread, 5) if spread else 0.0,
            "tint": max(t for _, _, t, _ in pairs)}


# ---------------------------------------------------------------- captures

def new_save(work: Path, name: str, specular: str = "_black", diffuse: str = "_white") -> Path:
    save = work / "runs" / name
    shutil.rmtree(save, ignore_errors=True)
    (save / "baseoq4").mkdir(parents=True)
    with zipfile.ZipFile(work / PACK) as source, zipfile.ZipFile(save / "baseoq4" / PACK, "w", zipfile.ZIP_DEFLATED) as copy:
        for name in source.namelist():
            data = source.read(name)
            if name == MATERIALS:
                assert data.count(b"specularmap _black") == data.count(b"diffusemap _white") == 2
                data = data.replace(b"specularmap _black", f"specularmap {specular}".encode())
                data = data.replace(b"diffusemap _white", f"diffusemap {diffuse}".encode())
            copy.writestr(name, data)
    return save


def view(room: str) -> str:
    return view_of(ROOM[room][0])


def view_of(index: int) -> str:
    x, y, z = CAMERA
    return f"setviewpos {index * SPACING + x:g} {y:g} {z:g} 0 90 0"


def client(args, save: Path, cvars: dict[str, str], commands: list[str], extra: list[str] = (),
           runtime: Path | None = None, map_name: str = MAP[5:], tics: int = 0) -> tuple[int, str, float]:
    """With `tics` the commands start with the load and stop the game after that
    many frames. Otherwise they wait for the first picture, so by the clock."""
    runtime = runtime or args.runtime
    commands = [f"wait {tics or 15}", "god", "notarget", "noclip", "g_stopTime 1", "wait 5", *commands, "wait 5", "quit"]
    runner.write_capture_commands(save / "baseoq4/light_profile_lab.cfg", commands)
    cvars = {**PROFILE, "r_glTier": "auto", "g_autoExecAfterMapLoadDelayMs": "500", **cvars, "fs_game": "baseoq4",
             "fs_basepath": str(args.basepath), "fs_savepath": str(save), "fs_devpath": str(save),
             "g_autoExecAfterMapLoad": "" if tics else "light_profile_lab.cfg"}
    command = [str(executable(runtime, "client")), *runner.startup_args(cvars, save), *extra, "+map", map_name,
               *(["+exec", "light_profile_lab.cfg"] if tics else [])]
    code, seconds = runner.run(command, runtime, save / "process.log", args.timeout)
    log = save / "baseoq4/logs/openq4.log"
    text = log.read_text(errors="replace") if log.is_file() else (save / "process.log").read_text(errors="replace")
    return code, text, seconds


def diagnostics(text: str, expected=EXPECTED_WARNINGS) -> list[str]:
    lines = [line for line in text.splitlines() if DIAGNOSTIC.search(line)]
    return [line[:240] for line in lines if not any(e in line for e in expected) and "Non-portable: path" not in line]


def renderer_errors(text: str) -> list[str]:
    """Stock maps print warnings of their own; these belong to the renderer."""
    return [line[:240] for line in text.splitlines()
            if re.search(r"VUID-|Validation Error|GL_INVALID|shader compile failed|ERROR:|FATAL", line)]


def picture(path: Path) -> bytes:
    rgb = runner.capture_rgb(path, (WIDTH, HEIGHT))
    if rgb is None:
        raise RuntimeError(f"no {WIDTH}x{HEIGHT} capture at {path}")
    return rgb


def backend_problems(text: str, vulkan: bool) -> list[str]:
    if vulkan:
        return runner.vulkan_backend_failures(text)
    return [] if re.search(r"Renderer API:.*active=(gl|opengl)", text, re.I) else ["OpenGL renderer identity missing"]


def prediction_problems(room: Room, row: dict, mode: Mode) -> list[str]:
    # A physically based wall adds a highlight that the prediction leaves out.
    if row["mean"] <= mode.limits[0] and row["lit"] >= 200 and (
            row["correlation"] >= 0.99 if room.surface == "pbr" else row["p99"] <= mode.limits[1]):
        return []
    return [f"{room.name}: mean {row['mean']} p99 {row['p99']} lit {row['lit']} against the prediction"]


def run_mode(args, name: str) -> dict:
    mode = MODES[name]
    save = new_save(args.work, name, mode.specular, mode.diffuse)
    rooms = [r for r in mode.rooms if not args.room or r in args.room]
    commands = []
    for room in rooms:
        commands += [view(room), f"wait {mode.settle}", f'screenshot "screenshots/{room}.tga"', "wait 3",
                     f"echo LIGHT_PROFILE_ROOM {room}", "gfxInfo"]
    commands += ["listLightProfiles write lightprofiles"]
    code, text, seconds = client(args, save, mode.cvars, commands)
    problems = [f"exit {code}"] if code else []
    problems += diagnostics(text) + backend_problems(text, mode.cvars["r_renderApi"] == "vulkan")
    problems += [f"not in the log: {token}" for token in mode.tokens if not re.search(token, text)]
    # The console prints "point-quadrant" as three words.
    logs = {part.split("\n", 1)[0].replace(" ", ""): part for part in text.replace("\r", "").split("LIGHT_PROFILE_ROOM ")[1:]}
    problems += [f"{room}: not in the log: {mode.room_tokens[room]}" for room in rooms
                 if room in mode.room_tokens and not re.search(mode.room_tokens[room], logs.get(room, ""))]
    result = {"mode": name, "seconds": round(seconds, 1), "rooms": {}, "problems": problems}
    for room in rooms:
        shot = save / f"baseoq4/screenshots/{room}.tga"
        try:
            rgb = picture(shot)
        except RuntimeError as error:
            problems.append(str(error))
            continue
        row = {"sha256": hashlib.sha256(rgb).hexdigest()}
        if mode.limits:
            row.update(check_prediction(ROOM[room][1], rgb, mode.cvars.get("r_shadows") == "1"))
            problems += prediction_problems(ROOM[room][1], row, mode)
        result["rooms"][room] = row
    twins = [result["rooms"].get(room, {}).get("sha256") for room in ("pbr-point", "point-bilateral")]
    if all(twins) and twins[0] == twins[1]:
        problems.append("the physically based wall was drawn as a classic one")
    result["images"] = check_images(save, text, name.endswith("-off"), problems)
    return result


IMAGE = re.compile(r"image (\d+) (point|projected) (\S+) intensity (\S+) candela (\S+) rotate (\S+) last frame \d+ shape((?: -?\d+)+)")


def check_images(save: Path, text: str, none: bool, problems: list[str]) -> int:
    """The images the lights drew with, against the reference's own."""
    seen = 0
    for number, kind, file, intensity, candela, rotate, shape in IMAGE.findall(text):
        seen += 1
        path = save / f"baseoq4/lightprofiles/lightprofile{number}.tga"
        size = reference.SIZE
        rgb = runner.capture_rgb(path, (size, size))
        profile = reference.Profile(reference.PROFILES / Path(file).name)
        values = [int(v) for v in shape.split()]
        if kind == "point":
            want = reference.point_image(profile, values, float(rotate), float(intensity), float(candela))
        else:
            corner, across, down = values[0:3], values[3:6], values[6:9]
            right, up = scale(across, 0.5), scale(down, -0.5)
            target = add(corner, add(scale(across, 0.5), scale(down, 0.5)))
            want = reference.projected_image(profile, target, right, up, float(rotate), float(intensity), float(candela))
        if rgb is None or not reference.compare(f"{kind} {file}", rgb[0::3], want):
            problems.append(f"image {number} ({kind} {file}) does not match the reference")
    if (seen == 0) != none:
        problems.append(f"{seen} profile images listed")
    return seen


# ---------------------------------------------------------------- other drills

def run_lifetime(args, api: str) -> dict:
    """The same picture again after everything that rebuilds images or worlds; the plain one while switched off."""
    cvars = {**(VK if api == "vk" else GL), **MAPPED}
    save = new_save(args.work, f"{api}-lifetime")
    rooms = ("point-asymmetric", "spot-asymmetric")
    steps = [("first", []), ("off", ["r_lightProfiles 0"]), ("on", ["r_lightProfiles 1"]),
             ("reload", ["reloadLightProfiles"]), ("images", ["reloadImages all"]), ("decls", ["reloadDecls"]),
             ("restart", ["vid_restart"]),
             # The command file itself runs once; the new level needs its still camera again.
             ("map", ['g_autoExecAfterMapLoad ""', "g_stopTime 0", "map game/airdefense1", "wait 60", f"map {MAP[5:]}", "wait 60",
                      "god", "notarget", "noclip", "g_stopTime 1", "wait 5"]),
             ("resized", ["r_customWidth 1024", "r_customHeight 640", "r_windowWidth 1024", "r_windowHeight 640", "vid_restart", "wait 30",
                          "r_customWidth 1280", "r_customHeight 800", "r_windowWidth 1280", "r_windowHeight 800", "vid_restart"])]
    commands = []
    for step, actions in steps:
        commands += [*actions, "wait 60" if actions and "restart" in actions[-1] else "wait 10"]
        for room in rooms:
            commands += [view(room), "wait 30", f'screenshot "screenshots/{step}-{room}.tga"', "wait 3"]
    commands += ["listLightProfiles"]
    code, text, seconds = client(args, save, cvars, commands)
    # The stock map has warnings of its own, and reloadDecls makes more.
    problems = ([f"exit {code}"] if code else []) + renderer_errors(text) + (
        [] if "game/airdefense1" in text else ["the other map was not loaded"])
    hashes = {}
    for step, _ in steps:
        for room in rooms:
            try:
                hashes[f"{step}-{room}"] = hashlib.sha256(picture(save / f"baseoq4/screenshots/{step}-{room}.tga")).hexdigest()
            except RuntimeError as error:
                problems.append(str(error))
                continue
            same = hashes[f"{step}-{room}"] == hashes.get(f"first-{room}")
            if same == (step == "off"):
                problems.append(f"{room} after {step}: {'unchanged' if same else 'differs from the first picture'}")
    return {"mode": f"{api}-lifetime", "seconds": round(seconds, 1), "hashes": hashes, "problems": problems}


def run_stereo(args, api: str) -> dict:
    """Side by side eyes: without separation both are the single picture, with it they differ."""
    save = new_save(args.work, f"{api}-stereo")
    rooms = ("point-asymmetric", "spot-asymmetric")
    steps = (("mono", ["r_stereo3D 0"]), ("flat", ["r_stereoSeparation 0", "r_stereo3D 1"]), ("deep", ["r_stereoSeparation 8"]))
    commands = []
    for step, actions in steps:
        commands += [*actions, "wait 30"]
        for room in rooms:
            commands += [view(room), "wait 30", f'screenshot "screenshots/{step}-{room}.tga"', "wait 3"]
    code, text, seconds = client(args, save, {**(VK if api == "vk" else GL), **MAPPED}, commands)
    problems = ([f"exit {code}"] if code else []) + diagnostics(text)
    rows = {}
    for room in rooms:
        shots = {step: picture(save / f"baseoq4/screenshots/{step}-{room}.tga")[1::3] for step, _ in steps}
        half = WIDTH // 2

        def eyes(shot: bytes) -> tuple[bytes, bytes]:
            lines = [shot[y * WIDTH:(y + 1) * WIDTH] for y in range(HEIGHT)]
            return b"".join(line[:half] for line in lines), b"".join(line[half:] for line in lines)

        def difference(a: bytes, b: bytes) -> float:
            return round(sum(abs(p - q) for p, q in zip(a, b)) / len(a), 4)

        squeezed = bytes((a + b) // 2 for a, b in zip(shots["mono"][0::2], shots["mono"][1::2]))
        left, right = eyes(shots["flat"])
        row = rows[room] = {"level": round(sum(squeezed) / len(squeezed), 3), "left": difference(left, squeezed),
                            "right": difference(right, squeezed), "apart": difference(*eyes(shots["deep"]))}
        if max(row["left"], row["right"]) > 0.5 or row["apart"] < 0.2 or row["level"] < 2:
            problems.append(f"{room}: {row}")
    return {"mode": f"{api}-stereo", "seconds": round(seconds, 1), "eyes": rows, "problems": problems}


def run_restricted(args, api: str) -> dict:
    """A loose .ies file under the rules of a pure server: refused, the light still drawn."""
    problems, hashes, seconds = [], {}, 0.0
    room = "spot-quadrant"
    for name, loose, restrict in (("packed", False, True), ("loose", True, True), ("free", True, False)):
        save = new_save(args.work, f"{api}-restricted-{name}")
        if loose:
            pack = save / "baseoq4" / PACK
            with zipfile.ZipFile(args.work / PACK) as source, zipfile.ZipFile(pack, "w", zipfile.ZIP_DEFLATED) as target:
                for entry in source.namelist():
                    if entry.endswith(".ies"):
                        (save / "baseoq4" / entry).parent.mkdir(parents=True, exist_ok=True)
                        (save / "baseoq4" / entry).write_bytes(source.read(entry))
                    else:
                        target.writestr(entry, source.read(entry))
        code, text, took = client(args, save, {**(VK if api == "vk" else GL), **STENCIL},
                                  [view(room), "wait 30", f'screenshot "screenshots/{room}.tga"', "wait 3",
                                   "listLightProfiles"], ["+set", "fs_restrict", "1"] if restrict else [])
        seconds += took
        refused = f"light profile '{IES}/quadrant.ies' was not found" in text
        problems += [f"{name}: exit {code}"] if code else []
        problems += [f"{name}: {line}" for line in diagnostics(text, EXPECTED_WARNINGS + ("' was not found; its lights",))]
        if refused != (name == "loose"):
            problems.append(f"{name}: the file was {'refused' if refused else 'read'}")
        hashes[name] = hashlib.sha256(picture(save / f"baseoq4/screenshots/{room}.tga")).hexdigest()
    if hashes["packed"] != hashes["free"] or hashes["packed"] == hashes["loose"]:
        problems.append(f"pictures: {hashes}")
    return {"mode": f"{api}-restricted", "seconds": round(seconds, 1), "hashes": hashes, "problems": problems}


def run_selftest(args, api: str) -> dict:
    save = new_save(args.work, f"{api}-selftest")
    code, text, seconds = client(args, save, VK if api == "vk" else GL, ["rendererLightProfileSelfTest"])
    problems = [f"exit {code}"] if code else []
    if "RendererLightProfile self-test: material parser passed" not in text:
        problems.append("the self-test did not pass")
    return {"mode": f"{api}-selftest", "seconds": round(seconds, 1), "problems": problems}


def run_pure(args, api: str) -> dict:
    """A client with a loose file over the packed one, on a pure server and on one that is not.

    Both peers bind 127.0.0.1 only.
    """
    problems, found, seconds = [], {}, 0.0
    port = 28960 if api == "gl" else 28964
    network = {"fs_game": "baseoq4", "fs_basepath": str(args.basepath), "com_gameMode": "MP", "si_gameType": "DM", "logFile": "2",
               "logFileName": "logs/openq4.log", "developer": "1", "s_noSound": "1", "in_mouse": "0", "in_joystick": "0",
               "com_skipLoadingContinue": "1", "net_LANServer": "1", "net_clientDownload": "0", "net_enableIPv4": "1",
               "net_enableIPv6": "0", "net_ip": "127.0.0.1", "g_autoExecAfterMapLoadDelayMs": "500",
               "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances": "1"}
    for pure in ("1", "0"):
        home = new_save(args.work, f"{api}-pure-{pure}-server")
        save = new_save(args.work, f"{api}-pure-{pure}-client")
        loose = save / "baseoq4" / IES / "symmetric.ies"
        loose.parent.mkdir(parents=True)
        shutil.copy2(reference.PROFILES / "quadrant.ies", loose)
        server_log = home / "baseoq4/logs/openq4.log"
        # An empty dedicated server runs no game frame, and a pure one lets
        # nobody in before its first. A script to run after the load makes it run some.
        (home / "baseoq4/light_profile_server.cfg").write_text("echo LIGHT_PROFILE_SERVER_READY\n")
        command = [str(executable(args.runtime, "ded")), *runner.engine_args({
            **network, "fs_savepath": str(home), "fs_devpath": str(home), "net_port": str(port), "net_serverDedicated": "1",
            "si_pure": pure, "si_name": "light profiles", "si_maxPlayers": "2", "si_warmup": "0", "si_mapCycle": "",
            "g_autoExecAfterMapLoad": "light_profile_server.cfg"}),
            "+spawnServer", MAP[5:]]
        with (home / "process.log").open("wb") as stream:
            server = subprocess.Popen(command, cwd=args.runtime, stdout=stream, stderr=subprocess.STDOUT,
                                      creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
            try:
                until = time.monotonic() + 60
                while time.monotonic() < until and server.poll() is None and not (
                        server_log.is_file() and "\nLIGHT_PROFILE_SERVER_READY" in server_log.read_text(errors="replace")):
                    time.sleep(0.5)
                runner.write_capture_commands(save / "baseoq4/light_profile_lab.cfg", [
                    "wait 60", 'screenshot "screenshots/player.tga"', "wait 3", "listLightProfiles", "wait 3", "quit"])
                cvars = {**PROFILE, "r_glTier": "auto", **(VK if api == "vk" else GL), **MAPPED, **network, "fs_savepath": str(save),
                         "fs_devpath": str(save), "net_port": str(port + 1), "ui_name": "Lamp", "ui_autoJoin": "1", "ui_spectate": "Play",
                         "ui_retained": "0", "g_autoExecAfterMapLoad": "light_profile_lab.cfg"}
                code, took = runner.run([str(executable(args.runtime, "client")), *runner.startup_args(cvars, save),
                                         "+connect", f"127.0.0.1:{port}"], args.runtime, save / "process.log", 90)
            finally:
                server.kill()
                server.wait()
        seconds += took
        log = save / "baseoq4/logs/openq4.log"
        text = log.read_text(errors="replace") if log.is_file() else ""
        problems += [f"si_pure {pure}: exit {code}"] if code else []
        problems += [f"si_pure {pure}: {line}" for line in renderer_errors(text)]
        match = re.search(rf"file {IES}/symmetric\.ies: \S+, symmetry (\w+)", text)
        found[pure] = match[1] if match else None
    if found != {"1": "rotational", "0": "quadrant"}:
        problems.append(f"the file each client drew with: {found}")
    return {"mode": f"{api}-pure", "seconds": round(seconds, 1), "symmetry": found, "problems": problems}


def run_editor(args, api: str) -> dict:
    """The level editor's 3D view shows a selected light's distribution, and nothing for a plain one."""
    save = new_save(args.work, f"{api}-editor")
    lamps = {"profile": "lamp_3_0", "projected": "lamp_5_0", "plain": "lamp_8_2"}
    commands = ["wait 15", f"editorExperimental open {MAP[5:]}", "editorExperimental", "wait 30", "waitMsec 2000",
                "editorExperimentalWorkspace action mode_0"]
    for name, lamp in lamps.items():
        commands += [f"mapEdit select name:{lamp}", "editorExperimentalWorkspace action frame", "wait 20",
                     f'screenshot "screenshots/{name}.tga"', "wait 3", "mapEdit none", "wait 5",
                     f'screenshot "screenshots/{name}-unselected.tga"', "wait 3"]
    (save / "baseoq4/light_profile_editor.cfg").write_text("\n".join([*commands, "quit", ""]))
    cvars = {**PROFILE, "r_glTier": "auto", **(VK if api == "vk" else GL), "fs_game": "baseoq4", "fs_basepath": str(args.basepath),
             "fs_savepath": str(save), "fs_devpath": str(save), "com_allowConsole": "1", "editorExperimental_autoSaveSeconds": "0"}
    code, seconds = runner.run([str(executable(args.runtime, "client")), *runner.startup_args(cvars, save),
                                "+exec", "light_profile_editor.cfg"], args.runtime, save / "process.log", args.timeout)
    text = (save / "baseoq4/logs/openq4.log").read_text(errors="replace")
    problems = [f"exit {code}"] if code else []
    problems += [line[:200] for line in text.splitlines() if "editor rejected:" in line or "editor workspace rejected:" in line]
    problems += renderer_errors(text)
    # The wireframe is drawn in the selection's orange over a grey room.
    orange = {}
    for name in lamps:
        for suffix in ("", "-unselected"):
            rgb = picture(save / f"baseoq4/screenshots/{name}{suffix}.tga")
            orange[name + suffix] = sum(r > 200 and 90 < g < 190 and b < 70 for r, g, b in zip(rgb[0::3], rgb[1::3], rgb[2::3]))
    drawn = {name: orange[name] - orange[name + "-unselected"] for name in lamps}
    if drawn["profile"] < 2000 or drawn["projected"] < 2000 or drawn["plain"] > 1000:
        problems.append("wireframe pixels: " + str(drawn))
    return {"mode": f"{api}-editor", "seconds": round(seconds, 1), "wireframe": drawn, "problems": problems}


def run_reuse(args, name: str) -> dict:
    """More different lights than image slots, one room after another and then the first ones again."""
    mode = MODES[name]
    save = new_save(args.work, f"{name}-reuse")
    last = len(CROWD_ROOMS)
    shots = [("first", i) for i in range(3)] + [("late", i) for i in range(SLOTS, last)] + [("again", i) for i in range(3)]
    commands = []
    for step, i in shots:
        if (step, i) == ("late", SLOTS):
            for passed in range(3, SLOTS):
                commands += [view_of(passed), "wait 4"]
        commands += [view_of(i), f"wait {mode.settle}", f'screenshot "screenshots/{step}-{i}.tga"', "wait 3"]
    commands += ["listLightProfiles", "gfxInfo"]
    code, text, seconds = client(args, save, mode.cvars, commands, map_name=CROWD[5:])
    problems = ([f"exit {code}"] if code else []) + diagnostics(text) + backend_problems(text, mode.cvars["r_renderApi"] == "vulkan")
    problems += [f"not in the log: {token}" for token in mode.tokens if not re.search(token, text)]
    result = {"mode": f"{name}-reuse", "seconds": round(seconds, 1), "rooms": {}, "problems": problems}
    first = {}
    for step, i in shots:
        try:
            rgb = picture(save / f"baseoq4/screenshots/{step}-{i}.tga")
        except RuntimeError as error:
            problems.append(str(error))
            continue
        row = {"sha256": hashlib.sha256(rgb).hexdigest(), **check_prediction(CROWD_ROOMS[i], rgb, mode.cvars.get("r_shadows") == "1")}
        problems += [f"{step}: {problem}" for problem in prediction_problems(CROWD_ROOMS[i], row, mode)]
        if step == "first":
            first[i] = rgb
        elif step == "again":
            changed = [abs(a - b) for a, b in zip(first.get(i, b"\0" * len(rgb)), rgb) if a != b]
            row["changed"] = {"samples": len(changed), "largest": max(changed, default=0)}
            if row["changed"]["largest"] > mode.remade or len(changed) > len(rgb) // 10000:
                problems.append(f"crowd-{i} differs after its image was made again: {row['changed']}")
        result["rooms"][f"{step}-{i}"] = row
    totals = re.search(r"(\d+) of (\d+) images in use, (\d+) baked, (\d+) reused, (\d+) requests refused, (\d+) of (\d+) candela values held", text)
    if totals is None:
        return result | {"problems": problems + ["listLightProfiles gives no totals"]}
    used, slots, baked, reused, refused, held, limit = map(int, totals.groups())
    result["totals"] = {"used": used, "baked": baked, "reused": reused, "refused": refused, "held": held}
    # The rooms past the slots, and then the first three again, each took one.
    if (used, slots, limit) != (SLOTS, SLOTS, TABLE_VALUES) or reused < last - SLOTS + 3 or baked != SLOTS + reused or refused:
        problems.append(f"images: {result['totals']}")
    read = len(set(re.findall(rf"file {IES}/(large\d+)\.ies: \S+, symmetry none", text)))
    if read != LARGE_FILES or not LARGE_ROWS * LARGE_COLUMNS <= held <= TABLE_VALUES:
        problems.append(f"{read} large files read, {held} candela values held")
    return result


REUSE = ("gl-mapped", "gl-modern", "vk-mapped", "vk-clustered", "vk-hybrid", "vk-thread2")
DRILLS = {f"{api}-{name}": (run, api) for api in ("gl", "vk")
          for name, run in (("lifetime", run_lifetime), ("stereo", run_stereo), ("restricted", run_restricted), ("selftest", run_selftest), ("pure", run_pure),
                            ("editor", run_editor))}
DRILLS.update({f"{name}-reuse": (run_reuse, name) for name in REUSE})


STOCK_TICS = 180
STOCK_LAUNCHES = 6
# Maps that let the player walk from the start: elsewhere a scene holds the camera.
STOCK_MAPS = ("game/airdefense1", "game/hub2", "game/storage2")
# The last set follows others that ran with profiles on, so it is also the
# picture after switching them off live.
STOCK_OFF = {**MAPPED, "r_lightProfiles": "0"}
STOCK_SETS = {
    "gl": {"stencil": STENCIL, "mapped": MAPPED, "haze": {**MAPPED, **HAZE}, "modern": {**MODERN, **STENCIL}, "off": STOCK_OFF},
    "vk": {"stencil": STENCIL, "mapped": MAPPED, "haze": {**MAPPED, **HAZE},
           "clustered": {**MAPPED, "r_vkClusteredForwardPlus": "2"}, "hybrid": {**MAPPED, **TRACED, "r_rayTracing": "1"}, "off": STOCK_OFF},
}


def stock_views(basepath: Path, name: str, count: int = 5) -> list[str]:
    """Eye positions where the map keeps its people, facing a different way each time."""
    text = None
    for package in sorted((basepath / "q4base").glob("*.pk4")):
        with zipfile.ZipFile(package) as archive:
            for entry in archive.namelist():
                if entry.lower() == f"maps/{name}.map":
                    text = archive.read(entry).decode("latin-1")
    if text is None:
        raise RuntimeError(f"no maps/{name}.map below {basepath}")
    origins = []
    for block in re.findall(r"\{\s*((?:\"[^\"]*\"\s+\"[^\"]*\"\s*)+)", text):
        keys = dict(re.findall(r'"([^"]*)"\s+"([^"]*)"', block))
        if keys.get("classname", "").startswith(("monster_", "char_")) and len(keys.get("origin", "").split()) == 3:
            origins.append(tuple(float(v) for v in keys["origin"].split()))
    if not origins:
        raise RuntimeError(f"{name} has no views")
    chosen = [origins[i * len(origins) // count] for i in range(min(count, len(origins)))]
    return [f"setviewpos {x:g} {y:g} {z + 68:g} 5 {(i * 105) % 360} 0" for i, (x, y, z) in enumerate(chosen)]


def run_stock(args, api: str) -> dict:
    """Every picture has to be one the baseline draws.

    A stock map also shows a few things that differ from one launch to the
    next, such as the angle of a fan. So the baseline starts again, a limited
    number of times, while a picture has not turned up; one that the candidate
    draws in its own way never does.
    """
    result = {"mode": "-".join([f"stock-{api}", *(name.split("/")[-1] for name in args.map)]), "maps": {}, "problems": []}
    sets = {name: {"r_lightProfiles": "1", **changes} for name, changes in STOCK_SETS[api].items()}
    keys = sorted({key for changes in sets.values() for key in changes})
    for name in args.map or STOCK_MAPS:
        views = stock_views(args.basepath, name)
        commands = []
        for set_name, changes in sets.items():
            usual = {**PROFILE, **(VK if api == "vk" else GL)}
            commands += [f'set {key} "{changes.get(key, usual.get(key, "0"))}"' for key in keys]
            for i, position in enumerate(views):
                commands += [position, "wait 30", f'screenshot "screenshots/{set_name}-{i}.tga"', "wait 3"]
        # One game tic a frame from the load on, and nothing that runs by the
        # clock or by chance: effects, particles and the screens in the world.
        base = {**(VK if api == "vk" else GL), "com_fixedTic": "1", "bse_enabled": "0", "r_skipGuiShaders": "1",
                "r_skipParticles": "1"}

        def launch(label: str, runtime: Path) -> tuple[dict, dict, list[str]]:
            save = args.work / "runs" / f"stock-{api}-{name.split('/')[-1]}-{label}"
            shutil.rmtree(save, ignore_errors=True)
            (save / "baseoq4").mkdir(parents=True)
            code, text, _ = client(args, save, base, commands, runtime=runtime, map_name=name, tics=STOCK_TICS)
            result["problems"] += [f"{name} {label}: exit {code}"] if code else []
            shots = {shot.stem: picture(shot) for shot in sorted((save / "baseoq4/screenshots").glob("*.tga"))}
            return ({shot: hashlib.sha256(rgb).hexdigest() for shot, rgb in shots.items()},
                    {shot: sum(rgb) / len(rgb) for shot, rgb in shots.items()}, renderer_errors(text))

        drawn, levels, errors = launch("candidate", args.runtime)
        known = {shot: set() for shot in drawn}
        base_errors, launches = 0, 0
        while launches < STOCK_LAUNCHES and (launches < 2 or any(drawn[shot] not in known[shot] for shot in drawn)):
            launches += 1
            pictures, _, lines = launch(f"baseline{launches}", args.baseline.resolve())
            base_errors = max(base_errors, len(lines))
            for shot, digest in pictures.items():
                known.setdefault(shot, set()).add(digest)
        different = sorted(shot for shot in known if drawn.get(shot) not in known[shot])
        result["maps"][name] = {"views": len(drawn), "identical": len(known) - len(different),
                                "lit": sum(level >= 0.5 for level in levels.values()),
                                "different pictures": len(set(drawn.values())), "baseline launches": launches,
                                "views the baseline draws in several ways": sorted(s for s in known if len(known[s]) > 1),
                                "renderer errors": {"candidate": len(errors), "baseline": base_errors}}
        if len(errors) > base_errors:
            result["problems"] += [f"{name}: {line}" for line in sorted(set(errors))]
        # Black frames are identical too, and so is a picture that never changes.
        if result["maps"][name]["lit"] < 0.5 * len(drawn) or len(set(drawn.values())) < len(views) + 2:
            result["problems"].append(f"{name}: the pictures show too little to compare")
        if len(drawn) != len(views) * len(sets):
            result["problems"].append(f"{name}: {len(drawn)} pictures")
        result["problems"] += [f"{name} {shot}: the baseline never draws it" for shot in different]
        print(f"     {name}: {result['maps'][name]}", flush=True)
    return result


def compare_modes(args, name: str) -> dict:
    left, right, rooms, mean_limit, p99_limit = COMPARISONS[name]
    problems, rows = [], {}
    for room in rooms:
        a, b = (picture(args.work / "runs" / mode / f"baseoq4/screenshots/{room}.tga") for mode in (left, right))
        counts = [0] * 256
        for p, q in zip(a, b):
            counts[abs(p - q)] += 1
        total, run, p99 = len(a), 0, 0
        for level, count in enumerate(counts):
            run += count
            if run >= total * 0.99:
                p99 = level
                break
        mean = sum(level * count for level, count in enumerate(counts)) / total
        rows[room] = {"mean": round(mean, 4), "p99": p99, "largest": max(i for i, c in enumerate(counts) if c)}
        if mean > mean_limit or p99 > p99_limit:
            problems.append(f"{room}: mean {mean:.3f} p99 {p99} between {left} and {right}")
    return {"mode": f"compare-{name}", "rooms": rows, "problems": problems}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", type=Path, help="the client of a staged runtime")
    parser.add_argument("--basepath", type=Path, default=Path(os.environ.get("OPENQ4_BASEPATH", r"E:\SteamLibrary\steamapps\common\Quake 4")))
    parser.add_argument("--work", type=Path, default=ROOT / ".tmp" / "light-profiles")
    parser.add_argument("--prepare", action="store_true")
    parser.add_argument("--mode", nargs="+", default=[], choices=[*MODES, *DRILLS], metavar="NAME")
    parser.add_argument("--room", nargs="+", default=[], choices=NAMES, metavar="ROOM")
    parser.add_argument("--compare", nargs="+", default=[], choices=list(COMPARISONS), metavar="NAME")
    parser.add_argument("--stock", nargs="+", default=[], choices=list(STOCK_SETS), metavar="API")
    parser.add_argument("--map", nargs="+", default=[], metavar="MAP", help="stock maps for --stock")
    parser.add_argument("--baseline", type=Path, help="a runtime built without light profiles")
    parser.add_argument("--report", action="store_true")
    parser.add_argument("--timeout", type=int, default=180)
    args = parser.parse_args()
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    if args.binary:
        args.runtime = args.binary.resolve().parent
    elif args.prepare or args.mode or args.stock:
        parser.error("--binary is required to run the engine")
    if args.stock and not args.baseline:
        parser.error("--stock compares with --baseline")
    if args.prepare:
        prepare(args)
    failed = 0
    results = args.work / "results"
    results.mkdir(exist_ok=True)
    for work, names in ((lambda n: DRILLS[n][0](args, DRILLS[n][1]) if n in DRILLS else run_mode(args, n), args.mode),
                        (lambda n: run_stock(args, n), args.stock),
                        (lambda n: compare_modes(args, n), args.compare)):
        for name in names:
            result = work(name)
            (results / f"{result['mode']}.json").write_text(json.dumps(result, indent=1) + "\n")
            print(f"{'FAIL' if result['problems'] else 'ok  '} {result['mode']} {result.get('seconds', '')}")
            for room, row in result.get("rooms", {}).items():
                print("   ", room, {k: v for k, v in row.items() if k != "sha256"})
            for problem in result["problems"][:20]:
                print("    !", problem)
            failed += bool(result["problems"])
    if args.report:
        for path in sorted(results.glob("*.json")):
            result = json.loads(path.read_text())
            print(f"{'FAIL' if result['problems'] else 'ok  '} {result['mode']}")
            failed += bool(result["problems"])
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
