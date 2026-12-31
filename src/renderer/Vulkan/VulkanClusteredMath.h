// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VULKAN_CLUSTERED_MATH_H__
#define __VULKAN_CLUSTERED_MATH_H__

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

/*
===============================================================================

	Native Vulkan Clustered Forward+ Math, ABI & Frustum Binning Helpers.

	Pure, self-contained C++ header with zero engine/Vulkan-runtime linkage so
	both renderer-vk and standalone native unit tests (MSVC & Clang TSan/ASan)
	verify the exact GPU struct layouts, matrix inverse-transpose plane math,
	logarithmic depth slicing, 3D cluster AABB bounds, and 6-plane conservative
	light-vs-cluster intersection.

===============================================================================
*/

static const uint32_t VK_CLUSTERED_TILES_X = 32u;
static const uint32_t VK_CLUSTERED_TILES_Y = 18u;
static const uint32_t VK_CLUSTERED_SLICES_Z = 24u;
static const uint32_t VK_CLUSTERED_NUM_CLUSTERS =
		VK_CLUSTERED_TILES_X * VK_CLUSTERED_TILES_Y * VK_CLUSTERED_SLICES_Z; // 13824
static const uint32_t VK_CLUSTERED_COMPUTE_WORKGROUP_SIZE = 64u;

static const uint32_t VK_CLUSTERED_MAX_LIGHTS = 256u;
static const uint32_t VK_CLUSTERED_MASK_WORDS = VK_CLUSTERED_MAX_LIGHTS / 32u; // 8
static const uint32_t VK_CLUSTERED_MAX_SHADOWS = 128u;	// as many as a uniform block holds; further lights go to the classic pass
static const uint32_t VK_CLUSTERED_MAX_VIEWS_PER_FRAME = 8u;
static const uint32_t VK_CLUSTERED_MAX_DRAWS_PER_SLOT = 8192u;

// Bindless descriptor array capacities for Set 5 (UPDATE_AFTER_BIND).
// Total descriptors in Set 5: 128 + 32 + 32 + 96 + 96 = 384.
static const uint32_t VK_CLUSTERED_MAX_COOKIES = 128u;
static const uint32_t VK_CLUSTERED_MAX_PROJ_MAPS = 32u;
static const uint32_t VK_CLUSTERED_MAX_POINT_CUBES = 96u;
static const uint32_t VK_CLUSTERED_MIN_BINDLESS_BUDGET =
		VK_CLUSTERED_MAX_COOKIES
		+ VK_CLUSTERED_MAX_PROJ_MAPS * 2u
		+ VK_CLUSTERED_MAX_POINT_CUBES * 2u; // 384

// Per-light flags packed into vkClusteredLightGpu_t::meta[2]
static const uint32_t VK_CLUSTERED_LIGHT_FLAG_AMBIENT = 1u << 0;
static const uint32_t VK_CLUSTERED_LIGHT_FLAG_NO_SPECULAR = 1u << 1;
static const uint32_t VK_CLUSTERED_LIGHT_FLAG_PARALLEL = 1u << 2;
static const uint32_t VK_CLUSTERED_LIGHT_FLAG_POINT = 1u << 3;
static const uint32_t VK_CLUSTERED_LIGHT_FLAG_CONTACT_SHADOW = 1u << 4;
static const uint32_t VK_CLUSTERED_LIGHT_FLAG_BACKSIDES = 1u << 5;
static const uint32_t VK_CLUSTERED_LIGHT_FLAG_FALLOFF_CLAMP_ZERO = 1u << 6;
static const uint32_t VK_CLUSTERED_LIGHT_FLAG_PROJ_CLAMP_ZERO = 1u << 7;
static const uint32_t VK_CLUSTERED_LIGHT_FLAG_BY_DIRECTION = 1u << 8;

// Fragment specialization constant bitmask (constant_id = 0)
static const uint32_t VK_CLUSTERED_SPEC_PROJ_SHADOW = 1u << 0;
static const uint32_t VK_CLUSTERED_SPEC_POINT_SHADOW = 1u << 1;
static const uint32_t VK_CLUSTERED_SPEC_MOMENTS = 1u << 2;
static const uint32_t VK_CLUSTERED_SPEC_CONTACT_SHADOWS = 1u << 3;
static const uint32_t VK_CLUSTERED_SPEC_EXTRAS = 1u << 4;
static const uint32_t VK_CLUSTERED_SPEC_USE_SUBGROUP = 1u << 5;
static const uint32_t VK_CLUSTERED_SPEC_DISCARD_UNLIT = 1u << 6;
static const uint32_t VK_CLUSTERED_SPEC_LIGHT_SHAPING = 1u << 7;		// skin or cel bands, which bend the light and need its parts apart
static const uint32_t VK_CLUSTERED_SPEC_PASS_ROUNDING = 1u << 8;	// round each light as its own draw into 8 bits would

// Projected shadow filters one draw can need (constant_id = 1). A draw whose
// maps all use one filter compiles only that filter.
static const uint32_t VK_CLUSTERED_PROJ_FILTER_POISSON = 0u;	// hardware compare, no union map
static const uint32_t VK_CLUSTERED_PROJ_FILTER_PCSS9 = 1u;		// PCSS, 9 taps, no union map
static const uint32_t VK_CLUSTERED_PROJ_FILTER_PCSS13 = 2u;		// PCSS, 13 taps or a union map
static const uint32_t VK_CLUSTERED_PROJ_FILTER_GENERAL = 3u;	// every filter

// Point shadow filters (constant_id = 2).
static const uint32_t VK_CLUSTERED_POINT_FILTER_GRID = 0u;		// 9-tap hardware grid
static const uint32_t VK_CLUSTERED_POINT_FILTER_GENERAL = 1u;	// every filter
static const uint32_t VK_CLUSTERED_POINT_FILTER_DISC13 = 2u;	// 13-tap disc, hardware compare
static const uint32_t VK_CLUSTERED_POINT_FILTER_RING5 = 3u;		// 5-tap ring, hardware compare

// Per-draw flags packed into vkClusteredDrawGpu_t::flagsAndMeta[0] and vkClusteredPush_t::drawFlags
static const uint32_t VK_CLUSTERED_DRAW_FLAG_PBR = 1u << 0;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_TRANSLUCENT = 1u << 1;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_ENHANCED = 1u << 2;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_SKIN_SSS = 1u << 3;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_DECAL_SURFACE = 1u << 4;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_CONTACT_SHADOWS = 1u << 5;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_BACKSIDES = 1u << 6;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_PBR_DEBUG = 1u << 7;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_WEAPON_DEPTH = 1u << 8;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_FLAT_DIFFUSE = 1u << 9;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_CEL_BANDED = 1u << 10;
static const uint32_t VK_CLUSTERED_DRAW_FLAG_NON_ORTHO = 1u << 11;

// Shadow record kind in vkClusteredShadowGpu_t::meta[0]
static const uint32_t VK_CLUSTERED_SHADOW_KIND_NONE = 0u;
static const uint32_t VK_CLUSTERED_SHADOW_KIND_PROJECTED = 1u;
static const uint32_t VK_CLUSTERED_SHADOW_KIND_POINT = 2u;

// ---------------------------------------------------------------------------
// Exact GPU ABI structs (std140 / std430) — hand-synced with GLSL shaders
// ---------------------------------------------------------------------------

struct vkClusteredBinParams_t {
	uint32_t	gridDims[ 4 ];		// x=tilesX, y=tilesY, z=slicesZ, w=lightCount
	float		depthParams[ 4 ];	// x=nearZ, y=farZ, z=log(farZ/nearZ), w=farZ/nearZ
	float		projParams[ 4 ];	// x=P[0], y=P[5], z=P[8], w=P[9]
	float		extraParams[ 4 ];	// x=planeSlop, y=0, z=0, w=0
};
static_assert( sizeof( vkClusteredBinParams_t ) == 64u, "vkClusteredBinParams_t ABI size" );

struct vkClusteredBinLight_t {
	uint32_t	tileMinMax[ 4 ];			// x=minTileX, y=minTileY, z=maxTileX, w=maxTileY
	float		eyeDepthAndFlags[ 4 ];		// x=eyeDepthMin, y=eyeDepthMax, z=fullVolume (>0.5 skips 6-plane), w=0
	float		frustumPlanesEye[ 6 ][ 4 ];	// 6 eye-space planes; dot(p.xyz, eyePos) + p.w <= 0 is inside
};
static_assert( sizeof( vkClusteredBinLight_t ) == 128u, "vkClusteredBinLight_t ABI size" );
static_assert( offsetof( vkClusteredBinLight_t, frustumPlanesEye ) == 32u, "vkClusteredBinLight_t planes offset" );

struct vkClusteredViewParams_t {
	uint32_t	gridDims[ 4 ];			// x=tilesX, y=tilesY, z=slicesZ, w=lightCount
	float		depthParams[ 4 ];		// x=nearZ, y=farZ, z=1/log(farZ/nearZ), w=1/nearZ
	float		viewportInfo[ 4 ];		// x=vpX, y=vpYGL, z=tilesX/vpW, w=tilesY/vpH
	float		viewOriginFb[ 4 ];		// xyz=world vieworg, w=fbHeight
	float		ambientDirAndFlags[ 4 ];// xyz=ambientDir, w=lowerOrigin (>0.5 ? 1 : 0)
	float		csProj[ 4 ];			// P[0], P[5], P[8], P[9]
	float		csDepth[ 4 ];			// P[10], P[14], 0, fbHeight
	float		csViewport[ 4 ];		// vpX, vpYGL, 1/vpW, 1/vpH
	float		csDepthRect[ 4 ];		// vpW/texW, vpH/texH, clampMaxX, clampMaxY
	float		csParams0[ 4 ];			// strength, length, thickness, steps
	float		csParams1[ 4 ];			// softness, bias, invFadeDist, 0
	float		sssParams[ 4 ];			// strength, wrap, scatter, shadowTint
	float		decalParams[ 4 ];		// enabled, matteRoughness, matteSpecDamp, bloodRoughness
	float		enhancedParams[ 4 ];	// specBoost, fresnel, normalScale, debugMode
	uint32_t	globalFlags[ 4 ];		// x=translucentReceiversShadow, y=contactShadowsView, z=decalSurfaceView, w=maskWords
};
static_assert( sizeof( vkClusteredViewParams_t ) == 240u, "vkClusteredViewParams_t ABI size" );
static_assert( offsetof( vkClusteredViewParams_t, globalFlags ) == 224u, "vkClusteredViewParams_t globalFlags offset" );

struct vkClusteredLightGpu_t {
	float		worldOriginRadius[ 4 ];	// xyz=globalLightOrigin, w=0
	float		colorAndFlags[ 4 ];		// rgb=lightColor * backEnd.lightScale, w=0
	float		lightProjS[ 4 ];		// world-space S plane (light tex matrix baked)
	float		lightProjT[ 4 ];		// world-space T plane (light tex matrix baked)
	float		lightProjQ[ 4 ];		// world-space Q plane (light tex matrix baked)
	float		lightFalloffS[ 4 ];		// world-space falloff S plane
	float		scissorPx[ 4 ];			// x1, y1, x2, y2 in GL bottom-left window pixels
	float		csLightView[ 4 ];		// xyz=eye-space light pos (w=1) or unit dir (w=0)
	uint32_t	meta[ 4 ];				// x=falloffIdx|(projIdx<<16), y=(localSh+1)|((globalSh+1)<<16), z=lightFlags, w=spectrum
};
static_assert( sizeof( vkClusteredLightGpu_t ) == 144u, "vkClusteredLightGpu_t ABI size" );
static_assert( offsetof( vkClusteredLightGpu_t, meta ) == 128u, "vkClusteredLightGpu_t meta offset" );

struct vkClusteredShadowGpu_t {
	// Projected: world-space clip planes for up to 4 cascades.
	// Point: row0[0]=lightOriginFar, row0[1]=biasParams, row0[2]=filterParams,
	//        row0[3]=samplingParams, row1[0]=momentRect, row1[1]=momentParams.
	float		shadowRow0[ 4 ][ 4 ];
	float		shadowRow1[ 4 ][ 4 ];
	float		shadowRow2[ 4 ][ 4 ];
	float		shadowRow3[ 4 ][ 4 ];
	float		atlasRects[ 4 ][ 4 ];
	float		splitDepths[ 4 ];
	float		cascadeBiasScale[ 4 ];
	float		texelDepthStep[ 4 ];
	float		normalOffsetWorld[ 4 ];
	float		biasParams[ 4 ];		// x=constantBias, y=normalBias, z=cascadeBlend, w=cascadeCount
	float		texelSize[ 4 ];			// xy=invMapSize, z=texelBiasScale, w=wholeLightCascade+1
	float		filterParams[ 4 ];		// x=radius, y=taps, z=mode, w=tapCompare
	float		pcssParams[ 4 ];		// x=lightRadius/blueNoisePhase, y=maxRadius, z=effectiveRadius, w=rcvrPlane+sunTan
	float		unionAndFade[ 4 ];		// x=shadowFade, y=0, zw=unionLocalDepth UV offset
	float		momentAtlas[ 4 ];		// x=scale, yz=bias, w=invMomentAtlasSize
	float		momentParams[ 4 ];		// x=density, y=minVariance, z=bleedReduction, w=filterRadius
	uint32_t	meta[ 4 ];				// x=kind (1=proj,2=point), y=mapSlotIndex, z=flags, w=0
};
static_assert( sizeof( vkClusteredShadowGpu_t ) == 512u, "vkClusteredShadowGpu_t ABI size" );
static_assert( offsetof( vkClusteredShadowGpu_t, meta ) == 496u, "vkClusteredShadowGpu_t meta offset" );

struct vkClusteredDrawGpu_t {
	float		modelRow0[ 4 ];			// model -> world row 0
	float		modelRow1[ 4 ];			// model -> world row 1
	float		modelRow2[ 4 ];			// model -> world row 2
	float		normalRow0[ 4 ];		// inverse-transpose 3x3 row 0 (w=0)
	float		normalRow1[ 4 ];		// inverse-transpose 3x3 row 1 (w=0)
	float		normalRow2[ 4 ];		// inverse-transpose 3x3 row 2 (w=0)
	float		viewDepthRow[ 4 ];		// -modelView[2, 6, 10, 14] (exact positive eye depth)
	float		bumpMatrixS[ 4 ];
	float		bumpMatrixT[ 4 ];
	float		diffuseMatrixS[ 4 ];
	float		diffuseMatrixT[ 4 ];
	float		specularMatrixS[ 4 ];
	float		specularMatrixT[ 4 ];
	float		diffuseColor[ 4 ];
	float		specularColor[ 4 ];
	float		flatDiffuseParams[ 4 ];
	float		celParams[ 4 ];
	float		vcAndSurfaceParams[ 4 ];// x=vcMod, y=vcAdd, z=weaponDepthScale (1 or 2), w=pbrDisplayReferred
	float		pbrMaterialParams[ 4 ];	// x=metallic, y=roughness, z=normalScale, w=ao
	float		pbrParallaxParams[ 4 ];	// x=scale, y=bias, z=maxSamples, w=selfShadow
	float		pbrParallaxFade[ 4 ];	// x=fadeStart, y=fadeEnd, z=dataFlags, w=normalEncoding
	uint32_t	flagsAndMeta[ 4 ];		// x=drawFlags, y=spectrum, z=pbrSpecAA, w=0
	uint32_t	lightMask[ VK_CLUSTERED_MASK_WORDS ];
	uint32_t	localShadowMask[ VK_CLUSTERED_MASK_WORDS ];
};
static_assert( sizeof( vkClusteredDrawGpu_t ) == 416u, "vkClusteredDrawGpu_t ABI size" );
static_assert( offsetof( vkClusteredDrawGpu_t, lightMask ) == 352u, "vkClusteredDrawGpu_t lightMask offset" );
static_assert( offsetof( vkClusteredDrawGpu_t, localShadowMask ) == 384u, "vkClusteredDrawGpu_t localShadowMask offset" );

struct vkClusteredPush_t {
	float		mvp[ 16 ];
	uint32_t	drawIndex;
	uint32_t	drawFlags;
	uint32_t	pad0;
	uint32_t	pad1;
};
static_assert( sizeof( vkClusteredPush_t ) == 80u, "vkClusteredPush_t fits 128B Vulkan floor" );
static_assert( VK_CLUSTERED_MAX_LIGHTS * sizeof( vkClusteredLightGpu_t ) <= 65536u, "the light records fit a uniform block" );
static_assert( VK_CLUSTERED_MAX_SHADOWS * sizeof( vkClusteredShadowGpu_t ) <= 65536u, "the shadow records fit a uniform block" );

// ---------------------------------------------------------------------------
// Pure CPU math helpers mirroring clustered_light_bin.comp & vertex shaders
// ---------------------------------------------------------------------------

// Invert a general column-major 4x4 matrix (used to transform world-space
// light frustum planes into eye space, including mirror reflections).
static inline bool VK_Clustered_InvertMatrix4x4( const float m[ 16 ], float outInv[ 16 ] ) {
	double inv[ 16 ];
	inv[ 0 ] =  (double)m[ 5 ] * m[ 10 ] * m[ 15 ] - (double)m[ 5 ] * m[ 11 ] * m[ 14 ]
	          - (double)m[ 9 ] * m[ 6 ]  * m[ 15 ] + (double)m[ 9 ] * m[ 7 ]  * m[ 14 ]
	          + (double)m[ 13 ] * m[ 6 ] * m[ 11 ] - (double)m[ 13 ] * m[ 7 ] * m[ 10 ];
	inv[ 4 ] = -(double)m[ 4 ] * m[ 10 ] * m[ 15 ] + (double)m[ 4 ] * m[ 11 ] * m[ 14 ]
	          + (double)m[ 8 ] * m[ 6 ]  * m[ 15 ] - (double)m[ 8 ] * m[ 7 ]  * m[ 14 ]
	          - (double)m[ 12 ] * m[ 6 ] * m[ 11 ] + (double)m[ 12 ] * m[ 7 ] * m[ 10 ];
	inv[ 8 ] =  (double)m[ 4 ] * m[ 9 ]  * m[ 15 ] - (double)m[ 4 ] * m[ 11 ] * m[ 13 ]
	          - (double)m[ 8 ] * m[ 5 ]  * m[ 15 ] + (double)m[ 8 ] * m[ 7 ]  * m[ 13 ]
	          + (double)m[ 12 ] * m[ 5 ] * m[ 11 ] - (double)m[ 12 ] * m[ 7 ] * m[ 9 ];
	inv[ 12 ] = -(double)m[ 4 ] * m[ 9 ] * m[ 14 ] + (double)m[ 4 ] * m[ 10 ] * m[ 13 ]
	          + (double)m[ 8 ] * m[ 5 ]  * m[ 14 ] - (double)m[ 8 ] * m[ 6 ]  * m[ 13 ]
	          - (double)m[ 12 ] * m[ 5 ] * m[ 10 ] + (double)m[ 12 ] * m[ 6 ] * m[ 9 ];

	inv[ 1 ] = -(double)m[ 1 ] * m[ 10 ] * m[ 15 ] + (double)m[ 1 ] * m[ 11 ] * m[ 14 ]
	          + (double)m[ 9 ] * m[ 2 ]  * m[ 15 ] - (double)m[ 9 ] * m[ 3 ]  * m[ 14 ]
	          - (double)m[ 13 ] * m[ 2 ] * m[ 11 ] + (double)m[ 13 ] * m[ 3 ] * m[ 10 ];
	inv[ 5 ] =  (double)m[ 0 ] * m[ 10 ] * m[ 15 ] - (double)m[ 0 ] * m[ 11 ] * m[ 14 ]
	          - (double)m[ 8 ] * m[ 2 ]  * m[ 15 ] + (double)m[ 8 ] * m[ 3 ]  * m[ 14 ]
	          + (double)m[ 12 ] * m[ 2 ] * m[ 11 ] - (double)m[ 12 ] * m[ 3 ] * m[ 10 ];
	inv[ 9 ] = -(double)m[ 0 ] * m[ 9 ]  * m[ 15 ] + (double)m[ 0 ] * m[ 11 ] * m[ 13 ]
	          + (double)m[ 8 ] * m[ 1 ]  * m[ 15 ] - (double)m[ 8 ] * m[ 3 ]  * m[ 13 ]
	          - (double)m[ 12 ] * m[ 1 ] * m[ 11 ] + (double)m[ 12 ] * m[ 3 ] * m[ 9 ];
	inv[ 13 ] = (double)m[ 0 ] * m[ 9 ]  * m[ 14 ] - (double)m[ 0 ] * m[ 10 ] * m[ 13 ]
	          - (double)m[ 8 ] * m[ 1 ]  * m[ 14 ] + (double)m[ 8 ] * m[ 2 ]  * m[ 13 ]
	          + (double)m[ 12 ] * m[ 1 ] * m[ 10 ] - (double)m[ 12 ] * m[ 2 ] * m[ 9 ];

	inv[ 2 ] =  (double)m[ 1 ] * m[ 6 ]  * m[ 15 ] - (double)m[ 1 ] * m[ 7 ]  * m[ 14 ]
	          - (double)m[ 5 ] * m[ 2 ]  * m[ 15 ] + (double)m[ 5 ] * m[ 3 ]  * m[ 14 ]
	          + (double)m[ 13 ] * m[ 2 ] * m[ 7 ]  - (double)m[ 13 ] * m[ 3 ] * m[ 6 ];
	inv[ 6 ] = -(double)m[ 0 ] * m[ 6 ]  * m[ 15 ] + (double)m[ 0 ] * m[ 7 ]  * m[ 14 ]
	          + (double)m[ 4 ] * m[ 2 ]  * m[ 15 ] - (double)m[ 4 ] * m[ 3 ]  * m[ 14 ]
	          - (double)m[ 12 ] * m[ 2 ] * m[ 7 ]  + (double)m[ 12 ] * m[ 3 ] * m[ 6 ];
	inv[ 10 ] = (double)m[ 0 ] * m[ 5 ]  * m[ 15 ] - (double)m[ 0 ] * m[ 7 ]  * m[ 13 ]
	          - (double)m[ 4 ] * m[ 1 ]  * m[ 15 ] + (double)m[ 4 ] * m[ 3 ]  * m[ 13 ]
	          + (double)m[ 12 ] * m[ 1 ] * m[ 7 ]  - (double)m[ 12 ] * m[ 3 ] * m[ 5 ];
	inv[ 14 ] = -(double)m[ 0 ] * m[ 5 ] * m[ 14 ] + (double)m[ 0 ] * m[ 6 ]  * m[ 13 ]
	          + (double)m[ 4 ] * m[ 1 ]  * m[ 14 ] - (double)m[ 4 ] * m[ 2 ]  * m[ 13 ]
	          - (double)m[ 12 ] * m[ 1 ] * m[ 6 ]  + (double)m[ 12 ] * m[ 2 ] * m[ 5 ];

	inv[ 3 ] = -(double)m[ 1 ] * m[ 6 ]  * m[ 11 ] + (double)m[ 1 ] * m[ 7 ]  * m[ 10 ]
	          + (double)m[ 5 ] * m[ 2 ]  * m[ 11 ] - (double)m[ 5 ] * m[ 3 ]  * m[ 10 ]
	          - (double)m[ 9 ] * m[ 2 ]  * m[ 7 ]  + (double)m[ 9 ] * m[ 3 ]  * m[ 6 ];
	inv[ 7 ] =  (double)m[ 0 ] * m[ 6 ]  * m[ 11 ] - (double)m[ 0 ] * m[ 7 ]  * m[ 10 ]
	          - (double)m[ 4 ] * m[ 2 ]  * m[ 11 ] + (double)m[ 4 ] * m[ 3 ]  * m[ 10 ]
	          + (double)m[ 8 ] * m[ 2 ]  * m[ 7 ]  - (double)m[ 8 ] * m[ 3 ]  * m[ 6 ];
	inv[ 11 ] = -(double)m[ 0 ] * m[ 5 ] * m[ 11 ] + (double)m[ 0 ] * m[ 7 ]  * m[ 9 ]
	          + (double)m[ 4 ] * m[ 1 ]  * m[ 11 ] - (double)m[ 4 ] * m[ 3 ]  * m[ 9 ]
	          - (double)m[ 8 ] * m[ 1 ]  * m[ 7 ]  + (double)m[ 8 ] * m[ 3 ]  * m[ 5 ];
	inv[ 15 ] = (double)m[ 0 ] * m[ 5 ]  * m[ 10 ] - (double)m[ 0 ] * m[ 6 ]  * m[ 9 ]
	          - (double)m[ 4 ] * m[ 1 ]  * m[ 10 ] + (double)m[ 4 ] * m[ 2 ]  * m[ 9 ]
	          + (double)m[ 8 ] * m[ 1 ]  * m[ 6 ]  - (double)m[ 8 ] * m[ 2 ]  * m[ 5 ];

	const double det = (double)m[ 0 ] * inv[ 0 ] + (double)m[ 1 ] * inv[ 4 ]
			+ (double)m[ 2 ] * inv[ 8 ] + (double)m[ 3 ] * inv[ 12 ];
	if ( std::fabs( det ) < 1.0e-12 || !std::isfinite( det ) ) {
		return false;
	}
	const double invDet = 1.0 / det;
	for ( int i = 0; i < 16; ++i ) {
		outInv[ i ] = static_cast<float>( inv[ i ] * invDet );
	}
	return true;
}

// Detect non-orthonormal upper-3x3 model matrices (e.g. first-person weapon
// viewmodels scaled along local X by cl_gunfov_adjust, or scaled func_static
// entities). Classic R_GlobalPointToLocal multiplies by A^T rather than A^-1,
// so non-orthonormal draws evaluate light/view directions in object space for
// exact interaction.vert parity.
static inline bool VK_Clustered_IsNonOrthonormalModelMatrix( const float mm[ 16 ] ) {
	const float c00 = mm[ 0 ] * mm[ 0 ] + mm[ 1 ] * mm[ 1 ] + mm[ 2 ] * mm[ 2 ];
	const float c11 = mm[ 4 ] * mm[ 4 ] + mm[ 5 ] * mm[ 5 ] + mm[ 6 ] * mm[ 6 ];
	const float c22 = mm[ 8 ] * mm[ 8 ] + mm[ 9 ] * mm[ 9 ] + mm[ 10 ] * mm[ 10 ];
	const float c01 = mm[ 0 ] * mm[ 4 ] + mm[ 1 ] * mm[ 5 ] + mm[ 2 ] * mm[ 6 ];
	const float c02 = mm[ 0 ] * mm[ 8 ] + mm[ 1 ] * mm[ 9 ] + mm[ 2 ] * mm[ 10 ];
	const float c12 = mm[ 4 ] * mm[ 8 ] + mm[ 5 ] * mm[ 9 ] + mm[ 6 ] * mm[ 10 ];
	const float eps = 1.0e-3f;
	return std::fabs( c00 - 1.0f ) > eps || std::fabs( c11 - 1.0f ) > eps || std::fabs( c22 - 1.0f ) > eps
			|| std::fabs( c01 ) > eps || std::fabs( c02 ) > eps || std::fabs( c12 ) > eps;
}

// Pure CPU mirror of R_GlobalPointToLocal & ClusteredGlobalPointToLocal:
// multiplies (worldPt - origin) by the upper-3x3 transpose of column-major mm.
static inline void VK_Clustered_GlobalPointToLocal( const float mm[ 16 ],
		const float worldPt[ 3 ], float outLocal[ 3 ] ) {
	const float tx = worldPt[ 0 ] - mm[ 12 ];
	const float ty = worldPt[ 1 ] - mm[ 13 ];
	const float tz = worldPt[ 2 ] - mm[ 14 ];
	outLocal[ 0 ] = tx * mm[ 0 ] + ty * mm[ 1 ] + tz * mm[ 2 ];
	outLocal[ 1 ] = tx * mm[ 4 ] + ty * mm[ 5 ] + tz * mm[ 6 ];
	outLocal[ 2 ] = tx * mm[ 8 ] + ty * mm[ 9 ] + tz * mm[ 10 ];
}

// Compute the 3x3 inverse-transpose of a column-major 4x4 model matrix's upper
// 3x3 so tangent/normal vectors transform accurately under scale or reflection.
// Outputs row-major rows (each vec4 has w=0). Falls back to upper 3x3 rows if singular.
static inline void VK_Clustered_ComputeNormalRows( const float modelMatrix[ 16 ],
		float outRow0[ 4 ], float outRow1[ 4 ], float outRow2[ 4 ] ) {
	const double a00 = modelMatrix[ 0 ], a01 = modelMatrix[ 4 ], a02 = modelMatrix[ 8 ];
	const double a10 = modelMatrix[ 1 ], a11 = modelMatrix[ 5 ], a12 = modelMatrix[ 9 ];
	const double a20 = modelMatrix[ 2 ], a21 = modelMatrix[ 6 ], a22 = modelMatrix[ 10 ];

	const double c00 =  ( a11 * a22 - a12 * a21 );
	const double c01 = -( a10 * a22 - a12 * a20 );
	const double c02 =  ( a10 * a21 - a11 * a20 );

	const double c10 = -( a01 * a22 - a02 * a21 );
	const double c11 =  ( a00 * a22 - a02 * a20 );
	const double c12 = -( a00 * a21 - a01 * a20 );

	const double c20 =  ( a01 * a12 - a02 * a11 );
	const double c21 = -( a00 * a12 - a02 * a10 );
	const double c22 =  ( a00 * a11 - a01 * a10 );

	const double det = a00 * c00 + a01 * c01 + a02 * c02;
	if ( std::fabs( det ) < 1.0e-12 || !std::isfinite( det ) ) {
		outRow0[ 0 ] = modelMatrix[ 0 ]; outRow0[ 1 ] = modelMatrix[ 4 ]; outRow0[ 2 ] = modelMatrix[ 8 ];  outRow0[ 3 ] = 0.0f;
		outRow1[ 0 ] = modelMatrix[ 1 ]; outRow1[ 1 ] = modelMatrix[ 5 ]; outRow1[ 2 ] = modelMatrix[ 9 ];  outRow1[ 3 ] = 0.0f;
		outRow2[ 0 ] = modelMatrix[ 2 ]; outRow2[ 1 ] = modelMatrix[ 6 ]; outRow2[ 2 ] = modelMatrix[ 10 ]; outRow2[ 3 ] = 0.0f;
		return;
	}
	const double invDet = 1.0 / det;
	// (A^-1)^T has entries (cofactor(A)) / det directly.
	outRow0[ 0 ] = static_cast<float>( c00 * invDet );
	outRow0[ 1 ] = static_cast<float>( c01 * invDet );
	outRow0[ 2 ] = static_cast<float>( c02 * invDet );
	outRow0[ 3 ] = 0.0f;

	outRow1[ 0 ] = static_cast<float>( c10 * invDet );
	outRow1[ 1 ] = static_cast<float>( c11 * invDet );
	outRow1[ 2 ] = static_cast<float>( c12 * invDet );
	outRow1[ 3 ] = 0.0f;

	outRow2[ 0 ] = static_cast<float>( c20 * invDet );
	outRow2[ 1 ] = static_cast<float>( c21 * invDet );
	outRow2[ 2 ] = static_cast<float>( c22 * invDet );
	outRow2[ 3 ] = 0.0f;
}

// Transform a world-space plane p_world = (a, b, c, d) into eye space using
// invModelView (column-major inverse of worldSpace.modelViewMatrix):
//   x_world = invModelView * x_eye  ==>  p_world^T * x_world = (invModelView^T * p_world)^T * x_eye.
static inline void VK_Clustered_TransformWorldPlaneToEye( const float invModelView[ 16 ],
		const float worldPlane[ 4 ], float outEyePlane[ 4 ] ) {
	for ( int col = 0; col < 4; ++col ) {
		const float *c = invModelView + col * 4;
		outEyePlane[ col ] = c[ 0 ] * worldPlane[ 0 ]
				+ c[ 1 ] * worldPlane[ 1 ]
				+ c[ 2 ] * worldPlane[ 2 ]
				+ c[ 3 ] * worldPlane[ 3 ];
	}
}

// Compute conservative positive eye-space depth bounds [outMin, outMax] of a
// world-space AABB [boundsMin, boundsMax] under column-major worldToEye (modelViewMatrix).
static inline void VK_Clustered_ComputeWorldBoxEyeDepthBounds( const float modelView[ 16 ],
		const float boundsMin[ 3 ], const float boundsMax[ 3 ],
		float &outEyeDepthMin, float &outEyeDepthMax ) {
	// Positive eye depth d = -(mv[2]*x + mv[6]*y + mv[10]*z + mv[14]).
	const float rx = -modelView[ 2 ];
	const float ry = -modelView[ 6 ];
	const float rz = -modelView[ 10 ];
	const float rw = -modelView[ 14 ];

	const float xMin = ( rx >= 0.0f ) ? boundsMin[ 0 ] : boundsMax[ 0 ];
	const float xMax = ( rx >= 0.0f ) ? boundsMax[ 0 ] : boundsMin[ 0 ];
	const float yMin = ( ry >= 0.0f ) ? boundsMin[ 1 ] : boundsMax[ 1 ];
	const float yMax = ( ry >= 0.0f ) ? boundsMax[ 1 ] : boundsMin[ 1 ];
	const float zMin = ( rz >= 0.0f ) ? boundsMin[ 2 ] : boundsMax[ 2 ];
	const float zMax = ( rz >= 0.0f ) ? boundsMax[ 2 ] : boundsMin[ 2 ];

	outEyeDepthMin = rx * xMin + ry * yMin + rz * zMin + rw;
	outEyeDepthMax = rx * xMax + ry * yMax + rz * zMax + rw;
}

// Logarithmic depth slice index matching clustered_interaction_common.glsl.
static inline uint32_t VK_Clustered_DepthSliceForZ( float eyeDepth, float nearZ, float farZ,
		uint32_t sliceCountZ ) {
	if ( sliceCountZ <= 1u ) {
		return 0u;
	}
	const float n = ( nearZ > 0.01f ) ? nearZ : 0.01f;
	const float f = ( farZ > n + 1.0f ) ? farZ : ( n + 1.0f );
	float d = eyeDepth;
	if ( d < n ) { d = n; }
	if ( d > f ) { d = f; }
	const float logRatio = std::log( f / n );
	const float norm = ( logRatio > 1.0e-5f ) ? ( std::log( d / n ) / logRatio ) : 0.0f;
	const int idx = static_cast<int>( std::floor( norm * static_cast<float>( sliceCountZ ) ) );
	if ( idx < 0 ) { return 0u; }
	if ( static_cast<uint32_t>( idx ) >= sliceCountZ ) { return sliceCountZ - 1u; }
	return static_cast<uint32_t>( idx );
}

// Eye-space positive depth interval [outNear, outFar] for slice sz.
// Slice 0 extends down to 0.0 so geometry inside nearZ (e.g. near view weapons)
// is never clipped out; the last slice extends its upper bound to farZ for AABB
// construction while light-depth culling tests against zNear only.
static inline void VK_Clustered_SliceDepthRange( uint32_t sz, uint32_t sliceCountZ,
		float nearZ, float farZ, float &outNear, float &outFar ) {
	const float n = ( nearZ > 0.01f ) ? nearZ : 0.01f;
	const float f = ( farZ > n + 1.0f ) ? farZ : ( n + 1.0f );
	if ( sliceCountZ <= 1u ) {
		outNear = 0.0f;
		outFar = f;
		return;
	}
	const float ratio = f / n;
	const float invSlices = 1.0f / static_cast<float>( sliceCountZ );
	outNear = ( sz == 0u ) ? 0.0f : ( n * std::pow( ratio, static_cast<float>( sz ) * invSlices ) );
	outFar = n * std::pow( ratio, static_cast<float>( sz + 1u ) * invSlices );
}

// The depth span the logarithmic slices divide, from the farthest light and the
// farthest lit surface of the view. A sun reaches far beyond anything on screen
// and must not stretch the slices to it. Nothing lit may lie beyond the span,
// because the boxes of the last slice end there; both limits guarantee that.
// Slice 0 starts at the eye, whatever the near end is: what lies nearer than 16
// units is mostly the weapon, which does not use the clusters.
static inline void VK_Clustered_ChooseDepthSpan( float farthestLight, float farthestSurface,
		float &outNear, float &outFar ) {
	float f = ( farthestSurface < farthestLight ) ? farthestSurface : farthestLight;
	if ( !( f > 512.0f ) ) { f = 512.0f; }
	if ( f > 32768.0f ) { f = 32768.0f; }
	outNear = 16.0f;
	outFar = f;
}

// Compute the tight eye-space AABB [outMin, outMax] of frustum cluster (tx, ty, sz).
// projParams = { P[0], P[5], P[8], P[9] }. Handles negative/mirrored P[0]/P[5].
static inline void VK_Clustered_ComputeClusterEyeAABB( uint32_t tx, uint32_t ty, uint32_t sz,
		uint32_t tilesX, uint32_t tilesY, uint32_t slicesZ,
		float nearZ, float farZ, const float projParams[ 4 ],
		float outMin[ 3 ], float outMax[ 3 ] ) {
	float dNear = 0.0f, dFar = 1.0f;
	VK_Clustered_SliceDepthRange( sz, slicesZ, nearZ, farZ, dNear, dFar );

	const float nx0 = ( static_cast<float>( tx ) / static_cast<float>( tilesX ) ) * 2.0f - 1.0f;
	const float nx1 = ( static_cast<float>( tx + 1u ) / static_cast<float>( tilesX ) ) * 2.0f - 1.0f;
	const float ny0 = ( static_cast<float>( ty ) / static_cast<float>( tilesY ) ) * 2.0f - 1.0f;
	const float ny1 = ( static_cast<float>( ty + 1u ) / static_cast<float>( tilesY ) ) * 2.0f - 1.0f;

	const float p0 = ( std::fabs( projParams[ 0 ] ) > 1.0e-5f ) ? projParams[ 0 ] : 1.0f;
	const float p5 = ( std::fabs( projParams[ 1 ] ) > 1.0e-5f ) ? projParams[ 1 ] : 1.0f;
	const float p8 = projParams[ 2 ];
	const float p9 = projParams[ 3 ];

	const float rx0 = ( nx0 + p8 ) / p0;
	const float rx1 = ( nx1 + p8 ) / p0;
	const float ry0 = ( ny0 + p9 ) / p5;
	const float ry1 = ( ny1 + p9 ) / p5;

	const float xs[ 4 ] = { dNear * rx0, dNear * rx1, dFar * rx0, dFar * rx1 };
	const float ys[ 4 ] = { dNear * ry0, dNear * ry1, dFar * ry0, dFar * ry1 };

	float minX = xs[ 0 ], maxX = xs[ 0 ];
	float minY = ys[ 0 ], maxY = ys[ 0 ];
	for ( int i = 1; i < 4; ++i ) {
		if ( xs[ i ] < minX ) minX = xs[ i ];
		if ( xs[ i ] > maxX ) maxX = xs[ i ];
		if ( ys[ i ] < minY ) minY = ys[ i ];
		if ( ys[ i ] > maxY ) maxY = ys[ i ];
	}
	outMin[ 0 ] = minX; outMax[ 0 ] = maxX;
	outMin[ 1 ] = minY; outMax[ 1 ] = maxY;
	// Right-handed eye space looks down -Z, so ez = -d.
	outMin[ 2 ] = -dFar;
	outMax[ 2 ] = -dNear;
}

// Exact CPU mirror of clustered_light_bin.comp's conservative light-vs-cluster test.
static inline bool VK_Clustered_TestLightAgainstCluster( const vkClusteredBinLight_t &light,
		uint32_t tx, uint32_t ty, uint32_t sz, uint32_t slicesZ,
		float zNear, float zFar, const float aabbMin[ 3 ], const float aabbMax[ 3 ],
		float planeSlop = 0.5f ) {
	if ( tx < light.tileMinMax[ 0 ] || tx > light.tileMinMax[ 2 ]
			|| ty < light.tileMinMax[ 1 ] || ty > light.tileMinMax[ 3 ] ) {
		return false;
	}
	const bool isLastSlice = ( sz + 1u >= slicesZ );
	if ( light.eyeDepthAndFlags[ 1 ] < zNear - planeSlop ) {
		return false;
	}
	if ( !isLastSlice && light.eyeDepthAndFlags[ 0 ] > zFar + planeSlop ) {
		return false;
	}
	// On the far catch-all slice, lights extending beyond farZ must remain
	// conservatively accepted without inflating the AABB to infinity.
	if ( light.eyeDepthAndFlags[ 2 ] > 0.5f || ( isLastSlice && light.eyeDepthAndFlags[ 1 ] > zFar ) ) {
		return true;
	}
	for ( int p = 0; p < 6; ++p ) {
		const float *pl = light.frustumPlanesEye[ p ];
		const float px = ( pl[ 0 ] >= 0.0f ) ? aabbMin[ 0 ] : aabbMax[ 0 ];
		const float py = ( pl[ 1 ] >= 0.0f ) ? aabbMin[ 1 ] : aabbMax[ 1 ];
		const float pz = ( pl[ 2 ] >= 0.0f ) ? aabbMin[ 2 ] : aabbMax[ 2 ];
		if ( pl[ 0 ] * px + pl[ 1 ] * py + pl[ 2 ] * pz + pl[ 3 ] > planeSlop ) {
			return false;
		}
	}
	return true;
}

// Convert a viewport-relative inclusive scissor rectangle [scX1, scY1, scX2, scY2]
// (in GL bottom-left coordinates relative to viewport origin, matching vLight->scissorRect)
// into inclusive cluster tile indices [outMinX, outMinY, outMaxX, outMaxY].
static inline void VK_Clustered_ComputeScissorTileBounds( int scX1, int scY1, int scX2, int scY2,
		int vpW, int vpH, uint32_t tilesX, uint32_t tilesY,
		uint32_t outTileMinMax[ 4 ] ) {
	if ( vpW <= 0 || vpH <= 0 || scX2 < scX1 || scY2 < scY1 ) {
		outTileMinMax[ 0 ] = 0u;
		outTileMinMax[ 1 ] = 0u;
		outTileMinMax[ 2 ] = tilesX > 0u ? tilesX - 1u : 0u;
		outTileMinMax[ 3 ] = tilesY > 0u ? tilesY - 1u : 0u;
		return;
	}
	const int x1 = ( scX1 < 0 ) ? 0 : ( scX1 >= vpW ? vpW - 1 : scX1 );
	const int x2 = ( scX2 < 0 ) ? 0 : ( scX2 >= vpW ? vpW - 1 : scX2 );
	const int y1 = ( scY1 < 0 ) ? 0 : ( scY1 >= vpH ? vpH - 1 : scY1 );
	const int y2 = ( scY2 < 0 ) ? 0 : ( scY2 >= vpH ? vpH - 1 : scY2 );

	uint32_t minTx = static_cast<uint32_t>( ( static_cast<int64_t>( x1 ) * tilesX ) / vpW );
	uint32_t maxTx = static_cast<uint32_t>( ( static_cast<int64_t>( x2 ) * tilesX ) / vpW );
	uint32_t minTy = static_cast<uint32_t>( ( static_cast<int64_t>( y1 ) * tilesY ) / vpH );
	uint32_t maxTy = static_cast<uint32_t>( ( static_cast<int64_t>( y2 ) * tilesY ) / vpH );

	if ( minTx >= tilesX ) minTx = tilesX - 1u;
	if ( maxTx >= tilesX ) maxTx = tilesX - 1u;
	if ( minTy >= tilesY ) minTy = tilesY - 1u;
	if ( maxTy >= tilesY ) maxTy = tilesY - 1u;
	// Expand by 0? Integer floor(x * tilesX / vpW) maps pixel [x1, x2] cleanly;
	// guard against rounding edge at pixel centers (x + 0.5) by checking x2 + 1.
	if ( maxTx + 1u < tilesX && ( static_cast<int64_t>( x2 + 1 ) * tilesX ) > static_cast<int64_t>( maxTx + 1u ) * vpW ) {
		++maxTx;
	}
	if ( maxTy + 1u < tilesY && ( static_cast<int64_t>( y2 + 1 ) * tilesY ) > static_cast<int64_t>( maxTy + 1u ) * vpH ) {
		++maxTy;
	}
	outTileMinMax[ 0 ] = minTx;
	outTileMinMax[ 1 ] = minTy;
	outTileMinMax[ 2 ] = maxTx;
	outTileMinMax[ 3 ] = maxTy;
}

// ---------------------------------------------------------------------------
// Per-surface link bounds and shadow filter choice
// ---------------------------------------------------------------------------

// The screen area and depth range one surface can receive light in, collected
// from the light-surface pairs the front end linked. The classic path draws
// each pair inside its own scissor and depth bounds; the single clustered draw
// gets the union, because every pixel outside it only ever added zero.
struct vkClusteredLinkBounds_t {
	int		rect[ 4 ];		// inclusive x1, y1, x2, y2 relative to the viewport
	float	depthMin;
	float	depthMax;
	bool	wholeSurface;	// a pair without a scissor of its own
	bool	depthUsable;	// every light so far had a depth range
	int		count;
};

static inline void VK_Clustered_LinkBoundsAdd( vkClusteredLinkBounds_t &b,
		int x1, int y1, int x2, int y2, float depthMin, float depthMax ) {
	const bool empty = x1 > x2 || y1 > y2;
	const bool hasDepth = depthMin < depthMax;
	if ( b.count == 0 ) {
		b.rect[ 0 ] = x1; b.rect[ 1 ] = y1; b.rect[ 2 ] = x2; b.rect[ 3 ] = y2;
		b.depthMin = depthMin;
		b.depthMax = depthMax;
		b.wholeSurface = empty;
		b.depthUsable = hasDepth;
		b.count = 1;
		return;
	}
	++b.count;
	if ( empty ) {
		b.wholeSurface = true;
	} else if ( !b.wholeSurface ) {
		if ( x1 < b.rect[ 0 ] ) { b.rect[ 0 ] = x1; }
		if ( y1 < b.rect[ 1 ] ) { b.rect[ 1 ] = y1; }
		if ( x2 > b.rect[ 2 ] ) { b.rect[ 2 ] = x2; }
		if ( y2 > b.rect[ 3 ] ) { b.rect[ 3 ] = y2; }
	}
	if ( !hasDepth ) {
		b.depthUsable = false;
	} else if ( b.depthUsable ) {
		if ( depthMin < b.depthMin ) { b.depthMin = depthMin; }
		if ( depthMax > b.depthMax ) { b.depthMax = depthMax; }
	}
}

// Narrows an inclusive surface scissor to the link union. False when nothing
// of the surface can receive light, so the draw can be left out.
static inline bool VK_Clustered_LinkBoundsNarrow( const vkClusteredLinkBounds_t &b, int rect[ 4 ] ) {
	if ( b.count == 0 || b.wholeSurface ) {
		return true;
	}
	if ( b.rect[ 0 ] > rect[ 0 ] ) { rect[ 0 ] = b.rect[ 0 ]; }
	if ( b.rect[ 1 ] > rect[ 1 ] ) { rect[ 1 ] = b.rect[ 1 ]; }
	if ( b.rect[ 2 ] < rect[ 2 ] ) { rect[ 2 ] = b.rect[ 2 ]; }
	if ( b.rect[ 3 ] < rect[ 3 ] ) { rect[ 3 ] = b.rect[ 3 ]; }
	return rect[ 0 ] <= rect[ 2 ] && rect[ 1 ] <= rect[ 3 ];
}

// Pixels of an inclusive rectangle inside another; zero when they are apart.
static inline float VK_Clustered_SharedPixels( const int rect[ 4 ], int x1, int y1, int x2, int y2 ) {
	const int left = x1 > rect[ 0 ] ? x1 : rect[ 0 ];
	const int bottom = y1 > rect[ 1 ] ? y1 : rect[ 1 ];
	const int right = x2 < rect[ 2 ] ? x2 : rect[ 2 ];
	const int top = y2 < rect[ 3 ] ? y2 : rect[ 3 ];
	if ( left > right || bottom > top ) {
		return 0.0f;
	}
	return static_cast<float>( right - left + 1 ) * static_cast<float>( top - bottom + 1 );
}

// The depth bounds the interaction passes use for a light depth range: padded a
// little, clamped, and left off when they would keep everything.
static inline bool VK_Clustered_InteractionDepthBounds( float zmin, float zmax,
		float &outMin, float &outMax ) {
	if ( !( zmin < zmax ) ) {
		return false;
	}
	float lo = zmin - 1.0e-4f;
	float hi = zmax + 1.0e-4f;
	if ( lo < 0.0f ) { lo = 0.0f; }
	if ( lo > 1.0f ) { lo = 1.0f; }
	if ( hi < lo ) { hi = lo; }
	if ( hi > 1.0f ) { hi = 1.0f; }
	if ( !( lo < hi ) || ( lo <= 0.0f && hi >= 1.0f ) ) {
		return false;
	}
	outMin = lo;
	outMax = hi;
	return true;
}

// What one shadow record needs from the fragment shader.
struct vkClusteredShadowTraits_t {
	uint32_t	kind;			// VK_CLUSTERED_SHADOW_KIND_*
	uint32_t	filter;			// VK_CLUSTERED_PROJ_FILTER_* or VK_CLUSTERED_POINT_FILTER_*
	bool		moments;
};

// The point filter a set of point shadow settings needs. The specialized
// kernels are the general shader's own, with its tests decided beforehand.
static inline uint32_t VK_Clustered_ClassifyPointFilter( bool hardwareCompare, float radius,
		float taps, float mode, float texelScale ) {
	if ( !hardwareCompare || !( radius > 0.0f ) || !( texelScale > 0.0f ) || mode > 1.5f || taps <= 1.0f ) {
		return VK_CLUSTERED_POINT_FILTER_GENERAL;
	}
	if ( mode < 0.5f && taps > 5.0f && taps <= 9.0f && std::fabs( radius - 1.0f ) < 0.01f ) {
		return VK_CLUSTERED_POINT_FILTER_GRID;
	}
	if ( taps > 9.0f ) {
		return VK_CLUSTERED_POINT_FILTER_DISC13;
	}
	return taps <= 5.0f ? VK_CLUSTERED_POINT_FILTER_RING5 : VK_CLUSTERED_POINT_FILTER_GENERAL;
}

// The least general filter that still draws every record seen so far. 'seen' is
// a bit mask of filters; zero means no record of that kind.
static inline uint32_t VK_Clustered_ResolveProjFilter( uint32_t seen ) {
	if ( seen == 0u || seen == ( 1u << VK_CLUSTERED_PROJ_FILTER_POISSON ) ) {
		return VK_CLUSTERED_PROJ_FILTER_POISSON;
	}
	if ( ( seen & ( 1u << VK_CLUSTERED_PROJ_FILTER_GENERAL ) ) != 0u
			|| ( seen & ( 1u << VK_CLUSTERED_PROJ_FILTER_POISSON ) ) != 0u ) {
		return VK_CLUSTERED_PROJ_FILTER_GENERAL;
	}
	return ( seen & ( 1u << VK_CLUSTERED_PROJ_FILTER_PCSS13 ) ) != 0u
			? VK_CLUSTERED_PROJ_FILTER_PCSS13 : VK_CLUSTERED_PROJ_FILTER_PCSS9;
}

static inline uint32_t VK_Clustered_ResolvePointFilter( uint32_t seen ) {
	for ( uint32_t filter = 0u; filter < 4u; ++filter ) {
		if ( seen == ( 1u << filter ) ) {
			return filter;
		}
	}
	return seen == 0u ? VK_CLUSTERED_POINT_FILTER_GRID : VK_CLUSTERED_POINT_FILTER_GENERAL;
}

#endif /* !__VULKAN_CLUSTERED_MATH_H__ */
