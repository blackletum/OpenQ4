// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __OCCLUSION_CULLING_H__
#define __OCCLUSION_CULLING_H__

/*
===============================================================================

	Software occlusion culling in the front end, and the counters that it and
	the GPU-driven passes of both back ends report into.

===============================================================================
*/

#include <stdint.h>

struct viewDef_s;
class idCmdArgs;
class idRenderWorldLocal;

struct occlusionStats_t {
	uint64_t	viewsEvaluated;
	uint64_t	viewsSkippedIndoor;
	uint64_t	viewsResting;
	uint64_t	viewsSkippedSpecial;
	uint64_t	trisVisited;
	uint64_t	entitiesTested;
	uint64_t	entitiesCulled;
	uint64_t	animatedCulled;
	uint64_t	lightsTested;
	uint64_t	lightsCulled;
	uint64_t	worldSurfsTested;
	uint64_t	worldSurfsCulled;
	uint64_t	worldTrisCulled;
	uint64_t	subviewsEvaluated;
	uint64_t	subviewObjectsCulled;		// entities, lights and world surfaces
	double		totalCpuUs;
	float		maxCpuUs;
	uint32_t	lastEntitiesCulled;
	uint32_t	lastLightsCulled;
	uint32_t	lastWorldSurfsCulled;
	float		lastCpuUs;

	// GPU-driven backend summary (published by Vulkan vk_GpuDriven or OpenGL gl_GpuDriven).
	uint64_t	gpuViews;
	uint64_t	gpuHiZBuilds;
	uint64_t	gpuDepthIndirectCalls;
	uint64_t	gpuDepthCandidates;
	uint64_t	gpuDepthFrustumCulled;
	uint64_t	gpuDepthPhase1Passed;
	uint64_t	gpuDepthPhase1Occluded;
	uint64_t	gpuDepthPhase2Rescued;
	uint64_t	gpuDepthPhase2Confirmed;
	uint64_t	gpuClusteredIndirectCalls;
	uint64_t	gpuClusteredCandidates;
	uint64_t	gpuClusteredHiZCulled;
	uint64_t	gpuShadowIndirectCalls;
	uint64_t	gpuShadowCandidates;
	uint64_t	gpuTrisSubmitted;
	uint64_t	gpuTrisCulled;
	bool		gpuIndirectCountUsed;
	bool		gpuTwoPhaseActive;
	char		gpuBackendName[ 32 ];
};

// Takes hidden entities, lights and world surfaces out of a view. Runs in
// R_RenderView after the portal flood and before R_AddLightSurfaces.
void	R_Occlusion_CullViewFrontEnd( struct viewDef_s *viewDef );
// Runs after R_AddModelSurfaces.
void	R_Occlusion_ModelsBuilt( const struct viewDef_s *viewDef );
void	R_Occlusion_WorldLoaded( const idRenderWorldLocal *world );
void	R_Occlusion_WorldFreed( const idRenderWorldLocal *world );

// Reset accumulated counters and report status.
void	R_Occlusion_ResetStats( void );
void	R_Occlusion_GetStats( occlusionStats_t &outStats );
void	R_Occlusion_PrintStatus( bool reset = false );
void	R_Occlusion_Status_f( const idCmdArgs &args );
void	R_Occlusion_MaybePrintPeriodicStats( int frameCount );

// Backend telemetry bridge (called by Vulkan vk_GpuDriven or OpenGL gl_GpuDriven).
void	R_Occlusion_ReportGpuPass(
			const char *backendName,
			bool indirectCountUsed,
			bool twoPhaseActive,
			uint32_t hizBuilt,
			uint32_t depthIndirectCalls,
			uint32_t depthCandidates,
			uint32_t clusteredIndirectCalls,
			uint32_t clusteredCandidates,
			uint32_t shadowIndirectCalls,
			uint32_t shadowCandidates );

void	R_Occlusion_ReportGpuReadbackDeltas(
			uint32_t frustumCulled,
			uint32_t phase1Passed,
			uint32_t phase1Occluded,
			uint32_t phase2Rescued,
			uint32_t phase2Confirmed,
			uint32_t trisSubmitted,
			uint32_t trisCulled,
			uint32_t clusteredHiZCulled );

// Compact one-line summary for profiler overlays / diagnostics.
bool	R_Occlusion_FormatOverlayLine( char *buf, int bufSize );

#endif /* !__OCCLUSION_CULLING_H__ */
