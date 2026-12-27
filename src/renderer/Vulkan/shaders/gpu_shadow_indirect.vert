#version 450

// openQ4 REN-16: GPU-Driven Multi-Draw Indirect Solid Shadow Caster Vertex Shader.
// Matches shadow_caster.vert linear vShadowDepth contract bit-for-bit for solid
// (non-alpha-tested) projected / CSM shadow casters.

layout(location = 0) in vec3 inPosition;

struct ShadowDrawData {
    mat4 lightMvp;
    vec4 depthRow;    // model-local shadow depth plane (clip plane 2)
    vec4 biasParams;  // x = slopeScale (alphaS.z), y = constOffset (alphaT.z)
};

layout(set = 0, binding = 0, std430) readonly buffer ShadowDrawDataBuf {
    ShadowDrawData draws[];
};

layout(location = 0) out float vShadowDepth;
layout(location = 1) flat out vec2 vBiasParams;

void main() {
    ShadowDrawData d = draws[gl_InstanceIndex];
    vec4 position = vec4(inPosition, 1.0);
    vShadowDepth = dot(position, d.depthRow);
    vBiasParams = d.biasParams.xy;
    gl_Position = d.lightMvp * position;
}
