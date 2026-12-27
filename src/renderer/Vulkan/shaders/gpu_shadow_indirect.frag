#version 450

// openQ4 REN-16: GPU-Driven Multi-Draw Indirect Solid Shadow Caster Fragment Shader.
// Matches shadow_caster.frag linear depth + derivative slope bias bit-for-bit.

layout(location = 0) in float vShadowDepth;
layout(location = 1) flat in vec2 vBiasParams;

void main() {
    float depthSlope = max(abs(dFdx(vShadowDepth)), abs(dFdy(vShadowDepth)));
    if (vShadowDepth <= 0.0) {
        discard;
    }
    gl_FragDepth = clamp(vShadowDepth + vBiasParams.x * depthSlope + vBiasParams.y, 0.0, 1.0);
}
