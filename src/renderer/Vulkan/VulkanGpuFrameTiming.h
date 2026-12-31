// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VULKAN_GPU_FRAME_TIMING_H__
#define __VULKAN_GPU_FRAME_TIMING_H__

#include "VulkanDevice.h"

bool VK_GpuFrameTiming_Available( void );
void VK_GpuFrameTiming_BeginFrame( VkCommandBuffer commandBuffer, int frameSlot,
	int frameNumber );
void VK_GpuFrameTiming_EndFrame( VkCommandBuffer commandBuffer, int frameSlot );
void VK_GpuFrameTiming_SubmitFailed( int frameSlot );
void VK_GpuFrameTiming_Shutdown( void );
bool VK_GpuFrameTiming_RunSelfTest( void );

// The batches of the compute queue (VulkanAsyncCompute.h), stamped on that
// queue while r_rendererGpuTimers or r_vkGpuPhaseProfile is on. Begin and End
// frame a batch's own work; Join stamps the graphics queue where the segment
// before the one that waits for the batch ends. A batch's duration comes from
// one queue and is exact. Vulkan does not promise that two queues count from
// the same moment, so where a batch lies in the frame, and how long the
// graphics queue waited for it, is an estimate.
void VK_AsyncComputeTiming_Begin( VkCommandBuffer computeCmd, int frameSlot, uint32_t batch );
void VK_AsyncComputeTiming_End( VkCommandBuffer computeCmd, int frameSlot, uint32_t batch,
	const char *workloadTag, VkSemaphore timeline, uint64_t signalValue );
void VK_AsyncComputeTiming_Join( VkCommandBuffer graphicsCmd, int frameSlot, VkSemaphore timeline, uint64_t waitValue );
void VK_AsyncComputeTiming_PrintInfo( bool reset );

// Optional bounded diagnostic. Query ranges are reset outside rendering at the
// normal frame boundary and read only after its existing retirement fence.
enum vkGpuPhase_t {
	VK_GPU_PHASE_SSAO_DEPTH, VK_GPU_PHASE_SSAO_COLOR, VK_GPU_PHASE_SSAO_DRAW,
	VK_GPU_PHASE_MOTION, VK_GPU_PHASE_BLOOM,
	VK_GPU_PHASE_WORLD_DEPTH, VK_GPU_PHASE_WORLD_LIGHTS,
	VK_GPU_PHASE_WORLD_SHADOW_MAPS,
	VK_GPU_PHASE_WORLD_AMBIENT_PRE, VK_GPU_PHASE_WORLD_COMPOSITION,
	VK_GPU_PHASE_WORLD_FOG, VK_GPU_PHASE_WORLD_AMBIENT_POST, VK_GPU_PHASE_WORLD_MATERIAL_POST,
	VK_GPU_PHASE_SMAA_EDGE, VK_GPU_PHASE_SMAA_WEIGHTS, VK_GPU_PHASE_SMAA_BLEND,
	VK_GPU_PHASE_WORLD_VIEW, VK_GPU_PHASE_PORTAL_VIEW, VK_GPU_PHASE_TARGET_RESOLVE,
	VK_GPU_PHASE_SHADOW_PROJECTED, VK_GPU_PHASE_SHADOW_CACHE, VK_GPU_PHASE_SHADOW_COMPOSE,
	VK_GPU_PHASE_SHADOW_POINT,
	VK_GPU_PHASE_SSAO_SNAPSHOT,		// the prepass world-depth copy SSAO samples
	// The first _currentDepth feedback capture of the frame (soft particles,
	// the heat haze's depth test, depth-reading post materials): the
	// multisample resolve, then the copy into the sampled image.
	VK_GPU_PHASE_FEEDBACK_DEPTH_RESOLVE, VK_GPU_PHASE_FEEDBACK_DEPTH_COPY,
	VK_GPU_PHASE_FEEDBACK_COLOR,		// the frame's first colour copy out of the active target
	VK_GPU_PHASE_DOF,					// depth of field: its captures, passes and composite
	// Vulkan Hardware Ray Tracing phases (RT-02 .. RT-14)
	VK_GPU_PHASE_RT_PREPARE,
	VK_GPU_PHASE_RT_GBUFFER,
	VK_GPU_PHASE_RT_RESTIR0,
	VK_GPU_PHASE_RT_RESTIR1,
	VK_GPU_PHASE_RT_PATHTRACE,
	VK_GPU_PHASE_RT_AO_GI,
	VK_GPU_PHASE_RT_REFL,
	VK_GPU_PHASE_RT_IRRAD_RESOLVE,
	VK_GPU_PHASE_RT_SVGF_TEMPORAL,
	VK_GPU_PHASE_RT_SVGF_ATROUS,
	VK_GPU_PHASE_RT_COMPOSITE_UPSCALE,
	// HDR display output phases (VK-08)
	VK_GPU_PHASE_HDR_OUTPUT_REF,		// scene tone-map reference copy for highlight expansion
	VK_GPU_PHASE_HDR_OUTPUT,			// final HDR10 / scRGB output encode pass
	// Occlusion culling: the first of each in the frame
	VK_GPU_PHASE_OCCLUSION_DEPTH,		// making the prepass depth readable, by copy or resolve if need be
	VK_GPU_PHASE_OCCLUSION_PYRAMID,
	VK_GPU_PHASE_OCCLUSION_CULL,		// tests against the previous view's pyramid
	VK_GPU_PHASE_OCCLUSION_RESCUE,		// tests what those left out against this view's
	// The surface buffer (vk_SurfaceBuffer.cpp)
	VK_GPU_PHASE_SURFACE_FILL,			// its own pass; the merged one is part of the world depth
	VK_GPU_PHASE_SURFACE_DEPTH,			// linear depth and its levels
	VK_GPU_PHASE_SURFACE_OCCLUSION,		// occlusion, history, filter and field
	VK_GPU_PHASE_SURFACE_REFLECTION,	// scene copy, rays, history, filter and composite
	// What worldLights and worldComposition hold besides (VK-09)
	VK_GPU_PHASE_CLUSTERED_BIN,			// light binning on the graphics queue
	VK_GPU_PHASE_CLUSTERED_DRAW,		// the clustered single pass
	VK_GPU_PHASE_CLASSIC_INTERACTIONS,	// the per-light loop after the shadow maps
	VK_GPU_PHASE_VOLUMETRIC_MARCH,		// light shafts and fog volumes into their half-size targets
	VK_GPU_PHASE_VOLUMETRIC_COMPOSITE,	// the haze over the opaque scene (in worldComposition)
	VK_GPU_PHASE_VOLUMETRIC_FOG_COMPOSITE,	// the light in the fog volumes, over the fog (in worldFog)
	VK_GPU_PHASE_COUNT
};
bool VK_GpuPhaseTiming_Begin( VkCommandBuffer commandBuffer, vkGpuPhase_t phase );
void VK_GpuPhaseTiming_End( VkCommandBuffer commandBuffer, vkGpuPhase_t phase );
bool VK_GpuPhaseLabel_Begin( VkCommandBuffer commandBuffer, vkGpuPhase_t phase );
bool VK_GpuPhaseCheckpoint_Set( VkCommandBuffer commandBuffer, vkGpuPhase_t phase, bool isEnd );

// One selected projected-atlas or cascade span per profiled main view.
// Begin/end stay in the same rendering scope; counters retire with the existing
// frame-slot fence, with no additional wait.
bool VK_GpuProjectedShadowStatistics_Begin( VkCommandBuffer commandBuffer, int scope = 0, int light = -1, int orthographic = -1 );
void VK_GpuProjectedShadowStatistics_End( VkCommandBuffer commandBuffer );

class vkGpuProjectedShadowStatisticsScope {
public:
	vkGpuProjectedShadowStatisticsScope( VkCommandBuffer buffer, bool enabled, int scope = 0, int light = -1, int orthographic = -1 )
		: buffer( buffer ), active( enabled && VK_GpuProjectedShadowStatistics_Begin( buffer, scope, light, orthographic ) ) {}
	~vkGpuProjectedShadowStatisticsScope() { if ( active ) VK_GpuProjectedShadowStatistics_End( buffer ); }
	vkGpuProjectedShadowStatisticsScope( const vkGpuProjectedShadowStatisticsScope& ) = delete;
	vkGpuProjectedShadowStatisticsScope& operator=( const vkGpuProjectedShadowStatisticsScope& ) = delete;
private:
	VkCommandBuffer buffer;
	bool active;
};

extern VkCommandBuffer VK_Exec_ActiveCmd( void );

class vkGpuPhaseScope {
public:
	vkGpuPhaseScope( VkCommandBuffer buffer, vkGpuPhase_t phase, bool enabled = true )
		: buffer( buffer ), phase( phase ),
		  timingActive( enabled && VK_GpuPhaseTiming_Begin( buffer, phase ) ),
		  labelActive( enabled && vkCtx.debugUtilsEnabled && VK_GpuPhaseLabel_Begin( buffer, phase ) ),
		  checkpointActive( enabled && vkCtx.diagnosticCheckpointsEnabled && VK_GpuPhaseCheckpoint_Set( buffer, phase, false ) ) {}
	~vkGpuPhaseScope() { End(); }
	void End() {
		VkCommandBuffer active = VK_Exec_ActiveCmd();
		VkCommandBuffer endBuf = ( active != VK_NULL_HANDLE ) ? active : buffer;
		if ( checkpointActive ) {
			VK_GpuPhaseCheckpoint_Set( endBuf, phase, true );
			checkpointActive = false;
		}
		if ( labelActive ) {
			if ( endBuf == buffer ) {
				VK_Debug_EndLabel( buffer );
			}
			labelActive = false;
		}
		if ( timingActive ) {
			VK_GpuPhaseTiming_End( endBuf, phase );
			timingActive = false;
		}
	}
	vkGpuPhaseScope( const vkGpuPhaseScope& ) = delete;
	vkGpuPhaseScope& operator=( const vkGpuPhaseScope& ) = delete;
private:
	VkCommandBuffer buffer;
	vkGpuPhase_t phase;
	bool timingActive;
	bool labelActive;
	bool checkpointActive;
};

#endif /* !__VULKAN_GPU_FRAME_TIMING_H__ */
