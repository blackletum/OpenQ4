// Volumetric lighting (REN-09): the view depth of a scene pixel as the
// composite weighs its samples by, bounded to the march's reach.
// depthRow: invProj row 3 scaled so eyeZ = 1 / dot(depthRow, ndc4)

float VolumetricViewZ(vec4 depthRow, float maxDistance, vec2 uv, float d) {
    if (d >= 0.99999) {
        return maxDistance;
    }
    float denom = dot(depthRow, vec4(uv * 2.0 - 1.0, d * 2.0 - 1.0, 1.0));
    if (denom <= 1.0e-6) {
        return maxDistance;
    }
    return min(1.0 / denom, maxDistance);
}
