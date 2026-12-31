#!/usr/bin/env python3
"""The copies, loads and passes that the end of a frame no longer makes, and the
conditions under which each of them still has to be made."""

from __future__ import annotations

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
VULKAN = ROOT / "src/renderer/Vulkan"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8").replace("\r\n", "\n")


def body(source: str, signature: str) -> str:
    start = -1
    while (start := source.find(signature, start + 1)) >= 0:
        brace, end = source.find("{", start), source.find(";", start)
        if 0 <= brace and (end < 0 or brace < end):
            break
    if start < 0:
        raise AssertionError(f"no definition of {signature}")
    depth = 0
    for index in range(brace, len(source)):
        depth += {"{": 1, "}": -1}.get(source[index], 0)
        if depth == 0:
            return source[start:index + 1]
    raise AssertionError(f"unbalanced body: {signature}")


def require(source: str, *needles: str) -> None:
    for needle in needles:
        if needle not in source:
            raise AssertionError(f"missing: {needle}")


def ordered(source: str, *needles: str) -> None:
    at = 0
    for needle in needles:
        found = source.find(needle, at)
        if found < 0:
            raise AssertionError(f"missing or out of order: {needle}")
        at = found + len(needle)


def check_overwritten_targets(post: str) -> None:
    require(body(post, "static bool VK_Post_BindOverwritten("), "r_vkPostTargetLoadReference")
    for user in ("static bool VK_Post_ExecuteSteps(", "static bool VK_Post_DrawBloomStep(", "VK_Post_DofStep("):
        require(body(post, user), "VK_Post_BindOverwritten( ")
    # the scene is given up only by a draw that is sure to replace all of it
    require(body(post, "static bool VK_Post_DrawBloom("),
            "VK_Post_ViewCoversTarget( viewDef, sceneTarget,", "VK_Post_PreservesPortalSky( viewDef, sceneTarget )")


def check_waiting_tone_map(post: str, executor: str, backend: str) -> None:
    require(body(post, "static bool VK_Post_ToneMapCanWait("), "vkToneMap.resolveSource != sceneTarget",
            "from->GetOpts().format == to->GetOpts().format", "from->GetUploadWidth() == to->GetUploadWidth()",
            "from->GetOpts().numMSAASamples > 1")
    require(body(post, "void VK_PostProcess_PlanToneMapResolve("), "RC_RESOLVE_MSAA", "r_vkDeferToneMapResolve.GetBool()")
    ordered(backend, "VK_PostProcess_PlanToneMapResolve(", "VK_GuiExecutor_Draw3DView( cmd->viewDef );")
    ordered(backend, "VK_Exec_ResolveRenderTargets(", "VK_PostProcess_FlushToneMap();")
    # whoever opens or copies the scene first gets the finished picture
    begin = body(executor, "bool VK_Exec_BeginMainRendering( bool clearColorDepth )")
    ordered(begin, "VK_PostProcess_ToneMapWaits( vkExec.activeRenderTexture )", "vkExec.mainScopeOpen = true;",
            "VK_PostProcess_DrawWaitingToneMap( colorLoadOp == VK_ATTACHMENT_LOAD_OP_LOAD );")
    require(body(executor, "bool VK_Exec_CopyRender("), "VK_PostProcess_ToneMapWaits( vkExec.activeRenderTexture )")
    resolve = body(executor, "bool VK_Exec_ResolveRenderTargets(")
    ordered(resolve, "destination.samples != VK_SAMPLE_COUNT_1_BIT", "VK_PostProcess_ResolveToneMap(", "VK_Exec_EndMainRendering();",
            "i = colorDrawn ? 1 : 0")
    ordered(resolve, "if ( resumeScope ) {", "VK_Exec_BeginMainRendering( false );", "return depthResolved;")


def check_scene_swap(post: str, image: str) -> None:
    swap = body(image, "bool idImage::SwapStorage(")
    for field in ("format", "usage", "samples", "width", "height", "numMips", "numLayers", "viewType", "sampler"):
        require(swap, f"a->{field} != b->{field}")
    require(swap, "storageGeneration++;", "other.storageGeneration++;")
    require(body(post, "static idImage *VK_Post_TakeScene("), "r_vkSwapSceneForToneMap.GetBool()",
            "entry->samples != VK_SAMPLE_COUNT_1_BIT", "entry->materialSampleFlipY")
    bloom = body(post, "static bool VK_Post_DrawBloom(")
    ordered(bloom, "overwritesTarget ? VK_Post_TakeScene( viewDef, sceneTarget ) : NULL", "VK_Post_SwapScene( target, image )",
            "VK_Post_CaptureScene( viewDef,", "taken.image = NULL;")


def check_bloom_format(post: str) -> None:
    formats = read(ROOT / "src/renderer/ImageOpts.h")
    # a cached image file must never name a format that only render targets use
    ordered(formats, "FMT_R11G11B10F = 22", "#define FMT_MAX_VALID		FMT_BC6H_SF16")
    require(body(post, "static textureFormat_t VK_Post_BloomFormat("), "VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT",
            "VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT", "r_vkBloomPackedFormat.GetBool()")
    # a device may cut the missing mantissa bits off, which tints wide glows
    for shader in ("blur", "downsample", "extract"):
        require(read(VULKAN / f"shaders/post_bloom_{shader}.frag"), '#include "bloom_stored.glsl"', "outColor = vec4( BloomStored( ")


def check_captures_on_demand(executor: str) -> None:
    require(read(ROOT / "src/renderer/RenderSystem_init.cpp"), 'r_postProcessCaptureOnDemand( "r_postProcessCaptureOnDemand", "1"')
    ordered(body(executor, "void VK_GuiExecutor_Draw3DView("), "needsCurrentRender = !r_postProcessCaptureOnDemand.GetBool();",
            "VK_Exec_MaterialUsesCurrentRender( material )", "if ( needsCurrentRender && !backEnd.currentRenderCopied ) {")
    require(body(executor, "static bool VK_Exec_MaterialUsesCurrentRender("), "MF_NEED_CURRENT_RENDER", "VK_Exec_StageUsesCurrentRender(")


def check_window_and_game(backend: str) -> None:
    # the game sets SMAA state between leaving the window and binding its first target
    ordered(backend, "nextUse->commandId == RC_SET_POSTPROCESS_SOURCE_SIZE", "nextUse->commandId == RC_SET_POSTPROCESS_SOURCE_COLOR_SPACE",
            "nextUse->commandId == RC_SET_POSTPROCESS_SMAA_QUALITY", "const bool windowUnused = nextUse != NULL",
            "VK_Exec_SetRenderTarget( NULL, 0, true, nextIsCopy || windowUnused,")
    game = read(ROOT / "src/game/Game_render.cpp")
    require(game, "CreateRenderTexture(albedoImage, NULL, NULL);")
    if "_postProcessDepth" in game:
        raise AssertionError("the post targets have no depth image")
    # A request the renderer refuses costs a full-screen pass and a depth
    # resolve every frame: the game may ask for the temporal resolve only for
    # effects that the renderer still draws there.
    leaves = set(re.findall(r"r_renderer(FroxelVolumetrics|SSR|SSGI)\b", body(game, "static bool openQ4_AdvancedScreenSpaceRequested(")))
    tail = body(read(ROOT / "src/renderer/TemporalPresentation.cpp"),
                "static advancedScreenSpaceConfig_t R_TemporalPresentation_BuildAdvancedScreenSpaceConfig(")
    if leaves != set(re.findall(r"r_renderer(FroxelVolumetrics|SSR|SSGI)\b", tail)) or not leaves:
        raise AssertionError(f"the game asks for a temporal resolve for {sorted(leaves)}, the renderer draws other effects there")
    # the last SMAA pass is the picture only when nothing is left to do to it
    ordered(game, "const bool present = g_renderDirectPostAA.GetBool()", "!temporalResolveCandidate && !activeSplitViewValid",
            "gameRender.renderTargetWidth == screenWidth && gameRender.renderTargetHeight == screenHeight",
            "== gameRender.noPostProcessMaterial;", "postAASchedule.effectiveMode, present )")


def main() -> None:
    post, executor = read(VULKAN / "vk_PostProcess.cpp"), read(VULKAN / "vk_GuiExecutor.cpp")
    backend = read(VULKAN / "vk_Backend.cpp")
    check_overwritten_targets(post)
    check_waiting_tone_map(post, executor, backend)
    check_scene_swap(post, read(VULKAN / "vk_Image.cpp"))
    check_bloom_format(post)
    check_captures_on_demand(executor)
    check_window_and_game(backend)
    print("vk_post_chain: ok")


if __name__ == "__main__":
    main()
