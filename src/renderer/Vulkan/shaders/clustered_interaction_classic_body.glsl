
// openQ4 Native Vulkan Clustered Forward+ — Lean Classic Single-Pass Fragment Shader.
//
// Evaluates ALL clustered point, projected, parallel, and ambient lights
// touching a classic surface in ONE pass directly into Vulkan's native
// LDR/HDR/MSAA scene target, using the GPU-binned 3D frustum cluster bitmask
// intersected with the exact per-surface interaction link mask.

#include "clustered_interaction_common.glsl"

vec3 ClusteredEnhancedLocalNormal(vec4 bumpSample) {
    vec2 localNormalXY = vec2(bumpSample.a, bumpSample.g) * 2.0 - 1.0;
    localNormalXY *= max(view.enhancedParams.z, 0.0);
    float xyLengthSq = dot(localNormalXY, localNormalXY);
    if (xyLengthSq > 1.0) {
        localNormalXY *= inversesqrt(xyLengthSq);
        xyLengthSq = 1.0;
    }
    float encodedZ = max(bumpSample.b * 2.0 - 1.0, 0.0);
    float reconstructedZ = sqrt(max(1.0 - xyLengthSq, 0.0));
    return SafeNormalize(vec3(localNormalXY, mix(encodedZ, reconstructedZ, 0.75)));
}

float ClusteredEnhancedSpecularTerm(vec3 halfAngle, vec3 viewDir, vec3 localNormal, vec3 specularSample) {
    float ndoth = max(dot(halfAngle, localNormal), 0.0);
    float ndotv = max(dot(viewDir, localNormal), 0.0);
    float gloss = clamp(max(max(specularSample.r, specularSample.g), specularSample.b), 0.0, 1.0);
    float specularPower = mix(10.0, 40.0, gloss);
    float fresnel = 1.0 + (pow(1.0 - ndotv, 5.0) * 2.0 * clamp(view.enhancedParams.y, 0.0, 1.0));
    return pow(ndoth, specularPower) * max(view.enhancedParams.x, 0.0) * fresnel;
}

float ClusteredCelLadder(float value, vec4 celParams) {
    float steps = max(celParams.y - 1.0, 1.0);
    float scaled = value * steps;
    float softness = clamp(celParams.w, 0.0, 1.0);
    if (softness <= 0.0) {
        return floor(scaled + 0.5) / steps;
    }
    float lower = floor(scaled);
    float halfWidth = softness * 0.5;
    float blend = smoothstep(0.5 - halfWidth, 0.5 + halfWidth, scaled - lower);
    return (lower + blend) / steps;
}

vec3 ClusteredCelQuantizeLight(vec3 light, vec4 celParams) {
    if (celParams.x <= 0.5) return light;
    float peak = max(max(light.r, light.g), light.b);
    if (peak <= 0.0 || peak >= 1.0) return light;
    return light * (ClusteredCelLadder(peak, celParams) / peak);
}

float ClusteredCelSpecularTerm(float term, vec4 celParams) {
    if (celParams.x <= 0.5 || celParams.z <= 0.5) return term;
    return ClusteredCelLadder(clamp(term, 0.0, 1.0), celParams);
}

vec3 ClusteredApplyFlatDiffuseSweep(vec3 diffuse, vec4 flatParams, float localZ) {
    if (flatParams.x <= 0.0) return diffuse;
    float height = clamp((localZ - flatParams.y) * flatParams.z, 0.0, 1.0);
    float distanceToBand = abs(height - fract(flatParams.w));
    distanceToBand = min(distanceToBand, 1.0 - distanceToBand);
    float band = 1.0 - smoothstep(0.045, 0.16, distanceToBand);
    return mix(diffuse, vec3(1.0), flatParams.x * band);
}

void main() {
    uint dFlags = CL_DRAW_FLAGS;
    bool isWeapon = (dFlags & kDrawFlagWeaponDepth) != 0u;
    uint maskWords = view.globalFlags.w;
    vec2 fragGL = vec2(gl_FragCoord.x, CanonicalWindowY(view.viewOriginFb.w));
    float eyeDepth = vDepthAndLocalZ.x;
    uint clusterBase = ClusteredComputeClusterBase(fragGL, eyeDepth);

#ifdef VK_CLUSTERED_INDIRECT
    vec4 scRect = indirectMeta.meta[vDrawIndex].scissorRect;
    bool inScissor = (gl_FragCoord.x >= scRect.x && gl_FragCoord.y >= scRect.y
            && gl_FragCoord.x < scRect.z && gl_FragCoord.y < scRect.w);
#endif

    if (kSpecDebugMode != 0u && view.enhancedParams.w > 0.5) {
#ifdef VK_CLUSTERED_INDIRECT
        if (!inScissor) {
            outColor = vec4(0.0);
#ifdef VK_HDR_DOMAIN_MRT
            outPBRColor = vec4(0.0);
#endif
            return;
        }
#endif
        uint activeCount = 0u;
        for (uint w = 0u; w < maskWords; ++w) {
            uint m = gridBuf.clusterBits[clusterBase + w] & drawBuf.draws[CL_DRAW_INDEX].lightMask[w];
            activeCount += bitCount(m);
        }
        outColor = vec4(ClusteredDebugHeatmap(activeCount), 0.0);
#ifdef VK_HDR_DOMAIN_MRT
        outPBRColor = vec4(0.0);
#endif
        return;
    }

    // Early cluster-empty exit BEFORE material texture fetches & TBN setup.
    // Cache word 0 so <=32-light views avoid a duplicate SSBO read.
    uint firstMask = isWeapon
        ? drawBuf.draws[CL_DRAW_INDEX].lightMask[0]
        : (gridBuf.clusterBits[clusterBase] & drawBuf.draws[CL_DRAW_INDEX].lightMask[0]);
    uint anyWordMask = firstMask;
    if (maskWords > 1u) {
        for (uint w = 1u; w < maskWords; ++w) {
            uint m = isWeapon
                ? drawBuf.draws[CL_DRAW_INDEX].lightMask[w]
                : (gridBuf.clusterBits[clusterBase + w] & drawBuf.draws[CL_DRAW_INDEX].lightMask[w]);
            anyWordMask |= m;
        }
    }
#ifdef VK_CLUSTERED_INDIRECT
    if (!inScissor) {
        anyWordMask = 0u;
    }
#endif
    if ((kSpecFlags & kSpecBitUseSubgroup) != 0u) {
        if (subgroupOr(anyWordMask) == 0u) {
            outColor = vec4(0.0);
#ifdef VK_HDR_DOMAIN_MRT
            outPBRColor = vec4(0.0);
#endif
            return;
        }
    }

    vec3 worldPosDx = dFdx(vWorldPos);
    vec3 worldPosDy = dFdy(vWorldPos);
    vec4 bumpSample = texture(bumpMap, vBumpTexCoord);
    vec3 diffuseSample = texture(diffuseMap, vDiffuseTexCoord).rgb;
    vec3 specularSample = texture(specularMap, vSpecularTexCoord).rgb;
    if (anyWordMask == 0u) {
        outColor = vec4(0.0);
#ifdef VK_HDR_DOMAIN_MRT
        outPBRColor = vec4(0.0);
#endif
        return;
    }

    vec3 toViewWorld = view.viewOriginFb.xyz - vWorldPos;
    vec3 geoFaceN = cross(worldPosDx, worldPosDy);
    float geoFaceLenSq = dot(geoFaceN, geoFaceN);
    vec3 shadowWorldNormal = SafeNormalize(vShadowWorldNormal);
    if (geoFaceLenSq > 1.0e-20) {
        geoFaceN *= inversesqrt(geoFaceLenSq);
        if (dot(geoFaceN, toViewWorld) < 0.0) {
            geoFaceN = -geoFaceN;
        }
    } else {
        geoFaceN = vec3(0.0);
    }

    bool extrasAllowed = (kSpecFlags & kSpecBitHasExtras) != 0u;
    bool enhanced = extrasAllowed && (dFlags & kDrawFlagEnhanced) != 0u;
    bool translucent = (dFlags & kDrawFlagTranslucent) != 0u;
    bool skinSSS = extrasAllowed && (dFlags & kDrawFlagSkinSSS) != 0u && view.sssParams.x > 0.001;
    bool decalActive = extrasAllowed && (dFlags & kDrawFlagDecalSurface) != 0u && view.decalParams.x > 0.5;
    bool contactViewOn = ((kSpecFlags & kSpecBitHasContactShadows) != 0u)
        && (dFlags & kDrawFlagContactShadows) != 0u && view.csParams0.x > 0.001;
    bool includeBackFaces = (dFlags & kDrawFlagBacksides) != 0u;
    bool isNonOrtho = (dFlags & kDrawFlagNonOrtho) != 0u;
    bool flatDiffuse = extrasAllowed && (dFlags & kDrawFlagFlatDiffuse) != 0u;
    bool celBanded = extrasAllowed && (dFlags & kDrawFlagCelBanded) != 0u;

    vec3 localNormal = enhanced ? ClusteredEnhancedLocalNormal(bumpSample)
        : (vec3(bumpSample.a, bumpSample.g, bumpSample.b) * 2.0 - 1.0);

    vec3 baseDiffuse = diffuseSample * drawBuf.draws[CL_DRAW_INDEX].diffuseColor.rgb;
    vec3 baseSpecular = specularSample * drawBuf.draws[CL_DRAW_INDEX].specularColor.rgb;
    if (extrasAllowed && decalActive) {
        vec2 wm = ClusteredSampleDecalSurfaceClass();
        if (wm.y > 0.001) {
            baseSpecular *= (1.0 - wm.y * clamp(view.decalParams.z, 0.0, 1.0));
        }
        if (wm.x > 0.001) {
            baseSpecular *= (1.0 - wm.x * 0.70);
            baseDiffuse *= mix(1.0, 0.92, wm.x);
        }
    }

    vec4 celParams = (extrasAllowed && celBanded) ? drawBuf.draws[CL_DRAW_INDEX].celParams : vec4(0.0);
    vec4 flatParams = (extrasAllowed && flatDiffuse) ? drawBuf.draws[CL_DRAW_INDEX].flatDiffuseParams : vec4(0.0);
    float weaponScale = ((kSpecFlags & kSpecBitHasContactShadows) != 0u)
        ? drawBuf.draws[CL_DRAW_INDEX].vcAndSurfaceParams.z : 1.0;
    bool transShadowOn = view.globalFlags.x != 0u;

    vec4 worldPos4 = vec4(vWorldPos, 1.0);
    vec4 nonOrthoRow0 = isNonOrtho ? drawBuf.draws[CL_DRAW_INDEX].modelRow0 : vec4(0.0);
    vec4 nonOrthoRow1 = isNonOrtho ? drawBuf.draws[CL_DRAW_INDEX].modelRow1 : vec4(0.0);
    vec4 nonOrthoRow2 = isNonOrtho ? drawBuf.draws[CL_DRAW_INDEX].modelRow2 : vec4(0.0);
    vec3 toViewSpace = isNonOrtho
        ? (ClusteredGlobalPointToLocal(view.viewOriginFb.xyz, nonOrthoRow0, nonOrthoRow1, nonOrthoRow2) - vLocalPos)
        : toViewWorld;
    vec3 toViewDir = SafeNormalize(toViewSpace);
    vec3 viewDirTangent = enhanced ? SafeNormalize(vec3(
        dot(vWorldTangent0, toViewSpace),
        dot(vWorldTangent1, toViewSpace),
        dot(vWorldNormal, toViewSpace))) : vec3(0.0, 0.0, 1.0);

    vec3 accum = vec3(0.0);

    for (uint w = 0u; w < maskWords; ++w) {
        // Weapon viewmodels project with cl_gunfov != world FOV; use exact
        // per-surface lightMask directly instead of world-FOV cluster/scissor.
        uint activeMask = (w == 0u)
            ? firstMask
            : (isWeapon
                ? drawBuf.draws[CL_DRAW_INDEX].lightMask[w]
                : (gridBuf.clusterBits[clusterBase + w] & drawBuf.draws[CL_DRAW_INDEX].lightMask[w]));
        uint localMaskWord = (((kSpecFlags & (kSpecBitHasProjShadow | kSpecBitHasPointShadow)) != 0u)
            ? drawBuf.draws[CL_DRAW_INDEX].localShadowMask[w] : 0u);
        uint loopMask = ((kSpecFlags & kSpecBitUseSubgroup) != 0u) ? subgroupOr(activeMask) : activeMask;
        while (loopMask != 0u) {
            uint bit = uint(findLSB(loopMask));
            loopMask &= (loopMask - 1u);
            if (((kSpecFlags & kSpecBitUseSubgroup) != 0u) && (activeMask & (1u << bit)) == 0u) {
                continue;
            }
            uint lIdx = (w << 5u) + bit;

            // Exact hardware scissor parity against vLight->scissorRect.
            if (!isWeapon) {
                vec4 sc = lightBuf.lights[lIdx].scissorPx;
                if (fragGL.x < sc.x || fragGL.x >= sc.z + 1.0 || fragGL.y < sc.y || fragGL.y >= sc.w + 1.0) {
                    continue;
                }
            }

            uint lightFlags = lightBuf.lights[lIdx].meta.z;
            bool isAmbient = (lightFlags & kLightFlagAmbient) != 0u;
            vec3 lightOriginWorld = lightBuf.lights[lIdx].worldOriginRadius.xyz;
            vec3 toLightWorld = lightOriginWorld - vWorldPos;

            // Mirror R_CreateLightTris geometric face culling for clipped static surfaces.
            if (!isAmbient && !includeBackFaces && (lightFlags & kLightFlagBacksides) == 0u) {
                if (geoFaceLenSq > 1.0e-20 && dot(geoFaceN, toLightWorld) < -1.0e-4) {
                    continue;
                }
            }

            vec3 toLightSpace = isNonOrtho
                ? (ClusteredGlobalPointToLocal(lightOriginWorld, nonOrthoRow0, nonOrthoRow1, nonOrthoRow2) - vLocalPos)
                : toLightWorld;
            vec3 lightDirTangent;
            if (isAmbient) {
                lightDirTangent = view.ambientDirAndFlags.xyz;
            } else {
                lightDirTangent = SafeNormalize(vec3(
                    dot(vWorldTangent0, toLightSpace),
                    dot(vWorldTangent1, toLightSpace),
                    dot(vWorldNormal, toLightSpace)));
            }

            float rawNdotL = dot(lightDirTangent, localNormal);
            float ndotl = max(rawNdotL, 0.0);
            bool sssOn = extrasAllowed && (!isAmbient) && skinSSS;
            vec3 diffuseNdotL = sssOn ? ClusteredEvaluateSkinSSSDiffuse(rawNdotL) : vec3(ndotl);
            if (!sssOn && ndotl <= 0.0) {
                continue;
            }

            vec3 falloffProj;
            if (!ClusteredSampleFalloffProj(lIdx, lightFlags, worldPos4, worldPosDx, worldPosDy, falloffProj)) {
                continue;
            }

            vec3 lightTerm = diffuseNdotL * falloffProj;
            if (max(lightTerm.r, max(lightTerm.g, lightTerm.b)) <= 0.0) {
                continue;
            }

            float shadowVis = 1.0;
            vec3 transVis = vec3(1.0);
            if ((kSpecFlags & (kSpecBitHasProjShadow | kSpecBitHasPointShadow)) != 0u) {
                // Select exact LOCAL vs GLOBAL shadow record for this (surface, light) pair.
                uint shPacked = lightBuf.lights[lIdx].meta.y;
                uint shSlotPlus1 = 0u;
                if (!translucent) {
                    bool isLocalRcvr = (localMaskWord & (1u << bit)) != 0u;
                    shSlotPlus1 = isLocalRcvr ? (shPacked & 0xFFFFu) : (shPacked >> 16u);
                } else if (transShadowOn) {
                    shSlotPlus1 = shPacked >> 16u;
                }

                if (shSlotPlus1 > 0u) {
                    uint shIdx = shSlotPlus1 - 1u;
                    uint shKind = shadowBuf.shadows[shIdx].meta.x;
                    if ((kSpecFlags & kSpecBitHasProjShadow) != 0u && shKind == 1u) {
                        ClusteredEvaluateProjectedShadow(shIdx, vWorldPos, shadowWorldNormal,
                            toLightWorld, eyeDepth, worldPosDx, worldPosDy, shadowVis, transVis);
                    } else if ((kSpecFlags & kSpecBitHasPointShadow) != 0u && shKind == 2u) {
                        ClusteredEvaluatePointShadow(shIdx, vWorldPos, shadowWorldNormal,
                            toLightWorld, geoFaceN, shadowVis, transVis);
                    }
                }
            }

            if ((kSpecFlags & kSpecBitHasContactShadows) != 0u
                    && contactViewOn && (lightFlags & kLightFlagContactShadow) != 0u && shadowVis > 0.0) {
                shadowVis *= ClusteredEvaluateContactShadow(fragGL, lightBuf.lights[lIdx].csLightView, weaponScale);
            }

            if (shadowVis <= 0.0 || (((kSpecFlags & kSpecBitHasMoments) != 0u) && max(transVis.r, max(transVis.g, transVis.b)) <= 0.0)) {
                continue;
            }

            vec3 lightColor = lightBuf.lights[lIdx].colorAndFlags.rgb;
            vec3 diffCol = baseDiffuse * lightColor;
            if (extrasAllowed && flatDiffuse) {
                diffCol = ClusteredApplyFlatDiffuseSweep(diffCol, flatParams, vDepthAndLocalZ.y);
            }

            vec3 specCol = vec3(0.0);
            if (!isAmbient && (lightFlags & kLightFlagNoSpecular) == 0u) {
                vec3 halfSpace = SafeNormalize(toLightSpace) + toViewDir;
                vec3 halfTangent = SafeNormalize(vec3(
                    dot(vWorldTangent0, halfSpace),
                    dot(vWorldTangent1, halfSpace),
                    dot(vWorldNormal, halfSpace)));
                float specularTerm;
                if (extrasAllowed && enhanced) {
                    specularTerm = ClusteredEnhancedSpecularTerm(halfTangent, viewDirTangent, localNormal, specularSample);
                } else {
                    float specDot = clamp(dot(halfTangent, localNormal), 0.0, 1.0);
                    specularTerm = textureLod(specularTableMap, vec2(specDot, 0.5), 0.0).r * 2.0;
                }
                if (extrasAllowed && celBanded) {
                    specularTerm = ClusteredCelSpecularTerm(specularTerm, celParams);
                }
                specCol = baseSpecular * lightColor * specularTerm;
            }

            if (extrasAllowed && sssOn) {
                vec3 dLight = diffuseNdotL * falloffProj * ClusteredEvaluateSkinSSSShadow(shadowVis) * transVis;
                vec3 sLight = vec3(ndotl) * falloffProj * shadowVis * transVis;
                if (celBanded) {
                    dLight = ClusteredCelQuantizeLight(dLight, celParams);
                    sLight = ClusteredCelQuantizeLight(sLight, celParams);
                }
                accum += (diffCol * dLight + specCol * sLight);
            } else {
                vec3 visLight = ((kSpecFlags & kSpecBitHasMoments) != 0u)
                    ? (lightTerm * (shadowVis * transVis))
                    : (lightTerm * shadowVis);
                if (extrasAllowed && celBanded) {
                    visLight = ClusteredCelQuantizeLight(visLight, celParams);
                }
                accum += (diffCol + specCol) * visLight;
            }
        }
    }

    vec3 finalRgb = accum * vVertexColor;
    outColor = vec4(finalRgb, 0.0);
#ifdef VK_HDR_DOMAIN_MRT
    outPBRColor = vec4(0.0);
#endif
}
