// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VULKAN_INTERACTION_VARIANT_H__
#define __VULKAN_INTERACTION_VARIANT_H__

/*
===============================================================================

	Which parts of the direct-light shaders a specialized pipeline keeps.

	One interaction shader holds classic and native PBR lighting, every optional
	effect and every shadow filter. A variant names what its draws use as
	specialization constants, and the driver drops the rest
	(shaders/interaction_variant.glsl). The key is derived from the values that
	fill the draw's uniforms and push constants, so a variant never changes what
	is drawn; the pipeline without constants draws the same picture and stands
	in while a variant is compiled.

	Header-only and free of Vulkan types, so the native tests run the renderer's
	own packing.

===============================================================================
*/

#include <cstdint>

#include "../PointShadowSplitCore.h"

// INTER_* in interaction_variant.glsl. A bit is set when the draw may use the
// effect; a cleared bit promises that its uniforms have it off.
static const int VK_INTER_FEATURE_CONTACT			= 1 << 0;
static const int VK_INTER_FEATURE_SKIN				= 1 << 1;
static const int VK_INTER_FEATURE_DECAL				= 1 << 2;
static const int VK_INTER_FEATURE_CEL				= 1 << 3;
static const int VK_INTER_FEATURE_PARALLAX			= 1 << 4;
static const int VK_INTER_FEATURE_ENHANCED			= 1 << 5;
static const int VK_INTER_FEATURE_AMBIENT			= 1 << 6;
static const int VK_INTER_FEATURE_FLAT_DIFFUSE		= 1 << 7;
static const int VK_INTER_FEATURE_LIGHT_PROFILE		= 1 << 8;
static const int VK_INTER_FEATURE_COVERAGE			= 1 << 9;
static const int VK_INTER_FEATURE_SHADOW_DEBUG		= 1 << 10;
static const int VK_INTER_FEATURE_MOMENTS			= 1 << 11;
static const int VK_INTER_FEATURE_UNION				= 1 << 12;
static const int VK_INTER_FEATURE_CASCADES			= 1 << 13;
static const int VK_INTER_FEATURE_BITS				= 14;

// kInterMode
static const int VK_INTER_MODE_CLASSIC				= 1;
static const int VK_INTER_MODE_NATIVE_PBR			= 2;

typedef enum {
	VK_INTER_RECEIVER_UNSHADOWED = 0,
	VK_INTER_RECEIVER_PROJECTED,
	VK_INTER_RECEIVER_POINT,
	VK_INTER_RECEIVER_POINT_SPLIT,	// a static cube with a movers cube beside it
	VK_INTER_RECEIVER_COUNT
} vkInterReceiver_t;

typedef struct vkInterVariant_s {
	int			receiver;			// vkInterReceiver_t
	bool		nativePBR;
	bool		blendLayer;			// two-layer PBR, a module and layout of its own
	int			features;			// VK_INTER_FEATURE_*
	int			shadowFilter;		// kShadowFilter, 0 = from the light's block
} vkInterVariant_t;

// kShadowFilter of a projected receiver: SHADOW_FILTER_MODE, SHADOW_FILTER_TAPS
// and SHADOW_TAP_COMPARE in interaction_shadow.frag unpack it. 0, the uniforms'
// choice, when a value does not fit.
static inline int VK_InterVariant_ProjectedFilter( int filterMode, int filterTaps, int tapCompare ) {
	if ( filterMode < 0 || filterMode > 3 || filterTaps < 1 || filterTaps > 15
			|| tapCompare < 0 || tapCompare > 2 ) {
		return 0;
	}
	return 1 | ( filterMode << 1 ) | ( filterTaps << 3 ) | ( tapCompare << 7 );
}

// kShadowFilter of a point receiver: the kernel by its number. The kernels are
// written over the comparison cube, so a raw-depth receiver keeps the uniforms'.
static inline int VK_InterVariant_PointFilter( bool hardwareCompare, int filterMode, int filterTaps, float filterRadius ) {
	return hardwareCompare ? PointShadowSplit_FilterKernel( filterMode, filterTaps, filterRadius ) : 0;
}

// Everything that selects a variant except the render target, never 0.
static const int VK_INTER_VARIANT_KEY_BITS = 28;

static inline uint32_t VK_InterVariant_Key( const vkInterVariant_t &variant ) {
	return 1u | ( static_cast<uint32_t>( variant.receiver & 3 ) << 1 )
		| ( variant.nativePBR ? 1u << 3 : 0u )
		| ( variant.blendLayer ? 1u << 4 : 0u )
		| ( static_cast<uint32_t>( variant.features & ( ( 1 << VK_INTER_FEATURE_BITS ) - 1 ) ) << 5 )
		| ( static_cast<uint32_t>( variant.shadowFilter & 511 ) << ( 5 + VK_INTER_FEATURE_BITS ) );
}

static inline vkInterVariant_t VK_InterVariant_FromKey( uint32_t key ) {
	vkInterVariant_t variant;
	variant.receiver = static_cast<int>( ( key >> 1 ) & 3u );
	variant.nativePBR = ( key & ( 1u << 3 ) ) != 0u;
	variant.blendLayer = ( key & ( 1u << 4 ) ) != 0u;
	variant.features = static_cast<int>( ( key >> 5 ) & ( ( 1u << VK_INTER_FEATURE_BITS ) - 1u ) );
	variant.shadowFilter = static_cast<int>( ( key >> ( 5 + VK_INTER_FEATURE_BITS ) ) & 511u );
	return variant;
}

#endif
