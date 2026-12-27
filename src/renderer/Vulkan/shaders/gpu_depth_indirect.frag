#version 450

// openQ4 REN-16: GPU-Driven Multi-Draw Indirect Solid Opaque Depth Fill Fragment Shader.
// Zero discard -> full hardware Early-Z and Hi-Z write throughput.

layout(location = 0) out vec4 outColor;

void main() {
    outColor = vec4(0.0, 0.0, 0.0, 1.0);
}
