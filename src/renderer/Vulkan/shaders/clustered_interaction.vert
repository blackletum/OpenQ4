#version 450
#extension GL_GOOGLE_include_directive : require
#include "pbr_vertex.glsl"

// openQ4 Native Vulkan Clustered Forward+ — Shared Vertex Stage.
//
// Consumes the full idDrawVert (matching VK_Exec_InteractionVertexInput) and
// reads per-surface material/model transforms from the per-slot ClusteredDraws
// SSBO (set 4, binding 4) indexed by pc.drawIndex. Emits world-space position,
// world-space TBN (raw inverse-transpose for classic interaction.vfp parity or
// PBRVertexFrame orthonormal basis for native PBR), unclamped eye-space depth
// (for both cluster Z-slicing and projected CSM cascade selection, including
// first-person weapon viewmodels), and surface UVs/vertex color.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec4 inColor;
layout(location = 2) in vec3 inNormal;
layout(location = 3) in vec3 inTangent0;
layout(location = 4) in vec3 inTangent1;
layout(location = 5) in vec2 inTexCoord;

layout(push_constant) uniform ClusteredPushConstants {
    mat4 mvp;
    uint drawIndex;
    uint drawFlags;
    uint pad0;
    uint pad1;
} pc;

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

layout(location = 0) out vec2 vBumpTexCoord;
layout(location = 1) out vec2 vDiffuseTexCoord;
layout(location = 2) out vec2 vSpecularTexCoord;
layout(location = 3) out vec3 vWorldPos;
layout(location = 4) out vec3 vWorldNormal;
layout(location = 5) out vec3 vWorldTangent0;
layout(location = 6) out vec3 vWorldTangent1;
layout(location = 7) out vec3 vVertexColor;
layout(location = 8) out vec2 vDepthAndLocalZ;
layout(location = 9) out vec3 vShadowWorldNormal;
layout(location = 10) out vec3 vLocalPos;

vec3 TransformModelVec(vec3 v, vec4 r0, vec4 r1, vec4 r2) {
    return vec3(dot(r0.xyz, v), dot(r1.xyz, v), dot(r2.xyz, v));
}

void main() {
    ClusteredDrawRecord d = drawBuf.draws[pc.drawIndex];
    vec4 pos = vec4(inPosition, 1.0);
    vec4 tc = vec4(inTexCoord, 0.0, 1.0);

    vWorldPos = vec3(
        dot(pos, d.modelRow0),
        dot(pos, d.modelRow1),
        dot(pos, d.modelRow2));

    // Unnormalized inverse-transpose normal transform matches interaction.vert's
    // raw TangentSpaceVector(M^-1 * v_world) for classic, while PBR uses the
    // orthonormalized PBRVertexFrame transformed to world space.
    bool isPBR = (pc.drawFlags & 1u) != 0u;
    bool isNonOrtho = (pc.drawFlags & (1u << 11)) != 0u;
    if (isPBR) {
        vec3 pN, pT0, pT1;
        PBRVertexFrame(inNormal, inTangent0, inTangent1, pN, pT0, pT1);
        if (isNonOrtho) {
            vWorldNormal = pN;
            vWorldTangent0 = pT0;
            vWorldTangent1 = pT1;
        } else {
            vWorldNormal = TransformModelVec(pN, d.normalRow0, d.normalRow1, d.normalRow2);
            vWorldTangent0 = TransformModelVec(pT0, d.normalRow0, d.normalRow1, d.normalRow2);
            vWorldTangent1 = TransformModelVec(pT1, d.normalRow0, d.normalRow1, d.normalRow2);
        }
    } else if (isNonOrtho) {
        vWorldNormal = inNormal;
        vWorldTangent0 = inTangent0;
        vWorldTangent1 = inTangent1;
    } else {
        vWorldNormal = TransformModelVec(inNormal, d.normalRow0, d.normalRow1, d.normalRow2);
        vWorldTangent0 = TransformModelVec(inTangent0, d.normalRow0, d.normalRow1, d.normalRow2);
        vWorldTangent1 = TransformModelVec(inTangent1, d.normalRow0, d.normalRow1, d.normalRow2);
    }
    vLocalPos = inPosition;

    // World-space unit geometric vertex normal for shadow normal-offset bias
    // (matches interaction_shadow.vert & interaction_shadow_point.vert).
    vec3 rawWorldN = TransformModelVec(inNormal, d.modelRow0, d.modelRow1, d.modelRow2);
    float rawNLenSq = dot(rawWorldN, rawWorldN);
    vShadowWorldNormal = rawNLenSq > 1.0e-8 ? rawWorldN * inversesqrt(rawNLenSq) : vec3(0.0, 0.0, 1.0);

    vBumpTexCoord = vec2(dot(tc, d.bumpMatrixS), dot(tc, d.bumpMatrixT));
    vDiffuseTexCoord = vec2(dot(tc, d.diffuseMatrixS), dot(tc, d.diffuseMatrixT));
    vSpecularTexCoord = vec2(dot(tc, d.specularMatrixS), dot(tc, d.specularMatrixT));

    vVertexColor = inColor.rgb * d.vcAndSurfaceParams.x + vec3(d.vcAndSurfaceParams.y);
    vDepthAndLocalZ = vec2(dot(pos, d.viewDepthRow), inPosition.z);

    gl_Position = pc.mvp * pos;
}
