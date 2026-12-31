// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VK_CLUSTERED_LIGHTING_H__
#define __VK_CLUSTERED_LIGHTING_H__

#include "VulkanClusteredMath.h"

struct viewDef_s;
struct viewLight_s;
struct drawSurf_s;
class idImage;

/*
===============================================================================

	Native Vulkan Clustered Forward+ Single-Pass Lighting.

	- GPU compute cluster light binning (clustered_light_bin.comp) runs on the
	  VK-09 dedicated async compute queue (with automatic inline graphics-queue
	  fallback on single-queue adapters like Intel Iris Xe), building a
	  lossless 256-bit per-cluster light bitmask across 32x18x24 frustum clusters.
	- Direct shading renders directly into Vulkan's existing LDR/HDR/MSAA scene
	  target using Vulkan 1.2 descriptor indexing (UPDATE_AFTER_BIND) for light
	  cookies, projected/CSM shadow maps, and point shadow cubes, intersecting
	  each cluster's bitmask with each surface's exact interaction link mask for
	  portal/area/noSelfShadow parity with classic multipass vk_Interactions.cpp.
	- Cleanly falls back per-view, per-light, or per-surface to classic
	  multipass for stencil shadows, RT hybrid shadows, shadow debug views,
	  authored lighting programs, or capacity limits.

===============================================================================
*/

struct vkClusteredPBRDirectInfo_t {
	bool			eligible;
	idImage *		albedoImage;
	idImage *		normalImage;
	idImage *		dataImage;
	idImage *		metallicImage;
	idImage *		aoImage;
	int				dataFlags;
	int				normalFormat;
	float			metallic;
	float			roughness;
	float			normalScale;
	float			ao;
	float			parallaxScale;
	float			parallaxBias;
	int				parallaxMaxSamples;
	bool			parallaxSelfShadow;
	float			parallaxFadeStart;
	float			parallaxFadeEnd;
};

struct vkClusteredFallbackSurf_t {
	const struct viewLight_s *	vLight;
	const struct drawSurf_s *	surf;
	int							chainKind; // 0 = local, 1 = global, 2 = translucent
	int							lightIndex; // into ownedViewLights
};

struct vkClusteredViewPlan_t {
	bool			active;
	int				slot;
	int				viewSlice;
	int				lightCount;
	bool			asyncComputeUsed;
	bool			inlineComputeDispatched;
	float			nearZ;
	float			farZ;
	const struct viewLight_s *	lightStageOwners[ VK_CLUSTERED_MAX_LIGHTS ];
	int							lightStageIndices[ VK_CLUSTERED_MAX_LIGHTS ];
	bool						lightStageActive[ VK_CLUSTERED_MAX_LIGHTS ];
	idList<const struct viewLight_s *> ownedViewLights;
	// Light-surface pairs of owned lights that the classic pass still draws,
	// grouped by light and chain once GroupResiduals has run: the pairs of
	// owned light L and chain K are residualFirst[ L * 3 + K ] up to the next.
	idList<vkClusteredFallbackSurf_t>  residualSurfaces;
	idList<vkClusteredFallbackSurf_t>  residualScratch;
	idList<int>					residualFirst;

	void Reset( void ) {
		active = false;
		slot = -1;
		viewSlice = -1;
		lightCount = 0;
		asyncComputeUsed = false;
		inlineComputeDispatched = false;
		nearZ = 2.0f;
		farZ = 8192.0f;
		memset( lightStageOwners, 0, sizeof( lightStageOwners ) );
		memset( lightStageIndices, 0, sizeof( lightStageIndices ) );
		memset( lightStageActive, 0, sizeof( lightStageActive ) );
		ownedViewLights.SetNum( 0, false );
		residualSurfaces.SetNum( 0, false );
		residualFirst.SetNum( 0, false );
	}

	int OwnedLightIndex( const struct viewLight_s *vLight ) const {
		for ( int i = 0; i < ownedViewLights.Num(); ++i ) {
			if ( ownedViewLights[ i ] == vLight ) {
				return i;
			}
		}
		return -1;
	}

	bool OwnsLight( const struct viewLight_s *vLight ) const {
		return OwnedLightIndex( vLight ) >= 0;
	}

	// A counting sort: the order within a light's chain stays that of the chain.
	void GroupResiduals( void ) {
		const int keys = ownedViewLights.Num() * 3;
		const int count = residualSurfaces.Num();
		residualFirst.SetNum( keys + 1, false );
		memset( residualFirst.Ptr(), 0, static_cast<size_t>( keys + 1 ) * sizeof( int ) );
		for ( int i = 0; i < count; ++i ) {
			++residualFirst[ residualSurfaces[ i ].lightIndex * 3 + residualSurfaces[ i ].chainKind ];
		}
		int total = 0;
		for ( int k = 0; k < keys; ++k ) {
			total += residualFirst[ k ];
			residualFirst[ k ] = total;
		}
		residualFirst[ keys ] = count;
		residualScratch.SetNum( count, false );
		for ( int i = count - 1; i >= 0; --i ) {
			const vkClusteredFallbackSurf_t &fb = residualSurfaces[ i ];
			residualScratch[ --residualFirst[ fb.lightIndex * 3 + fb.chainKind ] ] = fb;
		}
		residualSurfaces.Swap( residualScratch );
	}

	void DropLight( const struct viewLight_s *vLight ) {
		for ( int i = 0; i < ownedViewLights.Num(); ++i ) {
			if ( ownedViewLights[ i ] == vLight ) {
				const int last = ownedViewLights.Num() - 1;
				if ( i != last ) {
					ownedViewLights[ i ] = ownedViewLights[ last ];
				}
				ownedViewLights.SetNum( last, false );
				break;
			}
		}
		for ( int i = 0; i < lightCount; ++i ) {
			if ( lightStageOwners[ i ] == vLight ) {
				lightStageActive[ i ] = false;
			}
		}
	}
};

void	VK_Clustered_BeginFrame( int slot );
void	VK_Clustered_Shutdown( void );
bool	VK_Clustered_Available( void );
bool	VK_Clustered_ViewRequested( const struct viewDef_s *viewDef );
void	VK_Clustered_WarmAutomatic( const struct viewDef_s *viewDef );

// Phase 1: called after VK_ShadowMap_PrepareViewLights and BEFORE
// VK_ShadowMap_RenderAtlas so async compute light binning overlaps shadow map
// rendering on VK-09 dedicated compute queues.
bool	VK_Clustered_PrepareAndKickBinning( const struct viewDef_s *viewDef,
			bool stencilFallbackAvailable, bool rtShadowsActive,
			vkClusteredViewPlan_t &plan );

// Phase 2: called after VK_ShadowMap_RenderAtlas inside the active scene target.
// Uploads final shadow/light/draw descriptors and emits single-pass draws
// (inline or via VK-09 parallel secondary command buffers).
bool	VK_Clustered_DrawPreparedView( const struct viewDef_s *viewDef,
			vkClusteredViewPlan_t &plan,
			bool shadowPassPrepared,
			bool contactShadowsViewActive,
			const float contactShadowsProj[ 4 ],
			const float contactShadowsDepth[ 4 ],
			const float contactShadowsViewport[ 4 ],
			const float contactShadowsDepthRect[ 4 ],
			idImage *decalMaskImg,
			const float ambientDir[ 3 ],
			bool allowParallelRecord,
			int &outDrawCount,
			int &outShadowDrawCount,
			int &outShadowLightCount,
			int &outNativePBRDrawCount );

void	VK_Clustered_PrintInfo( bool reset = false );

// Narrow helpers implemented in vk_Interactions.cpp for exact material parity.
bool	VK_Interactions_ExtractClusteredPBR( const struct drawSurf_s *surf,
			vkClusteredPBRDirectInfo_t &out, bool countParallaxDraw = false );
bool	VK_Interactions_IsPBRTransparentOwned( const struct drawSurf_s *surf );
bool	VK_Interactions_MaterialNeedsAuthoredOrCustom( const struct drawSurf_s *surf );
bool	VK_Interactions_EnhancedSurfaceEligible( const struct drawSurf_s *surf );
float	VK_Interactions_ShadowBlueNoisePhase( const struct viewDef_s *viewDef );
float	VK_Interactions_ProjectedTapCompare( bool depthCompare, int filterMode );
float	VK_Interactions_PcssFlagAndSun( bool receiverPlaneBias, float sunTan );
bool	VK_Interactions_PostProcessSSAOField( const struct viewDef_s *viewDef,
			idImage **image, bool *flip );

#endif /* !__VK_CLUSTERED_LIGHTING_H__ */
