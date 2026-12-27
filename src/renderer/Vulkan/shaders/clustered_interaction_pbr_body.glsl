#include "../../PBRMath.h"
#include "../../ParallaxOcclusion.h"

// openQ4 Native Vulkan Clustered Forward+ — Native PBR Single-Pass Fragment Shader.
//
// Evaluates ALL clustered direct and ambient lights for native PBR materials in
// one pass directly into Vulkan's display-referred or HDR-MRT target, matching
// pbr_direct.glsl + interaction_shadow*.frag with zero per-light vertex/material
// re-submission.

#include "clustered_interaction_common.glsl"

bool gClPBRParallax = false;
vec4 gClPBRParallaxHit = vec4(0.0);
vec4 gClPBRParallaxParams = vec4(0.0);
vec2 gClBumpDx, gClBumpDy, gClAlbedoDx, gClAlbedoDy, gClDataDx, gClDataDy;

float OpenQ4ParallaxHeight(vec2 uv, vec2 dx, vec2 dy) {
    return textureGrad(specularMap, uv, dx, dy).a;
}

vec3 ClusteredPBRParallaxTangent(vec3 worldVector) {
    return vec3(
        dot(SafeNormalize(vWorldTangent0), worldVector),
        dot(SafeNormalize(vWorldTangent1), worldVector),
        dot(SafeNormalize(vWorldNormal), worldVector));
}

vec3 ClusteredPBRDecodeNormal(vec4 value, int encoding, float scale, out float rawLen) {
    rawLen = 1.0;
    if (encoding == 0) {
        return vec3(0.0, 0.0, 1.0);
    }
    vec3 n;
    if (encoding == 2) {
        vec2 xy = (value.rg * 2.0 - 1.0) * scale;
        n = vec3(xy, sqrt(max(1.0 - dot(xy, xy), 0.0)));
    } else {
        vec3 raw = (encoding == 3 ? value.rgb : value.agb) * 2.0 - 1.0;
        rawLen = mix(1.0, min(length(raw), 1.0), clamp(scale, 0.0, 1.0));
        n = raw;
        n.xy *= scale;
    }
    float lenSq = dot(n, n);
    return lenSq > 1.0e-8 ? n * inversesqrt(lenSq) : vec3(0.0, 0.0, 1.0);
}

vec3 ClusteredPBRDisplayOutput(vec3 radiance, float displayReferred) {
    if (displayReferred < 0.5) return radiance;
    return vec3(
        PBRLinearToSRGBExtended(radiance.r),
        PBRLinearToSRGBExtended(radiance.g),
        PBRLinearToSRGBExtended(radiance.b));
}

vec3 ClusteredPBRClassicIrradiance(vec3 lightTerm) {
    return vec3(
        PBRClassicLightIrradiance(lightTerm.r),
        PBRClassicLightIrradiance(lightTerm.g),
        PBRClassicLightIrradiance(lightTerm.b));
}

vec3 ClusteredPBRMultiBounceAO(float visibility, vec3 albedo) {
    return vec3(
        PBRMultiBounceAO(visibility, albedo.r),
        PBRMultiBounceAO(visibility, albedo.g),
        PBRMultiBounceAO(visibility, albedo.b));
}

vec3 ClusteredPBREnergyComp(vec3 f0, float specAlbedo) {
    return vec3(
        PBREnergyCompensation(f0.r, specAlbedo),
        PBREnergyCompensation(f0.g, specAlbedo),
        PBREnergyCompensation(f0.b, specAlbedo));
}

float ClusteredPBRScreenAO(float ao, int dataFlags) {
    if ((dataFlags & 32) == 0) return ao;
    ivec2 texel = ivec2(gl_FragCoord.xy);
    if ((dataFlags & 64) != 0) {
        texel.y = textureSize(specularTableMap, 0).y - 1 - texel.y;
    }
    return min(ao, texelFetch(specularTableMap, texel, 0).r);
}

vec3 ClusteredPBRUniformEnv(vec3 irradiance, vec3 albedo, float metallic, float roughness,
        float ao, vec3 n, vec3 v, vec3 vertexNormal) {
    float NoV = PBRShadingNoV(dot(n, v));
    vec3 f0 = mix(vec3(0.04), albedo, metallic);
    vec3 diffColor = albedo * (1.0 - metallic);
    vec3 fresnel = f0 + (max(vec3(1.0 - roughness), f0) - f0) * PBRFresnelWeight(NoV);
    vec3 specular = vec3(
        PBRUniformEnvironmentSpecular(f0.r, NoV, roughness),
        PBRUniformEnvironmentSpecular(f0.g, NoV, roughness),
        PBRUniformEnvironmentSpecular(f0.b, NoV, roughness))
        * ClusteredPBRMultiBounceAO(PBRSpecularOcclusion(NoV, ao, roughness), f0)
        * PBRHorizonOcclusion(dot(reflect(-v, n), SafeNormalize(vertexNormal)));
    vec3 diffuse = (vec3(1.0) - fresnel) * diffColor * ClusteredPBRMultiBounceAO(ao, diffColor);
    return (diffuse + specular) * irradiance * (1.0 / 3.14159265);
}

void main() {
    uint dFlags = CL_DRAW_FLAGS;
    if ((dFlags & kDrawFlagPBRDebug) != 0u) {
        // Diagnostics/emission stay on their ambient owner, matching pbr_direct.glsl pc.d.x > 2.5.
        outColor = vec4(0.0);
#ifdef VK_HDR_DOMAIN_MRT
        outPBRColor = vec4(0.0);
#endif
        return;
    }

    vec2 fragGL = vec2(gl_FragCoord.x, CanonicalWindowY(view.viewOriginFb.w));
    float eyeDepth = vDepthAndLocalZ.x;
    uint clusterBase = ClusteredComputeClusterBase(fragGL, eyeDepth);
    uint maskWords = view.globalFlags.w;
    bool isWeapon = (dFlags & kDrawFlagWeaponDepth) != 0u;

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
        outColor = vec4(0.0);
#ifdef VK_HDR_DOMAIN_MRT
        outPBRColor = vec4(ClusteredDebugHeatmap(activeCount), 0.0);
#else
        outColor = vec4(ClusteredDebugHeatmap(activeCount), 0.0);
#endif
        return;
    }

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
    vec3 toViewWorld = view.viewOriginFb.xyz - vWorldPos;
    vec3 geoFaceN = cross(worldPosDx, worldPosDy);
    float geoFaceLenSq = dot(geoFaceN, geoFaceN);
    vec3 shadowWorldNormal = SafeNormalize(vShadowWorldNormal);
    if (geoFaceLenSq > 1.0e-20) {
        geoFaceN *= inversesqrt(geoFaceLenSq);
        if (dot(geoFaceN, toViewWorld) < 0.0) geoFaceN = -geoFaceN;
    } else {
        geoFaceN = vec3(0.0);
    }

    bool isNonOrtho = (dFlags & kDrawFlagNonOrtho) != 0u;
    vec4 nonOrthoRow0 = isNonOrtho ? drawBuf.draws[CL_DRAW_INDEX].modelRow0 : vec4(0.0);
    vec4 nonOrthoRow1 = isNonOrtho ? drawBuf.draws[CL_DRAW_INDEX].modelRow1 : vec4(0.0);
    vec4 nonOrthoRow2 = isNonOrtho ? drawBuf.draws[CL_DRAW_INDEX].modelRow2 : vec4(0.0);
    vec3 viewSpaceVec = isNonOrtho
        ? (ClusteredGlobalPointToLocal(view.viewOriginFb.xyz, nonOrthoRow0, nonOrthoRow1, nonOrthoRow2) - vLocalPos)
        : toViewWorld;

    vec4 parParams = drawBuf.draws[CL_DRAW_INDEX].pbrParallaxParams;
    vec4 parFade = drawBuf.draws[CL_DRAW_INDEX].pbrParallaxFade;
    gClPBRParallaxParams = parParams;
    gClPBRParallax = parParams.x > 0.0 && parParams.z > 0.5;
    if (gClPBRParallax) {
        gClBumpDx = dFdx(vBumpTexCoord);
        gClBumpDy = dFdy(vBumpTexCoord);
        gClAlbedoDx = dFdx(vDiffuseTexCoord);
        gClAlbedoDy = dFdy(vDiffuseTexCoord);
        gClDataDx = dFdx(vSpecularTexCoord);
        gClDataDy = dFdy(vSpecularTexCoord);
        gClPBRParallaxHit = OpenQ4ParallaxTrace(vSpecularTexCoord,
            ClusteredPBRParallaxTangent(viewSpaceVec), parParams,
            vec4(parFade.x, parFade.y, 0.0, 0.0), length(viewSpaceVec), gClDataDx, gClDataDy);
    }

    vec4 bumpSample = gClPBRParallax
        ? textureGrad(bumpMap, vBumpTexCoord + gClPBRParallaxHit.xy, gClBumpDx, gClBumpDy)
        : texture(bumpMap, vBumpTexCoord);
    vec3 albedo = (gClPBRParallax
        ? textureGrad(diffuseMap, vDiffuseTexCoord + gClPBRParallaxHit.xy, gClAlbedoDx, gClAlbedoDy)
        : texture(diffuseMap, vDiffuseTexCoord)).rgb;
    vec4 dataSample = gClPBRParallax
        ? textureGrad(specularMap, vSpecularTexCoord + gClPBRParallaxHit.xy, gClDataDx, gClDataDy)
        : texture(specularMap, vSpecularTexCoord);

    int dataFlags = int(parFade.z + 0.5);
    int normalEncoding = int(parFade.w + 0.5);
    vec4 matParams = drawBuf.draws[CL_DRAW_INDEX].pbrMaterialParams;
    float normalLen;
    vec3 localNormal = ClusteredPBRDecodeNormal(bumpSample, normalEncoding, matParams.z, normalLen);

    vec2 matData = vec2(1.0);
    float aoTexel = 1.0;
    if ((dataFlags & 1) != 0) {
        matData = dataSample.bg;
        aoTexel = dataSample.r;
    } else {
        if ((dataFlags & 2) != 0) {
            matData.x = (gClPBRParallax
                ? textureGrad(specularTableMap, vSpecularTexCoord + gClPBRParallaxHit.xy, gClDataDx, gClDataDy)
                : texture(specularTableMap, vSpecularTexCoord)).r;
        }
        if ((dataFlags & 4) != 0) {
            matData.y = dataSample.r;
        }
    }
    float metallic = clamp(matData.x * matParams.x, 0.0, 1.0);
    float roughness = PBRRoughness(matData.y * matParams.y);
    float aoValue = clamp(aoTexel * matParams.w, 0.0, 1.0);

    vec3 worldN = SafeNormalize(
        SafeNormalize(vWorldTangent0) * localNormal.x
        + SafeNormalize(vWorldTangent1) * localNormal.y
        + SafeNormalize(vWorldNormal) * localNormal.z);
    vec3 nDx = dFdx(worldN);
    vec3 nDy = dFdy(worldN);
    if (drawBuf.draws[CL_DRAW_INDEX].flagsAndMeta.z != 0u) {
        roughness = PBRFilteredRoughness(roughness, 0.5 * (dot(nDx, nDx) + dot(nDy, nDy)));
        roughness = PBRToksvigRoughness(roughness, normalLen);
    }

    if (anyWordMask == 0u) {
        outColor = vec4(0.0);
#ifdef VK_HDR_DOMAIN_MRT
        outPBRColor = vec4(0.0);
#endif
        return;
    }

    bool extrasAllowed = (kSpecFlags & kSpecBitHasExtras) != 0u;
    if (extrasAllowed && (dFlags & kDrawFlagDecalSurface) != 0u && view.decalParams.x > 0.5) {
        vec2 decalWM = ClusteredSampleDecalSurfaceClass();
        if (decalWM.y > 0.001) {
            roughness = mix(roughness, max(roughness, clamp(view.decalParams.y, 0.5, 1.0)), decalWM.y);
            metallic *= (1.0 - decalWM.y * 0.95);
        }
        if (decalWM.x > 0.001) {
            metallic *= (1.0 - decalWM.x * 0.90);
            roughness = mix(roughness, max(roughness, 0.65), decalWM.x * 0.5);
            albedo *= mix(1.0, 0.90, decalWM.x);
        }
    }

    bool translucent = (dFlags & kDrawFlagTranslucent) != 0u;
    bool includeBackFaces = (dFlags & kDrawFlagBacksides) != 0u;
    bool skinSSS = extrasAllowed && (dFlags & kDrawFlagSkinSSS) != 0u && view.sssParams.x > 0.001;
    bool contactViewOn = ((kSpecFlags & kSpecBitHasContactShadows) != 0u)
        && (dFlags & kDrawFlagContactShadows) != 0u && view.csParams0.x > 0.001;
    bool transShadowOn = view.globalFlags.x != 0u;
    float weaponScale = ((kSpecFlags & kSpecBitHasContactShadows) != 0u)
        ? drawBuf.draws[CL_DRAW_INDEX].vcAndSurfaceParams.z : 1.0;
    float displayReferred = drawBuf.draws[CL_DRAW_INDEX].vcAndSurfaceParams.w;
    vec3 surfDiffColor = drawBuf.draws[CL_DRAW_INDEX].diffuseColor.rgb;
    vec4 worldPos4 = vec4(vWorldPos, 1.0);
    vec3 viewDir = SafeNormalize(viewSpaceVec);
    float ndotv = PBRShadingNoV(dot(worldN, viewDir));
    vec3 f0 = mix(vec3(0.04), albedo, metallic);
    vec3 specComp = ClusteredPBREnergyComp(f0, PBRSpecularAlbedo(ndotv, roughness));

    vec3 accum = vec3(0.0);

    for (uint w = 0u; w < maskWords; ++w) {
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

            if (!isWeapon) {
                vec4 sc = lightBuf.lights[lIdx].scissorPx;
                if (fragGL.x < sc.x || fragGL.x >= sc.z + 1.0 || fragGL.y < sc.y || fragGL.y >= sc.w + 1.0) {
                    continue;
                }
            }

            uint lightFlags = lightBuf.lights[lIdx].meta.z;
            vec3 falloffProj;
            if (!ClusteredSampleFalloffProj(lIdx, lightFlags, worldPos4, worldPosDx, worldPosDy, falloffProj)) {
                continue;
            }

            bool isAmbient = (lightFlags & kLightFlagAmbient) != 0u;
            vec3 lightColor = lightBuf.lights[lIdx].colorAndFlags.rgb;
            vec3 baseRadiance = ClusteredPBRClassicIrradiance(falloffProj * surfDiffColor * lightColor);

            if (isAmbient) {
                float effAO = aoValue;
                if ((dataFlags & 16) != 0) {
                    effAO = clamp(dataSample.r * matParams.w, 0.0, 1.0);
                }
                vec3 envLit = ClusteredPBRUniformEnv(baseRadiance, albedo, metallic, roughness,
                    ClusteredPBRScreenAO(effAO, dataFlags), worldN, viewDir, vWorldNormal) * vVertexColor;
                accum += ClusteredPBRDisplayOutput(envLit, displayReferred);
                continue;
            }

            vec3 lightOriginWorld = lightBuf.lights[lIdx].worldOriginRadius.xyz;
            vec3 toLightWorld = lightOriginWorld - vWorldPos;
            // Match R_CreateLightTris pbrLightGeo backface culling: only cull when
            // both geometric face normal and vertex normal face away from the light.
            if (!includeBackFaces && (lightFlags & kLightFlagBacksides) == 0u) {
                if (geoFaceLenSq > 1.0e-20 && dot(geoFaceN, toLightWorld) < -1.0e-4
                        && dot(shadowWorldNormal, toLightWorld) < -1.0e-4) {
                    continue;
                }
            }
            vec3 toLightSpace = isNonOrtho
                ? (ClusteredGlobalPointToLocal(lightOriginWorld, nonOrthoRow0, nonOrthoRow1, nonOrthoRow2) - vLocalPos)
                : toLightWorld;
            vec3 lightDir = SafeNormalize(toLightSpace);
            float rawNdotL = dot(worldN, lightDir);
            float ndotl = max(rawNdotL, 0.0);
            if ((!skinSSS && ndotl <= 0.0) || dot(lightDir + viewDir, lightDir + viewDir) <= 1.0e-8) {
                continue;
            }

            float shadowVis = 1.0;
            vec3 transVis = vec3(1.0);
            if ((kSpecFlags & (kSpecBitHasProjShadow | kSpecBitHasPointShadow)) != 0u) {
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

            vec3 halfDir = SafeNormalize(lightDir + viewDir);
            float ndoth = max(dot(worldN, halfDir), 0.0);
            float vdoth = max(dot(viewDir, halfDir), 0.0);
            float distribution = PBRDistributionGGX(ndoth, roughness);
            float visibility = PBRVisibilitySmithGGX(ndotv, max(ndotl, 1.0e-4), roughness);
            vec3 fresnel = f0 + (vec3(1.0) - f0) * PBRFresnelWeight(vdoth);
            vec3 specular = distribution * visibility * fresnel * specComp;
            vec3 diffuse = (vec3(1.0) - fresnel) * (1.0 - metallic) * albedo * (1.0 / 3.14159265);
            float parallaxVis = gClPBRParallax
                ? OpenQ4ParallaxShadow(vSpecularTexCoord, gClPBRParallaxHit,
                    ClusteredPBRParallaxTangent(toLightSpace), gClPBRParallaxParams, gClDataDx, gClDataDy)
                : 1.0;

            vec3 lit;
            if (extrasAllowed && skinSSS) {
                float directVis = shadowVis * parallaxVis;
                vec3 sssDiff = ClusteredEvaluateSkinSSSDiffuse(rawNdotL) * ClusteredEvaluateSkinSSSShadow(directVis);
                lit = (diffuse * sssDiff + specular * (ndotl * directVis)) * baseRadiance * vVertexColor;
            } else {
                lit = (diffuse + specular) * (baseRadiance * shadowVis) * ndotl * vVertexColor * parallaxVis;
            }
            accum += ((kSpecFlags & kSpecBitHasMoments) != 0u)
                ? (ClusteredPBRDisplayOutput(lit, displayReferred) * transVis)
                : ClusteredPBRDisplayOutput(lit, displayReferred);
        }
    }

#ifdef VK_HDR_DOMAIN_MRT
    outColor = vec4(0.0);
    outPBRColor = vec4(accum, 0.0);
#else
    outColor = vec4(accum, 0.0);
#endif
}
