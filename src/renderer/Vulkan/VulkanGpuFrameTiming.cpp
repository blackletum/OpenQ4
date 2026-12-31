// Copyright (C) 2026 DarkMatter Productions
//

#ifdef OPENQ4_RENDERER_VK_MODULE

#include "../../idlib/precompiled.h"
#pragma hdrstop

#include "../tr_local.h"
#include "../GpuFrameTimingCore.h"
#include "../RendererMetrics.h"
#include "VulkanGpuFrameTiming.h"

static idCVar r_vkGpuPhaseProfile( "r_vkGpuPhaseProfile", "0", CVAR_RENDERER | CVAR_INTEGER,
	"capture up to 4096 Vulkan GPU scene/post-processing frames to diagnostics/gpu-phases.csv; 0 stops", 0, 4096 );
static idCVar r_vkGpuProjectedStatisticsScope( "r_vkGpuProjectedStatisticsScope", "0", CVAR_RENDERER | CVAR_INTEGER,
	"pipeline counter scope: 0 all projected maps, 1-4 first LOCAL cascade, 5-8 first GLOBAL cascade; scoped CSV suffix", 0, 8 );
static const int VK_GPU_QUERIES_PER_FRAME = 2 + VK_GPU_PHASE_COUNT * 2;
static const char *vkGpuPhaseNames[] = { "ssaoDepth", "ssaoColor", "ssaoDraw", "motion", "bloom", "worldDepth", "worldLights", "worldShadowMaps",
	"worldAmbientPre", "worldComposition", "worldFog", "worldAmbientPost", "worldMaterialPost", "smaaEdge", "smaaWeights", "smaaBlend",
	"worldView", "portalView", "targetResolve", "shadowProjected", "shadowCache", "shadowCompose", "shadowPoint",
	"ssaoSnapshot", "feedbackDepthResolve", "feedbackDepthCopy", "feedbackColor", "dof",
	"rtPrepare", "rtGBuffer", "rtReSTIR0", "rtReSTIR1", "rtPathTrace", "rtAOGI", "rtRefl",
	"rtIrradResolve", "rtSVGFTemporal", "rtSVGFAtrous", "rtCompositeUpscale",
	"hdrOutputRef", "hdrOutput",
	"occlusionDepth", "occlusionPyramid", "occlusionCull", "occlusionRescue",
	"surfaceFill", "surfaceDepth", "surfaceOcclusion", "surfaceReflection",
	"clusteredBin", "clusteredDraw", "classicInteractions", "volumetricMarch", "volumetricComposite", "volumetricFogComposite" };
static_assert( sizeof( vkGpuPhaseNames ) / sizeof( vkGpuPhaseNames[0] ) == VK_GPU_PHASE_COUNT, "GPU phase names must match query pairs" );
static_assert( VK_GPU_PHASE_COUNT <= 64, "GPU phase masks must contain every query pair" );
// Result order follows increasing VkQueryPipelineStatisticFlagBits values.
static const VkQueryPipelineStatisticFlags vkGpuPipelineCounters =
	VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
	VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
	VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
	VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
	VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
	VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
static const char *vkGpuPipelineNames[] = { "projectedVertices", "projectedPrimitives", "projectedVertexInvocations",
	"projectedClipInvocations", "projectedClipPrimitives", "projectedFragmentInvocations" };
static constexpr int VK_GPU_PIPELINE_COUNTER_COUNT = sizeof( vkGpuPipelineNames ) / sizeof( vkGpuPipelineNames[0] );
// Batches of the compute queue by the tag their submit carries.
static const char *vkAsyncWorkloadNames[] = { "async.ssao", "async.gpuSkinning", "async.rtPrepare",
	"async.clusteredLightBin", "async.volumetricMarch", "async.other" };
static constexpr int VK_ASYNC_WORKLOAD_COUNT = sizeof( vkAsyncWorkloadNames ) / sizeof( vkAsyncWorkloadNames[0] );
// Microseconds of one frame, all batches of a workload together.
struct vkAsyncWorkloadTime_t {
	int batches;
	std::uint64_t busy;		// between a batch's own stamps
	int placed;				// batches whose place in the graphics frame is known
	std::uint64_t start, end;	// of the last placed one, after the frame's first graphics command
	int joins;				// waits the graphics queue made on them
	std::uint64_t joinWait;	// how long it stood there
};
struct vkGpuPhaseSample_t {
	int frame;
	std::uint64_t mask;
	std::uint64_t total;
	std::uint64_t phases[VK_GPU_PHASE_COUNT];
	bool pipelineValid;
	int pipelineScope, pipelineLight, pipelineOrthographic;
	std::uint64_t pipeline[VK_GPU_PIPELINE_COUNTER_COUNT];
	vkAsyncWorkloadTime_t async[VK_ASYNC_WORKLOAD_COUNT];
};
static std::vector<vkGpuPhaseSample_t> vkGpuPhaseSamples;
static int vkGpuPhaseRequested = 0;
static int vkGpuPhaseActiveSlot = -1;
static int vkGpuPipelineScopeRequested = 0;

typedef struct vkGpuFrameTimingSlot_s {
	bool			open;
	bool			pending;
	int				frameNumber;
	unsigned int	generation;
	std::uint64_t	phaseOpen;
	std::uint64_t	phaseComplete;
	bool			profile;
	bool			pipelineOpen;
	bool			pipelineComplete;
	int				pipelineScope, pipelineLight, pipelineOrthographic;
} vkGpuFrameTimingSlot_t;

static VkQueryPool vkGpuTimingQueryPool = VK_NULL_HANDLE;
static VkQueryPool vkGpuPipelineQueryPool = VK_NULL_HANDLE;
// Per frame slot a begin and an end query for every compute batch, written on
// the compute queue, then a join query for each, written on the graphics queue.
static const int VK_ASYNC_QUERIES_PER_FRAME = VK_MAX_ASYNC_COMPUTE_BATCHES * 3;
static VkQueryPool vkAsyncTimingQueryPool = VK_NULL_HANDLE;
struct vkAsyncTimingBatch_t {
	bool begun, ended, joined;
	int workload;
	VkSemaphore timeline;
	std::uint64_t value;
};
struct vkAsyncTimingSlot_t {
	bool open;
	vkAsyncTimingBatch_t batches[VK_MAX_ASYNC_COMPUTE_BATCHES];
	vkAsyncWorkloadTime_t resolved[VK_ASYNC_WORKLOAD_COUNT];
};
static vkAsyncTimingSlot_t vkAsyncTimingSlots[ VK_FRAMES_IN_FLIGHT ];
static struct { int frames; std::uint64_t maxBusy; vkAsyncWorkloadTime_t sum; } vkAsyncTimingTotals[VK_ASYNC_WORKLOAD_COUNT];
static VkDevice vkGpuTimingOwnerDevice = VK_NULL_HANDLE;
static vkGpuFrameTimingSlot_t vkGpuTimingSlots[ VK_FRAMES_IN_FLIGHT ];
static bool vkGpuTimingEnableStateKnown = false;
static bool vkGpuTimingEnabledLastFrame = false;

bool VK_GpuFrameTiming_Available( void ) {
	return vkCtx.initialized
		&& vkCtx.device != VK_NULL_HANDLE
		&& vkCtx.graphicsTimestampValidBits > 0
		&& vkCtx.deviceProperties.limits.timestampPeriod > 0.0f
		&& vkCreateQueryPool != NULL
		&& vkDestroyQueryPool != NULL
		&& vkGetQueryPoolResults != NULL
		&& vkCmdResetQueryPool != NULL
		&& vkCmdWriteTimestamp != NULL;
}

static bool VK_GpuFrameTiming_EnsureQueryPool( void ) {
	if ( vkGpuTimingQueryPool != VK_NULL_HANDLE && vkGpuTimingOwnerDevice == vkCtx.device ) {
		return true;
	}
	if ( vkGpuTimingOwnerDevice != VK_NULL_HANDLE && vkGpuTimingOwnerDevice != vkCtx.device ) {
		// The old device is already gone. Its non-dispatchable query-pool handle
		// must not be presented to the replacement device.
		vkGpuTimingQueryPool = VK_NULL_HANDLE;
		vkGpuPipelineQueryPool = VK_NULL_HANDLE;
		vkAsyncTimingQueryPool = VK_NULL_HANDLE;
		memset( vkGpuTimingSlots, 0, sizeof( vkGpuTimingSlots ) );
		memset( vkAsyncTimingSlots, 0, sizeof( vkAsyncTimingSlots ) );
		R_RendererMetrics_ResetGpuFrameTiming( "Vulkan device generation changed" );
	}

	VkQueryPoolCreateInfo createInfo;
	memset( &createInfo, 0, sizeof( createInfo ) );
	createInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
	createInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
	createInfo.queryCount = VK_FRAMES_IN_FLIGHT * VK_GPU_QUERIES_PER_FRAME;
	if ( vkCreateQueryPool( vkCtx.device, &createInfo, NULL, &vkGpuTimingQueryPool ) != VK_SUCCESS ) {
		vkGpuTimingQueryPool = VK_NULL_HANDLE;
		vkGpuTimingOwnerDevice = VK_NULL_HANDLE;
		return false;
	}
	vkGpuTimingOwnerDevice = vkCtx.device;
	return true;
}

static bool VK_GpuFrameTiming_EnsurePipelineQueryPool() {
	if ( !vkCtx.pipelineStatisticsEnabled || !vkCmdBeginQuery || !vkCmdEndQuery ) return false;
	if ( vkGpuPipelineQueryPool != VK_NULL_HANDLE ) return true;
	VkQueryPoolCreateInfo info = {};
	info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
	info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
	info.queryCount = VK_FRAMES_IN_FLIGHT;
	info.pipelineStatistics = vkGpuPipelineCounters;
	if ( vkCreateQueryPool( vkCtx.device, &info, NULL, &vkGpuPipelineQueryPool ) != VK_SUCCESS ) {
		vkGpuPipelineQueryPool = VK_NULL_HANDLE;
		return false;
	}
	return true;
}

static bool VK_AsyncComputeTiming_EnsureQueryPool() {
	if ( vkCtx.computeTimestampValidBits == 0u || !VK_Device_AsyncComputeActive() ) return false;
	if ( vkAsyncTimingQueryPool != VK_NULL_HANDLE ) return true;
	VkQueryPoolCreateInfo info = {};
	info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
	info.queryType = VK_QUERY_TYPE_TIMESTAMP;
	info.queryCount = VK_FRAMES_IN_FLIGHT * VK_ASYNC_QUERIES_PER_FRAME;
	if ( vkCreateQueryPool( vkCtx.device, &info, NULL, &vkAsyncTimingQueryPool ) != VK_SUCCESS ) {
		vkAsyncTimingQueryPool = VK_NULL_HANDLE;
		return false;
	}
	return true;
}

// Ticks from one stamp to a later one in microseconds. The stamps may come from
// two queues, so one that lies behind the other by an implausible time does not
// count as later.
static bool VK_AsyncComputeTiming_After( std::uint64_t from, std::uint64_t to, std::uint64_t &microseconds ) {
	const std::uint32_t bits = Min( vkCtx.graphicsTimestampValidBits, vkCtx.computeTimestampValidBits );
	microseconds = GpuFrameTimingCore_TicksToMicroseconds( GpuFrameTimingCore_TimestampDelta( from, to, bits ),
		vkCtx.deviceProperties.limits.timestampPeriod );
	return microseconds < 1000000u;
}

// Reads the batches of a slot whose compute work the frame boundary has already
// waited for (VK_Device_WaitSlotAsyncComputeIdle); frameBegin is the frame's
// first graphics stamp, 0 when unknown.
static void VK_AsyncComputeTiming_ResolveSlot( int frameSlot, std::uint64_t frameBegin ) {
	vkAsyncTimingSlot_t &slot = vkAsyncTimingSlots[frameSlot];
	memset( slot.resolved, 0, sizeof( slot.resolved ) );
	if ( !slot.open ) return;
	slot.open = false;
	const std::uint32_t first = static_cast<std::uint32_t>( frameSlot * VK_ASYNC_QUERIES_PER_FRAME );
	for ( std::uint32_t i = 0; i < VK_MAX_ASYNC_COMPUTE_BATCHES; ++i ) {
		const vkAsyncTimingBatch_t &batch = slot.batches[i];
		std::uint64_t pair[2] = {};
		if ( !batch.ended || vkGetQueryPoolResults( vkCtx.device, vkAsyncTimingQueryPool, first + i * 2, 2,
				sizeof( pair ), pair, sizeof( pair[0] ), VK_QUERY_RESULT_64_BIT ) != VK_SUCCESS ) continue;
		vkAsyncWorkloadTime_t &time = slot.resolved[batch.workload];
		++time.batches;
		time.busy += GpuFrameTimingCore_TicksToMicroseconds( GpuFrameTimingCore_TimestampDelta(
			pair[0], pair[1], vkCtx.computeTimestampValidBits ), vkCtx.deviceProperties.limits.timestampPeriod );
		std::uint64_t start = 0, end = 0;
		if ( frameBegin != 0 && VK_AsyncComputeTiming_After( frameBegin, pair[0], start )
				&& VK_AsyncComputeTiming_After( frameBegin, pair[1], end ) ) {
			++time.placed;
			time.start = start;
			time.end = end;
		}
		std::uint64_t join = 0, wait = 0;
		if ( batch.joined && vkGetQueryPoolResults( vkCtx.device, vkAsyncTimingQueryPool,
				first + VK_MAX_ASYNC_COMPUTE_BATCHES * 2 + i, 1, sizeof( join ), &join, sizeof( join ),
				VK_QUERY_RESULT_64_BIT ) == VK_SUCCESS ) {
			++time.joins;
			if ( VK_AsyncComputeTiming_After( join, pair[1], wait ) ) time.joinWait += wait;
		}
	}
	for ( int i = 0; i < VK_ASYNC_WORKLOAD_COUNT; ++i ) {
		const vkAsyncWorkloadTime_t &time = slot.resolved[i];
		if ( time.batches == 0 ) continue;
		auto &total = vkAsyncTimingTotals[i];
		++total.frames;
		total.maxBusy = Max( total.maxBusy, time.busy );
		total.sum.batches += time.batches;
		total.sum.busy += time.busy;
		total.sum.placed += time.placed > 0 ? 1 : 0;
		total.sum.start += time.start;
		total.sum.end += time.end;
		total.sum.joins += time.joins;
		total.sum.joinWait += time.joinWait;
	}
}

static void VK_AsyncComputeTiming_OpenSlot( VkCommandBuffer graphicsCmd, int frameSlot ) {
	vkAsyncTimingSlot_t &slot = vkAsyncTimingSlots[frameSlot];
	if ( !VK_AsyncComputeTiming_EnsureQueryPool() ) return;
	memset( slot.batches, 0, sizeof( slot.batches ) );
	vkCmdResetQueryPool( graphicsCmd, vkAsyncTimingQueryPool, frameSlot * VK_ASYNC_QUERIES_PER_FRAME
		+ VK_MAX_ASYNC_COMPUTE_BATCHES * 2, VK_MAX_ASYNC_COMPUTE_BATCHES );
	slot.open = true;
}

void VK_AsyncComputeTiming_Begin( VkCommandBuffer computeCmd, int frameSlot, uint32_t batch ) {
	if ( frameSlot < 0 || frameSlot >= VK_FRAMES_IN_FLIGHT || batch >= VK_MAX_ASYNC_COMPUTE_BATCHES
			|| computeCmd == VK_NULL_HANDLE || !vkAsyncTimingSlots[frameSlot].open ) return;
	const std::uint32_t query = frameSlot * VK_ASYNC_QUERIES_PER_FRAME + batch * 2;
	vkCmdResetQueryPool( computeCmd, vkAsyncTimingQueryPool, query, 2 );
	// Behind the batch's semaphore waits, which hold back the compute stage.
	vkCmdWriteTimestamp( computeCmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, vkAsyncTimingQueryPool, query );
	vkAsyncTimingSlots[frameSlot].batches[batch].begun = true;
}

void VK_AsyncComputeTiming_End( VkCommandBuffer computeCmd, int frameSlot, uint32_t batch,
		const char *workloadTag, VkSemaphore timeline, uint64_t signalValue ) {
	if ( frameSlot < 0 || frameSlot >= VK_FRAMES_IN_FLIGHT || batch >= VK_MAX_ASYNC_COMPUTE_BATCHES
			|| computeCmd == VK_NULL_HANDLE || !vkAsyncTimingSlots[frameSlot].open ) return;
	vkAsyncTimingBatch_t &entry = vkAsyncTimingSlots[frameSlot].batches[batch];
	if ( !entry.begun || entry.ended ) return;
	vkCmdWriteTimestamp( computeCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vkAsyncTimingQueryPool,
		frameSlot * VK_ASYNC_QUERIES_PER_FRAME + batch * 2 + 1 );
	entry.ended = true;
	entry.workload = VK_ASYNC_WORKLOAD_COUNT - 1;
	for ( int i = 0; workloadTag != NULL && i < VK_ASYNC_WORKLOAD_COUNT - 1; ++i ) {
		if ( strcmp( workloadTag, vkAsyncWorkloadNames[i] ) == 0 ) entry.workload = i;
	}
	entry.timeline = timeline;
	entry.value = signalValue;
}

void VK_AsyncComputeTiming_Join( VkCommandBuffer graphicsCmd, int frameSlot, VkSemaphore timeline, uint64_t waitValue ) {
	if ( frameSlot < 0 || frameSlot >= VK_FRAMES_IN_FLIGHT || graphicsCmd == VK_NULL_HANDLE
			|| waitValue == 0u || !vkAsyncTimingSlots[frameSlot].open ) return;
	for ( std::uint32_t i = 0; i < VK_MAX_ASYNC_COMPUTE_BATCHES; ++i ) {
		vkAsyncTimingBatch_t &entry = vkAsyncTimingSlots[frameSlot].batches[i];
		if ( !entry.ended || entry.joined || entry.timeline != timeline || entry.value != waitValue ) continue;
		vkCmdWriteTimestamp( graphicsCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vkAsyncTimingQueryPool,
			frameSlot * VK_ASYNC_QUERIES_PER_FRAME + VK_MAX_ASYNC_COMPUTE_BATCHES * 2 + i );
		entry.joined = true;
		return;
	}
}

void VK_AsyncComputeTiming_PrintInfo( bool reset ) {
	if ( vkCtx.computeTimestampValidBits == 0u ) {
		common->Printf( "Vulkan compute queue time: the queue has no timestamps\n" );
	}
	for ( int i = 0; i < VK_ASYNC_WORKLOAD_COUNT; ++i ) {
		const auto &total = vkAsyncTimingTotals[i];
		if ( total.frames == 0 ) continue;
		const double frames = total.frames;
		common->Printf( "Vulkan compute queue time: %s frames=%d batches=%d mean_us=%.1f max_us=%llu start_us~%.0f end_us~%.0f joins=%d wait_us~%.1f\n",
			vkAsyncWorkloadNames[i], total.frames, total.sum.batches, total.sum.busy / frames,
			static_cast<unsigned long long>( total.maxBusy ),
			total.sum.placed ? double( total.sum.start ) / total.sum.placed : 0.0,
			total.sum.placed ? double( total.sum.end ) / total.sum.placed : 0.0,
			total.sum.joins, total.sum.joins ? double( total.sum.joinWait ) / total.sum.joins : 0.0 );
	}
	if ( reset ) memset( vkAsyncTimingTotals, 0, sizeof( vkAsyncTimingTotals ) );
}

static void VK_GpuFrameTiming_ResolveRetiredSlot( int frameSlot, int currentFrameNumber ) {
	vkGpuFrameTimingSlot_t &slot = vkGpuTimingSlots[ frameSlot ];
	if ( !slot.pending ) {
		VK_AsyncComputeTiming_ResolveSlot( frameSlot, 0 );
		return;
	}

	std::uint64_t timestamps[ 2 ] = { 0, 0 };
	const VkResult result = vkGetQueryPoolResults( vkCtx.device, vkGpuTimingQueryPool,
		static_cast<std::uint32_t>( frameSlot * VK_GPU_QUERIES_PER_FRAME ), 2, sizeof( timestamps ), timestamps,
		sizeof( timestamps[ 0 ] ), VK_QUERY_RESULT_64_BIT );
	VK_AsyncComputeTiming_ResolveSlot( frameSlot, result == VK_SUCCESS ? timestamps[ 0 ] : 0 );
	// Deliberately no VK_QUERY_RESULT_WAIT_BIT: this function is reached only
	// after the normal frame-slot fence has retired, but readiness is still
	// treated as fallible and never escalated into an extra wait.
	if ( result == VK_NOT_READY ) {
		R_RendererMetrics_RecordGpuFrameTimingUnavailable();
		R_RendererMetrics_RecordGpuFrameTimingDropped();
		slot.pending = false;
		return;
	}
	if ( result != VK_SUCCESS ) {
		R_RendererMetrics_RecordGpuFrameTimingDropped();
		slot.pending = false;
		return;
	}

	const std::uint64_t ticks = GpuFrameTimingCore_TimestampDelta(
		timestamps[ 0 ], timestamps[ 1 ], vkCtx.graphicsTimestampValidBits );
	const std::uint64_t elapsedMicroseconds = GpuFrameTimingCore_TicksToMicroseconds(
		ticks, static_cast<double>( vkCtx.deviceProperties.limits.timestampPeriod ) );
	R_RendererMetrics_RecordGpuFrameTimingResolved( RENDER_GPU_TIMING_BACKEND_VULKAN,
		slot.frameNumber, slot.generation, elapsedMicroseconds, currentFrameNumber );
	if ( slot.profile && vkGpuPhaseRequested > 0 && r_vkGpuPhaseProfile.GetInteger() == vkGpuPhaseRequested
			&& slot.generation == R_RendererMetrics_GpuFrameTimingGeneration() ) {
		vkGpuPhaseSample_t sample = {};
		sample.frame = slot.frameNumber;
		sample.total = elapsedMicroseconds;
		sample.pipelineScope = slot.pipelineScope;
		sample.pipelineLight = slot.pipelineLight;
		sample.pipelineOrthographic = slot.pipelineOrthographic;
		for ( int phase = 0; phase < VK_GPU_PHASE_COUNT; ++phase ) {
			if ( !(slot.phaseComplete & (1ull << phase)) ) continue;
			std::uint64_t pair[2] = {};
			if ( vkGetQueryPoolResults( vkCtx.device, vkGpuTimingQueryPool,
				frameSlot * VK_GPU_QUERIES_PER_FRAME + 2 + phase * 2, 2, sizeof(pair), pair,
				sizeof(pair[0]), VK_QUERY_RESULT_64_BIT ) != VK_SUCCESS ) continue;
			sample.mask |= 1ull << phase;
			sample.phases[phase] = GpuFrameTimingCore_TicksToMicroseconds(
				GpuFrameTimingCore_TimestampDelta( pair[0], pair[1], vkCtx.graphicsTimestampValidBits ),
				vkCtx.deviceProperties.limits.timestampPeriod );
		}
		if ( slot.pipelineComplete && vkGpuPipelineQueryPool != VK_NULL_HANDLE ) {
			sample.pipelineValid = vkGetQueryPoolResults( vkCtx.device, vkGpuPipelineQueryPool,
				frameSlot, 1, sizeof( sample.pipeline ), sample.pipeline, sizeof( sample.pipeline ),
				VK_QUERY_RESULT_64_BIT ) == VK_SUCCESS;
			if ( !sample.pipelineValid ) memset( sample.pipeline, 0, sizeof( sample.pipeline ) );
		}
		memcpy( sample.async, vkAsyncTimingSlots[ frameSlot ].resolved, sizeof( sample.async ) );
		vkGpuPhaseSamples.push_back(sample);
		if ( static_cast<int>(vkGpuPhaseSamples.size()) == vkGpuPhaseRequested ) {
			const idStr profilePath = vkGpuPipelineScopeRequested == 0 ? "diagnostics/gpu-phases.csv" :
				va( "diagnostics/gpu-phases-scope%d.csv", vkGpuPipelineScopeRequested );
			idFile *file = fileSystem->OpenFileWrite( profilePath.c_str() );
			if (file) {
				file->Printf( "frame,mask,totalUs" );
				for ( const char *name : vkGpuPhaseNames ) file->Printf( ",%sUs", name );
				file->Printf( ",projectedPipelineValid,projectedScope,projectedLight,projectedOrthographic" );
				for ( const char *name : vkGpuPipelineNames ) file->Printf( ",%s", name );
				for ( const char *name : vkAsyncWorkloadNames ) file->Printf( ",%sUs,%sJoinWaitUs", name, name );
				file->Printf( "\n" );
				for (const auto& value:vkGpuPhaseSamples) {
					file->Printf("%d,%llu,%llu",value.frame,static_cast<unsigned long long>(value.mask),static_cast<unsigned long long>(value.total));
					for (auto duration:value.phases) file->Printf(",%llu",static_cast<unsigned long long>(duration));
					file->Printf( ",%d,%d,%d,%d", value.pipelineValid ? 1 : 0,
						value.pipelineScope, value.pipelineLight, value.pipelineOrthographic );
					for ( auto counter : value.pipeline ) file->Printf( ",%llu", static_cast<unsigned long long>( counter ) );
					for ( const auto &time : value.async ) file->Printf( ",%llu,%llu",
						static_cast<unsigned long long>( time.busy ), static_cast<unsigned long long>( time.joinWait ) );
					file->Printf("\n");
				}
				fileSystem->CloseFile(file);
			}
			for (int phase = 0; phase < VK_GPU_PHASE_COUNT; ++phase) {
				std::uint64_t total = 0, maximum = 0; int count = 0;
				for (const auto& value:vkGpuPhaseSamples) if (value.mask & (1ull << phase)) {
					total += value.phases[phase]; maximum = Max(maximum,value.phases[phase]); ++count;
				}
				common->Printf("Vulkan GPU phase=%s samples=%d mean_us=%.3f max_us=%llu\n",vkGpuPhaseNames[phase],count,
					count ? double(total)/count : 0.0,static_cast<unsigned long long>(maximum));
			}
			// The compute queue's work of the same frames. It overlaps the phases
			// above and is no part of their sum.
			for ( int i = 0; i < VK_ASYNC_WORKLOAD_COUNT; ++i ) {
				std::uint64_t busy = 0, maximum = 0, wait = 0, maximumWait = 0; int count = 0, joined = 0;
				for ( const auto &value : vkGpuPhaseSamples ) {
					const vkAsyncWorkloadTime_t &time = value.async[i];
					if ( time.batches == 0 ) continue;
					++count; busy += time.busy; maximum = Max( maximum, time.busy );
					if ( time.joins == 0 ) continue;
					++joined; wait += time.joinWait; maximumWait = Max( maximumWait, time.joinWait );
				}
				if ( count == 0 ) continue;
				common->Printf( "Vulkan GPU phase=%s samples=%d mean_us=%.3f max_us=%llu\n", vkAsyncWorkloadNames[i],
					count, double( busy ) / count, static_cast<unsigned long long>( maximum ) );
				if ( joined > 0 ) common->Printf( "Vulkan GPU phase=%s.joinWait samples=%d mean_us=%.3f max_us=%llu\n",
					vkAsyncWorkloadNames[i], joined, double( wait ) / joined, static_cast<unsigned long long>( maximumWait ) );
			}
			common->Printf("Vulkan GPU phase trace: %s\n",file ? profilePath.c_str() : "write failed");
			r_vkGpuPhaseProfile.SetInteger(0);
		}
	}
	slot.pending = false;
}

void VK_GpuFrameTiming_BeginFrame( VkCommandBuffer commandBuffer, int frameSlot,
		int frameNumber ) {
	const bool supported = VK_GpuFrameTiming_Available();
	vkGpuPhaseActiveSlot = -1;
	const int request = r_vkGpuPhaseProfile.GetInteger();
	const int pipelineScope = r_vkGpuProjectedStatisticsScope.GetInteger();
	if ( request != vkGpuPhaseRequested || pipelineScope != vkGpuPipelineScopeRequested ) {
		vkGpuPhaseRequested = request;
		vkGpuPipelineScopeRequested = pipelineScope;
		vkGpuPhaseSamples.clear();
		if (request > 0) vkGpuPhaseSamples.reserve(request);
		// Already submitted queries belong to the previous request.
		for (auto& slot:vkGpuTimingSlots) slot.profile = false;
	}
	R_RendererMetrics_SetGpuFrameTimingBackend( RENDER_GPU_TIMING_BACKEND_VULKAN, supported );
	const bool enabled = supported
		&& ( r_rendererGpuTimers.GetBool()
			|| r_rendererDynamicResolution.GetBool() || request > 0 );
	if ( vkGpuTimingEnableStateKnown && enabled != vkGpuTimingEnabledLastFrame ) {
		R_RendererMetrics_ResetGpuFrameTiming( enabled
			? "Vulkan whole-frame timing enabled" : "Vulkan whole-frame timing disabled" );
	}
	vkGpuTimingEnableStateKnown = true;
	vkGpuTimingEnabledLastFrame = enabled;

	if ( !enabled || commandBuffer == VK_NULL_HANDLE || frameSlot < 0
			|| frameSlot >= VK_FRAMES_IN_FLIGHT ) {
		return;
	}
	if ( !VK_GpuFrameTiming_EnsureQueryPool() ) {
		R_RendererMetrics_RecordGpuFrameTimingDropped();
		return;
	}

	VK_GpuFrameTiming_ResolveRetiredSlot( frameSlot, frameNumber );
	vkGpuFrameTimingSlot_t &slot = vkGpuTimingSlots[ frameSlot ];
	const std::uint32_t firstQuery = static_cast<std::uint32_t>( frameSlot * VK_GPU_QUERIES_PER_FRAME );
	vkCmdResetQueryPool( commandBuffer, vkGpuTimingQueryPool, firstQuery, VK_GPU_QUERIES_PER_FRAME );
	vkCmdWriteTimestamp( commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		vkGpuTimingQueryPool, firstQuery );
	slot.open = true;
	slot.pending = false;
	slot.frameNumber = frameNumber;
	slot.generation = R_RendererMetrics_GpuFrameTimingGeneration();
	slot.phaseOpen = slot.phaseComplete = 0;
	slot.pipelineOpen = slot.pipelineComplete = false;
	slot.pipelineScope = pipelineScope;
	slot.pipelineLight = slot.pipelineOrthographic = -1;
	slot.profile = r_vkGpuPhaseProfile.GetInteger() > 0;
	if ( slot.profile && VK_GpuFrameTiming_EnsurePipelineQueryPool() ) {
		vkCmdResetQueryPool( commandBuffer, vkGpuPipelineQueryPool, frameSlot, 1 );
	}
	VK_AsyncComputeTiming_OpenSlot( commandBuffer, frameSlot );
	vkGpuPhaseActiveSlot = frameSlot;
}

bool VK_GpuProjectedShadowStatistics_Begin( VkCommandBuffer commandBuffer, int scope, int light, int orthographic ) {
	if ( vkGpuPhaseActiveSlot < 0 || commandBuffer == VK_NULL_HANDLE || vkGpuPipelineQueryPool == VK_NULL_HANDLE ) return false;
	if ( scope != vkGpuPipelineScopeRequested ) return false;
	auto& slot = vkGpuTimingSlots[vkGpuPhaseActiveSlot];
	if ( !slot.open || !slot.profile || slot.pipelineOpen || slot.pipelineComplete ) return false;
	vkCmdBeginQuery( commandBuffer, vkGpuPipelineQueryPool, vkGpuPhaseActiveSlot, 0 );
	slot.pipelineOpen = true;
	slot.pipelineScope = scope;
	slot.pipelineLight = light;
	slot.pipelineOrthographic = orthographic;
	return true;
}

void VK_GpuProjectedShadowStatistics_End( VkCommandBuffer commandBuffer ) {
	if ( vkGpuPhaseActiveSlot < 0 || commandBuffer == VK_NULL_HANDLE ) return;
	auto& slot = vkGpuTimingSlots[vkGpuPhaseActiveSlot];
	if ( !slot.open || !slot.pipelineOpen ) return;
	vkCmdEndQuery( commandBuffer, vkGpuPipelineQueryPool, vkGpuPhaseActiveSlot );
	slot.pipelineOpen = false;
	slot.pipelineComplete = true;
}

bool VK_GpuPhaseTiming_Begin( VkCommandBuffer commandBuffer, vkGpuPhase_t phase ) {
	if (vkGpuPhaseActiveSlot < 0 || commandBuffer == VK_NULL_HANDLE || phase < 0 || phase >= VK_GPU_PHASE_COUNT) return false;
	auto& slot = vkGpuTimingSlots[vkGpuPhaseActiveSlot];
	const std::uint64_t bit = 1ull << phase;
	if (!slot.open || !slot.profile || ((slot.phaseOpen | slot.phaseComplete) & bit)) return false;
	vkCmdWriteTimestamp(commandBuffer,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,vkGpuTimingQueryPool,
		vkGpuPhaseActiveSlot * VK_GPU_QUERIES_PER_FRAME + 2 + phase * 2);
	slot.phaseOpen |= bit;
	return true;
}

void VK_GpuPhaseTiming_End( VkCommandBuffer commandBuffer, vkGpuPhase_t phase ) {
	if (vkGpuPhaseActiveSlot < 0 || commandBuffer == VK_NULL_HANDLE || phase < 0 || phase >= VK_GPU_PHASE_COUNT) return;
	auto& slot = vkGpuTimingSlots[vkGpuPhaseActiveSlot];
	const std::uint64_t bit = 1ull << phase;
	if (!slot.open || !(slot.phaseOpen & bit)) return;
	vkCmdWriteTimestamp(commandBuffer,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,vkGpuTimingQueryPool,
		vkGpuPhaseActiveSlot * VK_GPU_QUERIES_PER_FRAME + 3 + phase * 2);
	slot.phaseOpen &= ~bit;
	slot.phaseComplete |= bit;
}

bool VK_GpuPhaseLabel_Begin( VkCommandBuffer commandBuffer, vkGpuPhase_t phase ) {
	if ( commandBuffer == VK_NULL_HANDLE || phase < 0 || phase >= VK_GPU_PHASE_COUNT ) {
		return false;
	}
	float r = 0.25f, g = 0.55f, b = 0.85f;
	switch ( phase ) {
		case VK_GPU_PHASE_WORLD_SHADOW_MAPS:
		case VK_GPU_PHASE_SHADOW_PROJECTED:
		case VK_GPU_PHASE_SHADOW_CACHE:
		case VK_GPU_PHASE_SHADOW_COMPOSE:
		case VK_GPU_PHASE_SHADOW_POINT:
			r = 0.30f; g = 0.45f; b = 0.85f;
			break;
		case VK_GPU_PHASE_WORLD_LIGHTS:
			r = 0.85f; g = 0.65f; b = 0.20f;
			break;
		case VK_GPU_PHASE_WORLD_AMBIENT_PRE:
		case VK_GPU_PHASE_WORLD_COMPOSITION:
		case VK_GPU_PHASE_WORLD_FOG:
		case VK_GPU_PHASE_WORLD_AMBIENT_POST:
		case VK_GPU_PHASE_WORLD_MATERIAL_POST:
			r = 0.25f; g = 0.70f; b = 0.45f;
			break;
		case VK_GPU_PHASE_SSAO_SNAPSHOT:
		case VK_GPU_PHASE_SSAO_DEPTH:
		case VK_GPU_PHASE_SSAO_COLOR:
		case VK_GPU_PHASE_SSAO_DRAW:
		case VK_GPU_PHASE_SURFACE_FILL:
		case VK_GPU_PHASE_SURFACE_DEPTH:
		case VK_GPU_PHASE_SURFACE_OCCLUSION:
		case VK_GPU_PHASE_SURFACE_REFLECTION:
		case VK_GPU_PHASE_MOTION:
		case VK_GPU_PHASE_DOF:
		case VK_GPU_PHASE_BLOOM:
		case VK_GPU_PHASE_SMAA_EDGE:
		case VK_GPU_PHASE_SMAA_WEIGHTS:
		case VK_GPU_PHASE_SMAA_BLEND:
			r = 0.65f; g = 0.35f; b = 0.80f;
			break;
		case VK_GPU_PHASE_FEEDBACK_DEPTH_RESOLVE:
		case VK_GPU_PHASE_FEEDBACK_DEPTH_COPY:
		case VK_GPU_PHASE_FEEDBACK_COLOR:
		case VK_GPU_PHASE_TARGET_RESOLVE:
			r = 0.20f; g = 0.75f; b = 0.75f;
			break;
		case VK_GPU_PHASE_RT_PREPARE:
		case VK_GPU_PHASE_RT_GBUFFER:
		case VK_GPU_PHASE_RT_RESTIR0:
		case VK_GPU_PHASE_RT_RESTIR1:
		case VK_GPU_PHASE_RT_PATHTRACE:
		case VK_GPU_PHASE_RT_AO_GI:
		case VK_GPU_PHASE_RT_REFL:
		case VK_GPU_PHASE_RT_IRRAD_RESOLVE:
		case VK_GPU_PHASE_RT_SVGF_TEMPORAL:
		case VK_GPU_PHASE_RT_SVGF_ATROUS:
		case VK_GPU_PHASE_RT_COMPOSITE_UPSCALE:
			r = 0.90f; g = 0.45f; b = 0.15f;
			break;
		case VK_GPU_PHASE_HDR_OUTPUT_REF:
		case VK_GPU_PHASE_HDR_OUTPUT:
			r = 0.90f; g = 0.50f; b = 0.25f;
			break;
		default:
			break;
	}
	return VK_Debug_BeginLabel( commandBuffer, vkGpuPhaseNames[ phase ], r, g, b, 1.0f );
}

bool VK_GpuPhaseCheckpoint_Set( VkCommandBuffer commandBuffer, vkGpuPhase_t phase, bool isEnd ) {
	if ( !vkCtx.diagnosticCheckpointsEnabled || commandBuffer == VK_NULL_HANDLE
			|| phase < 0 || phase >= VK_GPU_PHASE_COUNT ) {
		return false;
	}
	VK_Checkpoint_Set( commandBuffer, vkGpuPhaseNames[ phase ], isEnd, static_cast<int>( phase ), false );
	return true;
}

void VK_GpuFrameTiming_EndFrame( VkCommandBuffer commandBuffer, int frameSlot ) {
	if ( vkGpuTimingQueryPool == VK_NULL_HANDLE || commandBuffer == VK_NULL_HANDLE
			|| frameSlot < 0 || frameSlot >= VK_FRAMES_IN_FLIGHT ) {
		return;
	}
	vkGpuFrameTimingSlot_t &slot = vkGpuTimingSlots[ frameSlot ];
	if ( !slot.open ) {
		return;
	}
	vkCmdWriteTimestamp( commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
		vkGpuTimingQueryPool, static_cast<std::uint32_t>( frameSlot * VK_GPU_QUERIES_PER_FRAME + 1 ) );
	slot.open = false;
	slot.pending = true;
}

void VK_GpuFrameTiming_SubmitFailed( int frameSlot ) {
	if ( frameSlot < 0 || frameSlot >= VK_FRAMES_IN_FLIGHT ) {
		return;
	}
	vkGpuFrameTimingSlot_t &slot = vkGpuTimingSlots[ frameSlot ];
	if ( slot.open || slot.pending ) {
		R_RendererMetrics_RecordGpuFrameTimingDropped();
	}
	slot.open = false;
	slot.pending = false;
}

void VK_GpuFrameTiming_Shutdown( void ) {
	if ( vkGpuTimingQueryPool != VK_NULL_HANDLE && vkGpuTimingOwnerDevice != VK_NULL_HANDLE ) {
		// Shutdown/vid_restart already accepts device retirement. Keeping the wait
		// here prevents destroying a pool referenced by an in-flight command
		// buffer; normal frame sampling never calls a device/queue wait.
		vkDeviceWaitIdle( vkGpuTimingOwnerDevice );
		if ( vkGpuPipelineQueryPool != VK_NULL_HANDLE ) vkDestroyQueryPool( vkGpuTimingOwnerDevice, vkGpuPipelineQueryPool, NULL );
		if ( vkAsyncTimingQueryPool != VK_NULL_HANDLE ) vkDestroyQueryPool( vkGpuTimingOwnerDevice, vkAsyncTimingQueryPool, NULL );
		vkDestroyQueryPool( vkGpuTimingOwnerDevice, vkGpuTimingQueryPool, NULL );
	}
	vkGpuTimingQueryPool = VK_NULL_HANDLE;
	vkGpuPipelineQueryPool = VK_NULL_HANDLE;
	vkAsyncTimingQueryPool = VK_NULL_HANDLE;
	vkGpuTimingOwnerDevice = VK_NULL_HANDLE;
	memset( vkGpuTimingSlots, 0, sizeof( vkGpuTimingSlots ) );
	memset( vkAsyncTimingSlots, 0, sizeof( vkAsyncTimingSlots ) );
	vkGpuTimingEnableStateKnown = false;
	vkGpuTimingEnabledLastFrame = false;
	vkGpuPhaseActiveSlot = -1;
	vkGpuPhaseRequested = 0;
	vkGpuPipelineScopeRequested = 0;
	vkGpuPhaseSamples.clear();
}

bool VK_GpuFrameTiming_RunSelfTest( void ) {
	if ( !VK_GpuFrameTiming_Available() ) {
		common->Printf( "RendererGpuTimer self-test skipped: Vulkan timestamps are unavailable\n" );
		return true;
	}
	VkQueryPoolCreateInfo createInfo;
	memset( &createInfo, 0, sizeof( createInfo ) );
	createInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
	createInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
	createInfo.queryCount = 2;
	VkQueryPool testPool = VK_NULL_HANDLE;
	if ( vkCreateQueryPool( vkCtx.device, &createInfo, NULL, &testPool ) != VK_SUCCESS ) {
		common->Printf( "RendererGpuTimer self-test failed: Vulkan query-pool creation failed\n" );
		return false;
	}
	vkDestroyQueryPool( vkCtx.device, testPool, NULL );
	common->Printf( "RendererGpuTimer self-test passed (Vulkan timestampPeriod=%.6fns validBits=%u waits=0)\n",
		vkCtx.deviceProperties.limits.timestampPeriod, vkCtx.graphicsTimestampValidBits );
	return true;
}

#endif /* OPENQ4_RENDERER_VK_MODULE */
