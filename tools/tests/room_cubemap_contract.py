#!/usr/bin/env python3
"""Room cube maps on glass (r_glassRoomCubes) and the bake that writes them.

Runs the two built-in OpenGL fragment programs in a small ARB interpreter and
compares the cube direction they look up with the same thing computed here from
the geometry: reflect the eye ray, follow it to the wall of the room, and look at
that point from where the cube was captured. Vulkan's shader is evaluated from
its own source for the same rays. Also checks that:

* a surface on, or just past, the room's bounds and a ray along an axis stay finite;
* moving the eye along a reflection leaves what the cube shows in place;
* a capture owns its file name (va() buffers are reused while its frames draw);
* the setting is off by default, off while a cube is captured, and only the
  parallax value picks the corrected programs, on both backends.
"""

from __future__ import annotations

import math
import pathlib
import random
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]
RENDERER = ROOT / "src" / "renderer"


def read(name: str) -> str:
    return (RENDERER / name).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def dot(a, b):
    return sum(x * y for x, y in zip(a[:3], b[:3]))


def unit(v):
    length = math.sqrt(dot(v, v))
    return [x / length for x in v]


def expected(low, high, capture, position, normal, eye):
    """Where the reflection meets the room, seen from the capture point."""
    ray = unit([p - e for p, e in zip(position, eye)])
    ray = [r - 2.0 * dot(ray, normal) * n for r, n in zip(ray, normal)]
    walls = [((high if r > 0 else low)[i] - position[i]) / r for i, r in enumerate(ray) if abs(r) > 1e-9]
    return unit([position[i] + min(walls) * ray[i] - capture[i] for i in range(3)])


# --- a fragment program interpreter for the instructions the two programs use

def arb_program(source: str, name: str) -> str:
    lookup = re.search(r"#define ARB2_ROOM_CUBE_LOOKUP(.*?)\n\n", source, re.S)
    body = re.search(name + r"\[\] =(.*?);\n\n", source, re.S)
    require(lookup is not None and body is not None, f"{name} is missing")
    text = body.group(1).replace("ARB2_ROOM_CUBE_LOOKUP", lookup.group(1))
    return "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', text)).replace("\\n", "\n").replace("\\t", "\t")


def run_arb(program: str, inputs: dict, textures: dict):
    require(program.startswith("!!ARBfp1.0\n") and program.endswith("END\n"), "not a fragment program")
    registers: dict[str, list[float]] = dict(inputs)
    looked_up = None
    for line in program.split("\n")[1:-2]:
        line = line.strip().rstrip(";")
        op, rest = line.split(None, 1)
        if op == "TEMP":
            for name in rest.split(","):
                registers[name.strip()] = [math.nan] * 4
            continue
        if op == "PARAM":
            name, values = rest.split("=")
            registers[name.strip()] = [float(v) for v in values.strip(" {}").split(",")]
            continue
        operands = [o.strip() for o in rest.split(",")]

        def value(text):
            negative = text.startswith("-")
            text = text.lstrip("-")
            swizzle = "xyzw"
            if text not in registers:
                text, swizzle = text.rsplit(".", 1)
                swizzle = swizzle * 4 if len(swizzle) == 1 else swizzle
            require(text in registers, f"{text} is not declared")
            picked = [registers[text]["xyzwrgba".index(c) % 4] for c in swizzle]
            return [-v for v in picked] if negative else picked

        if op == "TEX":
            at = value(operands[1])
            if operands[3] == "CUBE":
                looked_up = at[:3]
            result = textures[operands[2]]
        else:
            a = [value(o) for o in operands[1:]]
            result = {
                "MOV": lambda: a[0],
                "ABS": lambda: [abs(x) for x in a[0]],
                "ADD": lambda: [x + y for x, y in zip(*a)],
                "SUB": lambda: [x - y for x, y in zip(*a)],
                "MUL": lambda: [x * y for x, y in zip(*a)],
                "MAD": lambda: [x * y + z for x, y, z in zip(*a)],
                "MIN": lambda: [min(x, y) for x, y in zip(*a)],
                "MAX": lambda: [max(x, y) for x, y in zip(*a)],
                "CMP": lambda: [y if x < 0 else z for x, y, z in zip(*a)],
                "DP3": lambda: [dot(*a)] * 4,
                "RSQ": lambda: [1.0 / math.sqrt(abs(a[0][0]))] * 4,
                "RCP": lambda: [1.0 / a[0][0]] * 4,
            }[op]()
        target, mask = operands[0], "xyzw"
        if target not in registers and "." in target and target != "result.color":
            head, tail = target.rsplit(".", 1)
            if set(tail) <= set("xyzw"):
                target, mask = head, tail
        cell = registers.setdefault(target, [math.nan] * 4)
        registers[target] = [result[i] if "xyzw"[i] in mask else cell[i] for i in range(4)]
    return looked_up, registers["result.color"]


# --- the lookup of room_environment.frag, evaluated from its source

def vulkan_lookup(source: str):
    body = re.search(r"vec3 RoomDirection\(vec3 position, vec3 direction\) \{(.*?)\n\}", source, re.S)
    require(body is not None, "room_environment.frag has no RoomDirection")
    lines = [re.sub(r"\s+", " ", line).strip() for line in body.group(1).strip().split(";") if line.strip()]
    require(lines == [
        "vec3 at = clamp(position, env.roomLow.xyz, env.roomHigh.xyz)",
        "vec3 ray = mix(direction, vec3(1.0e-5), lessThan(abs(direction), vec3(1.0e-5)))",
        "vec3 leave = max((env.roomLow.xyz - at) / ray, (env.roomHigh.xyz - at) / ray)",
        "return at + ray * min(leave.x, min(leave.y, leave.z)) - env.roomCapture.xyz",
    ], "RoomDirection changed: change its copy in this test with it")

    def lookup(low, high, capture, position, direction):
        at = [min(max(p, l), h) for p, l, h in zip(position, low, high)]
        ray = [1e-5 if abs(d) < 1e-5 else d for d in direction]
        leave = min(max((l - a) / r, (h - a) / r) for a, r, l, h in zip(at, ray, low, high))
        return [a + r * leave - c for a, r, c in zip(at, ray, capture)]
    return lookup


def check_lookups() -> None:
    source = read("draw_arb2.cpp")
    plain = arb_program(source, "arb2RoomEnvironmentProgram")
    bumpy = arb_program(source, "arb2RoomBumpyEnvironmentProgram")
    vulkan = vulkan_lookup(read("Vulkan/shaders/room_environment.frag"))
    rng = random.Random(351)
    cube = [0.25, 0.5, 0.75, 1.0]

    def one(low, high, capture, position, normal, eye, exact=True):
        to_eye = [e - p for e, p in zip(eye, position)]
        relative = lambda v: [x - e for x, e in zip(v, eye)] + [0.0]
        # The model stands turned by a quarter about z: the plain program gets local vectors.
        rows = [[0.0, -1.0, 0.0, 0.0], [1.0, 0.0, 0.0, 0.0], [0.0, 0.0, 1.0, 0.0]]
        local = lambda v: [sum(rows[r][c] * v[r] for r in range(3)) for c in range(3)] + [0.0]
        room = {"program.local[0]": relative(low), "program.local[1]": relative(high), "program.local[2]": relative(capture)}
        got, color = run_arb(plain, {**room, "fragment.texcoord[0]": local([3.0 * n for n in normal]),
            "fragment.texcoord[1]": local(to_eye), "fragment.color": [0.5, 0.5, 0.5, 0.5],
            **{f"program.local[{3 + i}]": rows[i] for i in range(3)}}, {"texture[0]": cube})
        require(color == [0.125, 0.25, 0.375, 0.5], "the stage colour does not scale the reflection")
        # A flat normal map over a frame whose third axis is the normal.
        got_bumpy, color = run_arb(bumpy, {**room, "fragment.texcoord[0]": [0.0] * 4, "fragment.texcoord[1]": to_eye + [0.0],
            **{f"fragment.texcoord[{2 + i}]": [0.0, 0.0, normal[i], 0.0] for i in range(3)}},
            {"texture[0]": cube, "texture[1]": [0.9, 0.5, 1.0, 0.5]})
        require(color == [0.25, 0.5, 0.75, 1.0], "glass with a normal map does not show the cube as it is")
        view = unit(to_eye)
        ray = [2.0 * dot(view, normal) * n - v for n, v in zip(normal, view)]
        native = vulkan(relative(low)[:3], relative(high)[:3], relative(capture)[:3], [-x for x in to_eye], ray)
        want = expected(low, high, capture, position, normal, eye) if exact else unit(native)
        for name, direction in (("OpenGL", got), ("OpenGL bumpy", got_bumpy), ("Vulkan", native)):
            require(all(math.isfinite(x) for x in direction), f"{name}: not finite")
            off = max(abs(a - b) for a, b in zip(unit(direction), want))
            require(off < 1e-3, f"{name}: looks up {unit(direction)}, the room is at {want}")
        return want

    for _ in range(500):
        low = [rng.uniform(-4000, 4000) for _ in range(3)]
        high = [l + rng.uniform(100, 2000) for l in low]
        inside = lambda: [rng.uniform(l + 1, h - 1) for l, h in zip(low, high)]
        position, eye, capture = inside(), inside(), inside()
        normal = unit([rng.gauss(0, 1) for _ in range(3)])
        if dot(normal, [e - p for e, p in zip(eye, position)]) < 0:
            normal = [-n for n in normal]
        one(low, high, capture, position, normal, eye)

    low, high, capture = [0.0, 0.0, 0.0], [512.0, 256.0, 128.0], [256.0, 128.0, 64.0]
    # A window in the wall x = 512, seen straight on (two axes of the ray are zero).
    one(low, high, capture, [512.0, 100.0, 60.0], [-1.0, 0.0, 0.0], [300.0, 100.0, 60.0])
    # The same a little behind the wall: clamped onto it, not dropped.
    one(low, high, capture, [512.5, 100.0, 60.0], [-1.0, 0.0, 0.0], [300.0, 140.0, 70.0], exact=False)
    # Two eyes that see the same lamp in the window look up the same direction,
    # which by direction alone they would not.
    lamp = [0.0, 128.0, 100.0]
    seen = []
    for eye in ([300.0, 60.0, 40.0], [400.0, 200.0, 90.0]):
        mirrored = [2 * 512.0 - lamp[0], lamp[1], lamp[2]]
        along = (512.0 - eye[0]) / (mirrored[0] - eye[0])
        hit = [e + along * (m - e) for e, m in zip(eye, mirrored)]
        seen.append(one(low, high, capture, hit, [-1.0, 0.0, 0.0], eye))
    require(max(abs(a - b) for a, b in zip(*seen)) < 1e-6, "the lamp moves with the eye")
    require(max(abs(a - b) for a, b in zip(seen[0], unit([l - c for l, c in zip(lamp, capture)]))) < 1e-6,
            "the window does not show the lamp")


def check_wiring() -> None:
    init, select, arb, common, vk = (read(name) for name in ("RenderSystem_init.cpp", "SurfaceBuffer.cpp",
        "draw_arb2.cpp", "draw_common.cpp", "Vulkan/vk_GuiExecutor.cpp"))
    capture = init[init.index("void idRenderSystemLocal::TakeScreenshot("):]
    require(0 < capture.find("const idStr ownName( fileName );") < capture.find("fileName = ownName.c_str();")
            < capture.find("R_RenderThread_Sync("), "a capture must copy its name before it draws")
    scope = init[init.index("cubeCaptureScope_t::cubeCaptureScope_t( void ) {"):init.index("cubeCaptureScope_t::~cubeCaptureScope_t")]
    count = int(re.search(r"NUM_SETTINGS = (\d+);", init).group(1))
    require(scope.count("{ &r_") == count, "the capture scope does not hold every setting it lists")
    require('{ &r_glassRoomCubes, "0" }' in scope, "a bake would photograph the last bake")
    require('idCVar r_glassRoomCubes( "r_glassRoomCubes", "0",' in select, "room cubes on glass must stay opt-in")
    require("R_SurfaceBuffer_RoomCubePoint( world, area, ref.vieworg )" in init
            and "R_SurfaceBuffer_RoomCubePoint( world, area, surfaceRooms.points[area] )" in select,
            "the bake and the lookup must use the same capture point")
    glass = re.search(r"const bool glass = (.*?);", select, re.S).group(1)
    require("r_rendererModernQuality" in glass and "R_SurfaceBuffer_DeclineView(" in glass and "r_rendererSSR" not in glass
            and "Consumers" not in glass, "room cubes on glass must not need reflections or the surface buffer")
    parallax = select.index("viewDef->glassCubeParallax = true;")
    require(select.index("viewDef->glassCube = surfaceRooms.image;") < select.index("r_glassRoomCubes.GetInteger() < 2") < parallax,
            "only value 2 lines the reflection up")
    require("R_SurfaceBuffer_StageParallax( backEnd.viewDef, &pStage->texture )" in common
            and common.count("!room && !R_BindARBProgram( GL_FRAGMENT_PROGRAM_ARB,") == 2,
            "OpenGL must fall back on the stock programs")
    require("glassCubeBounds" in arb and arb.count("arb2RoomEnvironmentProgram }") == 1, "the OpenGL program is not registered")
    require("R_SurfaceBuffer_StageParallax( viewDef, &pStage->texture )" in vk, "Vulkan does not pick the room pipeline")


if __name__ == "__main__":
    check_lookups()
    check_wiring()
    print("room_cubemap_contract: ok")
