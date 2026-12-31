#!/usr/bin/env python3
"""Static contracts of the Vulkan volumetric march and the async compute queue.

The march has two paths, a draw per light stage and one compute dispatch per
view, and the dispatch may run on the compute queue while the graphics queue
shades the view (VK-09). This holds the shader and the CPU side to one record
layout, and keeps the parts that order the two queues: which images are shared,
where the march starts, where the graphics queue waits, and what happens when a
view ends without its composite.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
VULKAN = ROOT / "src" / "renderer" / "Vulkan"
SHADERS = VULKAN / "shaders"
TEST = "renderer_vulkan_async_volumetrics.py"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n")


def function(text: str, signature: str) -> str:
    start = text.find(signature)
    assert start >= 0, f"no {signature!r}"
    depth = 0
    for index in range(text.index("{", start), len(text)):
        depth += {"{": 1, "}": -1}.get(text[index], 0)
        if depth == 0:
            return text[start : index + 1]
    raise AssertionError(f"{signature!r} does not end")


def require(text: str, token: str, label: str) -> None:
    assert token in text, f"{label}: missing {token!r}"


def ordered(text: str, tokens: tuple[str, ...], label: str) -> None:
    position = -1
    for token in tokens:
        found = text.find(token, position + 1)
        assert found >= 0, f"{label}: {token!r} is missing or out of order"
        position = found


def struct_floats(text: str, start: str, end: str) -> int:
    """32-bit members of a C structure of float and int arrays."""
    body = text[text.index(start) : text.index(end)]
    total = 0
    for dimensions in re.findall(r"^\s*(?:float|int32_t|uint32_t)\s+\w+((?:\[ \w+ \])*);", body, re.M):
        count = 1
        for size in re.findall(r"\[ (\w+) \]", dimensions):
            count *= 4 if size == "VOLUMETRIC_MAX_CASCADES" else int(size)
        total += count
    return total


def block_floats(text: str, start: str, end: str) -> int:
    """32-bit members of a GLSL block of vec4 and mat4."""
    body = re.sub(r"//.*", "", text[text.index(start) : text.index(end, text.index(start))])
    total = 0
    for kind, size in re.findall(r"\b(mat4|vec4)\s+\w+(?:\[(\d+)\])?;", body):
        total += {"mat4": 16, "vec4": 4}[kind] * int(size or 1)
    return total


def validate_records() -> None:
    header = read(VULKAN / "vk_VolumetricCompute.h")
    inject = read(SHADERS / "volumetric_inject.glsl")
    march = read(SHADERS / "volumetric_march.comp")
    for name, shader in (("MARCHES", "MARCHES"), ("SHADOWS", "SHADOWS"), ("MAPS", "MAPS"), ("CUBES", "CUBES")):
        cpu = re.search(rf"VK_VOLUMETRIC_MAX_{name} = (\d+)u;", header)
        gpu = re.search(rf"VOL_MAX_{shader} = (\d+)u;", march)
        assert cpu and gpu and cpu[1] == gpu[1], f"VK_VOLUMETRIC_MAX_{name} differs from the shader's"
    for struct, block, end in (
        ("vkVolumetricPush", "VolumetricPushConstants {", "#if defined(VOL_COMPUTE)\n};"),
        ("vkVolumetricBlock", "uniform VolumetricBlock {", "#if defined(VOL_COMPUTE)\n};"),
        ("vkVolumetricShadowBlock", "uniform VolumetricShadowBlock {", "#if defined(VOL_COMPUTE)\n};"),
    ):
        cpu = struct_floats(header, f"typedef struct {struct}_s {{", f"}} {struct}_t;")
        gpu = block_floats(inject, block, end)
        assert cpu == gpu > 0, f"{struct}_t has {cpu} members, its shader block {gpu}"
    records = inject[inject.index("struct VolumetricMarchRecord {") :]
    ordered(records, ("VolumetricBlock block;", "VolumetricPushConstants fog;", "ivec4 rect;", "uvec4 refs;"), "march record")
    ordered(header[header.index("typedef struct vkVolumetricMarchGpu_s") :],
            ("vkVolumetricBlock_t	block;", "vkVolumetricPush_t	fog;", "rect[ 4 ];", "refs[ 4 ];"), "vkVolumetricMarchGpu_t")
    # the view's targets: 1 haze, 2 fog
    ordered(header, ("VK_VOLUMETRIC_TARGET_HAZE = 1", "VK_VOLUMETRIC_TARGET_FOG = 2"), "target bits")
    require(march, "(view.targets & 1u) != 0u", "haze target")
    require(march, "(view.targets & 2u) != 0u", "fog target")
    # every target texel carries the view depth the composite weighs it by
    require(march, "vec4(haze, viewZ)", "stored depth")
    composite = read(SHADERS / "volumetric_composite.frag")
    for shader in (march, composite, read(SHADERS / "volumetric_depth.frag")):
        require(shader, "VolumetricViewZ(", "one conversion from depth to distance")


def validate_paths() -> None:
    post = read(VULKAN / "vk_PostProcess.cpp")
    draw = function(post, "void VK_PostProcess_DrawVolumetricLights(")
    ordered(draw, ("vkVolumetric.marched", "VK_Post_VolumetricGather(", "VK_Post_VolumetricMarchCompute(",
                   "VK_Post_VolumetricMarchDraw("), "the draws take over what compute declines")
    # both paths pack a stage's constants in one place
    assert post.count("VK_Post_VolumetricStageBlock( ") >= 3, "draws and records must share their constants"
    march = function(post, "static bool VK_Post_VolumetricMarchCompute(")
    ordered(march, ("const volumetricViewStats_t before = state.stats;", "VK_VolumetricCompute_Dispatch(",
                    "VK_Exec_BeginMainRendering( false )", "state.stats = before;"), "a declined dispatch leaves no trace")
    require(function(post, "static bool VK_Post_VolumetricComputeLights("), "cand.kind == VOLUMETRIC_SHADOW_RT", "ray queries stay with the draws")
    depth = function(post, "static bool VK_Post_VolumetricDepth(")
    ordered(depth, ("state.depthSerial == VK_Exec_CurrentDepthSerial()", "VK_Exec_CaptureViewDepth( viewDef )",
                    "VK_Post_CaptureDepth( "), "one depth copy per view where the shared one serves")


def validate_queues() -> None:
    device = read(VULKAN / "VulkanDevice.cpp")
    post = read(VULKAN / "vk_PostProcess.cpp")
    compute = read(VULKAN / "vk_VolumetricCompute.cpp")
    executor = read(VULKAN / "vk_GuiExecutor.cpp")
    lights = function(read(VULKAN / "vk_Interactions.cpp"), "void VK_Interactions_DrawLights( const viewDef_t *viewDef ) {")
    ordered(lights, ("VK_ShadowMap_RenderAtlas( viewDef )", "VK_DetermineLightScale();", "VK_PostProcess_KickVolumetrics( viewDef );",
                     "cmd = VK_Exec_ActiveCmd();", "VK_Clustered_DrawPreparedView("), "the march starts between shadow maps and shading")
    ordered(executor, ("~volumetricJoin_t() { VK_PostProcess_JoinVolumetrics( false ); }", "VK_Interactions_DrawLights( viewDef );",
                       "VK_PostProcess_JoinVolumetrics( true );", "VK_PostProcess_CompositeVolumetrics( viewDef )"),
            "the graphics queue waits before the composite, and on any other way out")
    join = function(post, "void VK_PostProcess_JoinVolumetrics( bool split ) {")
    assert join.count("VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT") == 2, "later passes overwrite what the march reads, at any stage"
    require(function(post, "static bool VK_Post_DrawSSAO( "), "asyncSSAOValue > vkPostJoinedComputeValue", "SSAO does not wait twice")
    submit = function(compute, "static bool VK_VolumetricCompute_Submit(")
    ordered(submit, ("!vkVolCompute.sharedMaps || vkVolCompute.unsharedImage != NULL", "VK_AsyncCompute_SplitsLeft( ", "VK_Device_BeginAsyncComputeCmd( slot )",
                     "VK_Exec_FlushGraphicsSegmentForAsyncCompute( true, graphicsValue )", "VK_Device_SubmitAsyncComputeCmd( "),
            "a march that cannot run beside the shading is declined before it costs a split")

    # An exclusive image must never reach the other queue family.
    shadow = read(VULKAN / "vk_ShadowMap.cpp")
    depth_images = shadow.count("ici.format = vkCtx.shadowDepthFormat;")
    assert depth_images == shadow.count("VK_Device_ApplyVolumetricImageSharing( ici, queueFamilies );") >= 4, \
        "every image a shadow map can live in must be shared alike"
    allocate = function(read(VULKAN / "vk_Image.cpp"), "void idImage::AllocImage( void )")
    ordered(allocate, ("VK_Device_ApplyVolumetricImageSharing( ici, asyncComputeFamilies );",
                       "entry.sharedWithCompute = lightImage && VK_Device_ShadowMapsSharedWithCompute();"), "light images")
    # An upload on the transfer queue passes ownership on, which a shared image has none of.
    require(device, "vkCtx.volumetricImageSharing = r_vkAsyncComputeVolumetrics.GetBool() && !wantDedicatedTransfer;", "latched sharing")
    require(function(device, "bool VK_Device_AsyncComputeVolumetricsEnabled( void ) {"), "vkCtx.volumetricImageSharing", "no march of unshared images")

    # r_vkAsyncComputeLoopback replaces the compute queue by the graphics queue.
    require(device, "const bool wantDedicatedCompute = !loopbackCompute && selected.hasDedicatedComputeQueue", "loopback")
    require(device, "( enableLowLatency2 || wantDedicatedCompute || loopbackCompute );", "loopback needs timeline semaphores as well")
    require(device, 'static idCVar r_vkAsyncComputeLoopback( "r_vkAsyncComputeLoopback", "0"', "loopback is a test setting")

    # One set of images and descriptors per frame slot and splitscreen seat. The
    # seats stay on the graphics queue until two of them have been qualified there.
    kick = function(post, "bool VK_PostProcess_KickAsyncSSAO( const viewDef_t *viewDef ) {")
    require(kick, "viewDef == NULL || viewDef->splitscreenActive", "splitscreen seats stay on the graphics queue")
    for name in ("computeSets", "resolveSets", "qtrPack", "occlusion", "filter"):
        assert f"vkPostAsyncSSAO.{name}[ slot ]" not in post, f"{name} belongs to a lane, not to a frame slot"


def validate_timing() -> None:
    device = read(VULKAN / "VulkanDevice.cpp")
    timing = read(VULKAN / "VulkanGpuFrameTiming.cpp")
    executor = read(VULKAN / "vk_GuiExecutor.cpp")
    tags = set()
    for path in VULKAN.glob("*.cpp"):
        tags |= set(re.findall(r'"(async\.\w+)"', read(path)))
    names = re.search(r"vkAsyncWorkloadNames\[\] = \{(.*?)\};", timing, re.S)
    assert names, "no compute queue workload names"
    missing = tags - set(re.findall(r'"([^"]+)"', names[1]))
    assert not missing, f"compute queue workloads without a time of their own: {sorted(missing)}"
    require(function(device, "VkCommandBuffer VK_Device_BeginAsyncComputeCmd( int slot ) {"), "VK_AsyncComputeTiming_Begin(", "begin stamp")
    require(function(device, "uint64_t VK_Device_SubmitAsyncComputeCmd("), "VK_AsyncComputeTiming_End(", "end stamp")
    require(function(executor, "bool VK_Exec_FlushGraphicsSegmentForAsyncCompute("), "VK_AsyncComputeTiming_Join(", "join stamp")
    for phase in ("VK_GPU_PHASE_VOLUMETRIC_MARCH", "VK_GPU_PHASE_VOLUMETRIC_COMPOSITE", "VK_GPU_PHASE_VOLUMETRIC_FOG_COMPOSITE"):
        require(executor, phase, "volumetric GPU phases")


def validate_registration() -> None:
    assert read(ROOT / "tools" / "validation" / "openq4_validate.py").count(TEST) == 1, "register the test in openq4_validate.py"
    for workflow in ("commit-validation.yml", "push-verification.yml"):
        assert read(ROOT / ".github" / "workflows" / workflow).count(TEST) == 2, f"register the test in {workflow}"


def main() -> int:
    try:
        validate_records()
        validate_paths()
        validate_queues()
        validate_timing()
        validate_registration()
    except AssertionError as error:
        print(f"renderer_vulkan_async_volumetrics: FAILED - {error}")
        return 1
    print("renderer_vulkan_async_volumetrics: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
