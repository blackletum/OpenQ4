#!/usr/bin/env python3
"""Pin the committed Vulkan shader header to its GLSL sources.

The renderer-vk module embeds SPIR-V from a COMMITTED generated header so
builds never require glslang (CI runners carry no Vulkan SDK). When
glslangValidator IS available, this test regenerates the header and
byte-compares; when it is not, the test skips cleanly.
"""

from __future__ import annotations

import pathlib
import subprocess
import sys
import tempfile

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
GENERATOR = REPO_ROOT / "tools" / "build" / "spirv_to_header.py"
COMMITTED = REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "gui_shaders_spv.h"
SHADERS = [
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "gpu_skinning.comp",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "gui.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "gui.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "screen.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "screen.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "sky.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "sky.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "environment.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "environment.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "bumpy_environment.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "bumpy_environment.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "heathaze.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "heathaze.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "heathaze_mask.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "heathaze_vertex.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "heathaze_mask_vertex.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "monochrome.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "monochrome.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "glasswarp.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "glasswarp.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_displacement.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_displacement.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_displacement_two_stage.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_displacement_two_stage.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_ghost_pulling.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_ghost_pulling.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_displacement2.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_displacement2.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_multiply_blend.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_multiply_blend.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_displacement_cube.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_displacement_cube.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_sniper_stretch2.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_sniper_stretch2.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_depth_texture.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_depth_texture.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_blur.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_blur.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_medlabs.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_medlabs.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_depth_texture2.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_depth_texture2.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_al.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_al.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_water.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_water.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "refractive_glass.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "refractive_glass.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_depth_aware_blur.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_depth_aware_blur.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_smaa_edge.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_smaa_edge.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_smaa_weights.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_smaa_weights.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_smaa_blend.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "material_smaa_blend.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "interaction.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "interaction.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "pbr_probe_environment.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "pbr_baked_environment.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "pbr_baked_probe_environment.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "interaction_shadow.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "interaction_shadow.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "interaction_shadow_point.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "interaction_shadow_point.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_caster.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_caster.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_point_caster.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_point_caster_layered.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_point_caster.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_moment_caster.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_moment_caster.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_point_moment_caster.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_point_moment_caster.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_volume.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_volume.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_debug_overlay.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_debug_overlay.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_debug_overlay_point.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "shadow_debug_overlay_text.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "fog.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "fog.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "blend_light.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "blend_light.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "soft_particle.frag",
]

# The full-screen post passes (vk_PostProcess.cpp) embed their own header, so
# only that translation unit carries their SPIR-V.
POST_COMMITTED = REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_shaders_spv.h"
POST_GUARD = "__VK_POST_SHADERS_SPV_H__"
POST_SHADERS = [
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_fullscreen.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_crt.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_ssao.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_ssao_async.comp",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_bloom_extract.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_bloom_downsample.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_bloom_blur.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_bloom_composite.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_motionblur.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_motionvectors.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_motionvectors.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_motionvectors_previous.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_motionvectors_reactive.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_motionvectors_reactive.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_celoutline.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_underwater.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_debug_view.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_skymask.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_dof.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_stereo.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "post_hdr_resolve.frag",
]

# The scene overlays (vk_SceneEffects.cpp): light grid, player visibility
# effects and cel outline shells.
SCENE_COMMITTED = REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "scene_shaders_spv.h"
SCENE_GUARD = "__VK_SCENE_SHADERS_SPV_H__"
SCENE_SHADERS = [
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "lightgrid_indirect.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "lightgrid_indirect.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "player_outline.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "player_outline.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "player_rimlight.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "player_rimlight.frag",
]

# The debug tools' fixed-function emulation (vk_DebugTools.cpp).
DEBUG_COMMITTED = REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "debug_shaders_spv.h"
DEBUG_GUARD = "__VK_DEBUG_SHADERS_SPV_H__"
DEBUG_SHADERS = [
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "debug_draw.vert",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "debug_draw.frag",
    REPO_ROOT / "src" / "renderer" / "Vulkan" / "shaders" / "debug_draw_textured.frag",
]

# Headers embedded by a single translation unit each, with their own guards.
EXTRA_HEADERS = [
    (
        REPO_ROOT / "src/renderer/Vulkan/shaders/hdr_scene_spv.h",
        [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
         ("hdr_scene.vert", "hdr_scene_seed.frag", "hdr_scene_seed_ms.frag",
          "hdr_scene_combine.frag", "hdr_scene_combine_ms.frag", "hdr_scene_test.frag",
          "hdr_scene_test_seed.frag", "hdr_scene_preview.frag", "hdr_scene_preview_ms.frag")],
        "__VK_HDR_SCENE_SPV_H__",
    ),
    (
        REPO_ROOT / "src/renderer/Vulkan/shaders/hdr_luminance_spv.h",
        [REPO_ROOT / "src/renderer/Vulkan/shaders/post_hdr_luminance.frag"],
        "__VK_HDR_LUMINANCE_SPV_H__",
    ),
    ( POST_COMMITTED, POST_SHADERS, POST_GUARD ),
    (
        REPO_ROOT / "src/renderer/Vulkan/shaders/volumetric_shaders_spv.h",
        [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
         ("volumetric_inject.frag", "volumetric_inject_projected.frag",
          "volumetric_inject_point.frag", "volumetric_inject_point_split.frag",
          "volumetric_composite.frag", "volumetric_depth.frag")],
        "__VK_VOLUMETRIC_SHADERS_SPV_H__",
    ),
    ( SCENE_COMMITTED, SCENE_SHADERS, SCENE_GUARD ),
    ( DEBUG_COMMITTED, DEBUG_SHADERS, DEBUG_GUARD ),
    (
        REPO_ROOT / "src/renderer/Vulkan/shaders/color_resolve_spv.h",
        [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
         ("color_resolve.vert", "color_resolve.frag")],
        "__VK_COLOR_RESOLVE_SPV_H__",
    ),
    (
        REPO_ROOT / "src/renderer/Vulkan/shaders/hdr_output_spv.h",
        [REPO_ROOT / "src/renderer/Vulkan/shaders/hdr_output.frag"],
        "__VK_HDR_OUTPUT_SPV_H__",
    ),
    (
        REPO_ROOT / "src/renderer/Vulkan/shaders/target_test_spv.h",
        [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
         ("target_test.vert", "target_test.frag", "target_test_five.frag", "target_test_resolve.frag")],
        "__VK_TARGET_TEST_SPV_H__",
    ),
    (
        REPO_ROOT / "src/renderer/Vulkan/shaders/decal_surface_spv.h",
        [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
         ("decal_surface.vert", "decal_surface.frag", "decal_wet_clearcoat.frag")],
        "__VK_DECAL_SURFACE_SPV_H__",
    ),
    (
        REPO_ROOT / "src/renderer/Vulkan/shaders/room_environment_spv.h",
        [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
         ("room_environment.vert", "room_environment.frag")],
        "__VK_ROOM_ENVIRONMENT_SPV_H__",
    ),
    (
        REPO_ROOT / "src/renderer/Vulkan/shaders/surface_buffer_spv.h",
        [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
         ("surface_buffer.vert", "surface_buffer.frag", "surface_buffer_merged.frag",
          "surface_depth.comp", "surface_ao_occlusion.frag", "surface_ao_temporal.frag",
          "surface_ao_filter.frag", "surface_ao_field.frag", "surface_ao_debug.frag",
          "surface_ssr_trace.frag", "surface_ssr_temporal.frag", "surface_ssr_filter.frag",
          "surface_ssr_composite.frag")],
        "__VK_SURFACE_BUFFER_SPV_H__",
    ),
]

# The light grid pass looking up along the occlusion field's bent normals.
LIGHTGRID_BENT_COMMITTED = REPO_ROOT / "src/renderer/Vulkan/shaders/lightgrid_bent_spv.h"
LIGHTGRID_BENT_SHADERS = [REPO_ROOT / "src/renderer/Vulkan/shaders/lightgrid_indirect.frag"]
LIGHTGRID_BENT_OPTIONS = ["--define", "LIGHTGRID_BENT_NORMAL", "--symbol-prefix", "vk_bent_"]

# The layered point caster for a device that offers Vulkan 1.2's
# shaderOutputLayer without VK_EXT_shader_viewport_index_layer.
SHADOW_LAYERED_CORE_COMMITTED = REPO_ROOT / "src/renderer/Vulkan/shaders/shadow_layered_core_spv.h"
SHADOW_LAYERED_CORE_SHADERS = [REPO_ROOT / "src/renderer/Vulkan/shaders/shadow_point_caster_layered.vert"]
SHADOW_LAYERED_CORE_OPTIONS = ["--target-env", "vulkan1.2", "--symbol-prefix", "vk_core_"]


HDR_DOMAIN_COMMITTED = REPO_ROOT / "src/renderer/Vulkan/shaders/hdr_domain_spv.h"
HDR_DOMAIN_SHADERS = [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
    ("gui.frag", "interaction.frag", "interaction_shadow.frag",
     "interaction_shadow_point.frag", "pbr_probe_environment.frag",
     "pbr_baked_environment.frag", "pbr_baked_probe_environment.frag")]
HDR_DOMAIN_OPTIONS = ["--define", "VK_HDR_DOMAIN_MRT", "--symbol-prefix", "vk_hdr_"]

PBR_BLEND_SHADERS = [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
    ("interaction.frag", "interaction_shadow.frag",
     "interaction_shadow_point.frag", "pbr_probe_environment.frag",
     "pbr_baked_environment.frag", "pbr_baked_probe_environment.frag")]
PBR_BLEND_COMMITTED = REPO_ROOT / "src/renderer/Vulkan/shaders/pbr_blend_spv.h"
PBR_BLEND_OPTIONS = ["--define", "VK_PBR_BLEND_LAYER", "--symbol-prefix", "vk_pbr_blend_"]
PBR_BLEND_HDR_COMMITTED = REPO_ROOT / "src/renderer/Vulkan/shaders/pbr_blend_hdr_spv.h"
PBR_BLEND_HDR_OPTIONS = [
    "--define", "VK_PBR_BLEND_LAYER",
    "--define", "VK_HDR_DOMAIN_MRT",
    "--symbol-prefix", "vk_pbr_blend_hdr_",
]

# interaction_shadow_point.frag reading a static cube and a movers cube
# (r_shadowMapPointSplit), once for each domain the receiver itself has.
POINT_SPLIT_HEADERS = [
    (
        REPO_ROOT / f"src/renderer/Vulkan/shaders/point_split{suffix}_spv.h",
        f"__VK_POINT_SPLIT{suffix.upper()}_SPV_H__",
        ["--define", "VK_POINT_SHADOW_SPLIT"]
        + [option for define in defines for option in ("--define", define)]
        + ["--symbol-prefix", f"vk_point_split{suffix}_"],
    )
    for suffix, defines in (
        ("", ()),
        ("_hdr", ("VK_HDR_DOMAIN_MRT",)),
        ("_blend", ("VK_PBR_BLEND_LAYER",)),
        ("_blend_hdr", ("VK_PBR_BLEND_LAYER", "VK_HDR_DOMAIN_MRT")),
    )
]
POINT_SPLIT_SHADER = REPO_ROOT / "src/renderer/Vulkan/shaders/interaction_shadow_point.frag"

RT_COMMITTED = REPO_ROOT / "src/renderer/Vulkan/shaders/rt_shaders_spv.h"
RT_SHADERS = [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
    ("rt_gbuffer.vert", "rt_gbuffer_prev.vert", "rt_gbuffer.frag",
     "interaction_rt_shadow.vert", "interaction_rt_shadow.frag",
     "interaction_rt_shadow_hdr.frag",
     "interaction_rt_shadow_blend.frag", "interaction_rt_shadow_blend_hdr.frag",
     "volumetric_inject_rt.frag",
     "soft_particle_rt.vert", "soft_particle_rt.frag",
     "rt_present_cas.frag",
     "rt_skin_pack.comp",
     "rt_light_grid.comp", "rt_irradiance_cache.comp",
     "rt_ao.comp", "rt_reflections.comp",
     "rt_restir_di.comp", "rt_pathtrace.comp",
     "rt_temporal_grad.comp",
     "rt_denoise_temporal.comp", "rt_denoise_atrous.comp",
     "rt_composite.comp", "rt_upscale.comp")]
RT_OPTIONS = ["--target-env", "vulkan1.3"]

CLUSTERED_COMMITTED = REPO_ROOT / "src/renderer/Vulkan/shaders/clustered_shaders_spv.h"
CLUSTERED_SHADERS = [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
    ("clustered_light_bin.comp",
     "clustered_interaction.vert",
     "clustered_interaction_classic.frag",
     "clustered_interaction_classic_hdr.frag",
     "clustered_interaction_pbr.frag",
     "clustered_interaction_pbr_hdr.frag")]
CLUSTERED_OPTIONS = ["--target-env", "vulkan1.2"]

# Every volumetric march of a view in one dispatch (vk_VolumetricCompute.cpp)
VOLUMETRIC_COMPUTE_COMMITTED = REPO_ROOT / "src/renderer/Vulkan/shaders/volumetric_compute_spv.h"
VOLUMETRIC_COMPUTE_SHADERS = [REPO_ROOT / "src/renderer/Vulkan/shaders/volumetric_march.comp"]
VOLUMETRIC_COMPUTE_OPTIONS = ["--target-env", "vulkan1.2"]

GPU_DRIVEN_COMMITTED = REPO_ROOT / "src/renderer/Vulkan/shaders/gpu_driven_shaders_spv.h"
GPU_DRIVEN_SHADERS = [REPO_ROOT / "src/renderer/Vulkan/shaders" / name for name in
    ("hiz_downsample.comp",
     "gpu_cull.comp",
     "gpu_depth_indirect.vert",
     "gpu_depth_indirect.frag",
     "gpu_shadow_indirect.vert",
     "gpu_shadow_indirect.frag",
     "gpu_clustered_indirect.vert",
     "gpu_clustered_classic_indirect.frag",
     "gpu_clustered_classic_hdr_indirect.frag",
     "gpu_clustered_pbr_indirect.frag",
     "gpu_clustered_pbr_hdr_indirect.frag")]
GPU_DRIVEN_OPTIONS = ["--target-env", "vulkan1.2"]


def check_header(committed: pathlib.Path, shaders: list[pathlib.Path], guard: str | None = None,
                 options: list[str] | None = None) -> bool:
    if not committed.is_file():
        print(f"vk_shader_header_pin: missing committed header {committed}", file=sys.stderr)
        return False

    with tempfile.TemporaryDirectory() as tmp:
        regenerated = pathlib.Path(tmp) / committed.name
        result = subprocess.run(
            [
                sys.executable,
                str(GENERATOR),
                "--header-out",
                str(regenerated),
                *( ["--guard", guard] if guard else [] ),
                *(options or []),
                *[str(s) for s in shaders],
            ],
            capture_output=True,
            text=True,
        )
        if result.returncode != 0:
            print(f"vk_shader_header_pin: regeneration failed:\n{result.stdout}\n{result.stderr}", file=sys.stderr)
            return False
        # EOL-insensitive: a fresh checkout can materialize the committed
        # header with LF while the generator writes platform line endings
        if regenerated.read_bytes().replace(b"\r\n", b"\n") != committed.read_bytes().replace(b"\r\n", b"\n"):
            shader_args = " ".join(s.relative_to(REPO_ROOT).as_posix() for s in shaders)
            guard_arg = (f"--guard {guard} " if guard else "") + " ".join(options or []) + " "
            print(
                "vk_shader_header_pin: committed header is stale — regenerate with:\n"
                f"  python tools/build/spirv_to_header.py {guard_arg}--header-out {committed.relative_to(REPO_ROOT).as_posix()} "
                f"{shader_args}",
                file=sys.stderr,
            )
            return False
    return True


def main() -> int:
    sys.path.insert(0, str(GENERATOR.parent))
    import spirv_to_header  # noqa: E402

    if spirv_to_header.find_glslang(None) is None:
        print("vk_shader_header_pin: skipped (glslangValidator not available)")
        return 0

    ok = check_header(COMMITTED, SHADERS)
    for committed, shaders, guard in EXTRA_HEADERS:
        ok = check_header(committed, shaders, guard) and ok
    ok = check_header(LIGHTGRID_BENT_COMMITTED, LIGHTGRID_BENT_SHADERS,
                      "__VK_LIGHTGRID_BENT_SPV_H__", LIGHTGRID_BENT_OPTIONS) and ok
    ok = check_header(SHADOW_LAYERED_CORE_COMMITTED, SHADOW_LAYERED_CORE_SHADERS,
                      "__VK_SHADOW_LAYERED_CORE_SPV_H__", SHADOW_LAYERED_CORE_OPTIONS) and ok
    ok = check_header(HDR_DOMAIN_COMMITTED, HDR_DOMAIN_SHADERS,
                      "__VK_HDR_DOMAIN_SPV_H__", HDR_DOMAIN_OPTIONS) and ok
    ok = check_header(PBR_BLEND_COMMITTED, PBR_BLEND_SHADERS,
                      "__VK_PBR_BLEND_SPV_H__", PBR_BLEND_OPTIONS) and ok
    ok = check_header(PBR_BLEND_HDR_COMMITTED, PBR_BLEND_SHADERS,
                      "__VK_PBR_BLEND_HDR_SPV_H__", PBR_BLEND_HDR_OPTIONS) and ok
    for committed, guard, options in POINT_SPLIT_HEADERS:
        ok = check_header(committed, [POINT_SPLIT_SHADER], guard, options) and ok
    ok = check_header(RT_COMMITTED, RT_SHADERS,
                      "__VK_RT_SHADERS_SPV_H__", RT_OPTIONS) and ok
    ok = check_header(CLUSTERED_COMMITTED, CLUSTERED_SHADERS,
                      "__VK_CLUSTERED_SHADERS_SPV_H__", CLUSTERED_OPTIONS) and ok
    ok = check_header(VOLUMETRIC_COMPUTE_COMMITTED, VOLUMETRIC_COMPUTE_SHADERS,
                      "__VK_VOLUMETRIC_COMPUTE_SPV_H__", VOLUMETRIC_COMPUTE_OPTIONS) and ok
    ok = check_header(GPU_DRIVEN_COMMITTED, GPU_DRIVEN_SHADERS,
                      "__VK_GPU_DRIVEN_SHADERS_SPV_H__", GPU_DRIVEN_OPTIONS) and ok
    if not ok:
        return 1

    print("vk_shader_header_pin: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
