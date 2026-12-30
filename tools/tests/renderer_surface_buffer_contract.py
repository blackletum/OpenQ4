#!/usr/bin/env python3
"""Static contracts of the surface buffer (REN-23).

The two backends draw the buffer and its occlusion with the same shader text,
and what one side writes the other side reads by agreed numbers. This holds
them together, and keeps the feature opt-in: its CVars default to nothing
drawn, and a view that declines it uses the occlusion it always had.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SHADERS = ROOT / "src" / "renderer" / "Vulkan" / "shaders"
PROGRAMS = ROOT / "content" / "baseoq4" / "pak0" / "glprogs"
RENDERER = ROOT / "src" / "renderer"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n")


def body(text: str, mark: str, label: str) -> str:
    begin, end = f"// [{mark}]", f"// [/{mark}]"
    assert text.count(begin) == 1 and text.count(end) == 1, f"{label}: {begin} and {end} once each"
    return text[text.index(begin) : text.index(end)]


def function(text: str, signature: str, label: str) -> str:
    start = text.find(signature)
    assert start >= 0, f"{label}: no {signature!r}"
    depth = 0
    for index in range(text.index("{", start), len(text)):
        depth += {"{": 1, "}": -1}.get(text[index], 0)
        if depth == 0:
            return text[start : index + 1]
    raise AssertionError(f"{label}: {signature!r} does not end")


def require(text: str, token: str, label: str) -> None:
    assert token in text, f"{label}: missing {token!r}"


def validate_shared_shader_text() -> None:
    for name, mark in (("surface_buffer", "surface-buffer-body"), ("surface_ao", "surface-ao-body"), ("surface_ssr", "surface-ssr-body")):
        vulkan = body(read(SHADERS / f"{name}.glsl"), mark, f"{name}.glsl")
        opengl = body(read(PROGRAMS / f"{name}.fs"), mark, f"{name}.fs")
        assert vulkan == opengl, f"{name}.glsl and {name}.fs differ between their marks"
    # Both compute programs build the levels that the OpenGL passes draw.
    occlusion = read(SHADERS / "surface_ao.glsl")
    for path in (SHADERS / "surface_depth.comp", RENDERER / "draw_surfacebuffer.cpp"):
        for signature in ("float LinearizeDepth( float depth )", "float FilterDepthBlock( vec4 depths, float radius )"):
            assert function(occlusion, signature, "surface_ao.glsl") \
                == function(read(path), signature, path.name).replace("pc.depthInfo", "depthInfo"), \
                f"{path.name}: {signature} differs from surface_ao.glsl"
    # A dispatch waits for the last eye's or frame's reads only where it is told to.
    dispatch = function(read(RENDERER / "draw_surfacebuffer.cpp"), "static void RB_SurfaceBuffer_DispatchPyramid(", "draw_surfacebuffer.cpp")
    assert 0 < dispatch.find("glMemoryBarrier( GL_SHADER_IMAGE_ACCESS_BARRIER_BIT );") < dispatch.find("glDispatchCompute(") \
        < dispatch.find("glMemoryBarrier( GL_TEXTURE_FETCH_BARRIER_BIT"), "draw_surfacebuffer.cpp: the dispatch needs a barrier on either side"
    # The passes read one buffer: its texels and the pyramid mean one thing.
    reflection = read(SHADERS / "surface_ssr.glsl")
    for signature in ("vec2 EncodeOctahedral( vec3 n )", "vec3 DecodeOctahedral( vec2 e )", "float SurfaceKind( vec4 surface )",
                      "float AxisSlope( float centre, float before, float after )", "vec2 DepthSlope( ivec2 pixel, float viewDepth )"):
        assert function(occlusion, signature, "surface_ao.glsl") == function(reflection, signature, "surface_ssr.glsl"), \
            f"surface_ssr.glsl: {signature} differs from surface_ao.glsl"
    # The light grid decodes the bent normal alike; only the texture fetch differs.
    signature = "vec3 BentNormal( vec3 normal )"
    decoders = [re.sub(r"vec4 field = [^;]+;", "", function(read(path), signature, path.name))
                for path in (SHADERS / "lightgrid_indirect.frag", PROGRAMS / "lightgrid_indirect.fs")]
    assert decoders[0] == decoders[1], "lightgrid_indirect: BentNormal differs between the backends"


def validate_agreed_numbers() -> None:
    core = read(RENDERER / "SurfaceBufferCore.h")
    kinds = re.findall(r"\b(SURFACE_KIND_\w+) = (\d+)", core)
    assert kinds == [("SURFACE_KIND_NONE", "0"), ("SURFACE_KIND_STATIC", "1"), ("SURFACE_KIND_MOVING", "2"),
                     ("SURFACE_KIND_WEAPON", "3")], "SurfaceBufferCore.h: the shaders count on these surface kinds"
    environment = read(SHADERS / "pbr_environment.glsl")
    # Without bent normals the pipeline compiles to the program it always was.
    require(environment, "layout(constant_id = 0) const bool kBentNormals = false;", "pbr_environment.glsl")
    require(read(RENDERER / "Vulkan" / "vk_GuiExecutor.cpp"), "static const vkPostSpecInfo_t vkBentNormalSpec = { 1, { 1, 0, 0, 0 } };",
            "vk_GuiExecutor.cpp")
    require(read(RENDERER / "Vulkan" / "vk_Interactions.cpp"),
            "const bool bentNormals = screenAOField && VK_PostProcess_SSAOFieldBent( viewDef );", "vk_Interactions.cpp")
    # Automatic materials light their surfaces too: the buffer holds them, on both backends.
    require(read(RENDERER / "Vulkan" / "vk_SurfaceBuffer.cpp"), "const bool native = VK_PBR_LitOpaqueSurface( surf );", "vk_SurfaceBuffer.cpp")
    require(read(RENDERER / "draw_surfacebuffer.cpp"), "const bool native = material->HasPBR() && RB_GLPBR_SurfaceOwned( surf );",
            "draw_surfacebuffer.cpp")
    hooks = read(RENDERER / "Vulkan" / "vk_ExecutorHooks.h")
    bases = sorted(int(value) for value in re.findall(r"VK_EXTRA_KIND_\w+_BASE\s*=\s*(\d+)", hooks))
    assert bases and all(b - a >= 16 for a, b in zip(bases, bases[1:])) and bases[-1] == 112, \
        "vk_ExecutorHooks.h: pipeline kinds of two owners overlap"


def validate_reflection_numbers() -> None:
    """The reflection shader and SurfaceBufferCore.h hold the same constants."""
    core, shader = read(RENDERER / "SurfaceBufferCore.h"), read(SHADERS / "surface_ssr.glsl")
    taps = int(re.search(r"SURFACE_REFLECTION_BLUR_TAPS = (\d+)", core).group(1))
    blur = float(re.search(r"SURFACE_REFLECTION_MAX_BLUR = ([0-9.]+)f", core).group(1))
    require(shader, f"spread = min( spread, {blur:.1f} ) / {taps:.1f};", "surface_ssr.glsl")
    require(shader, f"for ( int i = 0; i < {2 * taps}; ++i ) {{\n\t\tint step = i < {taps} ? i - {taps} : i - {taps - 1};", "surface_ssr.glsl")
    require(shader, "float facing = 0.04 + 0.92 * metalness;", "surface_ssr.glsl")
    require(core, "0.04f + 0.92f * Clamp( metalness, 0.0f, 1.0f )", "SurfaceBufferCore.h")
    owners = [read(RENDERER / name) for name in ("draw_surfacebuffer.cpp", "Vulkan/vk_SurfaceBuffer.cpp")]
    assert all("R_SurfaceBuffer_ReflectionBlock( viewDef, " in owner for owner in owners), "both owners fill the shared reflection block"


def validate_opt_in() -> None:
    shared = read(RENDERER / "SurfaceBuffer.cpp")
    for name, default in (("r_surfaceBuffer", "0"), ("r_surfaceBufferDebug", "0"), ("r_gtaoTemporal", "0")):
        require(shared, f'idCVar {name}( "{name}", "{default}",', "SurfaceBuffer.cpp")
    decline = function(shared, "int R_SurfaceBuffer_Decline( const viewDef_t *viewDef )", "SurfaceBuffer.cpp")
    first = decline[decline.index("{") + 1 :].lstrip()
    assert first.startswith("if ( !r_surfaceBuffer.GetBool() ) {"), "R_SurfaceBuffer_Decline: r_surfaceBuffer 0 must decide first"
    # A declined view goes on to the occlusion it always had.
    gl = read(RENDERER / "draw_common.cpp")
    vk = read(RENDERER / "Vulkan" / "vk_GuiExecutor.cpp")
    require(gl, "const bool surfaceField = RB_SurfaceBuffer_DrawView( drawSurfs, numDrawSurfs, modernDepthSkipped );", "draw_common.cpp")
    require(gl, "if ( !surfaceField ) {\n\t\t\tRB_PrepareSSAOIndirectField();", "draw_common.cpp")
    require(vk, "bool ssaoFieldPrepared = VK_SurfaceBuffer_DrawView( viewDef, drawSurfs, numDrawSurfs, surfaceStateChanged );",
            "vk_GuiExecutor.cpp")
    require(vk, "if ( !ssaoFieldPrepared && worldDepthCaptures != 0 && VK_PostProcess_PrepareSSAOField( viewDef ) ) {", "vk_GuiExecutor.cpp")
    # The presentation tail keeps its own reflections unless the passes drew the view's.
    require(gl, "AdvancedScreenSpaceCore_Pack( RB_SurfaceBuffer_DrewReflections( command.viewDef )", "draw_common.cpp")
    require(vk, "AdvancedScreenSpaceCore_Pack( VK_SurfaceBuffer_DrewReflections( command.viewDef )", "vk_GuiExecutor.cpp")
    sources = read(ROOT / "tools" / "build" / "meson_sources.py")
    assert sources.count('"src/renderer/draw_surfacebuffer.cpp"') == 2, \
        "meson_sources.py: the OpenGL owner stays out of the Vulkan and OpenGL ES modules"


GLSL_BUILTINS = set(
    "abs all any ceil clamp cross dFdx dFdy dot equal exp exp2 float floor fract fwidth greaterThan greaterThanEqual int "
    "inversesqrt length lessThan lessThanEqual log log2 mat3 max min mix mod normalize pow reflect sign sin smoothstep "
    "sqrt step texture texture2D texture2DLod texture3D textureCube textureLod textureSize vec2 vec3 vec4 ivec2 ivec3 "
    "bool bvec2 bvec3 cos texelFetch ftransform isinf isnan texture2DProj transpose".split())


def validate_embedded_pbr_calls() -> None:
    """Every function the OpenGL PBR programs call exists in some GLSL library.

    Their text is compiled by the driver, and only in a scene with PBR
    materials: a name that no library defines loses all their ambient light.
    """
    source = read(RENDERER / "draw_pbr.cpp")
    # Its own GLSL, that of the libraries whose headers it includes, and that of
    # the shadow receivers its lighting is spliced into.
    defined = set(re.findall(r"\b(?:float|vec[234]|mat3|bool|int|void)\s+(\w+)\s*\(", source))
    for name in re.findall(r'(?m)^#include "([^"]+)"', source):
        library = read(RENDERER / name)
        defined.update(re.findall(r"\b(\w+)\s*\(", library) + re.findall(r"#define\s+(\w+)", library))
    defined.update(re.findall(r"#define\s+(\w+)", source))
    for name in ("shadow_interaction.fs", "shadow_point_interaction.fs"):
        defined.update(re.findall(r"\b(?:float|vec[234])\s+((?:Evaluate|Sample)\w+)\s*\(", read(PROGRAMS / name)))
    code = re.sub(r"/\*.*?\*/|^\s*//[^\n]*", "", source, flags=re.S | re.M)
    text = "\n".join(literal for literal in re.findall(r'"((?:[^"\\]|\\.)*)"', code) if ";" in literal or "{" in literal or "?" in literal)
    called = set(re.findall(r"\b([A-Za-z_]\w*)\s*\(", text)) - {"if", "for", "while", "return", "defined"}
    unknown = sorted(name for name in called - defined - GLSL_BUILTINS)
    assert not unknown, f"draw_pbr.cpp: GLSL calls functions nothing defines: {', '.join(unknown)}"


def main() -> int:
    try:
        validate_shared_shader_text()
        validate_agreed_numbers()
        validate_reflection_numbers()
        validate_opt_in()
        validate_embedded_pbr_calls()
    except AssertionError as error:
        print(f"renderer_surface_buffer_contract: FAILED - {error}")
        return 1
    print("renderer_surface_buffer_contract: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
