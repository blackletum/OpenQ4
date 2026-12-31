#!/usr/bin/env python3
"""Regression contract for Vulkan image residency: GUI draws and lit draws load what a level load purged or missed."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
TEST_PATH = "tools/tests/renderer_vulkan_gui_residency.py"


def read(relative_path: str) -> str:
    return (ROOT / relative_path).read_text(encoding="utf-8")


def require(haystack: str, needle: str, context: str) -> None:
    if needle not in haystack:
        raise AssertionError(f"Missing {needle!r} in {context}")


def require_order(haystack: str, needles: tuple[str, ...], context: str) -> None:
    previous = -1
    for needle in needles:
        position = haystack.find(needle, previous + 1)
        if position == -1:
            raise AssertionError(f"Missing {needle!r} in {context}")
        if position <= previous:
            raise AssertionError(f"Expected ordered contracts in {context}: {needles!r}")
        previous = position


def braced_body(source: str, marker: str, context: str) -> str:
    start = source.find(marker)
    if start == -1:
        raise AssertionError(f"Missing {marker!r} in {context}")
    opening_brace = source.find("{", start + len(marker))
    if opening_brace == -1:
        raise AssertionError(f"Missing opening brace after {marker!r} in {context}")

    depth = 0
    for index in range(opening_brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start : index + 1]
    raise AssertionError(f"Could not find closing brace for {marker!r} in {context}")


def validate_level_load_residency_scenario() -> None:
    session = read("src/framework/Session.cpp")
    execute_map_change = braced_body(
        session,
        "void idSessionLocal::ExecuteMapChange(",
        "map-change loading presentation",
    )
    require_order(
        execute_map_change,
        (
            "renderSystem->BeginLevelLoad();",
            "LoadLoadingGui( mapString );",
            "insideExecuteMapChange = true;",
            "ShowLoadingGui();",
            "renderSystem->EndLevelLoad();",
        ),
        "loading GUI lifetime around renderer level-load residency",
    )

    images = read("src/renderer/ImageManager.cpp")
    begin_level_load = braced_body(
        images,
        "void idImageManager::BeginLevelLoad()",
        "image level-load purge",
    )
    require_order(
        begin_level_load,
        (
            "insideLevelLoad = true;",
            "if ( !image->referencedOutsideLevelLoad && image->IsLoaded() )",
            "image->PurgeImage();",
        ),
        "non-persistent image purge before loading GUI drawing",
    )


def validate_vulkan_lazy_residency_contract() -> None:
    executor = read("src/renderer/Vulkan/vk_GuiExecutor.cpp")
    resident_descriptor = braced_body(
        executor,
        "static VkDescriptorSet VK_GuiExecutor_GetResidentImageDescriptor(",
        "Vulkan resident image descriptor",
    )
    require_order(
        resident_descriptor,
        (
            "image = VK_Exec_ResidentImage( image, NULL );",
            "if ( image == NULL )",
            "VK_GuiExecutor_GetImageDescriptor( image->GetDeviceHandle() )",
        ),
        "Vulkan lazy image residency before descriptor lookup",
    )

    ambient_stages = braced_body(
        executor,
        "static void VK_Exec_DrawAmbientStages(",
        "Vulkan GUI and ambient stage drawing",
    )
    require_order(
        ambient_stages,
        (
            # native emission replaces the authored glow image before residency
            ": pStage->texture.image;",
            "VK_GuiExecutor_GetResidentImageDescriptor( stageImage )",
            "vkCmdBindDescriptorSets(",
            "vkCmdDrawIndexed(",
        ),
        "resident image binding for GUI stages",
    )

    draw_2d = braced_body(
        executor,
        "void VK_GuiExecutor_Draw2DView(",
        "Vulkan 2D view",
    )
    require(
        draw_2d,
        "VK_Exec_DrawAmbientStages( viewDef, drawSurf, tri, mvp, false, false, &guiBindCache );",
        "loading GUI route through resident ambient-stage binding",
    )


# VK_Exec_ResidentImage runs as compiled, around doubles of what it asks. When a
# missing image is loaded, and when it is only queued, is renderer_image_demand_load.py's.
RESIDENT_SUPPORT = r"""
#undef NDEBUG
#include <cassert>
#include <cstddef>
struct idImage {
	bool loaded = false, pending = false;
	bool IsLoaded() const { return loaded; }
};
struct { const void *viewDef; } backEnd = { &backEnd };
struct { idImage *whiteImage, *pendingImage; } imagesDouble, *globalImages = &imagesDouble;
static bool loadsNow = true;
static int asked = 0;
static bool R_ImageDemand_Resolve( idImage *image, const void *view ) {
	assert( image != nullptr && view == backEnd.viewDef );
	asked++;
	image->loaded = loadsNow;
	image->pending = !loadsNow;
	return image->loaded;
}
static bool R_ImageDemand_IsPending( const idImage *image ) { return image->pending; }
"""

RESIDENT_CASES = r"""
int main() {
	idImage white, pending, flat, wall;
	white.loaded = pending.loaded = flat.loaded = true;
	imagesDouble = { &white, &pending };
	// a texture the level load missed is asked for by the first draw that needs it
	assert( VK_Exec_ResidentImage( &wall, &white ) == &wall && asked == 1 );
	assert( VK_Exec_ResidentImage( &wall, &white ) == &wall && asked == 1 );
	assert( VK_Exec_ResidentImage( nullptr, &white ) == &white && asked == 1 );
	// one that is on its way keeps the surface drawn without a white flash
	idImage queued;
	loadsNow = false;
	assert( VK_Exec_ResidentImage( &queued, &white ) == &pending );
	assert( VK_Exec_ResidentImage( &queued, &flat ) == &flat );		// a normal map has its own stand-in
	assert( VK_Exec_ResidentImage( &queued, nullptr ) == nullptr );
	pending.loaded = false;
	assert( VK_Exec_ResidentImage( &queued, &white ) == &white );
	return 0;
}
"""


def validate_resident_image_behavior() -> None:
    executor = read("src/renderer/Vulkan/vk_GuiExecutor.cpp")
    source = "\n".join((
        RESIDENT_SUPPORT,
        braced_body(executor, "idImage *VK_Exec_ResidentImage( idImage *image, idImage *standIn )", "resident image"),
        RESIDENT_CASES,
    ))
    compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)
    if compiler is None:
        raise RuntimeError("a C++ compiler is required")
    (ROOT / ".tmp").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="residency-", dir=ROOT / ".tmp") as directory:
        cpp = Path(directory) / "residency.cpp"
        cpp.write_text(source, encoding="utf-8")
        exe = Path(directory) / ("residency.exe" if os.name == "nt" else "residency")
        subprocess.run([compiler, "-std=c++20", str(cpp), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


def validate_every_draw_path_asks() -> None:
    """A draw that only looks an image up by handle never gets a missing one loaded (#259)."""
    for path, signature, count in (
        ("src/renderer/Vulkan/vk_SceneEffects.cpp", "static VkDescriptorSet VK_Scene_ImageSet(", 1),
        ("src/renderer/Vulkan/vk_ShadowMap.cpp", "static VkDescriptorSet VK_ShadowMap_MomentStageImageSet(", 1),
        ("src/renderer/Vulkan/vk_DebugTools.cpp", "VK_Debug_Draw(", 1),
    ):
        require(braced_body(read(path), signature, path), "VK_Exec_ResidentImage(", f"{path} {signature}")
    programs = read("src/renderer/Vulkan/vk_MaterialPrograms.cpp")
    require(programs, "VK_Exec_ResidentImage(", "authored material programs")
    # rays see surfaces no raster draw asks for
    tracing = read("src/renderer/Vulkan/vk_RayTracing.cpp")
    for signature in ("static uint32_t VK_RT_RegisterBindlessImage(", "static void VK_RT_UpdateSkyCubeDescriptor("):
        body = braced_body(tracing, signature, signature)
        require(body, "R_ImageDemand_Request(", signature)
        # a scene build visits hundreds of materials: it must not load one itself
        if "ActuallyLoadImage" in body or "R_ImageDemand_LoadNow" in body:
            raise AssertionError(f"{signature} must queue its images")
    # no draw reads a file by itself any more; what is left are two self tests
    direct = {path.name: count for path in (ROOT / "src/renderer/Vulkan").glob("*.cpp")
              if (count := path.read_text(encoding="utf-8").count("->ActuallyLoadImage("))}
    if direct != {"vk_GuiExecutor.cpp": 1, "vk_ProbeSource.cpp": 1}:
        raise AssertionError(f"images loaded past the demand queue: {direct}")


def validate_lit_draw_residency_contract() -> None:
    """A lit draw that skips a missing texture is a black surface (#259)."""
    interactions = read("src/renderer/Vulkan/vk_Interactions.cpp")
    single = braced_body(interactions, "static void VK_DrawSingleInteractionMode(", "Vulkan interaction draw")
    # the stand-in of each slot leaves the surface lit
    for needle in (
        "nativePBR ? pbr.normalImage : din->bumpImage, globalImages->flatNormalMap )",
        "nativePBR ? pbr.albedoImage : din->diffuseImage, globalImages->whiteImage )",
        "nativePBR ? pbrDataImage : globalImages->blackImage )",
        "VK_Exec_ResidentImage( din->lightFalloffImage, globalImages->noFalloffImage )",
        "VK_Exec_ResidentImage( din->lightImage, globalImages->whiteImage )",
    ):
        require(single, needle, "resident images of a Vulkan interaction")
    # outside developer mode the default image is black
    if "defaultImage" in single:
        raise AssertionError("a lit draw must not fall back to the default image")
    ready = braced_body(interactions, "static bool VK_PBRImageReady(", "PBR image readiness")
    require(ready, "VK_Exec_ResidentImage( image, NULL ) != NULL", "PBR images load before a material turns classic")
    blend = braced_body(interactions, "static void VK_BlendLight( const drawSurf_t *drawSurfs, const drawSurf_t *drawSurfs2 )", "blend light")
    if blend.count("VK_Exec_ResidentImage(") != 2:
        raise AssertionError("a blend light's falloff and stage images must be resident")
    for path, count in (
        ("src/renderer/Vulkan/vk_ClusteredLighting.cpp", 3),
        ("src/renderer/Vulkan/vk_ShadowMap.cpp", 4),
        ("src/renderer/Vulkan/vk_SurfaceBuffer.cpp", 1),
    ):
        if read(path).count("VK_Exec_ResidentImage(") != count:
            raise AssertionError(f"{path} must load the images it draws with")
    executor = read("src/renderer/Vulkan/vk_GuiExecutor.cpp")
    for signature in ("static bool VK_Exec_FillDepthSurface(", "static bool VK_Exec_FillDepthPhaseParallel("):
        depth = braced_body(executor, signature, "alpha-tested depth")
        # without its depth an alpha-tested surface fails every EQUAL-tested light
        require(depth, "VK_Exec_ResidentImage( depthImage, globalImages->whiteImage )", signature)
    # a freed slot ends the refusal, or one full level would block loads for good
    purge = braced_body(read("src/renderer/Vulkan/vk_Image.cpp"), "void idImage::PurgeImage( void )", "Vulkan image purge")
    require_order(purge, ("memset( entry, 0, sizeof( *entry ) );", "vkImageTableWarned = false;"), "image slot release")


def validate_ci_registration() -> None:
    validator = read("tools/validation/openq4_validate.py")
    commit = read(".github/workflows/commit-validation.yml")
    push = read(".github/workflows/push-verification.yml")

    if validator.count("renderer_vulkan_gui_residency.py") != 1:
        raise AssertionError(
            "Local validation must register the Vulkan GUI residency test exactly once"
        )
    for workflow, context in (
        (commit, "commit validation workflow"),
        (push, "push verification workflow"),
    ):
        if workflow.count(TEST_PATH) != 2:
            raise AssertionError(f"{context} must compile and directly run {TEST_PATH}")
        require(workflow, f"python {TEST_PATH}", context)


def main() -> None:
    validate_level_load_residency_scenario()
    validate_vulkan_lazy_residency_contract()
    validate_resident_image_behavior()
    validate_every_draw_path_asks()
    validate_lit_draw_residency_contract()
    validate_ci_registration()
    print("renderer_vulkan_gui_residency: ok")


if __name__ == "__main__":
    main()
