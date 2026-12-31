// The falloff and projection of the light an interaction shader draws.
#include "light_profile.glsl"
#include "interaction_variant.glsl"

vec3 InteractionLightAttenuation() {
    if (INTER_HAS(INTER_LIGHT_PROFILE, inter.localLightOrigin.w > 0.5)) {
        vec3 box = 2.0 * vec3(vLightProjectionTexCoord.xy / vLightProjectionTexCoord.w,
            vLightFalloffTexCoord.x) - 1.0;
        float radius = length(box);
        return texture(lightFalloffMap, vec2(0.5 + 0.5 * radius, 0.5)).rgb
            * texture(lightProjectionMap, LightProfileImageUV(box)).rgb
            * (radius < 1.0 ? 1.0 : 0.0);
    }
    return textureProj(lightFalloffMap, vLightFalloffTexCoord).rgb
        * textureProj(lightProjectionMap, vLightProjectionTexCoord).rgb;
}
