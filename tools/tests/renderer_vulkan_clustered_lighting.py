#!/usr/bin/env python3
"""Static contracts for Vulkan clustered lighting (VK-09).

The arithmetic itself is covered by tools/tests/native/VulkanClusteredLightingTest.cpp;
this checks how vk_ClusteredLighting.cpp, vk_Interactions.cpp and the shaders use it.
"""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[2]
VULKAN = ROOT / "src" / "renderer" / "Vulkan"
SHADERS = VULKAN / "shaders"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def body(source: str, signature: str) -> str:
    start = source.find(signature)
    require(start >= 0, f"missing function: {signature}")
    brace = source.find("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace + 1 : index]
    raise AssertionError(f"unterminated function: {signature}")


def check_phases(clustered: str, interactions: str) -> None:
    """The three phases split worldLights, so each must cover its own work and no other."""
    kick = body(clustered, "bool VK_Clustered_PrepareAndKickBinning(")
    scope = kick.index("VK_GPU_PHASE_CLUSTERED_BIN")
    require(scope < kick.index("vkCmdDispatch( gfxCmd", scope), "the bin phase must open before the inline dispatch")
    require("VK_GPU_PHASE_CLUSTERED_BIN" not in kick[: kick.index("if ( !dispatchedAsync )")],
            "the graphics timer cannot measure the async queue")

    draw = body(clustered, "bool VK_Clustered_DrawPreparedView(")
    opened, closed = draw.index("VK_GPU_PHASE_CLUSTERED_DRAW"), draw.index("drawTiming.End();")
    for token in ("vkCmdDrawIndexed(", "vkCmdExecuteCommands("):
        for match in re.finditer(re.escape(token), draw):
            require(opened < match.start() < closed, f"{token} lies outside the clustered draw phase")

    lights = body(interactions, "void VK_Interactions_DrawLights(")
    phase = lights.index("VK_GPU_PHASE_CLASSIC_INTERACTIONS")
    require(lights.index("VK_Clustered_DrawPreparedView(") < phase, "the clustered draws belong to their own phase")
    require(phase < lights.index("for ( viewLight_t *vLight = viewDef->viewLights"),
            "the classic phase must cover the light loop")


def check_tuning(clustered: str) -> None:
    """Every part of the pass has a rollback bit, and all are on."""
    enum = body(clustered, "enum {\n\tVK_CLUSTERED_TUNE_LINK_BOUNDS")
    bits = [int(value) for value in re.findall(r"VK_CLUSTERED_TUNE_\w+\s*=\s*(\d+)", "VK_CLUSTERED_TUNE_LINK_BOUNDS" + enum)]
    require(bits == [1 << index for index in range(len(bits))], f"tuning bits must be consecutive: {bits}")
    declared = re.search(r'r_vkClusteredTuning\(\s*"r_vkClusteredTuning",\s*"(\d+)".*?,\s*0,\s*(\d+)\s*\);', clustered, re.S)
    require(declared is not None, "r_vkClusteredTuning is not declared")
    require(int(declared.group(1)) == int(declared.group(2)) == sum(bits), "r_vkClusteredTuning must default to all parts")


def check_shader_constants(math: str) -> None:
    """The specialization bits are written once in C++ and once in GLSL."""
    common = read(SHADERS / "clustered_interaction_common.glsl")
    names = {
        "PROJ_SHADOW": "HasProjShadow", "POINT_SHADOW": "HasPointShadow", "MOMENTS": "HasMoments",
        "CONTACT_SHADOWS": "HasContactShadows", "EXTRAS": "HasExtras", "USE_SUBGROUP": "UseSubgroup",
        "DISCARD_UNLIT": "DiscardUnlit", "LIGHT_SHAPING": "LightShaping",
        "PASS_ROUNDING": "PassRounding",
    }
    cpp = dict(re.findall(r"VK_CLUSTERED_SPEC_(\w+)\s*=\s*1u << (\d+);", math))
    glsl = dict(re.findall(r"kSpecBit(\w+)\s*=\s*1u << (\d+);", common))
    for cpp_name, glsl_name in names.items():
        require(cpp.get(cpp_name) is not None and cpp.get(cpp_name) == glsl.get(glsl_name),
                f"specialization bit {cpp_name} differs between C++ and GLSL")


def check_record_blocks(clustered: str, math: str) -> None:
    """The per-light records are uniform blocks, read directly: a choice between two buffers per
    read made the drivers keep far more registers alive (NVIDIA) and spill to memory (Intel)."""
    common = read(SHADERS / "clustered_interaction_common.glsl")
    init = body(clustered, "static bool VK_Clustered_EnsureInit( void ) {")
    for binding, block, record, limit in (("1", "ClusteredLightsBuffer", "ClusteredLightRecord lights", "VK_CLUSTERED_MAX_LIGHTS"),
                                          ("2", "ClusteredShadowsBuffer", "ClusteredShadowRecord shadows", "VK_CLUSTERED_MAX_SHADOWS")):
        declared = re.search(rf"binding = {binding}, std140\) uniform {block} \{{\s*{record}\[(\d+)\];", common)
        value = re.search(rf"{limit} = (\d+)u;", math)
        require(declared is not None and value is not None and declared.group(1) == value.group(1),
                f"{block} must be a uniform block of {limit} records")
        require(f"bindings[ {binding} ].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;" in init,
                f"the layout of {block} must match the shader")


def check_unlit_pixels() -> None:
    """A pixel no light reaches leaves through one function, which may drop it before the blend."""
    common = read(SHADERS / "clustered_interaction_common.glsl")
    unlit = body(common, "void ClusteredWriteUnlit()")
    require("kSpecBitDiscardUnlit" in unlit and "discard;" in unlit, "unlit pixels must be discardable")
    for name in ("clustered_interaction_classic_body.glsl", "clustered_interaction_pbr_body.glsl"):
        source = read(SHADERS / name)
        require("ClusteredWriteUnlit();" in source, f"{name} must drop unlit pixels")
        # Zero in one target is right where the other carries the light.
        zero = re.search(r"outColor = vec4\(0\.0\);\s*(#ifdef VK_HDR_DOMAIN_MRT\s*outPBRColor = vec4\(0\.0\);|return;)", source)
        require(zero is None, f"{name} writes a zero that only costs a blend")


def check_light_vector() -> None:
    """Light and half vector come from what the classic pass interpolates, not from per-pixel geometry."""
    classic = read(SHADERS / "interaction.vert")
    for line in ("vLightVector = pc.d.x > 0.5 ? toLight : TangentSpaceVector(toLight);",
                 "vHalfAngleVector = TangentSpaceVector(normalize(toLight) + normalize(toView));"):
        require(line in classic, "the classic light vectors changed: clustered_interaction*.vert must follow them")
    for name in ("clustered_interaction.vert", "gpu_clustered_indirect.vert"):
        source = read(SHADERS / name)
        require("vToViewTangent = vec3(dot(inTangent0, toView), dot(inTangent1, toView), dot(inNormal, toView));" in source,
                f"{name} must interpolate the vector to the eye in tangent space")
        for output, value in (("vWorldTangent0", "inTangent0"), ("vWorldTangent1", "inTangent1"), ("vWorldNormal", "inNormal")):
            require(f"{output} = TransformModelVec({value}, d.modelRow0, d.modelRow1, d.modelRow2);" in source,
                    f"{name} must take {value} through the model matrix, scaled models included")
    fragment = read(SHADERS / "clustered_interaction_classic_body.glsl")
    require("vec3 toLightTangent = vToViewTangent + vec3(" in fragment and "vViewDirTangent + SafeNormalize(toLightTangent)" in fragment,
            "the clustered light vector must be built from the interpolated parts")


def check_mapped_memory(clustered: str) -> None:
    """The record buffers are write-combined: reading one back stalls the thread that records the frame."""
    draw = body(clustered, "bool VK_Clustered_DrawPreparedView(")
    for name in ("shadowsDst", "lightsDst"):
        for match in re.finditer(rf"{name}\s*\[[^\]]*\]\s*(?:\.\w+(?:\s*\[[^\]]*\])*)?\s*(==|!=|<|>|&)(?!=)", draw):
            raise AssertionError(f"{name} is read back from mapped memory: {match.group(0)}")


def check_residuals(clustered: str, interactions: str) -> None:
    """The pairs left to the classic pass are grouped once, not searched for per light."""
    draw = body(clustered, "bool VK_Clustered_DrawPreparedView(")
    require(draw.index("VK_Clustered_KeepMultipassSurfaces(") < draw.index("plan.GroupResiduals();"),
            "surfaces moved to the classic pass must be grouped with the rest")
    lights = body(interactions, "void VK_Interactions_DrawLights(")
    require("clusteredPlan.residualFirst" in lights, "the replay must use the grouped pairs")
    require("ri < clusteredPlan.residualSurfaces.Num()" not in lights, "the replay must not scan every pair per light")
    replay = lights[lights.index("auto drawResidualKind") :]
    require("VK_Inter_BeginChainDepthBounds( kind != 2 );" in replay,
            "replayed opaque pairs must use their light's depth range, as the classic chain does")


def check_modes(clustered: str, interactions: str) -> None:
    """0 = off, 1 = automatic, 2 = always; automatic must neither flicker nor wait for a compile."""
    declared = re.search(r'idCVar r_vkClusteredForwardPlus\(\s*"r_vkClusteredForwardPlus",\s*"(\d+)".*?,\s*0,\s*2,', clustered, re.S)
    require(declared is not None, "r_vkClusteredForwardPlus must be a mode from 0 to 2")
    require("mode >= 2 || VK_Clustered_AutomaticWants( viewDef )" in body(clustered, "bool VK_Clustered_ViewRequested("),
            "only the automatic mode may decline a view it could draw")
    wants = body(clustered, "static bool VK_Clustered_AutomaticWants( const viewDef_t *viewDef ) {")
    require("if ( !automatic.decided )" in wants and "governor.Frame(" in wants and "pipelinesReady" in wants,
            "a frame needs one answer, held by the governor and only given with the pipelines built")
    require("vkClusteredAutomatic.decided = false;" in body(clustered, "void VK_Clustered_BeginFrame("),
            "every frame decides again")
    require("VK_Clustered_WarmAutomatic( viewDef );" in body(interactions, "void VK_Interactions_DrawLights("),
            "a classic frame must build what the automatic mode starts with")
    draw = body(clustered, "bool VK_Clustered_DrawPreparedView(")
    require("specDebugMode, automaticMode );" in draw and "if ( pipe == VK_NULL_HANDLE && automaticMode )" in draw,
            "a missing variant is built in the background and drawn with the general one")
    executor = read(VULKAN / "vk_GuiExecutor.cpp")
    shutdown = body(executor, "void VK_GuiExecutor_Shutdown( void ) {")
    require(shutdown.index("VK_Exec_StopClusteredPipelineBuilds();") < shutdown.index("VK_Clustered_Shutdown();"),
            "the worker must stop before the shader modules go")
    occlusion = body(read(ROOT / "src" / "renderer" / "OcclusionCulling.cpp"), "static bool R_Occ_FeaturesShareTheView(")
    require("r_vkClusteredForwardPlus.GetInteger() >= 2" in occlusion,
            "the automatic mode must not switch software occlusion culling off")


def check_capabilities(clustered: str) -> None:
    """The fragment modules declare GroupNonUniformArithmetic, so a device without it cannot create them."""
    require("vkCtx.fragmentSubgroupArithmeticSupported" in body(clustered, "bool VK_Clustered_Available("),
            "clustered lighting must be unavailable without fragment subgroup arithmetic")


def main() -> None:
    clustered = read(VULKAN / "vk_ClusteredLighting.cpp")
    interactions = read(VULKAN / "vk_Interactions.cpp")
    math = read(VULKAN / "VulkanClusteredMath.h")
    check_phases(clustered, interactions)
    check_modes(clustered, interactions)
    check_capabilities(clustered)
    check_tuning(clustered)
    check_shader_constants(math)
    check_record_blocks(clustered, math)
    check_unlit_pixels()
    check_light_vector()
    check_mapped_memory(clustered)
    check_residuals(clustered, interactions)
    print("renderer_vulkan_clustered_lighting: ok")


if __name__ == "__main__":
    main()
