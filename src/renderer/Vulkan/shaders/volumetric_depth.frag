#version 450
#extension GL_GOOGLE_include_directive : require

// Volumetric lighting (REN-09): what a scattering target holds before its
// marches add their light. The alpha keeps the view depth of the scene pixel
// each texel marches, which volumetric_composite.frag weighs its samples by.
// Drawn into the target with a positive viewport, rows bottom-up like the
// depth capture.

#include "volumetric_depth.glsl"

layout(set = 0, binding = 0) uniform sampler2D uDepth;

layout(std140, set = 6, binding = 0) uniform VolumetricCompositeBlock {
    vec4 depthRow;      // see VolumetricViewZ
    vec4 rayScale;
    vec4 sceneInfo;     // scene width/height, target width/height
    vec4 params0;       // extinction, scattering, anisotropy, max distance
    vec4 params1;       // w: divisor
} comp;

layout(location = 0) out vec4 outColor;

void main() {
    vec2 uv = clamp((floor(gl_FragCoord.xy) * comp.params1.w + 0.5) / comp.sceneInfo.xy,
        vec2(0.0), vec2(1.0));
    outColor = vec4(0.0, 0.0, 0.0,
        VolumetricViewZ(comp.depthRow, comp.params0.w, uv, textureLod(uDepth, uv, 0.0).r));
}
