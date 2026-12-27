#version 450

// openQ4 REN-16: GPU-Driven Multi-Draw Indirect Solid Opaque Depth Fill Vertex Shader.
// Reads per-draw MVP from SSBO indexed by gl_InstanceIndex (= firstInstance).

layout(location = 0) in vec3 inPosition;

struct DepthDrawData {
    mat4 mvp;
    vec4 colorParams;
};

layout(set = 0, binding = 0, std430) readonly buffer DepthDrawDataBuf {
    DepthDrawData draws[];
};

void main() {
    DepthDrawData d = draws[gl_InstanceIndex];
    gl_Position = d.mvp * vec4(inPosition, 1.0);
}
