#version 450

// environment.frag and bumpy_environment.frag for the room's cube map
// (r_glassRoomCubes 2). The cube is looked up where the reflection leaves the
// room, seen from where the cube was captured, so what it shows stays in place
// as the eye moves. OpenGL: ARB2_ROOM_CUBE_LOOKUP in draw_arb2.cpp.

layout(set = 0, binding = 0) uniform samplerCube environmentMap;
layout(set = 1, binding = 0) uniform sampler2D normalMap;

layout(push_constant) uniform GuiPushConstants {
    mat4 mvp;
    vec4 stageColor;
    vec4 texMatrixS;
    vec4 texMatrixT;
    vec4 params;
} pc;

layout(set = 6, binding = 0, std140) uniform RoomEnvironmentBlock {
    vec4 localViewOrigin;
    vec4 modelRow0;
    vec4 modelRow1;
    vec4 modelRow2;
    vec4 roomLow;
    vec4 roomHigh;
    vec4 roomCapture;
} env;

layout(location = 0) in vec2 vNormalTexCoord;
layout(location = 1) in vec3 vGlobalToEye;
layout(location = 2) in vec3 vGlobalTangent;
layout(location = 3) in vec3 vGlobalBitangent;
layout(location = 4) in vec3 vGlobalNormal;
layout(location = 5) in vec4 vColor;

layout(location = 0) out vec4 outColor;

vec3 SafeNormalize(vec3 value) {
    return value * inversesqrt(max(dot(value, value), 1.0e-8));
}

bool AlphaTestFails(float alpha) {
    if (pc.params.y > 1.5) {
        return abs(alpha - pc.params.z) > (0.5 / 255.0);
    }
    if (pc.params.y > 0.5) {
        return alpha <= pc.params.z;
    }
    if (pc.params.y < -0.5) {
        return alpha >= pc.params.z;
    }
    return false;
}

// A surface on or just outside the bounds counts as on them, and an axis the
// reflection runs along never ends it.
vec3 RoomDirection(vec3 position, vec3 direction) {
    vec3 at = clamp(position, env.roomLow.xyz, env.roomHigh.xyz);
    vec3 ray = mix(direction, vec3(1.0e-5), lessThan(abs(direction), vec3(1.0e-5)));
    vec3 leave = max((env.roomLow.xyz - at) / ray, (env.roomHigh.xyz - at) / ray);
    return at + ray * min(leave.x, min(leave.y, leave.z)) - env.roomCapture.xyz;
}

void main() {
    // The normal map is read either way: derivatives must not depend on a branch.
    vec4 bumpSample = texture(normalMap, vNormalTexCoord);
    bool bumpy = env.roomLow.w > 0.5;
    vec3 normal;
    if (bumpy) {
        // As in bumpy_environment.frag: X is in alpha, and the interpolated
        // frame is not normalized again.
        vec3 localNormal = SafeNormalize(vec3(bumpSample.a, bumpSample.g, bumpSample.b) * 2.0 - 1.0);
        normal = localNormal.x * vGlobalTangent + localNormal.y * vGlobalBitangent + localNormal.z * vGlobalNormal;
    } else {
        normal = SafeNormalize(vGlobalNormal);
    }
    vec3 toEye = SafeNormalize(vGlobalToEye);
    vec3 reflection = 2.0 * dot(toEye, normal) * normal - toEye;
    vec4 color = texture(environmentMap, RoomDirection(-vGlobalToEye, reflection));
    color = bumpy ? vec4(color.rgb, 1.0) : color * vColor;
    if (AlphaTestFails(color.a)) {
        discard;
    }
    outColor = color;
}
