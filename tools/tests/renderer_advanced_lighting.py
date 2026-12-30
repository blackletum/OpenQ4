#!/usr/bin/env python3
"""Static integration contracts for the guarded Milestone F lighting work."""

from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
RENDERER = ROOT / "src" / "renderer"


def read(relative_path: str) -> str:
    path = ROOT / relative_path
    if not path.is_file():
        raise AssertionError(f"required source is missing: {relative_path}")
    return path.read_text(encoding="utf-8")


def require(source: str, token: str, context: str) -> None:
    if token not in source:
        raise AssertionError(f"missing {token!r} in {context}")


def section(source: str, start_marker: str, end_marker: str) -> str:
    start = source.find(start_marker)
    end = source.find(end_marker, start + len(start_marker))
    if start < 0 or end < 0:
        raise AssertionError(
            f"missing source section {start_marker!r}..{end_marker!r}"
        )
    return source[start:end]


def test_conservative_leaf_defaults_and_master_rollback() -> None:
    init = read("src/renderer/RenderSystem_init.cpp")
    for name, default in (
        ("r_pbrMaterials", "1"),
        ("r_rendererModernQuality", "1"),
        ("r_rendererReflectionProbes", "0"),
        ("r_rendererClusteredDecals", "0"),
    ):
        require(
            init,
            f'idCVar {name}( "{name}", "{default}"',
            "Milestone F cvar defaults",
        )
    require(init, "0 rolls every domain back to classic ownership", "master rollback help")

    bootstrap = read("src/renderer/RendererBootstrap.cpp")
    for token in (
        '{ "r_rendererModernQuality", &r_rendererModernQuality, 1 }',
        '{ "r_pbrMaterials", &r_pbrMaterials, 1 }',
        '{ "r_rendererReflectionProbes", &r_rendererReflectionProbes, 0 }',
        '{ "r_rendererClusteredDecals", &r_rendererClusteredDecals, 0 }',
    ):
        require(bootstrap, token, "default-safety inventory")

    material_table = read("src/renderer/MaterialResourceTable.cpp")
    require(
        material_table,
        "if ( !r_rendererModernQuality.GetBool() || !r_pbrMaterials.GetBool() )",
        "PBR master rollback",
    )
    require(
        material_table,
        "return r_rendererModernQuality.GetBool()",
        "PBR eligibility master gate",
    )

    light_frontend = read("src/renderer/tr_light.cpp")
    probe_gate = section(
        light_frontend,
        "const bool specularProbeRequested",
        "// When its leaf/master gate",
    )
    require(probe_gate, "r_rendererModernQuality.GetBool()", "probe master gate")
    require(probe_gate, "r_rendererReflectionProbes.GetBool()", "probe leaf gate")

    draw_plan = read("src/renderer/ModernGLDrawPlan.cpp")
    decal_gate = section(
        draw_plan,
        "context.forwardPlusRequested",
        "for ( int kind",
    )
    require(decal_gate, "r_rendererModernQuality.GetBool()", "decal master gate")
    require(decal_gate, "r_rendererClusteredDecals.GetBool()", "decal leaf gate")

    # Either advanced-lighting leaf must request packet construction even when
    # no aggregate modern-visible diagnostic is enabled.
    scene_packets = read("src/renderer/ScenePackets.cpp")
    for token in (
        "advancedLightingLeafRequested",
        "r_rendererReflectionProbes.GetBool() || r_rendererClusteredDecals.GetBool()",
        "|| advancedLightingLeafRequested",
    ):
        require(scene_packets, token, "advanced-lighting leaf packet activation")

    backend = read("src/renderer/tr_backend.cpp")
    require(
        backend,
        "R_ModernClusteredLighting_ResetDecalsForFrame();",
        "empty-command stale decal reset",
    )


def test_probe_decal_bounds_and_shader_abi_markers() -> None:
    core = read("src/renderer/AdvancedLightingCore.h")
    require(core, "const int ADVANCED_LIGHTING_PROBES_PER_CLUSTER = 2;", "top-two probe bound")
    for token in (
        "ADVANCED_LIGHTING_RECORD_PROBE = 0",
        "ADVANCED_LIGHTING_RECORD_DECAL",
        "ADVANCED_LIGHTING_REJECT_CAPACITY",
        "ADVANCED_LIGHTING_REJECT_REFERENCE_CAPACITY",
        "volume.generation == 0 || volume.generation != generation",
        "const int total = state.probeReferences + state.decalReferences;",
        "total >= state.referenceCapacity",
    ):
        require(core, token, "advanced-lighting CPU contract")

    atlas = read("src/renderer/ModernSpecularProbeAtlas.h")
    for token in (
        "MODERN_SPECULAR_PROBE_ATLAS_SIZE = 2048",
        "MODERN_SPECULAR_PROBE_ATLAS_FACE_SIZE = 256",
        "MODERN_SPECULAR_PROBE_ATLAS_FACE_COUNT = 6",
        "MODERN_SPECULAR_PROBE_ATLAS_MAX_ENTRIES = 8",
        "slot >= MODERN_SPECULAR_PROBE_ATLAS_MAX_ENTRIES",
        "faceSize > MODERN_SPECULAR_PROBE_ATLAS_FACE_SIZE",
        "std::uint64_t atlasGeneration",
        "std::uint64_t residencyGeneration",
        "std::uint64_t sourceStorageGeneration",
        "faceRects[MODERN_SPECULAR_PROBE_ATLAS_FACE_COUNT][4]",
    ):
        require(atlas, token, "specular-probe atlas bound/ABI")

    clustered_header = read("src/renderer/ModernClusteredLighting.h")
    for token in (
        "RENDERER_CLUSTER_DECAL_MAX_RECORDS = 1024",
        "RENDERER_CLUSTER_DECAL_MAX_REFERENCES = 65536",
        "unsigned int\t\tmaterialStableId;",
        "unsigned int\t\tgeometryStableId;",
        "unsigned int\t\tinstanceStableId;",
        "unsigned int\t\tgeneration;",
        "RENDERER_CLUSTER_DECAL_REJECT_STALE_GENERATION",
        "RENDERER_CLUSTER_DECAL_REJECT_REFERENCE_CAPACITY",
    ):
        require(clustered_header, token, "clustered-decal bound/identity ABI")

    clustered = read("src/renderer/ModernClusteredLighting.cpp")
    for token in (
        "sourceCount > RENDERER_CLUSTER_DECAL_MAX_RECORDS",
        "referenceCount > RENDERER_CLUSTER_DECAL_MAX_REFERENCES",
        "totalReferences ) + referenceCount > RENDERER_CLUSTER_DECAL_MAX_REFERENCES",
        "!rg_clusteredDecalStats.ownershipReady",
        "candidate.priority = sphericalWeight > 0.0f ? probe.priority : -1;",
        "rg_clusteredDecalStats.generation != R_ModernClusteredLighting_CurrentDecalGeneration()",
    ):
        require(clustered, token, "clustered-decal bounded publication")

    shader = read("src/renderer/ModernGLShaderLibrary.cpp")
    for token in (
        '"#define MODERN_SPECULAR_PROBE_MAX_RECORDS 32\\n"',
        '"#define MODERN_SPECULAR_PROBE_ATLAS_SLOTS 8\\n"',
        '"    vec4 positionRadius;\\n"',
        '"    vec4 tintIntensity;\\n"',
        '"    vec4 axisXPriority;\\n"',
        '"    vec4 axisYBlend;\\n"',
        '"    vec4 axisZSlot;\\n"',
        '"    vec4 identity;\\n"',
        '"layout(std140) uniform ModernSpecularProbeRecords {\\n"',
        "probeIndex = candidate == 0 ? clusterRange.z : clusterRange.w",
        "probe.identity.w != frameGeneration",
    ):
        require(shader, token, "specular-probe shader ABI")


def test_clustered_decal_executor_is_atomic_and_exact() -> None:
    executor = read("src/renderer/ModernGLExecutor.cpp")
    clustered = read("src/renderer/ModernClusteredLighting.cpp")
    exact_surface = section(
        executor,
        "static bool R_ModernGLExecutor_IsExactSingleStageClusteredDecalSurface",
        "static bool R_ModernGLExecutor_IsExactSingleStageClusteredDecal",
    )
    for token in (
        "material->IsPortalSky()",
        "material->SuppressInSubview()",
        "stage->texture.image->GetOpts().textureType != TT_2D",
    ):
        require(exact_surface, token, "classic-suppressed clustered-decal rejection")

    transaction = section(
        executor,
        "static void R_ModernGLExecutor_PrepareClusteredDecalTransaction",
        "static bool R_ModernGLExecutor_ForwardPlusDecalOverlayAllowed",
    )
    for token in (
        "packetFrame.NumScenes()",
        "packetFrame.NumDrawPackets()",
        "packetStats.overflow",
        "R_ModernGLExecutor_IsRootWorldDrawScene",
        "sourceInventoryCount != authoritativeCount",
        "scene.firstDrawPacket",
        "viewDef->numDrawSurfs",
        "R_ModernGLExecutor_IsAuthoritativeClusteredDecalDraw",
        "command.drawPlanEntry->drawPacket == &draw",
        "R_ModernGLExecutor_ClusteredDecalCommandReady",
        "sourceCount != authoritativeCount",
        "R_ModernClusteredLighting_BindGridForView",
        "R_ModernClusteredLighting_PrepareDecals",
        "R_ModernClusteredLighting_SealDecals",
    ):
        require(transaction, token, "authoritative clustered-decal transaction")
    for token in (
        "geometry->ambientCacheBytes - surface->decalColorOffset",
        "R_ModernGLExecutor_BindClusteredDecalColorStream",
        "R_ModernGLExecutor_RestoreDrawVertColorStream",
        "MODERN_GL_DECAL_COLOR_BINDING_INDEX",
        "clusteredDecalSurface != NULL",
        "useLegacyViewportOffset ? RB_TileOffsetX() : 0",
        "useLegacyViewportOffset ? RB_TileOffsetY() : 0",
        "|| command.negativeScale",
        "R_ModernGLExecutor_TextureForCommand( command ) != binding->textureHandle",
        "binding->image->GetOpts().textureType != TT_2D",
    ):
        require(executor, token, "clustered-decal baked color-stream binding")

    texture_binding = section(
        executor,
        "static void R_ModernGLExecutor_BindMaterialTextures",
        "static bool R_ModernGLExecutor_ExerciseMaterialTextureTableForSelfTest",
    )
    for token in (
        "forceClassicTextureObjectSampling",
        "R_ModernGLExecutor_SetTextureTableMode( command, false )",
        "R_GLStateCache().BindTexture(",
        "R_GLStateCache().BindSampler( MODERN_GL_MATERIAL_TEXTURE_MAIN, 0 )",
    ):
        require(texture_binding, token, "clustered-decal exact texture sampling")

    legacy_view_restore = section(
        executor,
        "static void R_ModernGLExecutor_RestoreLegacyViewRect",
        "static void R_ModernGLExecutor_RestoreAfterForwardPlusDecalOverlay",
    )
    for token in (
        # A tiled capture moves only window draws (RB_TileOffsetX).
        "RB_TileOffsetX() + viewDef->viewport.x1",
        "RB_TileOffsetY() + viewDef->viewport.y1",
        "R_GLStateCache().SetViewport",
        "R_GLStateCache().SetScissor",
        "backEnd.currentScissor = viewDef->scissor",
    ):
        require(legacy_view_restore, token, "clustered-decal legacy view restoration")
    if "r_useScissor.GetBool()" in legacy_view_restore:
        raise AssertionError("clustered-decal view restoration must not depend on r_useScissor")

    overlay_gate = section(
        executor,
        "static bool R_ModernGLExecutor_ForwardPlusDecalOverlayAllowed",
        "static void R_ModernGLExecutor_RestoreAfterForwardPlusDecalOverlay",
    )
    for token in (
        "!r_rendererModernQuality.GetBool()",
        "!r_rendererClusteredDecals.GetBool()",
        "r_showOverDraw.GetInteger() != 0",
        "r_rendererSharedWorldAmbient.GetBool()",
        "R_ModernClusteredLighting_DecalViewStats",
    ):
        require(overlay_gate, token, "clustered-decal master/leaf/view gate")

    ownership_gate = section(
        clustered,
        "bool R_ModernClusteredLighting_DecalOwnsSurface",
        "static void R_ModernClusteredLighting_CountClusterReference",
    )
    if ownership_gate.count("r_skipDecals.GetBool()") != 2:
        raise AssertionError(
            "clustered-decal surface and command ownership must both honor r_skipDecals"
        )

    overlay = section(
        executor,
        "bool R_ModernGLExecutor_SubmitForwardPlusDecalSurface",
        "static bool R_ModernGLExecutor_SharedGuiOwnsCommand",
    )
    for token in (
        "R_ModernClusteredLighting_DecalSealedCommandForSurface(",
        "Modern clustered decal surface has duplicate sealed commands",
        "R_ModernClusteredLighting_BindGridForView( viewDef )",
        "GL_DST_COLOR, GL_ZERO",
        "GL_ZERO, GL_SRC_COLOR",
        "Modern clustered decal command failed after complete preflight",
    ):
        require(overlay, token, "exact sealed decal surface submission")
    if "R_ModernGLExecutor_RejectClusteredDecals" in overlay:
        raise AssertionError("sealed clustered-decal submission must not attempt late rollback")
    for forbidden in (
        "CommandMatchesForwardPlusDecalOverlayView",
        "CommandVisibleForModernPath",
        "ForwardPlusMaterialSupported",
    ):
        if forbidden in overlay:
            raise AssertionError(
                f"sealed clustered-decal overlay must not re-filter through {forbidden}"
            )

    polygon_offset = section(
        executor,
        "static bool R_ModernGLExecutor_ClusteredDecalPolygonOffset",
        "static bool R_ModernGLExecutor_ClusteredDecalDepthRange",
    )
    for token in (
        "stage->privatePolygonOffset != 0.0f",
        "polygonOffset = stage->privatePolygonOffset",
        "materialRecord->hasMaterialPolygonOffset",
        "polygonOffset = materialRecord->polygonOffset",
    ):
        require(polygon_offset, token, "classic clustered-decal polygon-offset precedence")
    if polygon_offset.index("stage->privatePolygonOffset != 0.0f") > polygon_offset.index(
        "materialRecord->hasMaterialPolygonOffset"
    ):
        raise AssertionError("stage-private polygon offset must override the material-wide value")
    for token in (
        "R_ModernGLExecutor_ClusteredDecalPolygonOffset(",
        "r_offsetUnits.GetFloat() * polygonOffset",
    ):
        require(overlay, token, "clustered-decal polygon-offset submission")

    executor_selftest = section(
        executor,
        "static bool R_ModernGLExecutor_ClusteredDecalPolygonOffsetSelfTest",
        "static bool R_ModernGLExecutor_InitSelfTestTriangleGeometry",
    )
    for token in (
        "privateOverridesMaterial",
        "privateAcceptedAlone",
        "polygonOffset == -3.0f",
        "polygonOffset == 4.0f",
    ):
        require(executor_selftest, token, "clustered-decal polygon-offset self-test")
    require(
        executor,
        "if ( !R_ModernGLExecutor_ClusteredDecalPolygonOffsetSelfTest() )",
        "clustered-decal polygon-offset self-test wiring",
    )

    clustered_header = read("src/renderer/ModernClusteredLighting.h")
    require(
        clustered_header,
        "R_ModernClusteredLighting_RejectDecalsForFrame",
        "explicit zero-ownership rejection API",
    )

    classic = read("src/renderer/draw_common.cpp")
    for token in (
        "RB_STD_DrawShaderPasses( drawSurfs, processed, RB_DrawSurfIsPreFogMaterialPass )",
        "R_ModernGLExecutor_SubmitForwardPlusDecalSurface",
    ):
        require(classic, token, "ordered one-for-one clustered-decal replacement")


def test_hiz_and_diagnostic_submit_own_complete_framebuffer_targets() -> None:
    executor = read("src/renderer/ModernGLExecutor.cpp")
    hiz_restore = section(
        executor,
        "static void R_ModernGLExecutor_RestoreAfterHiZBuild",
        "static bool R_ModernGLExecutor_PrimeGpuDrivenSelfTestHiZ",
    )
    diagnostic_submit = section(
        executor,
        "static void R_ModernGLExecutor_SubmitPlan",
        "static void R_ModernGLExecutor_SubmitModernGui",
    )
    for source, label in (
        (hiz_restore, "Hi-Z soft handoff"),
        (diagnostic_submit, "diagnostic submit"),
    ):
        require(source, "BindFramebuffer( GL_FRAMEBUFFER, 0 )", f"{label} framebuffer ownership")
        require(source, "glReadBuffer( GL_BACK )", f"{label} read target")
        require(source, "glDrawBuffer( GL_BACK )", f"{label} draw target")


def test_native_cpu_and_atlas_tests_are_wired() -> None:
    meson = read("meson.build")
    for token in (
        "'openq4-advanced-lighting-core-test'",
        "files('tools/tests/native/AdvancedLightingCoreTest.cpp')",
        "'openq4-advanced-lighting-core'",
        "'openq4-advanced-screen-space-core-test'",
        "files('tools/tests/native/AdvancedScreenSpaceCoreTest.cpp')",
        "'openq4-advanced-screen-space-core'",
        "'openq4-specular-probe-atlas-packing-test'",
        "files('tools/tests/native/ModernSpecularProbeAtlasPackingTest.cpp')",
        "'openq4-specular-probe-atlas-packing'",
    ):
        require(meson, token, "native Milestone F Meson wiring")

    validator = read("tools/validation/openq4_validate.py")
    require(validator, 'base.append("-Dbuild_native_tests=true")', "local native-test setup")
    require(validator, "wrapper + test_args(build_dir)", "local native-test execution")

    cpu_test = read("tools/tests/native/AdvancedLightingCoreTest.cpp")
    for token in (
        "ADVANCED_LIGHTING_REJECT_INVALID_GENERATION",
        "ADVANCED_LIGHTING_REJECT_CAPACITY",
        "reference overflow must be bounded",
        "numeric_limits<float>::quiet_NaN()",
        "the default-off master gate must publish no records",
    ):
        require(cpu_test, token, "native advanced-lighting coverage")

    atlas_test = read("tools/tests/native/ModernSpecularProbeAtlasPackingTest.cpp")
    for token in (
        "MODERN_SPECULAR_PROBE_ATLAS_MAX_ENTRIES",
        "MODERN_SPECULAR_PROBE_ATLAS_FACE_COUNT",
        "face rectangles must be disjoint",
        "oversized faces must not produce a placement",
    ):
        require(atlas_test, token, "native atlas-packing coverage")

    screen_space_test = read("tools/tests/native/AdvancedScreenSpaceCoreTest.cpp")
    for token in (
        "ADVANCED_SCREEN_SPACE_FROXEL_MAX_SLICES",
        "ADVANCED_SCREEN_SPACE_SSR_MAX_STEPS",
        "the GL/Vulkan eight-float packet must be stable",
        "the master rollback packet must be exactly zero-initialized",
    ):
        require(screen_space_test, token, "native screen-space lighting coverage")

    source_discovery = read("tools/build/meson_sources.py")
    if source_discovery.count('"src/renderer/ModernSpecularProbeAtlas.cpp"') != 1:
        raise AssertionError("specular-probe atlas implementation must be discovered exactly once")


def test_validation_entry_points_include_this_contract() -> None:
    validator = read("tools/validation/openq4_validate.py")
    if validator.count('root / "tools" / "tests" / "renderer_advanced_lighting.py"') != 1:
        raise AssertionError("local validation must include this contract exactly once")

    for workflow_path in (
        ".github/workflows/commit-validation.yml",
        ".github/workflows/push-verification.yml",
    ):
        workflow = read(workflow_path)
        if workflow.count("tools/tests/renderer_advanced_lighting.py") != 2:
            raise AssertionError(
                f"{workflow_path} must syntax-check and execute this contract exactly once"
            )


def test_parity_stays_unpromoted_and_follow_ons_have_separate_gates() -> None:
    executor = read("src/renderer/ModernGLExecutor.cpp")
    matches = re.findall(
        r"static const int\s+MODERN_LIGHTING_PARITY_PROVEN_DOMAINS\s*=\s*([^;]+);",
        executor,
    )
    if matches != ["0"]:
        raise AssertionError(
            "MODERN_LIGHTING_PARITY_PROVEN_DOMAINS must have one declaration equal to 0"
        )

    docs = "\n".join(
        (
            read("docs/dev/engine-capability-matrix.md"),
            read("docs/dev/archive/2026-10-18/idtech5-modernization-roadmap.md"),
            read("docs/dev/renderer-validation-matrix.md"),
        )
    )
    for feature in ("Froxel", "SSR", "SSGI"):
        require(docs, feature, "separate advanced-lighting follow-on documentation")
    if not re.search(
        r"Froxel[^\n]*(?:SSR[^\n]*SSGI|volumetrics)[^\n]*(?:separate|independent)",
        docs,
        re.IGNORECASE,
    ):
        raise AssertionError("froxel, SSR, and SSGI must remain independently gated")

    temporal = read("src/renderer/TemporalPresentation.cpp")
    for feature, symbol in (
        ("froxel", "r_rendererFroxelVolumetrics"),
        ("SSR", "r_rendererSSR"),
        ("SSGI", "r_rendererSSGI"),
    ):
        require(
            temporal,
            f'idCVar {symbol}( "{symbol}", "0"',
            f"{feature} explicit default-off gate",
        )
    require(
        temporal,
        "AdvancedScreenSpaceCore_Build(\n\t\tallowed && r_rendererModernQuality.GetBool()",
        "Milestone F master admission",
    )
    # VR eyes share one history per frame, so the history-backed effects stand down
    require(
        temporal,
        "const bool allowed = !R_TemporalPresentation_VRFrame()\n\t\t&& R_TemporalPresentation_ScreenSpaceEffectsSupported();",
        "advanced screen space stands down while a VR frame presents, and where it cannot draw",
    )

    core = read("src/renderer/AdvancedScreenSpaceCore.h")
    for token in (
        "ADVANCED_SCREEN_SPACE_EFFECT_FROXEL = 1 << 0",
        "ADVANCED_SCREEN_SPACE_EFFECT_SSR = 1 << 1",
        "ADVANCED_SCREEN_SPACE_EFFECT_SSGI = 1 << 2",
        "ADVANCED_SCREEN_SPACE_FROXEL_MAX_SLICES = 16",
        "ADVANCED_SCREEN_SPACE_SSR_MAX_STEPS = 16",
        "ADVANCED_SCREEN_SPACE_SSGI_TAPS = 8",
    ):
        require(core, token, "bounded independent screen-space contract")

    gl = read("src/renderer/draw_common.cpp")
    vk = read("src/renderer/Vulkan/shaders/temporal_resolve.frag")
    for source, label in ((gl, "OpenGL"), (vk, "Vulkan")):
        for token in (
            "ApplyScreenSpaceReflection",
            "ApplyScreenSpaceGI",
        ):
            require(source, token, f"{label} screen-space implementation")
        # REN-09 moved the froxel leaf out of the presentation tail.
        if "ApplyFroxelVolumetrics" in source:
            raise AssertionError(f"{label} resolve must not keep the unshadowed froxel haze")
    require(temporal, "allowed && r_rendererModernQuality.GetBool(),\n\t\tfalse,",
            "the froxel leaf no longer requests the presentation tail")
    for path, token in (
        ("src/renderer/draw_volumetric.cpp", "RB_Volumetric_GL_InjectLight"),
        ("src/renderer/Vulkan/vk_PostProcess.cpp", "VK_PostProcess_DrawVolumetricLights"),
        ("src/renderer/VolumetricLighting.cpp", "R_Volumetric_Requested"),
    ):
        require(read(path), token, "REN-09 shadowed volumetric implementation")


def test_volumetric_fallbacks_match_cvar_defaults() -> None:
    # A non-finite volumetric setting falls back to a named constant, which
    # must equal its cvar's default; each call must use its own cvar's constant.
    lighting = read("src/renderer/VolumetricLighting.cpp")
    defaults: dict[str, str] = {}
    for path in ("src/renderer/VolumetricLighting.cpp", "src/renderer/TemporalPresentation.cpp"):
        for name, default in re.findall(r'idCVar\s+\w+\(\s*"(\w+)",\s*"([^"]*)"', read(path)):
            defaults[name] = default
    constants: dict[str, str] = {}
    for constant, value, cvar in re.findall(
        r"static const float (VOLUMETRIC_DEFAULT_\w+) = ([0-9.]+)f;\s*// (\w+)", lighting
    ):
        if cvar not in defaults:
            raise AssertionError(f"{constant} names {cvar}, which is not a volumetric cvar")
        if float(value) != float(defaults[cvar]):
            raise AssertionError(f"{constant} is {value} but {cvar} defaults to {defaults[cvar]}")
        constants[constant] = cvar
    calls = re.findall(
        r"R_Volumetric_ClampFinite\(\s*(\w+)\.GetFloat\(\)[^;]*,\s*([^,;]+?)\s*\);", lighting
    )
    if not calls or len(calls) != lighting.count("R_Volumetric_ClampFinite(") - 1:
        raise AssertionError("every R_Volumetric_ClampFinite call must clamp a cvar's GetFloat()")
    for variable, fallback in calls:
        if constants.get(fallback) != variable:
            raise AssertionError(
                f"{variable} must fall back to the constant of its own default, not {fallback}"
            )


# GLSL enough to run the reflection code of the resolve shaders as C++.
REFLECTION_SHIM = r"""
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>
namespace glsl {
struct vec2 { float x, y; vec2() = default; explicit vec2(float s) : x(s), y(s) {} vec2(float a, float b) : x(a), y(b) {} };
struct vec3 {
    union { struct { float x, y, z; }; vec2 xy; };
    vec3() = default; explicit vec3(float s) : x(s), y(s), z(s) {} vec3(float a, float b, float c) : x(a), y(b), z(c) {}
    vec3(vec2 a, float c) : x(a.x), y(a.y), z(c) {}
    float &operator[](int i) { return i == 0 ? x : i == 1 ? y : z; }
};
struct vec4 {
    union { struct { float x, y, z, w; }; struct { float r, g, b, a; }; struct { vec2 xy, zw; }; };
    vec4() = default; vec4(float p, float q, float s, float t) : x(p), y(q), z(s), w(t) {}
};
#define EACH(OP) \
    static inline vec2 operator OP(vec2 a, vec2 b) { return vec2(a.x OP b.x, a.y OP b.y); } \
    static inline vec2 operator OP(vec2 a, float b) { return vec2(a.x OP b, a.y OP b); } \
    static inline vec3 operator OP(vec3 a, vec3 b) { return vec3(a.x OP b.x, a.y OP b.y, a.z OP b.z); } \
    static inline vec3 operator OP(vec3 a, float b) { return vec3(a.x OP b, a.y OP b, a.z OP b); }
EACH(+) EACH(-) EACH(*) EACH(/)
static inline vec2 operator-(vec2 a) { return vec2(-a.x, -a.y); }
static inline vec3 operator-(vec3 a) { return vec3(-a.x, -a.y, -a.z); }
static inline float min(float a, float b) { return a < b ? a : b; }
static inline float max(float a, float b) { return a > b ? a : b; }
static inline vec2 max(vec2 a, vec2 b) { return vec2(max(a.x, b.x), max(a.y, b.y)); }
static inline float clamp(float v, float a, float b) { return min(max(v, a), b); }
static inline vec2 clamp(vec2 v, vec2 a, vec2 b) { return vec2(clamp(v.x, a.x, b.x), clamp(v.y, a.y, b.y)); }
static inline float mix(float a, float b, float t) { return a + (b - a) * t; }
static inline vec3 mix(vec3 a, vec3 b, float t) { return a + (b - a) * t; }
static inline vec2 floor(vec2 v) { return vec2(std::floor(v.x), std::floor(v.y)); }
static inline float ceil(float v) { return std::ceil(v); }
static inline float abs(float v) { return std::fabs(v); }
static inline float inversesqrt(float v) { return 1.0f / std::sqrt(v); }
static inline float dot(vec3 a, vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline float length(vec2 a) { return std::sqrt(a.x * a.x + a.y * a.y); }
static inline float length(vec3 a) { return std::sqrt(dot(a, a)); }
static inline vec3 normalize(vec3 a) { return a * inversesqrt(dot(a, a)); }
static inline vec3 cross(vec3 a, vec3 b) { return vec3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static inline vec3 reflect(vec3 i, vec3 n) { return i - n * (2.0f * dot(n, i)); }
static inline float smoothstep(float a, float b, float v) { const float t = clamp((v - a) / (b - a), 0.0f, 1.0f); return t * t * (3.0f - 2.0f * t); }
static inline vec2 smoothstep(vec2 a, vec2 b, vec2 v) { return vec2(smoothstep(a.x, b.x, v.x), smoothstep(a.y, b.y, v.y)); }
enum { WIDTH = 480, HEIGHT = 270 };
static float depthImage[HEIGHT][WIDTH];
static int Texel(float at, int size) { return std::min(std::max(static_cast<int>(std::floor(at * size)), 0), size - 1); }
static vec4 DepthTexture(int, vec2 uv) { return vec4(depthImage[Texel(uv.y, HEIGHT)][Texel(uv.x, WIDTH)], 0, 0, 0); }
"""

REFLECTION_VULKAN_INPUTS = r"""
static const int sceneDepth = 0;
#define texture DepthTexture
static struct { vec4 sceneOutputExtent, currentReconstruct, depthFeedback; } temporal;
static vec2 CameraToTextureUV(vec2 uv) { return uv; }
static vec2 StoredTextureUV(vec2 uv, int) { return uv; }
static void SetInputs(vec4 reconstruct, float projectionZ, float projectionW) {
    temporal.sceneOutputExtent = vec4(1.0f / WIDTH, 1.0f / HEIGHT, 0, 0);
    temporal.currentReconstruct = reconstruct;
    temporal.depthFeedback = vec4(projectionZ, projectionW, 0, 0);
}
"""

REFLECTION_OPENGL_INPUTS = r"""
static const int DepthBuffer = 0;
#define texture2D DepthTexture
static vec2 InvSceneSize, DepthProjection;
static vec4 CurrentReconstructInfo;
static void SetInputs(vec4 reconstruct, float projectionZ, float projectionW) {
    InvSceneSize = vec2(1.0f / WIDTH, 1.0f / HEIGHT);
    CurrentReconstructInfo = reconstruct;
    DepthProjection = vec2(projectionZ, projectionW);
}
"""

# A corridor with a wall 24 units beside the eye and, optionally, a crate.
REFLECTION_SCENE = r"""
struct Hit { float t; vec3 normal; int surface; };
static Hit Cast(vec3 o, vec3 d, bool crate) {
    Hit best = { 1e9f, vec3(0.0f), -1 };
    const struct { int axis; float at; } planes[] = { { 0, 24 }, { 1, -60 }, { 1, 90 }, { 2, -900 }, { 0, -300 } };
    for (int i = 0; i < 5; ++i) {
        const int axis = planes[i].axis;
        const float t = (planes[i].at - o[axis]) / d[axis];
        if (t > 1e-3f && t < best.t) {
            best = { t, vec3(0.0f), i };
            best.normal[axis] = d[axis] > 0 ? -1.0f : 1.0f;
        }
    }
    vec3 low(-60, -60, -420), high(-10, -20, -370);
    float enter = 1e-3f, leave = 1e9f;
    int face = -1;
    for (int axis = 0; crate && axis < 3; ++axis) {
        float a = (low[axis] - o[axis]) / d[axis], b = (high[axis] - o[axis]) / d[axis];
        if (a > b) std::swap(a, b);
        if (a > enter) { enter = a; face = axis; }
        leave = std::min(leave, b);
    }
    if (face >= 0 && enter < leave && enter < best.t) {
        best = { enter, vec3(0.0f), 5 };
        best.normal[face] = d[face] > 0 ? -1.0f : 1.0f;
    }
    return best;
}
static void Run(bool crate, float steps) {
    const float reach = 512.0f, halfX = 1.0f, halfY = static_cast<float>(HEIGHT) / WIDTH;
    SetInputs(vec4(halfX, halfY, 0, 0), -1.0f, -6.0f);
    static int surface[HEIGHT][WIDTH];
    static vec3 where[HEIGHT][WIDTH], normals[HEIGHT][WIDTH];
    for (int y = 0; y < HEIGHT; ++y) for (int x = 0; x < WIDTH; ++x) {
        const vec3 d(((x + 0.5f) / WIDTH * 2 - 1) * halfX, ((y + 0.5f) / HEIGHT * 2 - 1) * halfY, -1);
        const Hit seen = Cast(vec3(0.0f), d, crate);
        surface[y][x] = seen.surface;
        where[y][x] = d * seen.t;
        normals[y][x] = seen.normal;
        depthImage[y][x] = (6.0f / -seen.t + 2.0f) * 0.5f;
    }
    int expected = 0, missing = 0, drawn = 0, wrong = 0;
    for (int y = 0; y < HEIGHT; ++y) for (int x = 0; x < WIDTH; ++x) {
        const vec2 uv((x + 0.5f) / WIDTH, (y + 0.5f) / HEIGHT);
        const float depth = depthImage[y][x];
        const vec3 position = CurrentViewPosition(uv, depth), normal = DepthNormal(uv, depth, position);
        const vec3 ray = normalize(reflect(normalize(position), normal));
        const vec3 hit = TraceReflection(position, normal,
            position + normal * max(1.0f, abs(position.z) * 0.002f), ray, reach, steps);
        // What a perfect mirror shows here.
        const vec3 mirrored = reflect(normalize(where[y][x]), normals[y][x]);
        const Hit truth = Cast(where[y][x] + normals[y][x] * 0.01f, mirrored, crate);
        if (hit.z >= 0.5f) {
            ++drawn;
            wrong += surface[Texel(hit.y, HEIGHT)][Texel(hit.x, WIDTH)] != truth.surface;
        }
        // It must be drawn wherever the screen holds it, away from the fades.
        const vec3 at = where[y][x] + mirrored * truth.t;
        const vec2 shown = ProjectCurrentView(at);
        if (truth.t > reach * 0.65f || at.z > -1 || min(shown.x, shown.y) < 0.1f || max(shown.x, shown.y) > 0.9f
                || dot(mirrored, normalize(-where[y][x])) > 0.3f || abs(Cast(vec3(0.0f), at, crate).t - 1) > 1e-3f) {
            continue;
        }
        ++expected;
        missing += hit.z < 0.5f;
    }
    std::printf("%d %d %d %d\n", expected, missing, drawn, wrong);
}
}
int main() {
    for (const float steps : { 4.0f, 10.0f, 16.0f }) {
        glsl::Run(false, steps);
        glsl::Run(true, steps);
    }
}
"""


def opengl_resolve_shader() -> str:
    source = read("src/renderer/draw_common.cpp")
    source = source[source.index("RB_EnsureTemporalResolveProgram( void ) {"):]
    source = section(source, "static const char *fragmentSource =", "static bool")
    return "".join(re.findall(r'^\s*"(.*)"', source, re.M)).replace("\\n", "\n").replace("\\t", "\t")


def shader_function(shader: str, signature: str) -> str:
    start = shader.index(signature)
    depth = 0
    for end in range(shader.index("{", start), len(shader)):
        depth += {"{": 1, "}": -1}.get(shader[end], 0)
        if depth == 0:
            # C++ would read the shader's constants as doubles.
            return re.sub(r"(?<![\w.])(\d+\.\d+(?:e-?\d+)?)", r"\1f", shader[start:end + 1]) + "\n"
    raise AssertionError(f"unterminated {signature!r}")


def test_screen_space_reflections_leave_no_lines() -> None:
    # The reflection march used to accept a hit only when a step happened to end
    # just behind a surface: 85% of what this corridor should mirror was missing,
    # and the rest showed as one line per step along the walls (#323).
    vulkan = read("src/renderer/Vulkan/shaders/temporal_resolve.frag")
    epsilon = re.search(r"const float kDepthEpsilon = [^;]+;", vulkan)
    results = {}
    with tempfile.TemporaryDirectory() as folder:
        for backend, shader, inputs in (
            ("Vulkan", vulkan, f"static {epsilon.group(0)}\n" + REFLECTION_VULKAN_INPUTS),
            ("OpenGL", opengl_resolve_shader(), REFLECTION_OPENGL_INPUTS),
        ):
            functions = "".join(
                shader_function(shader, signature)
                for signature in (
                    "float ViewZFromDepth(", "float SceneDepthAt(", "vec3 ViewPositionAtZ(",
                    "vec3 CurrentViewPosition(", "vec2 ProjectCurrentView(", "vec3 SurfaceTangent(",
                    "vec3 DepthNormal(", "vec3 RayOnScreen(", "float SceneSurfaceZ(",
                    "float RayBehindSurface(", "vec3 TraceReflection(",
                )
            )
            source = Path(folder) / f"{backend}.cpp"
            source.write_text(REFLECTION_SHIM + inputs + functions + REFLECTION_SCENE, encoding="utf-8")
            program = source.with_suffix(".exe")
            subprocess.run(
                [shutil.which("clang++") or "c++", "-std=c++17", "-O1", str(source), "-o", str(program)], check=True
            )
            results[backend] = [
                tuple(map(int, line.split()))
                for line in subprocess.run(
                    [str(program)], check=True, capture_output=True, text=True
                ).stdout.splitlines()
            ]
    if results["Vulkan"] != results["OpenGL"]:
        raise AssertionError(f"the backends must draw the same reflections: {results}")
    for expected, missing, drawn, wrong in results["Vulkan"]:
        if expected < 10000 or missing > expected * 0.02 or wrong > drawn * 0.02:
            raise AssertionError(
                f"reflections: {missing} of {expected} pixels missing, {wrong} of {drawn} show another surface"
            )


def main() -> int:
    tests = [value for name, value in sorted(globals().items()) if name.startswith("test_")]
    for test in tests:
        test()
    print("renderer_advanced_lighting: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
