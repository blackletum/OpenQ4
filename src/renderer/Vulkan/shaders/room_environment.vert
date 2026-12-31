#version 450

// environment.vert and bumpy_environment.vert for the room's cube map
// (r_glassRoomCubes 2): both hand everything over in global space.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec4 inColor;
layout(location = 2) in vec3 inNormal;
layout(location = 3) in vec3 inTangent0;
layout(location = 4) in vec3 inTangent1;
layout(location = 5) in vec2 inTexCoord;

layout(push_constant) uniform GuiPushConstants {
    mat4 mvp;
    vec4 stageColor;
    vec4 texMatrixS;
    vec4 texMatrixT;
    // x: vertex color mode, y: alpha-test mode, z: alpha-test reference
    vec4 params;
} pc;

layout(set = 6, binding = 0, std140) uniform RoomEnvironmentBlock {
    vec4 localViewOrigin;
    vec4 modelRow0;
    vec4 modelRow1;
    vec4 modelRow2;
    vec4 roomLow;       // the room's bounds minus the view origin; w: 1 with a normal map
    vec4 roomHigh;
    vec4 roomCapture;   // where the cube was captured minus the view origin
} env;

layout(location = 0) out vec2 vNormalTexCoord;
layout(location = 1) out vec3 vGlobalToEye;
layout(location = 2) out vec3 vGlobalTangent;
layout(location = 3) out vec3 vGlobalBitangent;
layout(location = 4) out vec3 vGlobalNormal;
layout(location = 5) out vec4 vColor;

vec3 TransformDirectionToGlobal(vec3 direction) {
    return vec3(
        dot(direction, env.modelRow0.xyz),
        dot(direction, env.modelRow1.xyz),
        dot(direction, env.modelRow2.xyz));
}

void main() {
    gl_Position = pc.mvp * vec4(inPosition, 1.0);
    vNormalTexCoord = inTexCoord;
    vGlobalToEye = TransformDirectionToGlobal(env.localViewOrigin.xyz - inPosition);
    vGlobalTangent = TransformDirectionToGlobal(inTangent0);
    vGlobalBitangent = TransformDirectionToGlobal(inTangent1);
    vGlobalNormal = TransformDirectionToGlobal(inNormal);
    vColor = pc.params.x < 0.5 ? pc.stageColor : inColor;
}
