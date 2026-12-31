// openQ4 Native Vulkan Clustered Forward+ — Shared Fragment Definitions & Helpers.
// Included by clustered_interaction_classic.frag and clustered_interaction_pbr.frag.

#include "framebuffer_coords.glsl"
#include "light_profile.glsl"
#include "point_shadow_math.glsl"
#include "shadow_moment_resolve.glsl"

// Guarantee hardware Early-Z / Hi-Z rejection on additive lighting passes.
layout(early_fragment_tests) in;

// Specialization constants (constant_id 0..3; 15 is lowerOrigin in framebuffer_coords.glsl).
// Allows the Vulkan driver to dead-code-eliminate unused shadow/filter/effect paths at
// pipeline creation time, drastically reducing VGPR pressure and register spills.
layout(constant_id = 0) const uint kSpecFlags           = 0x1Fu;
layout(constant_id = 1) const uint kSpecProjFilterMode  = 3u; // 0=HW Poisson no-union, 1=PCSS-9 bilinear no-union, 2=PCSS-13/union bilinear, 3=all
layout(constant_id = 2) const uint kSpecPointFilterMode = 1u; // 0 = shipped 9-tap gather grid only; 1 = all (incl. general Poisson/Vogel); 2 = 13-tap disc, hardware compare; 3 = 5-tap ring, hardware compare
layout(constant_id = 3) const uint kSpecDebugMode       = 0u; // 0 = normal; 1 = cluster heatmap

const uint kSpecBitHasProjShadow     = 1u << 0;
const uint kSpecBitHasPointShadow    = 1u << 1;
const uint kSpecBitHasMoments        = 1u << 2;
const uint kSpecBitHasContactShadows = 1u << 3;
const uint kSpecBitHasExtras         = 1u << 4;
const uint kSpecBitUseSubgroup       = 1u << 5;
const uint kSpecBitDiscardUnlit      = 1u << 6;
const uint kSpecBitLightShaping      = 1u << 7;
const uint kSpecBitPassRounding      = 1u << 8;

#ifdef VK_CLUSTERED_INDIRECT
// GPU-driven Multi-Draw Indirect (REN-16): Set 0 carries per-draw indirect metadata
// and a bindless surface texture table (UPDATE_AFTER_BIND, PARTIALLY_BOUND), keeping
// Sets 4 and 5 at their exact canonical indices.
struct ClusteredIndirectMeta {
    mat4  mvp;
    uvec4 texIndices; // x=specTable/extra, y=bump, z=diffuse, w=specular
    vec4  scissorRect; // Vulkan framebuffer pixel scissor [x0, y0, x1, y1)
};
layout(set = 0, binding = 0, std430) readonly buffer ClusteredIndirectMetaBuf {
    ClusteredIndirectMeta meta[];
} indirectMeta;
layout(set = 0, binding = 1) uniform sampler2D uSurfaceTextures[512];
layout(location = 11) flat in uint vDrawIndex;
#define CL_DRAW_INDEX vDrawIndex
#define CL_DRAW_FLAGS drawBuf.draws[vDrawIndex].flagsAndMeta.x
#define specularTableMap uSurfaceTextures[nonuniformEXT(indirectMeta.meta[vDrawIndex].texIndices.x)]
#define bumpMap          uSurfaceTextures[nonuniformEXT(indirectMeta.meta[vDrawIndex].texIndices.y)]
#define diffuseMap       uSurfaceTextures[nonuniformEXT(indirectMeta.meta[vDrawIndex].texIndices.z)]
#define specularMap      uSurfaceTextures[nonuniformEXT(indirectMeta.meta[vDrawIndex].texIndices.w)]
#else
// Per-surface material samplers (Sets 0..3; unchanged across all clustered lights).
layout(set = 0, binding = 0) uniform sampler2D specularTableMap;
layout(set = 1, binding = 0) uniform sampler2D bumpMap;
layout(set = 2, binding = 0) uniform sampler2D diffuseMap;
layout(set = 3, binding = 0) uniform sampler2D specularMap;

layout(push_constant) uniform ClusteredPushConstants {
    mat4 mvp;
    uint drawIndex;
    uint drawFlags;
    uint pad0;
    uint pad1;
} pc;
#define CL_DRAW_INDEX pc.drawIndex
#define CL_DRAW_FLAGS pc.drawFlags
#endif

// Set 4: Per-view clustered data & fixed auxiliary samplers (bound once per view).
layout(set = 4, binding = 0, std140) uniform ClusteredViewParams {
    uvec4 gridDims;           // x=tilesX, y=tilesY, z=slicesZ, w=lightCount
    vec4  depthParams;        // x=nearZ, y=farZ, z=1/log(farZ/nearZ), w=1/nearZ
    vec4  viewportInfo;       // x=vpX, y=vpYGL, z=tilesX/vpW, w=tilesY/vpH
    vec4  viewOriginFb;       // xyz=world vieworg, w=fbHeight
    vec4  ambientDirAndFlags; // xyz=ambientDir, w=lowerOrigin
    vec4  csProj;             // P[0], P[5], P[8], P[9]
    vec4  csDepth;            // P[10], P[14], 0, fbHeight
    vec4  csViewport;         // vpX, vpYGL, 1/vpW, 1/vpH
    vec4  csDepthRect;        // vpW/texW, vpH/texH, clampMaxX, clampMaxY
    vec4  csParams0;          // strength, length, thickness, steps
    vec4  csParams1;          // softness, bias, invFadeDist, 0
    vec4  sssParams;          // strength, wrap, scatter, shadowTint
    vec4  decalParams;        // enabled, matteRoughness, matteSpecDamp, bloodRoughness
    vec4  enhancedParams;     // specBoost, fresnel, normalScale, debugMode
    uvec4 globalFlags;        // x=translucentReceiversShadow, y=contactShadowsView, z=decalSurfaceView, w=maskWords
} view;

struct ClusteredLightRecord {
    vec4  worldOriginRadius;
    vec4  colorAndFlags;
    vec4  lightProjS;
    vec4  lightProjT;
    vec4  lightProjQ;
    vec4  lightFalloffS;
    vec4  scissorPx;
    vec4  csLightView;
    uvec4 meta; // x=falloffIdx|(projIdx<<16), y=(localSh+1)|((globalSh+1)<<16), z=lightFlags, w=spectrum
};

// Uniform blocks, not storage buffers: the loop reads ten vectors per light and
// three times as many for a shadow, and uniform reads have a cache of their own.
layout(set = 4, binding = 1, std140) uniform ClusteredLightsBuffer {
    ClusteredLightRecord lights[256];
} lightBuf;

struct ClusteredShadowRecord {
    vec4  shadowRow0[4];
    vec4  shadowRow1[4];
    vec4  shadowRow2[4];
    vec4  shadowRow3[4];
    vec4  atlasRects[4];
    vec4  splitDepths;
    vec4  cascadeBiasScale;
    vec4  texelDepthStep;
    vec4  normalOffsetWorld;
    vec4  biasParams;
    vec4  texelSize;
    vec4  filterParams;
    vec4  pcssParams;
    vec4  unionAndFade;
    vec4  momentAtlas;
    vec4  momentParams;
    uvec4 meta; // x=kind (1=proj, 2=point), y=mapSlotIndex, z=flags, w=0
};

layout(set = 4, binding = 2, std140) uniform ClusteredShadowsBuffer {
    ClusteredShadowRecord shadows[128];
} shadowBuf;

layout(set = 4, binding = 3, std430) readonly buffer ClusteredGridBuffer {
    uint clusterBits[];
} gridBuf;

struct ClusteredDrawRecord {
    vec4  modelRow0;
    vec4  modelRow1;
    vec4  modelRow2;
    vec4  normalRow0;
    vec4  normalRow1;
    vec4  normalRow2;
    vec4  viewDepthRow;
    vec4  bumpMatrixS;
    vec4  bumpMatrixT;
    vec4  diffuseMatrixS;
    vec4  diffuseMatrixT;
    vec4  specularMatrixS;
    vec4  specularMatrixT;
    vec4  diffuseColor;
    vec4  specularColor;
    vec4  flatDiffuseParams;
    vec4  celParams;
    vec4  vcAndSurfaceParams;
    vec4  pbrMaterialParams;
    vec4  pbrParallaxParams;
    vec4  pbrParallaxFade;
    uvec4 flagsAndMeta;
    uint  lightMask[8];
    uint  localShadowMask[8];
};

layout(set = 4, binding = 4, std430) readonly buffer ClusteredDrawsBuffer {
    ClusteredDrawRecord draws[];
} drawBuf;

layout(set = 4, binding = 5) uniform sampler2D sceneDepthMap;
layout(set = 4, binding = 6) uniform sampler2D decalSurfaceMap;
layout(set = 4, binding = 7) uniform sampler2D shadowMomentMapR;
layout(set = 4, binding = 8) uniform sampler2D shadowMomentMapG;
layout(set = 4, binding = 9) uniform sampler2D shadowMomentMapB;
layout(set = 4, binding = 10) uniform sampler2D shadowBlueNoiseMap;

// Set 5: Per-view bindless light cookies and shadow maps (UPDATE_AFTER_BIND, PARTIALLY_BOUND).
layout(set = 5, binding = 0) uniform sampler2D       uLightCookies[128];
layout(set = 5, binding = 1) uniform sampler2DShadow uProjShadowCompare[32];
layout(set = 5, binding = 2) uniform sampler2D       uProjShadowRaw[32];
layout(set = 5, binding = 3) uniform samplerCubeShadow uPointShadowCompare[96];
layout(set = 5, binding = 4) uniform samplerCube     uPointShadowRaw[96];

layout(location = 0) in vec2 vBumpTexCoord;
layout(location = 1) in vec2 vDiffuseTexCoord;
layout(location = 2) in vec2 vSpecularTexCoord;
layout(location = 3) in vec3 vWorldPos;
layout(location = 4) in vec3 vWorldNormal;
layout(location = 5) in vec3 vWorldTangent0;
layout(location = 6) in vec3 vWorldTangent1;
layout(location = 7) in vec3 vVertexColor;
layout(location = 8) in vec2 vDepthAndLocalZ;
layout(location = 9) in vec3 vShadowWorldNormal;
layout(location = 10) in vec3 vLocalPos;
layout(location = 12) in vec3 vViewDirTangent;
layout(location = 13) in vec3 vToViewTangent;

layout(location = 0) out vec4 outColor;
#ifdef VK_HDR_DOMAIN_MRT
layout(location = 1) out vec4 outPBRColor;
#endif

// A pixel no light reaches. The pass adds onto the scene, so writing its zero
// is a blend, one per sample and target, that changes nothing.
void ClusteredWriteUnlit() {
    if ((kSpecFlags & kSpecBitDiscardUnlit) != 0u) discard;
    outColor = vec4(0.0);
#ifdef VK_HDR_DOMAIN_MRT
    outPBRColor = vec4(0.0);
#endif
}

// Light flags
const uint kLightFlagAmbient          = 1u << 0;
const uint kLightFlagNoSpecular       = 1u << 1;
const uint kLightFlagParallel         = 1u << 2;
const uint kLightFlagPoint            = 1u << 3;
const uint kLightFlagContactShadow    = 1u << 4;
const uint kLightFlagBacksides        = 1u << 5;
const uint kLightFlagFalloffClampZero = 1u << 6;
const uint kLightFlagProjClampZero    = 1u << 7;
const uint kLightFlagByDirection      = 1u << 8;

// Draw flags
const uint kDrawFlagPBR            = 1u << 0;
const uint kDrawFlagTranslucent    = 1u << 1;
const uint kDrawFlagEnhanced       = 1u << 2;
const uint kDrawFlagSkinSSS        = 1u << 3;
const uint kDrawFlagDecalSurface   = 1u << 4;
const uint kDrawFlagContactShadows = 1u << 5;
const uint kDrawFlagBacksides      = 1u << 6;
const uint kDrawFlagPBRDebug       = 1u << 7;
const uint kDrawFlagWeaponDepth    = 1u << 8;
const uint kDrawFlagFlatDiffuse    = 1u << 9;
const uint kDrawFlagCelBanded      = 1u << 10;
const uint kDrawFlagNonOrtho       = 1u << 11;

vec3 SafeNormalize(vec3 value) {
    return value * inversesqrt(max(dot(value, value), 1.0e-8));
}

// Exact mirror of R_GlobalPointToLocal(modelMatrix, worldPt) for non-orthonormal
// model matrices (e.g. cl_gunfov_adjust weapon viewmodels, scaled func_static).
vec3 ClusteredGlobalPointToLocal(vec3 worldPt, vec4 mRow0, vec4 mRow1, vec4 mRow2) {
    vec3 t = worldPt - vec3(mRow0.w, mRow1.w, mRow2.w);
    return vec3(
        dot(t, vec3(mRow0.x, mRow1.x, mRow2.x)),
        dot(t, vec3(mRow0.y, mRow1.y, mRow2.y)),
        dot(t, vec3(mRow0.z, mRow1.z, mRow2.z)));
}

uint ClusteredComputeClusterBase(vec2 fragGL, float eyeDepth) {
    int tx = clamp(int(floor((fragGL.x - view.viewportInfo.x) * view.viewportInfo.z)),
        0, int(view.gridDims.x) - 1);
    int ty = clamp(int(floor((fragGL.y - view.viewportInfo.y) * view.viewportInfo.w)),
        0, int(view.gridDims.y) - 1);
    float clampedDepth = clamp(eyeDepth, view.depthParams.x, view.depthParams.y);
    float sliceNorm = log(clampedDepth * view.depthParams.w) * view.depthParams.z;
    int sz = clamp(int(floor(sliceNorm * float(view.gridDims.z))),
        0, int(view.gridDims.z) - 1);
    return (uint(sz) * view.gridDims.x * view.gridDims.y
        + uint(ty) * view.gridDims.x + uint(tx)) * 8u;
}

vec3 ClusteredDebugHeatmap(uint count) {
    if (count == 0u) return vec3(0.02, 0.04, 0.14);
    float t = clamp(float(count) / 16.0, 0.0, 1.0);
    vec3 c0 = vec3(0.0, 0.65, 0.95);
    vec3 c1 = vec3(0.1, 0.95, 0.25);
    vec3 c2 = vec3(1.0, 0.85, 0.05);
    vec3 c3 = vec3(1.0, 0.12, 0.08);
    if (t < 0.333) return mix(c0, c1, t * 3.0);
    if (t < 0.666) return mix(c1, c2, (t - 0.333) * 3.0);
    return mix(c2, c3, (t - 0.666) * 3.0);
}

// ---------------------------------------------------------------------------
// The classic pass blends every light on its own into eight bits per channel, so
// each contribution is rounded to a whole step and less than half a step is
// lost. Added up unrounded, a surface in the reach of many lights is brighter.
// ---------------------------------------------------------------------------
const float kPassSteps = 255.0;

bool ClusteredLostInRounding(vec3 contribution) {
    return (kSpecFlags & kSpecBitPassRounding) != 0u
        && max(contribution.r, max(contribution.g, contribution.b)) * kPassSteps < 0.5;
}

vec3 ClusteredPassContribution(vec3 contribution) {
    return (kSpecFlags & kSpecBitPassRounding) != 0u
        ? floor(contribution * kPassSteps + 0.5) * (1.0 / kPassSteps) : contribution;
}

// ---------------------------------------------------------------------------
// Analytical light-cookie sampling (uniform-flow worldPosDx/Dy -> textureGrad)
// ---------------------------------------------------------------------------
bool ClusteredSampleFalloffProj(uint lightIdx, uint lightFlags, vec4 worldPos4, vec3 worldPosDx, vec3 worldPosDy,
        out vec3 outFalloffProj) {
    vec4 projQ = lightBuf.lights[lightIdx].lightProjQ;
    float q = dot(worldPos4, projQ);
    if (abs(q) < 1.0e-8) {
        outFalloffProj = vec3(0.0);
        return false;
    }

    vec4 falloffS = lightBuf.lights[lightIdx].lightFalloffS;
    vec2 fUv = vec2(dot(worldPos4, falloffS), 0.5);
    vec2 fDx = vec2(dot(worldPosDx, falloffS.xyz), 0.0);
    vec2 fDy = vec2(dot(worldPosDy, falloffS.xyz), 0.0);
    if ((lightFlags & kLightFlagFalloffClampZero) != 0u) {
        float fPad = max(abs(fDx.x), abs(fDy.x)) + 0.015625;
        if (fUv.x <= -fPad || fUv.x >= 1.0 + fPad) {
            outFalloffProj = vec3(0.0);
            return false;
        }
    }

    vec4 projS = lightBuf.lights[lightIdx].lightProjS;
    vec4 projT = lightBuf.lights[lightIdx].lightProjT;
    float s = dot(worldPos4, projS);
    float t = dot(worldPos4, projT);
    float invQ = 1.0 / q;
    vec2 pUv = vec2(s, t) * invQ;
    vec2 pDx = (vec2(dot(worldPosDx, projS.xyz), dot(worldPosDx, projT.xyz))
        - pUv * dot(worldPosDx, projQ.xyz)) * invQ;
    vec2 pDy = (vec2(dot(worldPosDy, projS.xyz), dot(worldPosDy, projT.xyz))
        - pUv * dot(worldPosDy, projQ.xyz)) * invQ;
    if ((lightFlags & kLightFlagProjClampZero) != 0u) {
        vec2 pPad = max(abs(pDx), abs(pDy)) + vec2(0.015625);
        if (pUv.x <= -pPad.x || pUv.x >= 1.0 + pPad.x || pUv.y <= -pPad.y || pUv.y >= 1.0 + pPad.y) {
            outFalloffProj = vec3(0.0);
            return false;
        }
    }

    uint texPacked = lightBuf.lights[lightIdx].meta.x;
    uint falloffIdx = texPacked & 0xFFFFu;
    uint projIdx = texPacked >> 16u;

    if ((lightFlags & kLightFlagByDirection) != 0u) {
        vec3 box = 2.0 * vec3(pUv, fUv.x) - 1.0;
        float radius = length(box);
        if (radius >= 1.0) {
            outFalloffProj = vec3(0.0);
            return false;
        }
        vec3 outward = box / max(radius, 1.0e-6);
        outFalloffProj = textureGrad(uLightCookies[nonuniformEXT(falloffIdx)], vec2(0.5 + 0.5 * radius, 0.5),
                vec2(dot(outward, vec3(pDx, fDx.x)), 0.0), vec2(dot(outward, vec3(pDy, fDy.x)), 0.0)).rgb
            * textureLod(uLightCookies[nonuniformEXT(projIdx)], LightProfileImageUV(box), 0.0).rgb;
        return max(outFalloffProj.r, max(outFalloffProj.g, outFalloffProj.b)) > 0.0;
    }

    vec3 falloffVal = textureGrad(uLightCookies[nonuniformEXT(falloffIdx)], fUv, fDx, fDy).rgb;
    if (max(falloffVal.r, max(falloffVal.g, falloffVal.b)) <= 0.0) {
        outFalloffProj = vec3(0.0);
        return false;
    }

    vec3 projVal = textureGrad(uLightCookies[nonuniformEXT(projIdx)], pUv, pDx, pDy).rgb;

    outFalloffProj = falloffVal * projVal;
    return max(outFalloffProj.r, max(outFalloffProj.g, outFalloffProj.b)) > 0.0;
}

// ---------------------------------------------------------------------------
// Direct interaction effects: decal wetness/matte, analytical skin SSS,
// and per-light screen-space contact shadows (matching interaction_effects.glsl).
// ---------------------------------------------------------------------------
vec2 ClusteredSampleDecalSurfaceClass() {
    if (view.decalParams.x <= 0.5) {
        return vec2(0.0);
    }
    ivec2 sz = textureSize(decalSurfaceMap, 0);
    if (sz.x <= 1 || sz.y <= 1) {
        return vec2(0.0);
    }
    ivec2 coord = clamp(ivec2(gl_FragCoord.xy), ivec2(0), sz - ivec2(1));
    vec4 m = texelFetch(decalSurfaceMap, coord, 0);
    if (m.a <= 0.004) {
        return vec2(0.0);
    }
    float signedClass = (m.r - (128.0 / 255.0)) * (255.0 / 127.0);
    return vec2(clamp(signedClass, 0.0, 1.0), clamp(-signedClass, 0.0, 1.0));
}

vec3 ClusteredEvaluateSkinSSSDiffuse(float rawNdotL) {
    float base = max(rawNdotL, 0.0);
    float s = clamp(view.sssParams.x, 0.0, 1.0);
    if (s <= 0.001) {
        return vec3(base);
    }
    float wrap = clamp(view.sssParams.y, 0.0, 1.0);
    float scatter = clamp(view.sssParams.z, 0.0, 1.0);
    vec3 w = wrap * vec3(1.0, 0.52, 0.24);
    vec3 wrapped = max(vec3(rawNdotL) + w, vec3(0.0)) / (vec3(1.0) + w);
    float termBand = clamp(1.0 - abs(rawNdotL), 0.0, 1.0);
    float terminator = termBand * termBand * smoothstep(-wrap - 0.15, 0.25, rawNdotL);
    vec3 sssDiffuse = wrapped + vec3(1.0, 0.30, 0.12) * (scatter * 0.45 * terminator);
    return mix(vec3(base), sssDiffuse, s);
}

vec3 ClusteredEvaluateSkinSSSShadow(float shadowFactor) {
    float sh = clamp(shadowFactor, 0.0, 1.0);
    float t = clamp(view.sssParams.x, 0.0, 1.0) * clamp(view.sssParams.w, 0.0, 1.0);
    if (t <= 0.001 || sh <= 0.0001 || sh >= 0.9999) {
        return vec3(sh);
    }
    vec3 gammaRgb = mix(vec3(1.0), vec3(0.65, 0.90, 1.12), t);
    return pow(vec3(sh), gammaRgb);
}

float ClusteredContactShadowViewZ(float depth01) {
    float ndcZ = depth01 * 2.0 - 1.0;
    float denom = ndcZ + view.csDepth.x;
    if (abs(denom) < 1.0e-5) {
        denom = (denom < 0.0) ? -1.0e-5 : 1.0e-5;
    }
    return (-view.csDepth.y) / denom;
}

float ClusteredEvaluateContactShadow(vec2 fragGL, vec4 csLightView, float weaponScale) {
    if (view.csParams0.x <= 0.001) {
        return 1.0;
    }
    vec2 vpUV = (fragGL - view.csViewport.xy) * view.csViewport.zw;
    bool weaponMode = weaponScale > 1.5;
    float fragDepth = clamp(gl_FragCoord.z * weaponScale, 0.0, 0.999999);
    float viewZ = ClusteredContactShadowViewZ(fragDepth);
    float viewDist = -viewZ;
    float distFade = 1.0 - smoothstep(0.65, 1.0, viewDist * view.csParams1.z);
    if (distFade <= 0.001 || vpUV.x < 0.0 || vpUV.y < 0.0 || vpUV.x > 1.0 || vpUV.y > 1.0) {
        return 1.0;
    }
    vec2 ndc = vpUV * 2.0 - 1.0;
    vec3 viewPos = vec3(
        -viewZ * (ndc.x + view.csProj.z) / view.csProj.x,
        -viewZ * (ndc.y + view.csProj.w) / view.csProj.y,
        viewZ);
    vec3 toLight = (csLightView.w > 0.5) ? (csLightView.xyz - viewPos) : csLightView.xyz;
    float lightDist = length(toLight);
    if (lightDist <= 1.0e-4) {
        return 1.0;
    }
    vec3 rayDir = toLight / lightDist;
    float spaceScale = weaponMode ? 0.35 : 1.0;
    float rayLen = view.csParams0.y * spaceScale;
    if (csLightView.w > 0.5) {
        rayLen = min(rayLen, lightDist * 0.85);
    }
    float thickness = max(view.csParams0.z * spaceScale, 0.25);
    float bias = view.csParams1.y * spaceScale + viewDist * (weaponMode ? 0.0015 : 0.0025);
    float softness = clamp(view.csParams1.x, 0.0, 1.0);
    int baseSteps = clamp(int(view.csParams0.w + 0.5), 4, 16);
    int stepCount = min(baseSteps * 2, 16);
    float invSteps = 1.0 / float(stepCount);
    // Centered half-texel march avoids raw 2x2 Bayer checkerboard speckle inside
    // per-light non-uniform loops where quad-derivative filtering is unavailable.
    float jitter = 0.5;
    float edgeSoft = max(thickness * (0.15 + 0.55 * softness), 0.15);
    float occlusion = 0.0;
    for (int i = 0; i < 16; ++i) {
        if (i >= stepCount) break;
        float t = (float(i) + jitter) * invSteps;
        vec3 samplePos = viewPos + rayDir * (bias + rayLen * t);
        if (samplePos.z >= -0.25) break;
        vec2 sampleNdc = vec2(
            samplePos.x * view.csProj.x / (-samplePos.z) - view.csProj.z,
            samplePos.y * view.csProj.y / (-samplePos.z) - view.csProj.w);
        vec2 sampleVpUV = sampleNdc * 0.5 + 0.5;
        if (sampleVpUV.x < 0.0 || sampleVpUV.y < 0.0 || sampleVpUV.x > 1.0 || sampleVpUV.y > 1.0) break;
        vec2 depthUV = clamp(sampleVpUV * view.csDepthRect.xy, vec2(0.0), view.csDepthRect.zw);
        float rawDepth = textureLod(sceneDepthMap, depthUV, 0.0).r;
        if (weaponMode && rawDepth >= 0.4995) continue;
        float sampleDepthZ = ClusteredContactShadowViewZ(clamp(rawDepth * weaponScale, 0.0, 0.999999));
        float delta = sampleDepthZ - samplePos.z;
        if (delta > bias * 0.35 && delta < thickness + edgeSoft) {
            float nearHit = smoothstep(bias * 0.35, bias + edgeSoft * 0.5, delta);
            float farHit = 1.0 - smoothstep(thickness * 0.55, thickness + edgeSoft, delta);
            float rayEndFade = 1.0 - smoothstep(0.70, 1.0, t);
            vec2 border = min(sampleVpUV, vec2(1.0) - sampleVpUV);
            float screenFade = smoothstep(0.0, 0.04, min(border.x, border.y));
            occlusion = max(occlusion, nearHit * farHit * rayEndFade * screenFade);
        }
    }
    return 1.0 - clamp(occlusion, 0.0, 1.0) * view.csParams0.x * distFade;
}

// ---------------------------------------------------------------------------
// Projected / CSM Shadow Map Evaluation (parity with interaction_shadow.frag)
// ---------------------------------------------------------------------------
const vec2 kShadowFiveTapRingA = vec2(0.670820, 0.223607);
const vec2 kShadowFiveTapRingB = vec2(-0.223607, 0.670820);
const float kShadowLenFiveTapRing = 0.7071065;
const float kShadowLenP1  = 0.5206649;
const float kShadowLenP2  = 0.8433599;
const float kShadowLenP3  = 0.8326287;
const float kShadowLenP4  = 0.6531750;
const float kShadowLenP5  = 0.9818944;
const float kShadowLenP6  = 0.6742141;
const float kShadowLenP7  = 0.9263678;
const float kShadowLenP8  = 0.9121767;
const float kShadowLenP9  = 0.5115044;
const float kShadowLenP10 = 0.9867575;
const float kShadowLenP11 = 0.9866185;
const float kShadowLenP12 = 0.9918755;
const float kShadowGoldenCos = -0.73736888;
const float kShadowGoldenSin =  0.67549029;
const float kWholeLightFade = 0.05;

float ClusteredStableShadowHash(vec3 value) {
    return fract(sin(dot(value, vec3(12.9898, 78.233, 37.719))) * 43758.5453);
}

mat2 ClusteredProjOffsetRotation(float filterMode, vec2 tileTexel, float depth) {
    if (filterMode < 0.5) {
        return mat2(1.0, 0.0, 0.0, 1.0);
    }
    float angle = ClusteredStableShadowHash(vec3(floor(tileTexel), floor(depth * 1024.0))) * 6.2831853;
    float s = sin(angle);
    float c = cos(angle);
    return mat2(c, s, -s, c);
}

float ClusteredShadowBlueNoiseAngle(float temporalPhase) {
    float noise = textureLod(shadowBlueNoiseMap, gl_FragCoord.xy * (1.0 / 64.0), 0.0).r;
    return fract(noise + temporalPhase) * 6.2831853;
}

vec4 ClusteredBuildProjCoord(uint shIdx, int c, vec3 worldPos, vec3 shadowNormal, float sinTheta) {
    float offsetWorld = shadowBuf.shadows[shIdx].normalOffsetWorld[c];
    if (offsetWorld < 0.0) {
        offsetWorld = -offsetWorld * max(dot(vec4(worldPos, 1.0), shadowBuf.shadows[shIdx].shadowRow3[c]), 0.0);
    }
    vec4 offsetPos = vec4(worldPos + shadowNormal * (offsetWorld * sinTheta), 1.0);
    return vec4(
        dot(offsetPos, shadowBuf.shadows[shIdx].shadowRow0[c]),
        dot(offsetPos, shadowBuf.shadows[shIdx].shadowRow1[c]),
        dot(offsetPos, shadowBuf.shadows[shIdx].shadowRow2[c]),
        dot(offsetPos, shadowBuf.shadows[shIdx].shadowRow3[c]));
}

bool ClusteredProjectCoord(vec4 shadowCoord, out vec2 localUv, out float depth) {
    float w = shadowCoord.w;
    if (!(w > 1.0e-5) || w > 65536.0) {
        localUv = vec2(0.0);
        depth = 0.0;
        return false;
    }
    vec2 projectedXY = shadowCoord.xy / w;
    float projectedDepth = shadowCoord.z;
    vec3 projected = vec3(projectedXY, projectedDepth);
    if (any(isnan(projected)) || any(isinf(projected)) || any(greaterThan(abs(projected), vec3(65536.0)))) {
        localUv = vec2(0.0);
        depth = 0.0;
        return false;
    }
    localUv = projectedXY * 0.5 + 0.5;
    depth = projectedDepth;
    return true;
}

float ClusteredProjRawDepth(uint mapSlot, vec2 uv, bool hasUnion, vec2 unionOffset) {
    float depth = textureLod(uProjShadowRaw[nonuniformEXT(mapSlot)], uv, 0.0).r;
    if (kSpecProjFilterMode >= 2u && hasUnion) {
        depth = min(depth, textureLod(uProjShadowRaw[nonuniformEXT(mapSlot)], uv + unionOffset, 0.0).r);
    }
    return depth;
}

float ClusteredProjBilinearCompare(uint mapSlot, vec2 uv, float compareDepth, vec2 atlasSize,
        bool hasUnion, vec2 unionOffset) {
    vec2 f = fract(uv * atlasSize - vec2(0.5));
    vec4 depths = textureGather(uProjShadowRaw[nonuniformEXT(mapSlot)], uv, 0);
    if (kSpecProjFilterMode >= 2u && hasUnion) {
        depths = min(depths, textureGather(uProjShadowRaw[nonuniformEXT(mapSlot)], uv + unionOffset, 0));
    }
    vec4 lit = step(vec4(compareDepth), depths);
    vec2 omf = vec2(1.0) - f;
    vec4 weights = vec4(omf.x * f.y, f.x * f.y, f.x * omf.y, omf.x * omf.y);
    return dot(lit, weights);
}

float ClusteredProjSampleCompare(uint mapSlot, float tapCompareMode, vec2 uv, float compareDepth,
        vec2 atlasSize, bool hasUnion, vec2 unionOffset) {
    if (kSpecProjFilterMode == 0u) {
        return texture(uProjShadowCompare[nonuniformEXT(mapSlot)], vec3(uv, compareDepth));
    }
    if (kSpecProjFilterMode == 1u || kSpecProjFilterMode == 2u) {
        return ClusteredProjBilinearCompare(mapSlot, uv, compareDepth, atlasSize, hasUnion, unionOffset);
    }
    if (tapCompareMode > 1.5) {
        return ClusteredProjBilinearCompare(mapSlot, uv, compareDepth, atlasSize, hasUnion, unionOffset);
    }
    if (tapCompareMode > 0.5) {
        return texture(uProjShadowCompare[nonuniformEXT(mapSlot)], vec3(uv, compareDepth));
    }
    float storedDepth = ClusteredProjRawDepth(mapSlot, uv, hasUnion, unionOffset);
    return compareDepth <= storedDepth ? 1.0 : 0.0;
}

float ClusteredProjSunPenumbraScale(uint shIdx, int c, vec2 tileTexels) {
    vec4 pcss = shadowBuf.shadows[shIdx].pcssParams;
    float sunTan = pcss.w - (pcss.w > 0.5 ? 1.0 : 0.0);
    if (sunTan <= 0.0) return 0.0;
    vec3 s = shadowBuf.shadows[shIdx].shadowRow0[c].xyz;
    vec3 t = shadowBuf.shadows[shIdx].shadowRow1[c].xyz;
    vec3 wAxis = shadowBuf.shadows[shIdx].shadowRow3[c].xyz;
    float wAxisSqr = dot(wAxis, wAxis);
    if (wAxisSqr > 0.0) {
        s -= wAxis * (dot(s, wAxis) / wAxisSqr);
        t -= wAxis * (dot(t, wAxis) / wAxisSqr);
    }
    float across = min(length(s) * tileTexels.x, length(t) * tileTexels.y);
    float depthRate = length(shadowBuf.shadows[shIdx].shadowRow2[c].xyz);
    if (!(across > 0.0) || !(depthRate > 0.0)) return 0.0;
    return sunTan * 0.5 * across / depthRate;
}

float ClusteredSampleProjCascade(uint shIdx, uint mapSlot, int c, vec4 shadowCoord,
        float shadowLightCos, vec3 worldPosDx, vec3 worldPosDy) {
    vec2 localUv;
    float depth;
    if (!ClusteredProjectCoord(shadowCoord, localUv, depth)) return 1.0;
    if (localUv.x <= 0.0 || localUv.x >= 1.0 || localUv.y <= 0.0 || localUv.y >= 1.0) return 1.0;
    if (depth <= 0.0 || depth >= 1.0) return 1.0;

    vec4 atlasRect = shadowBuf.shadows[shIdx].atlasRects[c];
    vec4 texelSize = shadowBuf.shadows[shIdx].texelSize;
    vec4 filterParams = shadowBuf.shadows[shIdx].filterParams;
    // What every map of this class has, so that the other filters fall away.
    if (kSpecProjFilterMode == 1u) filterParams.yzw = vec3(9.0, 2.0, 2.0);
    vec4 pcssParams = shadowBuf.shadows[shIdx].pcssParams;
    vec4 biasParams = shadowBuf.shadows[shIdx].biasParams;
    vec4 unionAndFade = shadowBuf.shadows[shIdx].unionAndFade;

    vec2 uv = mix(atlasRect.xy, atlasRect.zw, localUv);
    vec2 rectMin = min(atlasRect.xy, atlasRect.zw);
    vec2 rectMax = max(atlasRect.xy, atlasRect.zw);
    vec2 texelStep = texelSize.xy * sign(atlasRect.zw - atlasRect.xy);
    float guardRadius = max(0.5, pcssParams.z + 0.75);
    vec2 guardBand = abs(texelSize.xy) * guardRadius;
    vec2 clampMin = rectMin + guardBand;
    vec2 clampMax = rectMax - guardBand;
    clampMin = min(clampMin, clampMax);
    uv = clamp(uv, clampMin, clampMax);

    vec2 tileTexels = floor(abs(atlasRect.zw - atlasRect.xy) / max(abs(texelSize.xy), vec2(1.0e-6)) + vec2(0.5));
    vec2 tileTexel = clamp(localUv * tileTexels, vec2(guardRadius), max(tileTexels - vec2(guardRadius), vec2(guardRadius)));
    mat2 rotation = ClusteredProjOffsetRotation(filterParams.z, tileTexel, depth);

    // Biases (exact match with interaction_shadow.frag ShadowBiases)
    float lightCos = clamp(shadowLightCos, 0.20, 1.0);
    float sinTheta = sqrt(max(1.0 - lightCos * lightCos, 0.0));
    float slopeBias = min(sinTheta / lightCos, 4.0);
    float texelStepDepth = shadowBuf.shadows[shIdx].texelDepthStep[c];
    float scalarBias = (biasParams.x + biasParams.y * sinTheta) * shadowBuf.shadows[shIdx].cascadeBiasScale[c];
    float texelBias = texelSize.z * texelStepDepth * (1.0 + slopeBias);
    float receiverPlaneBias = 0.0;
    if (pcssParams.w > 0.5) {
        vec3 row2 = shadowBuf.shadows[shIdx].shadowRow2[c].xyz;
        float depthGrad = abs(dot(worldPosDx, row2)) + abs(dot(worldPosDy, row2));
        receiverPlaneBias = depthGrad * max(pcssParams.z, 1.0);
    }
    float receiverBias = max(max(scalarBias, 0.0), max(max(texelBias, receiverPlaneBias), 0.0));
    float footprintBias = max(texelStepDepth, 0.0) * slopeBias;
    float baseCompareDepth = depth - receiverBias;

    vec2 unionOffset = unionAndFade.zw;
    bool hasUnion = (kSpecProjFilterMode >= 2u) && any(notEqual(unionOffset, vec2(0.0)));
    vec2 atlasSize = (kSpecProjFilterMode == 1u || kSpecProjFilterMode == 2u || (kSpecProjFilterMode == 3u && filterParams.w > 1.5))
        ? (vec2(1.0) / max(abs(texelSize.xy), vec2(1.0e-6))) : vec2(0.0);

    if (kSpecProjFilterMode == 3u && filterParams.z > 2.5) {
        float vogelRadius = filterParams.x;
        if (vogelRadius <= 0.0 || filterParams.y <= 1.0) {
            return ClusteredProjSampleCompare(mapSlot, filterParams.w, uv, baseCompareDepth, atlasSize, hasUnion, unionOffset);
        }
        int sampleCount = clamp(int(floor(filterParams.y + 0.5)), 1, 13);
        float invCount = 1.0 / float(sampleCount);
        float phi = ClusteredShadowBlueNoiseAngle(pcssParams.x);
        vec2 dir = vec2(cos(phi), sin(phi));
        vec2 vogelTap = texelStep * vogelRadius;
        float vogelTapBias = footprintBias * vogelRadius;
        float vogelResult = 0.0;
        for (int i = 0; i < 13; i++) {
            if (i >= sampleCount) break;
            float r = sqrt((float(i) + 0.5) * invCount);
            vec2 offset = dir * r;
            vogelResult += ClusteredProjSampleCompare(mapSlot, filterParams.w,
                clamp(uv + offset * vogelTap, clampMin, clampMax),
                baseCompareDepth - r * vogelTapBias, atlasSize, hasUnion, unionOffset);
            dir = vec2(dir.x * kShadowGoldenCos - dir.y * kShadowGoldenSin,
                dir.x * kShadowGoldenSin + dir.y * kShadowGoldenCos);
        }
        return vogelResult * invCount;
    }

    float centreLit = -1.0;
    float filterRadius = filterParams.x;
    if (kSpecProjFilterMode != 0u && abs(filterParams.z - 2.0) <= 0.5
            && !(filterParams.w > 0.5 && filterParams.w < 1.5)
            && pcssParams.x > 0.0 && pcssParams.y > 0.0) {
        float sunPenumbra = ClusteredProjSunPenumbraScale(shIdx, c, tileTexels);
        float searchRadius = max(sunPenumbra > 0.0 ? pcssParams.y : pcssParams.x, 0.5);
        vec2 searchTap = texelStep * searchRadius;
        float searchBias = footprintBias * searchRadius;
        float blockerDepth = 0.0;
        float blockerCount = 0.0;
        float d0 = ClusteredProjRawDepth(mapSlot, uv, hasUnion, unionOffset);
        if (filterParams.w < 0.5) {
            centreLit = baseCompareDepth <= d0 ? 1.0 : 0.0;
        }
        if (d0 < baseCompareDepth) { blockerDepth += d0; blockerCount += 1.0; }
        float d1 = ClusteredProjRawDepth(mapSlot, clamp(uv + (rotation * vec2(-0.326212, -0.405805)) * searchTap, clampMin, clampMax), hasUnion, unionOffset);
        float d2 = ClusteredProjRawDepth(mapSlot, clamp(uv + (rotation * vec2(-0.840144, -0.073580)) * searchTap, clampMin, clampMax), hasUnion, unionOffset);
        float d3 = ClusteredProjRawDepth(mapSlot, clamp(uv + (rotation * vec2(-0.695914,  0.457137)) * searchTap, clampMin, clampMax), hasUnion, unionOffset);
        float d4 = ClusteredProjRawDepth(mapSlot, clamp(uv + (rotation * vec2(-0.203345,  0.620716)) * searchTap, clampMin, clampMax), hasUnion, unionOffset);
        if (d1 < baseCompareDepth - kShadowLenP1 * searchBias) { blockerDepth += d1; blockerCount += 1.0; }
        if (d2 < baseCompareDepth - kShadowLenP2 * searchBias) { blockerDepth += d2; blockerCount += 1.0; }
        if (d3 < baseCompareDepth - kShadowLenP3 * searchBias) { blockerDepth += d3; blockerCount += 1.0; }
        if (d4 < baseCompareDepth - kShadowLenP4 * searchBias) { blockerDepth += d4; blockerCount += 1.0; }
        float d5 = ClusteredProjRawDepth(mapSlot, clamp(uv + (rotation * vec2( 0.962340, -0.194983)) * searchTap, clampMin, clampMax), hasUnion, unionOffset);
        float d6 = ClusteredProjRawDepth(mapSlot, clamp(uv + (rotation * vec2( 0.473434, -0.480026)) * searchTap, clampMin, clampMax), hasUnion, unionOffset);
        float d7 = ClusteredProjRawDepth(mapSlot, clamp(uv + (rotation * vec2( 0.519456,  0.767022)) * searchTap, clampMin, clampMax), hasUnion, unionOffset);
        float d8 = ClusteredProjRawDepth(mapSlot, clamp(uv + (rotation * vec2( 0.185461, -0.893124)) * searchTap, clampMin, clampMax), hasUnion, unionOffset);
        if (d5 < baseCompareDepth - kShadowLenP5 * searchBias) { blockerDepth += d5; blockerCount += 1.0; }
        if (d6 < baseCompareDepth - kShadowLenP6 * searchBias) { blockerDepth += d6; blockerCount += 1.0; }
        if (d7 < baseCompareDepth - kShadowLenP7 * searchBias) { blockerDepth += d7; blockerCount += 1.0; }
        if (d8 < baseCompareDepth - kShadowLenP8 * searchBias) { blockerDepth += d8; blockerCount += 1.0; }
        if (blockerCount <= 0.0) {
            filterRadius = 0.0;
        } else {
            float avgBlocker = blockerDepth / blockerCount;
            float separation = max(baseCompareDepth - avgBlocker, 0.0);
            float penumbraRadius = sunPenumbra > 0.0
                ? separation * sunPenumbra / max(shadowCoord.w, 1.0e-4)
                : separation / max(avgBlocker, 1.0e-4) * pcssParams.x;
            float maxRadius = max(filterParams.x, pcssParams.y);
            filterRadius = clamp(max(filterParams.x, penumbraRadius), filterParams.x, maxRadius);
        }
    }

    if (centreLit < 0.0) {
        centreLit = ClusteredProjSampleCompare(mapSlot, filterParams.w, uv, baseCompareDepth, atlasSize, hasUnion, unionOffset);
    }
    if (filterRadius <= 0.0 || filterParams.y <= 1.0) {
        return centreLit;
    }

    vec2 tap = texelStep * filterRadius;
    float tapBias = footprintBias * filterRadius;
    float result = centreLit;
    if (filterParams.y <= 5.0) {
        vec2 o1 = rotation * kShadowFiveTapRingA;
        vec2 o2 = rotation * kShadowFiveTapRingB;
        float ringCompareDepth = baseCompareDepth - kShadowLenFiveTapRing * tapBias;
        result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + o1 * tap, clampMin, clampMax), ringCompareDepth, atlasSize, hasUnion, unionOffset);
        result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + o2 * tap, clampMin, clampMax), ringCompareDepth, atlasSize, hasUnion, unionOffset);
        result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv - o1 * tap, clampMin, clampMax), ringCompareDepth, atlasSize, hasUnion, unionOffset);
        result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv - o2 * tap, clampMin, clampMax), ringCompareDepth, atlasSize, hasUnion, unionOffset);
        return result * (1.0 / 5.0);
    }
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2(-0.326212, -0.405805)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP1 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2(-0.840144, -0.073580)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP2 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2(-0.695914,  0.457137)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP3 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2(-0.203345,  0.620716)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP4 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2( 0.962340, -0.194983)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP5 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2( 0.473434, -0.480026)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP6 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2( 0.519456,  0.767022)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP7 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2( 0.185461, -0.893124)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP8 * tapBias, atlasSize, hasUnion, unionOffset);
    if (kSpecProjFilterMode == 1u || filterParams.y <= 9.0) {
        return result * (1.0 / 9.0);
    }
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2( 0.507431,  0.064425)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP9 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2( 0.896420,  0.412458)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP10 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2(-0.321940, -0.932615)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP11 * tapBias, atlasSize, hasUnion, unionOffset);
    result += ClusteredProjSampleCompare(mapSlot, filterParams.w, clamp(uv + (rotation * vec2(-0.791559, -0.597705)) * tap, clampMin, clampMax), baseCompareDepth - kShadowLenP12 * tapBias, atlasSize, hasUnion, unionOffset);
    return result * (1.0 / 13.0);
}

vec4 ClusteredSampleFilteredMoments(sampler2D momentMap, vec2 uv, vec2 clampMin, vec2 clampMax, vec2 tap) {
    vec4 moments = textureLod(momentMap, uv, 0.0);
    if (tap.x <= 0.0) return moments;
    moments += textureLod(momentMap, clamp(uv + vec2(-0.5, -0.5) * tap, clampMin, clampMax), 0.0);
    moments += textureLod(momentMap, clamp(uv + vec2( 0.5, -0.5) * tap, clampMin, clampMax), 0.0);
    moments += textureLod(momentMap, clamp(uv + vec2(-0.5,  0.5) * tap, clampMin, clampMax), 0.0);
    moments += textureLod(momentMap, clamp(uv + vec2( 0.5,  0.5) * tap, clampMin, clampMax), 0.0);
    return moments * 0.2;
}

vec3 ClusteredSampleProjTranslucentCascade(uint shIdx, vec4 shadowCoord, vec4 atlasRect) {
    vec2 localUv;
    float depth;
    if (!ClusteredProjectCoord(shadowCoord, localUv, depth)) return vec3(1.0);
    if (localUv.x <= 0.0 || localUv.x >= 1.0 || localUv.y <= 0.0 || localUv.y >= 1.0) return vec3(1.0);
    if (depth <= 0.0 || depth >= 1.0) return vec3(1.0);

    vec4 texelSize = shadowBuf.shadows[shIdx].texelSize;
    vec4 pcssParams = shadowBuf.shadows[shIdx].pcssParams;
    vec4 momentAtlas = shadowBuf.shadows[shIdx].momentAtlas;
    vec4 momentParams = shadowBuf.shadows[shIdx].momentParams;

    vec2 uv = mix(atlasRect.xy, atlasRect.zw, localUv);
    vec2 rectMin = min(atlasRect.xy, atlasRect.zw);
    vec2 rectMax = max(atlasRect.xy, atlasRect.zw);
    float guardRadius = max(0.5, pcssParams.z + 0.75);
    vec2 guardBand = abs(texelSize.xy) * guardRadius;
    vec2 clampMin = min(rectMin + guardBand, rectMax - guardBand);
    vec2 clampMax = rectMax - guardBand;
    uv = clamp(uv, clampMin, clampMax);

    float scale = momentAtlas.x;
    vec2 mUv = uv * scale + momentAtlas.yz;
    vec2 mRectMin = rectMin * scale + momentAtlas.yz;
    vec2 mRectMax = rectMax * scale + momentAtlas.yz;
    vec2 halfTexel = vec2(0.5 * momentAtlas.w);
    vec2 mClampMin = min(mRectMin + halfTexel, mRectMax - halfTexel);
    vec2 mClampMax = mRectMax - halfTexel;
    mUv = clamp(mUv, mClampMin, mClampMax);

    vec2 tap = vec2(momentParams.w * momentAtlas.w);
    vec4 mR = ClusteredSampleFilteredMoments(shadowMomentMapR, mUv, mClampMin, mClampMax, tap);
    vec4 mG = ClusteredSampleFilteredMoments(shadowMomentMapG, mUv, mClampMin, mClampMax, tap);
    vec4 mB = ClusteredSampleFilteredMoments(shadowMomentMapB, mUv, mClampMin, mClampMax, tap);
    return vec3(
        ResolveTranslucentShadowMoments(mR, depth, momentParams),
        ResolveTranslucentShadowMoments(mG, depth, momentParams),
        ResolveTranslucentShadowMoments(mB, depth, momentParams));
}

void ClusteredEvaluateProjectedShadow(uint shIdx, vec3 worldPos, vec3 shadowNormal,
        vec3 toLightWorld, float eyeDepth, vec3 worldPosDx, vec3 worldPosDy,
        out float outShadowVis, out vec3 outTransVis) {
    outShadowVis = 1.0;
    outTransVis = vec3(1.0);

    float shadowLightCos = max(dot(shadowNormal, SafeNormalize(toLightWorld)), 0.0);
    float shadowSinTheta = sqrt(max(1.0 - shadowLightCos * shadowLightCos, 0.0));
    uint mapSlot = shadowBuf.shadows[shIdx].meta.y;
    vec4 biasParams = shadowBuf.shadows[shIdx].biasParams;
    vec4 splitDepths = shadowBuf.shadows[shIdx].splitDepths;
    vec4 texelSize = shadowBuf.shadows[shIdx].texelSize;
    vec4 pcssParams = shadowBuf.shadows[shIdx].pcssParams;
    float shadowFade = clamp(shadowBuf.shadows[shIdx].unionAndFade.x, 0.0, 1.0);

    int cascadeCount = clamp(int(biasParams.w + 0.5), 1, 4);
    int interiorSplitCount = cascadeCount - 1;
    int cascadeIndex = 0;
    if (interiorSplitCount > 0 && eyeDepth >= splitDepths.x) {
        cascadeIndex = 1;
        if (interiorSplitCount > 1 && eyeDepth >= splitDepths.y) {
            cascadeIndex = 2;
            if (interiorSplitCount > 2 && eyeDepth >= splitDepths.z) {
                cascadeIndex = 3;
            }
        }
    }

    int wholeLight = int(texelSize.w + 0.5) - 1;
    int nextIndex = cascadeIndex + 1;
    float blend = 0.0;
    if (wholeLight > 0 && cascadeIndex >= wholeLight) {
        vec4 prevCoord = ClusteredBuildProjCoord(shIdx, wholeLight - 1, worldPos, shadowNormal, shadowSinTheta);
        float margin = -1.0;
        if (!(prevCoord.w != prevCoord.w) && prevCoord.w > 1.0e-5 && prevCoord.w <= 65536.0
                && prevCoord.z > 0.0 && prevCoord.z < 1.0) {
            vec2 luv = prevCoord.xy / prevCoord.w * 0.5 + 0.5;
            vec4 rect = shadowBuf.shadows[shIdx].atlasRects[wholeLight - 1];
            float gr = max(0.5, pcssParams.z + 0.75);
            vec2 guard = abs(texelSize.xy) * gr / max(abs(rect.zw - rect.xy), vec2(1.0e-6));
            vec2 edge = min(luv, vec2(1.0) - luv) - guard;
            margin = min(edge.x, edge.y);
        }
        float held = clamp(margin / kWholeLightFade, 0.0, 1.0);
        cascadeIndex = wholeLight;
        nextIndex = wholeLight - 1;
        if (held > 0.0) {
            if (held >= 1.0) {
                cascadeIndex = nextIndex;
            } else {
                blend = held;
            }
        }
    } else {
        int lastInterior = cascadeCount - 2;
        if (cascadeIndex <= lastInterior && biasParams.z > 0.0 && cascadeIndex + 1 != wholeLight) {
            float prevSplit = cascadeIndex == 0 ? 0.0 : splitDepths[cascadeIndex - 1];
            float currSplit = splitDepths[cascadeIndex];
            float blendW = max(1.0, (currSplit - prevSplit) * biasParams.z);
            float blendStart = currSplit - blendW;
            if (eyeDepth > blendStart) {
                blend = clamp((eyeDepth - blendStart) / blendW, 0.0, 1.0);
                if (blend <= 0.02) blend = 0.0;
            }
        }
    }

    int count = blend > 0.0 ? 2 : 1;
    float factor = 1.0;
    bool hasMoments = ((kSpecFlags & kSpecBitHasMoments) != 0u) && shadowBuf.shadows[shIdx].momentAtlas.x > 0.0;
    vec3 trans = vec3(1.0);
    [[dont_unroll]] for (int i = 0; i < count; ++i) {
        int c = (i == 0) ? cascadeIndex : nextIndex;
        vec4 sc = ClusteredBuildProjCoord(shIdx, c, worldPos, shadowNormal, shadowSinTheta);
        float f = ClusteredSampleProjCascade(shIdx, mapSlot, c, sc, shadowLightCos, worldPosDx, worldPosDy);
        if (shadowFade > 0.0) f = mix(f, 1.0, shadowFade);
        factor = (i == 0) ? f : mix(factor, f, blend);
        if ((kSpecFlags & kSpecBitHasMoments) != 0u && hasMoments) {
            vec3 tf = ClusteredSampleProjTranslucentCascade(shIdx, sc, shadowBuf.shadows[shIdx].atlasRects[c]);
            if (shadowFade > 0.0) tf = mix(tf, vec3(1.0), shadowFade);
            trans = (i == 0) ? tf : mix(trans, tf, blend);
        }
    }
    outShadowVis = factor;
    outTransVis = trans;
}

// ---------------------------------------------------------------------------
// Point Cube Shadow Map Evaluation (parity with interaction_shadow_point.frag)
// ---------------------------------------------------------------------------
void ClusteredPointCubeAxes(vec3 direction, out vec3 face, out vec3 axisS, out vec3 axisT) {
    vec3 a = abs(direction);
    if (a.x >= a.y && a.x >= a.z) {
        float side = direction.x >= 0.0 ? 1.0 : -1.0;
        face = vec3(side, 0.0, 0.0);
        axisS = vec3(0.0, 0.0, -side);
        axisT = vec3(0.0, -1.0, 0.0);
    } else if (a.y >= a.z) {
        float side = direction.y >= 0.0 ? 1.0 : -1.0;
        face = vec3(0.0, side, 0.0);
        axisS = vec3(1.0, 0.0, 0.0);
        axisT = vec3(0.0, 0.0, side);
    } else {
        float side = direction.z >= 0.0 ? 1.0 : -1.0;
        face = vec3(0.0, 0.0, side);
        axisS = vec3(side, 0.0, 0.0);
        axisT = vec3(0.0, -1.0, 0.0);
    }
}

vec3 ClusteredPointTexelDir(vec3 direction, float texelScale) {
    vec3 face, axisS, axisT;
    ClusteredPointCubeAxes(direction, face, axisS, axisT);
    vec2 st = vec2(dot(direction, axisS), dot(direction, axisT)) / dot(direction, face);
    st = (floor((st + 1.0) / texelScale) + 0.5) * texelScale - 1.0;
    return normalize(face + axisS * st.x + axisT * st.y);
}

float ClusteredPointPlaneDepth(vec4 rcvrPlane, vec3 direction, float depth) {
    float denom = dot(rcvrPlane.xyz, direction);
    float dist = rcvrPlane.w / (abs(denom) > 1.0e-5 ? denom : 1.0);
    return abs(denom) > 1.0e-5 && dist > 0.0 && dist < 1.0 ? dist : depth;
}

float ClusteredPointCompareDepth(uint cubeSlot, bool hwCompare, float shadowFade, vec3 direction, float compareDepth) {
    float lit;
    if (hwCompare) {
        lit = texture(uPointShadowCompare[nonuniformEXT(cubeSlot)], vec4(direction, compareDepth));
    } else {
        float stored = textureLod(uPointShadowRaw[nonuniformEXT(cubeSlot)], direction, 0.0).r;
        lit = compareDepth <= stored ? 1.0 : 0.0;
    }
    return shadowFade > 0.0 ? mix(lit, 1.0, shadowFade) : lit;
}

float ClusteredPointPlaneCompare(uint cubeSlot, bool hwCompare, float shadowFade, vec4 rcvrPlane,
        vec3 direction, float depth, float bias, float texelScale) {
    vec3 sampleDir = ClusteredPointTexelDir(direction, texelScale);
    float sampleDepth = ClusteredPointPlaneDepth(rcvrPlane, sampleDir, depth);
    return ClusteredPointCompareDepth(cubeSlot, hwCompare, shadowFade, sampleDir, sampleDepth - bias);
}

float ClusteredPointFilteredCompare(uint cubeSlot, bool hwCompare, float shadowFade, vec4 rcvrPlane,
        vec3 direction, float depth, float bias, float texelScale) {
    if (texelScale <= 0.0 || dot(rcvrPlane.xyz, rcvrPlane.xyz) < 0.5) {
        return ClusteredPointCompareDepth(cubeSlot, hwCompare, shadowFade, direction, depth - bias);
    }
    float planeCos = abs(dot(rcvrPlane.xyz, direction));
    float planeSlope = sqrt(max(1.0 - planeCos * planeCos, 0.0)) / max(planeCos, 1.0e-5);
    float planeDepth = ClusteredPointPlaneDepth(rcvrPlane, direction, depth);
    float footprint = 2.0 * planeDepth * texelScale * (planeSlope + texelScale);
    if (abs(planeDepth - depth) + footprint < bias * 0.5) {
        return ClusteredPointCompareDepth(cubeSlot, hwCompare, shadowFade, direction, depth - bias);
    }
    if (!hwCompare) {
        return ClusteredPointPlaneCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, direction, depth, bias, texelScale);
    }
    if (planeDepth * texelScale * (planeSlope + texelScale) * 1.4142136 < bias) {
        return ClusteredPointCompareDepth(cubeSlot, hwCompare, shadowFade, direction, planeDepth - bias);
    }
    vec3 face, axisS, axisT;
    ClusteredPointCubeAxes(direction, face, axisS, axisT);
    vec2 st = vec2(dot(direction, axisS), dot(direction, axisT)) / dot(direction, face);
    vec2 grid = (st + 1.0) / texelScale - 0.5;
    vec2 weight = fract(grid);
    vec2 lower = (floor(grid) + 0.5) * texelScale - 1.0;
    vec3 corner = face + axisS * lower.x + axisT * lower.y;
    float a = ClusteredPointPlaneCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, corner, depth, bias, texelScale);
    float b = ClusteredPointPlaneCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, corner + axisS * texelScale, depth, bias, texelScale);
    float c = ClusteredPointPlaneCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, corner + axisT * texelScale, depth, bias, texelScale);
    float d = ClusteredPointPlaneCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, corner + (axisS + axisT) * texelScale, depth, bias, texelScale);
    return mix(mix(a, b, weight.x), mix(c, d, weight.x), weight.y);
}

float ClusteredPointGatherQuad(uint cubeSlot, vec4 rcvrPlane, vec3 face, vec3 axisS, vec3 axisT,
        float s0, float s1, float t0, float t1, float denom0, float dS, float dT,
        float depth, float bias, float wS0, float wS1, float wT0, float wT1) {
    vec3 midDir = face + axisS * (0.5 * (s0 + s1)) + axisT * (0.5 * (t0 + t1));
    vec4 depths = textureGather(uPointShadowRaw[nonuniformEXT(cubeSlot)], midDir, 0);
    vec4 sVec = vec4(s0, s1, s1, s0);
    vec4 tVec = vec4(t1, t1, t0, t0);
    vec4 denom = vec4(denom0) + dS * sVec + dT * tVec;
    vec4 len = sqrt(vec4(1.0) + sVec * sVec + tVec * tVec);
    bvec4 denomOk = greaterThan(abs(denom), vec4(1.0e-5));
    vec4 safeDenom = mix(vec4(1.0), denom, denomOk);
    vec4 pDepth = rcvrPlane.w * len / safeDenom;
    bvec4 valid = bvec4(
        denomOk.x && pDepth.x > 0.0 && pDepth.x < 1.0,
        denomOk.y && pDepth.y > 0.0 && pDepth.y < 1.0,
        denomOk.z && pDepth.z > 0.0 && pDepth.z < 1.0,
        denomOk.w && pDepth.w > 0.0 && pDepth.w < 1.0);
    vec4 cmpDepth = mix(vec4(depth), pDepth, valid) - vec4(bias);
    vec4 lit4 = step(cmpDepth, depths);
    vec4 weights = vec4(wS0 * wT1, wS1 * wT1, wS1 * wT0, wS0 * wT0);
    return dot(lit4, weights);
}

vec2 ClusteredPointMomentUv(vec4 momentRect, vec3 direction) {
    vec3 face, axisS, axisT;
    ClusteredPointCubeAxes(direction, face, axisS, axisT);
    vec2 st = vec2(dot(direction, axisS), dot(direction, axisT)) / dot(direction, face);
    float faceIndex = face.x != 0.0 ? (face.x > 0.0 ? 0.0 : 1.0)
        : face.y != 0.0 ? (face.y > 0.0 ? 2.0 : 3.0)
        : (face.z > 0.0 ? 4.0 : 5.0);
    vec2 cell = vec2(mod(faceIndex, 3.0), floor(faceIndex / 3.0));
    float size = momentRect.z;
    float halfTexel = 0.5 * momentRect.w;
    vec2 faceUv = clamp((st * 0.5 + 0.5) * size, vec2(halfTexel), vec2(size - halfTexel));
    return momentRect.xy + cell * size + faceUv;
}

void ClusteredEvaluatePointShadow(uint shIdx, vec3 worldPos, vec3 shadowNormal,
        vec3 toLightWorld, vec3 geoFaceN,
        out float outShadowVis, out vec3 outTransVis) {
    outShadowVis = 1.0;
    outTransVis = vec3(1.0);

    vec4 lightOriginFar = shadowBuf.shadows[shIdx].shadowRow0[0];
    float far = lightOriginFar.w;
    if (!(far > 0.0)) return;

    vec4 biasParams = shadowBuf.shadows[shIdx].shadowRow0[1];
    vec4 filterParams = shadowBuf.shadows[shIdx].shadowRow0[2];
    vec4 samplingParams = shadowBuf.shadows[shIdx].shadowRow0[3];
    uint cubeSlot = shadowBuf.shadows[shIdx].meta.y;

    float shadowLightCos = max(dot(shadowNormal, SafeNormalize(toLightWorld)), 0.0);
    float shadowSinTheta = sqrt(max(1.0 - shadowLightCos * shadowLightCos, 0.0));
    vec3 rawVec = worldPos - lightOriginFar.xyz;
    float normalOffset = biasParams.w * PointShadowRadialLength(rawVec) * shadowSinTheta;
    vec3 pointShadowVec = rawVec + shadowNormal * normalOffset;

    float depth = PointShadowRadialDepth(pointShadowVec, far);
    if (!(depth > 0.0 && depth < 1.0)) return;
    vec3 direction = SafeNormalize(pointShadowVec);

    vec4 rcvrPlane = vec4(geoFaceN, dot(geoFaceN, pointShadowVec) / max(far, 1.0));
    float lightCos = clamp(shadowLightCos, 0.20, 1.0);
    float sinTheta = sqrt(max(1.0 - lightCos * lightCos, 0.0));
    float slopeBias = min(sinTheta / lightCos, 4.0);
    float bias = max(max(biasParams.x + biasParams.y * sinTheta, 0.0), max(biasParams.z * (1.0 + slopeBias), 0.0));

    float texelScale = filterParams.w;
    bool hwCompare = kSpecPointFilterMode >= 2u || samplingParams.x > 0.5;
    float shadowFade = clamp(samplingParams.z, 0.0, 1.0);
    float filterRadius = filterParams.x;

    if (kSpecPointFilterMode == 1u && (filterRadius <= 0.0 || texelScale <= 0.0)) {
        outShadowVis = ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, direction, depth, bias, texelScale);
    } else if (kSpecPointFilterMode == 0u || (kSpecPointFilterMode == 1u && hwCompare
            && filterParams.z < 0.5 && filterParams.y > 5.0 && filterParams.y <= 9.0
            && abs(filterRadius - 1.0) < 0.01)) {
        // Shipped default 9-tap hardware grid (exact match with SamplePointShadowGrid)
        vec3 face, axisS, axisT;
        ClusteredPointCubeAxes(direction, face, axisS, axisT);
        vec2 st = vec2(dot(direction, axisS), dot(direction, axisT)) / dot(direction, face);
        bool perTexel = dot(rcvrPlane.xyz, rcvrPlane.xyz) >= 0.5;
        if (perTexel) {
            float planeCos = abs(dot(rcvrPlane.xyz, direction));
            float planeSlope = sqrt(max(1.0 - planeCos * planeCos, 0.0)) / max(planeCos, 1.0e-5);
            perTexel = 4.0 * depth * texelScale * (planeSlope + texelScale) >= bias * 0.5;
        }
        vec2 grid = (st + 1.0) / texelScale - 0.5;
        vec2 weight = fract(grid);
        vec2 lower = (floor(grid) + 0.5) * texelScale - 1.0;
        float s0 = lower.x - texelScale, s1 = lower.x, s2 = lower.x + texelScale, s3 = lower.x + 2.0 * texelScale;
        float t0 = lower.y - texelScale, t1 = lower.y, t2 = lower.y + texelScale, t3 = lower.y + 2.0 * texelScale;
        bool interior = max(max(abs(s0), abs(s3)), max(abs(t0), abs(t3))) < 1.0;
        float wS0 = 1.0 - weight.x, wS3 = weight.x, wT0 = 1.0 - weight.y, wT3 = weight.y;

        if (!perTexel) {
            float cmp = depth - bias;
            if (interior) {
                float sM01 = lower.x - 0.5 * texelScale, sM23 = lower.x + 1.5 * texelScale;
                float tM01 = lower.y - 0.5 * texelScale, tM23 = lower.y + 1.5 * texelScale;
                vec4 c = vec4(cmp);
                vec4 g00 = step(c, textureGather(uPointShadowRaw[nonuniformEXT(cubeSlot)], face + axisS * sM01 + axisT * tM01, 0));
                vec4 g10 = step(c, textureGather(uPointShadowRaw[nonuniformEXT(cubeSlot)], face + axisS * sM23 + axisT * tM01, 0));
                vec4 g01 = step(c, textureGather(uPointShadowRaw[nonuniformEXT(cubeSlot)], face + axisS * sM01 + axisT * tM23, 0));
                vec4 g11 = step(c, textureGather(uPointShadowRaw[nonuniformEXT(cubeSlot)], face + axisS * sM23 + axisT * tM23, 0));
                float lit = dot(g00, vec4(wS0, 1.0, wT0, wS0 * wT0))
                    + dot(g10, vec4(1.0, wS3, wS3 * wT0, wT0))
                    + dot(g01, vec4(wS0 * wT3, wT3, 1.0, wS0))
                    + dot(g11, vec4(wT3, wS3 * wT3, wS3, 1.0));
                float v = lit * (1.0 / 9.0);
                outShadowVis = shadowFade > 0.0 ? mix(v, 1.0, shadowFade) : v;
            } else {
                float lit = 0.0;
                for (int j = -1; j <= 1; j++) {
                    vec3 rowBase = face + axisT * (st.y + float(j) * texelScale);
                    for (int i = -1; i <= 1; i++) {
                        lit += texture(uPointShadowCompare[nonuniformEXT(cubeSlot)],
                            vec4(rowBase + axisS * (st.x + float(i) * texelScale), cmp));
                    }
                }
                float v = lit * (1.0 / 9.0);
                outShadowVis = shadowFade > 0.0 ? mix(v, 1.0, shadowFade) : v;
            }
        } else {
            float denom0 = dot(rcvrPlane.xyz, face);
            float dS = dot(rcvrPlane.xyz, axisS);
            float dT = dot(rcvrPlane.xyz, axisT);
            if (interior) {
                float lit = ClusteredPointGatherQuad(cubeSlot, rcvrPlane, face, axisS, axisT, s0, s1, t0, t1, denom0, dS, dT, depth, bias, wS0, 1.0, wT0, 1.0);
                lit += ClusteredPointGatherQuad(cubeSlot, rcvrPlane, face, axisS, axisT, s2, s3, t0, t1, denom0, dS, dT, depth, bias, 1.0, wS3, wT0, 1.0);
                lit += ClusteredPointGatherQuad(cubeSlot, rcvrPlane, face, axisS, axisT, s0, s1, t2, t3, denom0, dS, dT, depth, bias, wS0, 1.0, 1.0, wT3);
                lit += ClusteredPointGatherQuad(cubeSlot, rcvrPlane, face, axisS, axisT, s2, s3, t2, t3, denom0, dS, dT, depth, bias, 1.0, wS3, 1.0, wT3);
                float v = lit * (1.0 / 9.0);
                outShadowVis = shadowFade > 0.0 ? mix(v, 1.0, shadowFade) : v;
            } else {
                float lit = 0.0;
                for (int j = 0; j < 4; j++) {
                    float t = lower.y + (float(j) - 1.0) * texelScale;
                    float wT = (j == 0) ? wT0 : ((j == 3) ? wT3 : 1.0);
                    float denomT = denom0 + dT * t;
                    float tSq = 1.0 + t * t;
                    for (int i = 0; i < 4; i++) {
                        float s = lower.x + (float(i) - 1.0) * texelScale;
                        float wS = (i == 0) ? wS0 : ((i == 3) ? wS3 : 1.0);
                        vec3 texel = face + axisS * s + axisT * t;
                        float tLit;
                        if (max(abs(s), abs(t)) > 1.0) {
                            tLit = ClusteredPointPlaneCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, texel, depth, bias, texelScale);
                        } else {
                            float denominator = denomT + dS * s;
                            float pDepth = rcvrPlane.w * sqrt(tSq + s * s) / (abs(denominator) > 1.0e-5 ? denominator : 1.0);
                            float tDepth = (abs(denominator) > 1.0e-5 && pDepth > 0.0 && pDepth < 1.0) ? pDepth : depth;
                            float rawLit = texture(uPointShadowCompare[nonuniformEXT(cubeSlot)], vec4(texel, tDepth - bias));
                            tLit = shadowFade > 0.0 ? mix(rawLit, 1.0, shadowFade) : rawLit;
                        }
                        lit += tLit * wS * wT;
                    }
                }
                outShadowVis = lit * (1.0 / 9.0);
            }
        }
    } else {
        vec3 up = abs(direction.z) < 0.99 ? vec3(0.0, 0.0, 1.0) : vec3(0.0, 1.0, 0.0);
        vec3 tangent = SafeNormalize(cross(up, direction));
        vec3 bitangent = cross(direction, tangent);
        float tap = texelScale * filterRadius;
        vec3 tapT = tangent * tap;
        vec3 tapB = bitangent * tap;

        if (kSpecPointFilterMode == 1u && filterParams.z > 1.5) {
            if (filterParams.y <= 1.0) {
                outShadowVis = ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, direction, depth, bias, texelScale);
            } else {
                int sampleCount = clamp(int(floor(filterParams.y + 0.5)), 1, 13);
                float invCount = 1.0 / float(sampleCount);
                float phi = ClusteredShadowBlueNoiseAngle(samplingParams.y);
                vec2 dir = vec2(cos(phi), sin(phi));
                float vogelRes = 0.0;
                for (int i = 0; i < 13; i++) {
                    if (i >= sampleCount) break;
                    float r = sqrt((float(i) + 0.5) * invCount);
                    vec2 off = dir * r;
                    vogelRes += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane,
                        SafeNormalize(direction + tapT * off.x + tapB * off.y), depth, bias, texelScale);
                    dir = vec2(dir.x * kShadowGoldenCos - dir.y * kShadowGoldenSin,
                        dir.x * kShadowGoldenSin + dir.y * kShadowGoldenCos);
                }
                outShadowVis = vogelRes * invCount;
            }
        } else {
            float result = ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, direction, depth, bias, texelScale);
            if (kSpecPointFilterMode == 1u && filterParams.y <= 1.0) {
                outShadowVis = result;
            } else {
                mat2 rot = mat2(1.0, 0.0, 0.0, 1.0);
                if (filterParams.z >= 0.5) {
                    float angle = ClusteredStableShadowHash(floor(direction * 37.0)) * 6.2831853;
                    float s = sin(angle), c = cos(angle);
                    rot = mat2(c, s, -s, c);
                }
                if (kSpecPointFilterMode == 3u || (kSpecPointFilterMode == 1u && filterParams.y <= 5.0)) {
                    vec2 o1 = rot * kShadowFiveTapRingA;
                    vec2 o2 = rot * kShadowFiveTapRingB;
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o1.x + tapB * o1.y), depth, bias, texelScale);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o2.x + tapB * o2.y), depth, bias, texelScale);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction - tapT * o1.x - tapB * o1.y), depth, bias, texelScale);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction - tapT * o2.x - tapB * o2.y), depth, bias, texelScale);
                    outShadowVis = result * (1.0 / 5.0);
                } else {
                    vec2 o1 = rot * vec2(-0.326212, -0.405805);
                    vec2 o2 = rot * vec2(-0.840144, -0.073580);
                    vec2 o3 = rot * vec2(-0.695914,  0.457137);
                    vec2 o4 = rot * vec2(-0.203345,  0.620716);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o1.x + tapB * o1.y), depth, bias, texelScale);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o2.x + tapB * o2.y), depth, bias, texelScale);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o3.x + tapB * o3.y), depth, bias, texelScale);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o4.x + tapB * o4.y), depth, bias, texelScale);
                    vec2 o5 = rot * vec2( 0.962340, -0.194983);
                    vec2 o6 = rot * vec2( 0.473434, -0.480026);
                    vec2 o7 = rot * vec2( 0.519456,  0.767022);
                    vec2 o8 = rot * vec2( 0.185461, -0.893124);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o5.x + tapB * o5.y), depth, bias, texelScale);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o6.x + tapB * o6.y), depth, bias, texelScale);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o7.x + tapB * o7.y), depth, bias, texelScale);
                    result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o8.x + tapB * o8.y), depth, bias, texelScale);
                    if (kSpecPointFilterMode == 1u && filterParams.y <= 9.0) {
                        outShadowVis = result * (1.0 / 9.0);
                    } else {
                        vec2 o9  = rot * vec2( 0.507431,  0.064425);
                        vec2 o10 = rot * vec2( 0.896420,  0.412458);
                        vec2 o11 = rot * vec2(-0.321940, -0.932615);
                        vec2 o12 = rot * vec2(-0.791559, -0.597705);
                        result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o9.x  + tapB * o9.y ), depth, bias, texelScale);
                        result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o10.x + tapB * o10.y), depth, bias, texelScale);
                        result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o11.x + tapB * o11.y), depth, bias, texelScale);
                        result += ClusteredPointFilteredCompare(cubeSlot, hwCompare, shadowFade, rcvrPlane, SafeNormalize(direction + tapT * o12.x + tapB * o12.y), depth, bias, texelScale);
                        outShadowVis = result * (1.0 / 13.0);
                    }
                }
            }
        }
    }

    // Translucent moments for point shadow (exact parity with SamplePointTranslucentShadow)
    if ((kSpecFlags & kSpecBitHasMoments) != 0u) {
        vec4 momentRect = shadowBuf.shadows[shIdx].shadowRow1[0];
        if (momentRect.z > 0.0 && outShadowVis > 0.0) {
            vec4 momentParams = shadowBuf.shadows[shIdx].shadowRow1[1];
            vec2 uv = ClusteredPointMomentUv(momentRect, direction);
            vec4 mR = textureLod(shadowMomentMapR, uv, 0.0);
            vec4 mG = textureLod(shadowMomentMapG, uv, 0.0);
            vec4 mB = textureLod(shadowMomentMapB, uv, 0.0);
            float mRadius = momentParams.w;
            if (mRadius > 0.0 && texelScale > 0.0) {
                vec3 up = abs(direction.z) < 0.99 ? vec3(0.0, 0.0, 1.0) : vec3(0.0, 1.0, 0.0);
                vec3 tanU = SafeNormalize(cross(up, direction));
                vec3 bitanV = cross(direction, tanU);
                float mTap = texelScale * max(mRadius, 0.5);
                for (int i = 0; i < 4; i++) {
                    vec2 off = vec2((i & 1) != 0 ? 0.5 : -0.5, (i & 2) != 0 ? 0.5 : -0.5);
                    vec2 tapUv = ClusteredPointMomentUv(momentRect, SafeNormalize(direction + (tanU * off.x + bitanV * off.y) * mTap));
                    mR += textureLod(shadowMomentMapR, tapUv, 0.0);
                    mG += textureLod(shadowMomentMapG, tapUv, 0.0);
                    mB += textureLod(shadowMomentMapB, tapUv, 0.0);
                }
                mR *= 0.2; mG *= 0.2; mB *= 0.2;
            }
            vec3 tv = vec3(
                ResolveTranslucentShadowMoments(mR, depth, momentParams),
                ResolveTranslucentShadowMoments(mG, depth, momentParams),
                ResolveTranslucentShadowMoments(mB, depth, momentParams));
            outTransVis = shadowFade > 0.0 ? mix(tv, vec3(1.0), shadowFade) : tv;
        }
    }
}
