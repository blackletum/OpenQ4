// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VK_GPU_DRIVEN_H__
#define __VK_GPU_DRIVEN_H__

/*
===============================================================================

	Vulkan GPU-Driven Visibility + Conservative Hi-Z Occlusion Culling &
	Multi-Draw Indirect (REN-16).

	- Builds a power-of-two conservative MAX Hi-Z depth pyramid per stereo eye
	  and per frame slot (using VK_RESOLVE_MODE_MAX_BIT under MSAA 2x/4x/8x to
	  prevent silhouette false-occlusion, and VK_IMAGE_USAGE_TRANSFER_DST copy
	  at 1x without interfering with _currentDepth / async SSAO).
	- Executes two-phase occlusion culling in the Depth Prepass:
	    Phase 1: frustum + prev-frame Hi-Z (prevVP) -> compacted MDI draws +
	             phase-2 disocclusion queue.
	    Hi-Z:    build current-frame Hi-Z pyramid from Phase 1 depth.
	    Phase 2: re-test phase-2 queue against currHiZ (currVP) -> rescue any
	             disoccluded geometry on the exact same frame (zero popping!).
	- Exposes single-phase current-frame Hi-Z + frustum compute culling &
	  vkCmdDrawIndexedIndirectCount compaction (with vkCmdDrawIndexedIndirect
	  fallback when drawIndirectCount is absent) to:
	    1. Vulkan Clustered Forward+ (vk_ClusteredLighting.cpp)
	    2. Vulkan Projected/CSM Shadow Map Casters (vk_ShadowMap.cpp)

===============================================================================
*/

#include "VulkanGpuDrivenMath.h"

struct viewDef_s;
struct drawSurf_s;

struct vkGpuDrivenIndirectBatchIn_t {
	uint32_t	firstCandidate;
	uint32_t	candidateCount;
};

struct vkGpuDrivenIndirectBatchOut_t {
	VkBuffer		indirectBuffer;
	VkDeviceSize	indirectOffset;
	VkBuffer		countBuffer;
	VkDeviceSize	countOffset;
	uint32_t		maxDrawCount;
	bool			useIndirectCount;
};

// Frame & device lifecycle.
void	VK_GpuDriven_BeginFrame( int slot );
void	VK_GpuDriven_Shutdown( void );
void	VK_GpuDriven_InvalidateHistory( void );

bool	VK_GpuDriven_Available( void );
bool	VK_GpuDriven_Active( void );
bool	VK_GpuDriven_ViewHasCurrentHiZ( const struct viewDef_s *viewDef );

// Execute GPU-driven Depth Prepass for eligible solid opaque full-scissor
// surfaces in the given depth-fill phase. Non-MDI surfaces (alpha-tested,
// weapon, subviews, decals, tighter portal scissors) are returned via
// outFallbackIndices so the caller draws them through VK_Exec_FillDepthSurface
// before Hi-Z generation.
// Returns true if GPU-driven MDI owned the eligible opaque surfaces of this phase.
bool	VK_GpuDriven_PrepareDepthPhase(
			int slot,
			const struct viewDef_s *viewDef,
			struct drawSurf_s **drawSurfs,
			int numDrawSurfs,
			int fbWidth,
			int fbHeight,
			const VkViewport &baseViewport,
			int fillPhase,
			int worldDepthCaptures,
			bool filterPhase,
			bool snapshotOnlyPhase,
			idList<int> &outFallbackSurfs,
			int &outHandledSurfaces );

// Emit Phase 1 MDI depth draws (inside active main rendering scope).
void	VK_GpuDriven_DrawDepthPhase1( VkCommandBuffer cmd, const VkViewport &baseViewport,
			const VkRect2D &viewScissor, bool snapshotOnlyPhase );

// Suspend rendering, capture conservative depth & build current-frame Hi-Z pyramid,
// run Phase 2 disocclusion rescue compute + MDI draws (inside resumed main rendering scope),
// and commit current-frame Hi-Z as this eye's history.
// Sets outPhase2Ran = true when Phase 2 executed (caller must invalidate _currentDepth).
void	VK_GpuDriven_FinishDepthAndBuildHiZ(
			const struct viewDef_s *viewDef,
			const VkViewport &baseViewport,
			const VkRect2D &viewScissor,
			bool snapshotOnlyPhase,
			bool &outPhase2Ran );

// Build current-frame Hi-Z pyramid if Depth Prepass did not already build it for this view
// (so Clustered Forward+ can still Hi-Z cull on views whose depth fill fell back).
// When resumeRendering is false, leaves the main dynamic rendering scope suspended if it
// had to build Hi-Z (eliminating an extra suspend/resume cycle before CullSinglePhase).
bool	VK_GpuDriven_EnsureCurrentHiZ( const struct viewDef_s *viewDef, bool resumeRendering = true );

// Generic single-phase GPU compute frustum (+ optional current-frame Hi-Z) cull and
// indirect command compaction for Clustered Forward+ and Shadow Map Casters.
// Must be called OUTSIDE an active VkRendering scope (or it will suspend rendering).
bool	VK_GpuDriven_CullSinglePhase(
			int slot,
			const struct viewDef_s *viewDef,
			const float viewProj[ 16 ],
			bool clipZeroToOne,
			bool useCurrentHiZ,
			bool isClusteredStats,
			const vkGpuDrivenCandidate_t *candidates,
			uint32_t candidateCount,
			const vkGpuDrivenIndirectBatchIn_t *batches,
			uint32_t batchCount,
			vkGpuDrivenIndirectBatchOut_t *outBatches );

// Shadow-caster MDI helpers for vk_ShadowMap.cpp (projected / CSM opaque casters).
bool	VK_GpuDriven_UploadAndCullShadowPass(
			int slot,
			const float lightViewProj[ 16 ],
			bool clipZeroToOne,
			bool withStencilAttachment,
			const vkGpuDrivenShadowDrawData_t *drawData,
			const vkGpuDrivenCandidate_t *candidates,
			uint32_t candidateCount,
			const vkGpuDrivenIndirectBatchIn_t *batches,
			uint32_t batchCount,
			vkGpuDrivenIndirectBatchOut_t *outBatches,
			uint32_t &outBaseDrawDataIndex );

void	VK_GpuDriven_BindShadowIndirectPipeline( VkCommandBuffer cmd, int slot, bool withStencilAttachment );
void	VK_GpuDriven_IssueIndirectBatch( VkCommandBuffer cmd, const vkGpuDrivenIndirectBatchOut_t &batch );
void	VK_GpuDriven_BuildWorldVP( const struct viewDef_s *viewDef, float outVP[ 16 ], bool &outClipZeroToOne );

// Helper accessors for vk_ClusteredLighting.cpp GPU-driven bindless indirect shaders.
VkShaderModule	VK_GpuDriven_GetClusteredIndirectVert( void );
VkShaderModule	VK_GpuDriven_GetClusteredClassicIndirectFrag( bool hdrMrt );
VkShaderModule	VK_GpuDriven_GetClusteredPBRIndirectFrag( bool hdrMrt );

#endif /* !__VK_GPU_DRIVEN_H__ */
