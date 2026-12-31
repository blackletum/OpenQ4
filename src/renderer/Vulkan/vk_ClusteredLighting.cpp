// Copyright (C) 2026 DarkMatter Productions
//

#ifdef OPENQ4_RENDERER_VK_MODULE

#include "../../idlib/precompiled.h"
#pragma hdrstop

#include "../tr_local.h"
#include "../CelShading.h"
#include "../MaterialLightingHelpers.h"
#include "../ShadowMapProjected.h"

#undef snprintf
#undef vsnprintf
#ifndef INT_MAX
#define INT_MAX		2147483647
#endif
#ifndef INT_MIN
#define INT_MIN		( -2147483647 - 1 )
#endif
#ifndef UINT_MAX
#define UINT_MAX	0xffffffffu
#endif
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "volk.h"
#include "vk_mem_alloc.h"

#include "VulkanDevice.h"
#include "vk_Image.h"
#include "vk_ExecutorHooks.h"
#include "vk_ShadowMap.h"
#include "vk_HDRScene.h"
#include "vk_GpuDriven.h"
#include "vk_RayTracing.h"
#include "VulkanGpuFrameTiming.h"
#include "vk_ClusteredLighting.h"
#include "VulkanClusteredCost.h"
#include "shaders/clustered_shaders_spv.h"

extern idCVar r_vkShadowFallbackTest;
extern idCVar r_vkPBRSpecularAA;

idCVar r_vkClusteredForwardPlus( "r_vkClusteredForwardPlus", "0",
		CVAR_RENDERER | CVAR_INTEGER | CVAR_ARCHIVE,
		"native Vulkan Clustered Forward+ lighting, which draws a surface once for all its lights instead of once per light: "
		"0 = off, 1 = automatic, in the views where it is expected to be faster, 2 = in every view", 0, 2, idCmdSystem::ArgCompletion_Integer<0,2> );
static idCVar r_vkClusteredAsyncCompute( "r_vkClusteredAsyncCompute", "1",
		CVAR_RENDERER | CVAR_BOOL,
		"execute Vulkan Clustered Forward+ light binning on the VK-09 dedicated async compute queue when available" );
static idCVar r_vkClusteredDebug( "r_vkClusteredDebug", "0",
		CVAR_RENDERER | CVAR_INTEGER,
		"Vulkan Clustered Forward+ visualization: 0 = off, 1 = per-pixel active cluster light count heatmap", 0, 1 );
static idCVar r_vkClusteredSubgroup( "r_vkClusteredSubgroup", "-1",
		CVAR_RENDERER | CVAR_INTEGER,
		"let neighbouring pixels walk the lights of clustered lighting together: 0 = no, 1 = yes, -1 = not on NVIDIA, where it is slower", -1, 1 );
static idCVar r_vkClusteredTuning( "r_vkClusteredTuning", "127",
		CVAR_RENDERER | CVAR_INTEGER,
		"parts of the clustered lighting pass, added up: 1 = draw only where a surface's lights reach, "
		"2 = discard unlit pixels, 4 = shadow filters per draw, 8 = one light's own triangles for a surface with one light, 16 = point shadow kernels of their own for 5 and 13 taps, "
		"32 = round every light like the classic pass, whose draws go into 8 bits one by one, and skip those too faint to count, "
		"64 = depth slices only as far as the surfaces of the view", 0, 127 );

static idCVar r_vkClusteredMinOverlap( "r_vkClusteredMinOverlap", "1",
		CVAR_RENDERER | CVAR_FLOAT,
		"how often a surface has to be lit on average before clustered lighting draws it once for all its lights; "
		"surfaces at or below this keep one draw per light (0 = draw every surface once)", 0.0f, 16.0f );

enum {
	VK_CLUSTERED_TUNE_LINK_BOUNDS		= 1,
	VK_CLUSTERED_TUNE_DISCARD_UNLIT		= 2,
	VK_CLUSTERED_TUNE_DRAW_FILTERS		= 4,
	VK_CLUSTERED_TUNE_SOLE_LINK_GEO		= 8,
	VK_CLUSTERED_TUNE_POINT_KERNELS		= 16,
	VK_CLUSTERED_TUNE_PASS_ROUNDING		= 32,
	VK_CLUSTERED_TUNE_DEPTH_SPAN		= 64
};

static bool VK_Clustered_Tuned( int part ) {
	return ( r_vkClusteredTuning.GetInteger() & part ) != 0;
}

/*
===============================================================================

	Module state

===============================================================================
*/

struct vkClusteredBuffer_t {
	VkBuffer		buffer;
	VmaAllocation	allocation;
	void *			mapped;
	VkDeviceSize	size;
};

struct vkClusteredStats_t {
	uint64_t	viewsClustered;
	uint64_t	viewsFallback;
	uint64_t	asyncBinDispatches;
	uint64_t	inlineBinDispatches;
	uint64_t	clusteredLightsTotal;
	uint64_t	fallbackLightsTotal;
	uint64_t	clusteredDrawsTotal;
	uint64_t	multipassLinksReplaced;
	uint64_t	residualSurfacesTotal;
	uint64_t	parallelPasses;
	uint64_t	surfacesByLinks[ 4 ];		// lit surfaces with 1, 2, 3 to 4 and more lights
	uint64_t	surfacesToClassic;			// of those, left to the classic pass by r_vkClusteredMinOverlap
	uint32_t	peakLightsPerView;
	uint32_t	peakDrawsPerView;
	uint32_t	peakCookiesPerView;
	uint32_t	peakProjMapsPerView;
	uint32_t	peakPointCubesPerView;

	void Reset( void ) {
		memset( this, 0, sizeof( *this ) );
	}
};

static const uint32_t VK_CLUSTERED_INDIRECT_MAX_TEXTURES = 512u;

struct vkClusteredIndirectMetaGpu_t {
	float		mvp[ 16 ];
	uint32_t	texIndices[ 4 ];
	float		scissorRect[ 4 ];	// Vulkan framebuffer pixel scissor [x0, y0, x1, y1)
};
static_assert( sizeof( vkClusteredIndirectMetaGpu_t ) == 96, "vkClusteredIndirectMetaGpu_t must be 96 bytes" );

struct vkClusteredState_t {
	bool					initialized;
	bool					initFailed;
	bool					indirectInitialized;
	bool					indirectInitFailed;
	VkShaderModule			binCompModule;
	VkShaderModule			vertModule;
	VkShaderModule			classicFragModule;
	VkShaderModule			classicHdrFragModule;
	VkShaderModule			pbrFragModule;
	VkShaderModule			pbrHdrFragModule;

	VkDescriptorSetLayout	computeSetLayout;
	VkPipelineLayout		computePipelineLayout;
	VkPipeline				computePipeline;

	VkDescriptorSetLayout	viewDataSetLayout;
	VkDescriptorSetLayout	bindlessSetLayout;
	VkPipelineLayout		graphicsPipelineLayout;

	VkDescriptorSetLayout	indirectSetLayout;
	VkDescriptorSetLayout	emptySetLayout;
	VkPipelineLayout		indirectGraphicsPipelineLayout;
	VkDescriptorPool		indirectPool;

	VkDescriptorPool		fixedPool;
	VkDescriptorPool		bindlessPool;

	VkDeviceSize			binInputSliceStride;
	VkDeviceSize			clusterBitsSliceStride;
	VkDeviceSize			viewUboSliceStride;
	VkDeviceSize			lightsSliceStride;
	VkDeviceSize			shadowsSliceStride;

	vkClusteredBuffer_t		binInputBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkClusteredBuffer_t		clusterBitsBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkClusteredBuffer_t		viewUboBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkClusteredBuffer_t		lightsBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkClusteredBuffer_t		shadowsBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkClusteredBuffer_t		drawsBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkClusteredBuffer_t		indirectMetaBuffers[ VK_FRAMES_IN_FLIGHT ];

	VkDescriptorSet			computeSets[ VK_FRAMES_IN_FLIGHT ][ VK_CLUSTERED_MAX_VIEWS_PER_FRAME ];
	VkDescriptorSet			viewDataSets[ VK_FRAMES_IN_FLIGHT ][ VK_CLUSTERED_MAX_VIEWS_PER_FRAME ];
	VkDescriptorSet			bindlessSets[ VK_FRAMES_IN_FLIGHT ][ VK_CLUSTERED_MAX_VIEWS_PER_FRAME ];
	VkDescriptorSet			indirectSets[ VK_FRAMES_IN_FLIGHT ][ VK_CLUSTERED_MAX_VIEWS_PER_FRAME ];

	uint32_t				viewsUsedInSlot[ VK_FRAMES_IN_FLIGHT ];
	uint32_t				drawsUsedInSlot[ VK_FRAMES_IN_FLIGHT ];
	bool					loggedFirstClusteredPass;
};

static vkClusteredState_t vkClustered;

// r_vkClusteredForwardPlus 1. A frame gets one answer, because the passes that
// ask for it skip work the other kind of lighting needs.
struct vkClusteredAutomatic_t {
	bool					decided;		// this frame has its answer
	bool					wanted;			// it would pay
	bool					running;		// and nothing has to be built first
	bool					pipelinesReady;	// the general pipelines exist, so no draw waits for a compile
	float					saving;			// the frame's estimate, in the cost model's pixels
	float					cost;
	vkClusteredSurfaceCost_t	total;		// what it was made from
	vkClusteredGovernor_t	governor;
};
static vkClusteredAutomatic_t vkClusteredAutomatic;
static vkClusteredStats_t vkClusteredStats;
static std::mutex vkClusteredStatsMutex;

// Forward-declare shadow debug mode helper (vk_ShadowMap.cpp / tr_local.h).
static float VK_Clustered_ShadowDebugModeValue( void ) {
	const int mode = r_shadowMapDebugMode.GetInteger();
	return ( mode > 0 ) ? static_cast<float>( mode ) : 0.0f;
}

// The GPU phases time the main view only, as worldLights does, and the
// automatic mode decides for it only.
static bool VK_Clustered_MainView( const viewDef_t *viewDef ) {
	return !viewDef->isSubview && viewDef->superView == NULL
			&& ( viewDef->renderFlags & RF_PORTAL_SKY ) == 0;
}

static VkDeviceSize VK_Clustered_AlignUp( VkDeviceSize value, VkDeviceSize alignment ) {
	if ( alignment <= 1u ) {
		return value;
	}
	return ( value + alignment - 1u ) & ~( alignment - 1u );
}

static void VK_Clustered_DestroyBuffer( vkClusteredBuffer_t &buf ) {
	if ( buf.buffer != VK_NULL_HANDLE && vkCtx.allocator != NULL ) {
		vmaDestroyBuffer( vkCtx.allocator, buf.buffer, buf.allocation );
	}
	memset( &buf, 0, sizeof( buf ) );
}

static bool VK_Clustered_CreateBuffer( vkClusteredBuffer_t &out, VkDeviceSize bytes,
		VkBufferUsageFlags usage, bool hostVisible, bool shareAsyncCompute, const char *name ) {
	memset( &out, 0, sizeof( out ) );
	VkBufferCreateInfo bci;
	memset( &bci, 0, sizeof( bci ) );
	bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bci.size = bytes;
	bci.usage = usage;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	uint32_t queueFamilies[ 2 ] = { 0u, 0u };
	if ( shareAsyncCompute ) {
		VK_Device_ApplyAsyncComputeBufferSharing( bci, queueFamilies );
	}

	VmaAllocationCreateInfo aci;
	memset( &aci, 0, sizeof( aci ) );
	if ( hostVisible ) {
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT
				| VMA_ALLOCATION_CREATE_MAPPED_BIT;
	} else {
		aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	}

	VmaAllocationInfo allocInfo;
	memset( &allocInfo, 0, sizeof( allocInfo ) );
	if ( vmaCreateBuffer( vkCtx.allocator, &bci, &aci, &out.buffer, &out.allocation, &allocInfo ) != VK_SUCCESS ) {
		return false;
	}
	out.mapped = hostVisible ? allocInfo.pMappedData : NULL;
	out.size = bytes;
	if ( hostVisible && out.mapped == NULL ) {
		VK_Clustered_DestroyBuffer( out );
		return false;
	}
	VK_Debug_SetObjectName( VK_OBJECT_TYPE_BUFFER, (uint64_t)out.buffer, name );
	return true;
}

static VkShaderModule VK_Clustered_CreateShaderModule( const unsigned char *code, unsigned int size, const char *name ) {
	VkShaderModuleCreateInfo ci;
	memset( &ci, 0, sizeof( ci ) );
	ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	ci.codeSize = size;
	ci.pCode = reinterpret_cast<const uint32_t *>( code );
	VkShaderModule mod = VK_NULL_HANDLE;
	if ( vkCreateShaderModule( vkCtx.device, &ci, NULL, &mod ) != VK_SUCCESS ) {
		return VK_NULL_HANDLE;
	}
	VK_Debug_SetObjectName( VK_OBJECT_TYPE_SHADER_MODULE, (uint64_t)mod, name );
	return mod;
}

bool VK_Clustered_Available( void ) {
	return vkCtx.initialized
			&& vkCtx.device != VK_NULL_HANDLE
			&& vkCtx.descriptorIndexingEnabled
			&& vkCtx.maxBindlessSampledImages >= VK_CLUSTERED_MIN_BINDLESS_BUDGET
			// Its fragment shaders declare GroupNonUniformArithmetic, also where the loop does not use it.
			&& vkCtx.fragmentSubgroupArithmeticSupported
			&& vkCtx.deviceProperties.limits.maxUniformBufferRange >= VK_CLUSTERED_MAX_LIGHTS * sizeof( vkClusteredLightGpu_t )
			&& vkCtx.deviceProperties.limits.maxUniformBufferRange >= VK_CLUSTERED_MAX_SHADOWS * sizeof( vkClusteredShadowGpu_t )
			&& !vkClustered.initFailed;
}

static bool VK_Clustered_AutomaticWants( const viewDef_t *viewDef );

bool VK_Clustered_ViewRequested( const viewDef_t *viewDef ) {
	const int mode = r_vkClusteredForwardPlus.GetInteger();
	if ( mode <= 0 || viewDef == NULL || viewDef->viewLights == NULL ) {
		return false;
	}
	if ( !VK_Clustered_Available() ) {
		static bool reported = false;
		if ( vkCtx.initialized && !vkCtx.fragmentSubgroupArithmeticSupported && !reported ) {
			reported = true;
			common->Printf( "Vulkan: Clustered Forward+ needs subgroup arithmetic in fragment shaders, which this device does not offer; lights are drawn one by one\n" );
		}
		return false;
	}
	if ( r_skipInteractions.GetBool() || r_showOverDraw.GetBool()
			|| r_vkShadowFallbackTest.GetBool()
			|| VK_Clustered_ShadowDebugModeValue() >= 0.5f ) {
		return false;
	}
	return mode >= 2 || VK_Clustered_AutomaticWants( viewDef );
}

static bool VK_Clustered_EnsureInit( void ) {
	if ( vkClustered.initialized ) {
		return true;
	}
	if ( vkClustered.initFailed || !VK_Clustered_Available() ) {
		return false;
	}
	VkDescriptorSetLayout singleImageLayout = VK_Exec_SingleImageSetLayout();
	if ( singleImageLayout == VK_NULL_HANDLE ) {
		return false;
	}

	auto failInit = [&]( const char *reason ) -> bool {
		common->Warning( "Vulkan: Clustered Forward+ initialization failed (%s); falling back to multipass", reason );
		VK_Clustered_Shutdown();
		vkClustered.initFailed = true;
		return false;
	};

	vkClustered.binCompModule = VK_Clustered_CreateShaderModule(
			vk_clustered_light_bin_comp_spv, vk_clustered_light_bin_comp_spv_size, "clustered_light_bin.comp" );
	vkClustered.vertModule = VK_Clustered_CreateShaderModule(
			vk_clustered_interaction_vert_spv, vk_clustered_interaction_vert_spv_size, "clustered_interaction.vert" );
	vkClustered.classicFragModule = VK_Clustered_CreateShaderModule(
			vk_clustered_interaction_classic_frag_spv, vk_clustered_interaction_classic_frag_spv_size, "clustered_interaction_classic.frag" );
	vkClustered.classicHdrFragModule = VK_Clustered_CreateShaderModule(
			vk_clustered_interaction_classic_hdr_frag_spv, vk_clustered_interaction_classic_hdr_frag_spv_size, "clustered_interaction_classic_hdr.frag" );
	vkClustered.pbrFragModule = VK_Clustered_CreateShaderModule(
			vk_clustered_interaction_pbr_frag_spv, vk_clustered_interaction_pbr_frag_spv_size, "clustered_interaction_pbr.frag" );
	vkClustered.pbrHdrFragModule = VK_Clustered_CreateShaderModule(
			vk_clustered_interaction_pbr_hdr_frag_spv, vk_clustered_interaction_pbr_hdr_frag_spv_size, "clustered_interaction_pbr_hdr.frag" );
	if ( vkClustered.binCompModule == VK_NULL_HANDLE
			|| vkClustered.vertModule == VK_NULL_HANDLE
			|| vkClustered.classicFragModule == VK_NULL_HANDLE
			|| vkClustered.classicHdrFragModule == VK_NULL_HANDLE
			|| vkClustered.pbrFragModule == VK_NULL_HANDLE
			|| vkClustered.pbrHdrFragModule == VK_NULL_HANDLE ) {
		return failInit( "shader module creation" );
	}

	// Compute Set 0 layout: binding 0 = binInput SSBO, binding 1 = clusterBits SSBO.
	{
		VkDescriptorSetLayoutBinding bindings[ 2 ];
		memset( bindings, 0, sizeof( bindings ) );
		bindings[ 0 ].binding = 0u;
		bindings[ 0 ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[ 0 ].descriptorCount = 1u;
		bindings[ 0 ].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		bindings[ 1 ].binding = 1u;
		bindings[ 1 ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[ 1 ].descriptorCount = 1u;
		bindings[ 1 ].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

		VkDescriptorSetLayoutCreateInfo dslci;
		memset( &dslci, 0, sizeof( dslci ) );
		dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dslci.bindingCount = 2u;
		dslci.pBindings = bindings;
		if ( vkCreateDescriptorSetLayout( vkCtx.device, &dslci, NULL, &vkClustered.computeSetLayout ) != VK_SUCCESS ) {
			return failInit( "compute descriptor set layout" );
		}

		VkPipelineLayoutCreateInfo plci;
		memset( &plci, 0, sizeof( plci ) );
		plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		plci.setLayoutCount = 1u;
		plci.pSetLayouts = &vkClustered.computeSetLayout;
		if ( vkCreatePipelineLayout( vkCtx.device, &plci, NULL, &vkClustered.computePipelineLayout ) != VK_SUCCESS ) {
			return failInit( "compute pipeline layout" );
		}

		VkComputePipelineCreateInfo cpci;
		memset( &cpci, 0, sizeof( cpci ) );
		cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		cpci.flags = VK_PipelineExec_CreateFlags();
		cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		cpci.stage.module = vkClustered.binCompModule;
		cpci.stage.pName = "main";
		cpci.layout = vkClustered.computePipelineLayout;
		const auto t0 = std::chrono::steady_clock::now();
		const VkResult pipeRes = vkCreateComputePipelines( vkCtx.device,
				VK_PipelineExec_ShouldBypassCache() ? VK_NULL_HANDLE : vkCtx.pipelineCache,
				1u, &cpci, NULL, &vkClustered.computePipeline );
		const uint64 dt = static_cast<uint64>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - t0 ).count() );
		if ( pipeRes != VK_SUCCESS ) {
			return failInit( "compute pipeline" );
		}
		VK_Device_RecordPipelineCreation( dt );
		VK_PipelineExec_Capture( vkClustered.computePipeline, "clustered_light_bin", true, dt, cpci.flags );
		VK_Debug_SetObjectName( VK_OBJECT_TYPE_PIPELINE, (uint64_t)vkClustered.computePipeline, "ClusteredLightBin" );
	}

	// Graphics Set 4 layout: per-view UBO + light and shadow UBOs + 2 SSBOs + 6 fixed auxiliary samplers.
	{
		VkDescriptorSetLayoutBinding bindings[ 11 ];
		memset( bindings, 0, sizeof( bindings ) );
		bindings[ 0 ].binding = 0u;
		bindings[ 0 ].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		bindings[ 0 ].descriptorCount = 1u;
		bindings[ 0 ].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		bindings[ 1 ].binding = 1u;
		bindings[ 1 ].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		bindings[ 1 ].descriptorCount = 1u;
		bindings[ 1 ].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		bindings[ 2 ].binding = 2u;
		bindings[ 2 ].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		bindings[ 2 ].descriptorCount = 1u;
		bindings[ 2 ].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		bindings[ 3 ].binding = 3u;
		bindings[ 3 ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[ 3 ].descriptorCount = 1u;
		bindings[ 3 ].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		bindings[ 4 ].binding = 4u;
		bindings[ 4 ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[ 4 ].descriptorCount = 1u;
		bindings[ 4 ].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		for ( uint32_t b = 5u; b <= 10u; ++b ) {
			bindings[ b ].binding = b;
			bindings[ b ].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			bindings[ b ].descriptorCount = 1u;
			bindings[ b ].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		}

		VkDescriptorSetLayoutCreateInfo dslci;
		memset( &dslci, 0, sizeof( dslci ) );
		dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dslci.bindingCount = 11u;
		dslci.pBindings = bindings;
		if ( vkCreateDescriptorSetLayout( vkCtx.device, &dslci, NULL, &vkClustered.viewDataSetLayout ) != VK_SUCCESS ) {
			return failInit( "viewData descriptor set layout" );
		}
	}

	// Graphics Set 5 layout: UPDATE_AFTER_BIND + PARTIALLY_BOUND descriptor-indexed arrays.
	{
		VkDescriptorSetLayoutBinding bindings[ 5 ];
		memset( bindings, 0, sizeof( bindings ) );
		const uint32_t counts[ 5 ] = {
			VK_CLUSTERED_MAX_COOKIES,
			VK_CLUSTERED_MAX_PROJ_MAPS,
			VK_CLUSTERED_MAX_PROJ_MAPS,
			VK_CLUSTERED_MAX_POINT_CUBES,
			VK_CLUSTERED_MAX_POINT_CUBES
		};
		VkDescriptorBindingFlags bindingFlags[ 5 ];
		for ( uint32_t i = 0u; i < 5u; ++i ) {
			bindings[ i ].binding = i;
			bindings[ i ].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			bindings[ i ].descriptorCount = counts[ i ];
			bindings[ i ].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
			bindingFlags[ i ] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
					| VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
		}

		VkDescriptorSetLayoutBindingFlagsCreateInfo bfci;
		memset( &bfci, 0, sizeof( bfci ) );
		bfci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
		bfci.bindingCount = 5u;
		bfci.pBindingFlags = bindingFlags;

		VkDescriptorSetLayoutCreateInfo dslci;
		memset( &dslci, 0, sizeof( dslci ) );
		dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dslci.pNext = &bfci;
		dslci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
		dslci.bindingCount = 5u;
		dslci.pBindings = bindings;
		if ( vkCreateDescriptorSetLayout( vkCtx.device, &dslci, NULL, &vkClustered.bindlessSetLayout ) != VK_SUCCESS ) {
			return failInit( "bindless descriptor set layout" );
		}
	}

	// Graphics pipeline layout: sets 0..3 = singleImageLayout, set 4 = viewData, set 5 = bindless; 80B push constants.
	{
		VkDescriptorSetLayout setLayouts[ 6 ] = {
			singleImageLayout,
			singleImageLayout,
			singleImageLayout,
			singleImageLayout,
			vkClustered.viewDataSetLayout,
			vkClustered.bindlessSetLayout
		};
		VkPushConstantRange pcr;
		pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		pcr.offset = 0u;
		pcr.size = sizeof( vkClusteredPush_t );

		VkPipelineLayoutCreateInfo plci;
		memset( &plci, 0, sizeof( plci ) );
		plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		plci.setLayoutCount = 6u;
		plci.pSetLayouts = setLayouts;
		plci.pushConstantRangeCount = 1u;
		plci.pPushConstantRanges = &pcr;
		if ( vkCreatePipelineLayout( vkCtx.device, &plci, NULL, &vkClustered.graphicsPipelineLayout ) != VK_SUCCESS ) {
			return failInit( "graphics pipeline layout" );
		}
	}

	// Compute slice strides respecting physical device alignment limits.
	const VkDeviceSize uboAlign = Max( (VkDeviceSize)256u,
			vkCtx.deviceProperties.limits.minUniformBufferOffsetAlignment );
	const VkDeviceSize ssboAlign = Max( (VkDeviceSize)256u,
			vkCtx.deviceProperties.limits.minStorageBufferOffsetAlignment );
	const VkDeviceSize binRawBytes = sizeof( vkClusteredBinParams_t )
			+ VK_CLUSTERED_MAX_LIGHTS * sizeof( vkClusteredBinLight_t );
	const VkDeviceSize bitsRawBytes = VK_CLUSTERED_NUM_CLUSTERS
			* VK_CLUSTERED_MASK_WORDS * sizeof( uint32_t );
	vkClustered.binInputSliceStride = VK_Clustered_AlignUp( binRawBytes, ssboAlign );
	vkClustered.clusterBitsSliceStride = VK_Clustered_AlignUp( bitsRawBytes, ssboAlign );
	vkClustered.viewUboSliceStride = VK_Clustered_AlignUp( sizeof( vkClusteredViewParams_t ), uboAlign );
	vkClustered.lightsSliceStride = VK_Clustered_AlignUp(
			VK_CLUSTERED_MAX_LIGHTS * sizeof( vkClusteredLightGpu_t ), uboAlign );
	vkClustered.shadowsSliceStride = VK_Clustered_AlignUp(
			VK_CLUSTERED_MAX_SHADOWS * sizeof( vkClusteredShadowGpu_t ), uboAlign );

	for ( int s = 0; s < VK_FRAMES_IN_FLIGHT; ++s ) {
		if ( !VK_Clustered_CreateBuffer( vkClustered.binInputBuffers[ s ],
				vkClustered.binInputSliceStride * VK_CLUSTERED_MAX_VIEWS_PER_FRAME,
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, true, "ClusteredBinInput" ) ) {
			return failInit( "binInput buffer" );
		}
		if ( !VK_Clustered_CreateBuffer( vkClustered.clusterBitsBuffers[ s ],
				vkClustered.clusterBitsSliceStride * VK_CLUSTERED_MAX_VIEWS_PER_FRAME,
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, true, "ClusteredBits" ) ) {
			return failInit( "clusterBits buffer" );
		}
		if ( !VK_Clustered_CreateBuffer( vkClustered.viewUboBuffers[ s ],
				vkClustered.viewUboSliceStride * VK_CLUSTERED_MAX_VIEWS_PER_FRAME,
				VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, false, "ClusteredViewUBO" ) ) {
			return failInit( "viewUbo buffer" );
		}
		if ( !VK_Clustered_CreateBuffer( vkClustered.lightsBuffers[ s ],
				vkClustered.lightsSliceStride * VK_CLUSTERED_MAX_VIEWS_PER_FRAME,
				VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, false, "ClusteredLights" ) ) {
			return failInit( "lights buffer" );
		}
		if ( !VK_Clustered_CreateBuffer( vkClustered.shadowsBuffers[ s ],
				vkClustered.shadowsSliceStride * VK_CLUSTERED_MAX_VIEWS_PER_FRAME,
				VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, false, "ClusteredShadows" ) ) {
			return failInit( "shadows buffer" );
		}
		if ( !VK_Clustered_CreateBuffer( vkClustered.drawsBuffers[ s ],
				VK_CLUSTERED_MAX_DRAWS_PER_SLOT * sizeof( vkClusteredDrawGpu_t ),
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, "ClusteredDraws" ) ) {
			return failInit( "draws buffer" );
		}
	}

	const uint32_t totalSlices = static_cast<uint32_t>( VK_FRAMES_IN_FLIGHT ) * VK_CLUSTERED_MAX_VIEWS_PER_FRAME;
	{
		VkDescriptorPoolSize poolSizes[ 3 ];
		poolSizes[ 0 ].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		poolSizes[ 0 ].descriptorCount = totalSlices * 3u; // the view, its lights and their shadows
		poolSizes[ 1 ].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		poolSizes[ 1 ].descriptorCount = totalSlices * 4u; // 2 compute + 2 graphics
		poolSizes[ 2 ].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		poolSizes[ 2 ].descriptorCount = totalSlices * 6u;

		VkDescriptorPoolCreateInfo dpci;
		memset( &dpci, 0, sizeof( dpci ) );
		dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		dpci.maxSets = totalSlices * 2u;
		dpci.poolSizeCount = 3u;
		dpci.pPoolSizes = poolSizes;
		if ( vkCreateDescriptorPool( vkCtx.device, &dpci, NULL, &vkClustered.fixedPool ) != VK_SUCCESS ) {
			return failInit( "fixed descriptor pool" );
		}
	}
	{
		VkDescriptorPoolSize poolSize;
		poolSize.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		poolSize.descriptorCount = totalSlices * VK_CLUSTERED_MIN_BINDLESS_BUDGET;

		VkDescriptorPoolCreateInfo dpci;
		memset( &dpci, 0, sizeof( dpci ) );
		dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
		dpci.maxSets = totalSlices;
		dpci.poolSizeCount = 1u;
		dpci.pPoolSizes = &poolSize;
		if ( vkCreateDescriptorPool( vkCtx.device, &dpci, NULL, &vkClustered.bindlessPool ) != VK_SUCCESS ) {
			return failInit( "bindless descriptor pool" );
		}
	}

	// Allocate and statically wire all buffer bindings for every (slot, viewSlice).
	for ( int s = 0; s < VK_FRAMES_IN_FLIGHT; ++s ) {
		for ( uint32_t v = 0u; v < VK_CLUSTERED_MAX_VIEWS_PER_FRAME; ++v ) {
			VkDescriptorSetAllocateInfo dsai;
			memset( &dsai, 0, sizeof( dsai ) );
			dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			dsai.descriptorSetCount = 1u;

			dsai.descriptorPool = vkClustered.fixedPool;
			dsai.pSetLayouts = &vkClustered.computeSetLayout;
			if ( vkAllocateDescriptorSets( vkCtx.device, &dsai, &vkClustered.computeSets[ s ][ v ] ) != VK_SUCCESS ) {
				return failInit( "compute descriptor set alloc" );
			}

			dsai.pSetLayouts = &vkClustered.viewDataSetLayout;
			if ( vkAllocateDescriptorSets( vkCtx.device, &dsai, &vkClustered.viewDataSets[ s ][ v ] ) != VK_SUCCESS ) {
				return failInit( "viewData descriptor set alloc" );
			}

			dsai.descriptorPool = vkClustered.bindlessPool;
			dsai.pSetLayouts = &vkClustered.bindlessSetLayout;
			if ( vkAllocateDescriptorSets( vkCtx.device, &dsai, &vkClustered.bindlessSets[ s ][ v ] ) != VK_SUCCESS ) {
				return failInit( "bindless descriptor set alloc" );
			}

			VkDescriptorBufferInfo compBinInfo = {
				vkClustered.binInputBuffers[ s ].buffer,
				v * vkClustered.binInputSliceStride,
				vkClustered.binInputSliceStride
			};
			VkDescriptorBufferInfo compBitsInfo = {
				vkClustered.clusterBitsBuffers[ s ].buffer,
				v * vkClustered.clusterBitsSliceStride,
				vkClustered.clusterBitsSliceStride
			};
			VkDescriptorBufferInfo viewUboInfo = {
				vkClustered.viewUboBuffers[ s ].buffer,
				v * vkClustered.viewUboSliceStride,
				sizeof( vkClusteredViewParams_t )
			};
			VkDescriptorBufferInfo lightsInfo = {
				vkClustered.lightsBuffers[ s ].buffer,
				v * vkClustered.lightsSliceStride,
				VK_CLUSTERED_MAX_LIGHTS * sizeof( vkClusteredLightGpu_t )
			};
			VkDescriptorBufferInfo shadowsInfo = {
				vkClustered.shadowsBuffers[ s ].buffer,
				v * vkClustered.shadowsSliceStride,
				VK_CLUSTERED_MAX_SHADOWS * sizeof( vkClusteredShadowGpu_t )
			};
			VkDescriptorBufferInfo drawsInfo = {
				vkClustered.drawsBuffers[ s ].buffer,
				0u,
				vkClustered.drawsBuffers[ s ].size
			};

			VkWriteDescriptorSet writes[ 7 ];
			memset( writes, 0, sizeof( writes ) );
			writes[ 0 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[ 0 ].dstSet = vkClustered.computeSets[ s ][ v ];
			writes[ 0 ].dstBinding = 0u;
			writes[ 0 ].descriptorCount = 1u;
			writes[ 0 ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			writes[ 0 ].pBufferInfo = &compBinInfo;

			writes[ 1 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[ 1 ].dstSet = vkClustered.computeSets[ s ][ v ];
			writes[ 1 ].dstBinding = 1u;
			writes[ 1 ].descriptorCount = 1u;
			writes[ 1 ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			writes[ 1 ].pBufferInfo = &compBitsInfo;

			writes[ 2 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[ 2 ].dstSet = vkClustered.viewDataSets[ s ][ v ];
			writes[ 2 ].dstBinding = 0u;
			writes[ 2 ].descriptorCount = 1u;
			writes[ 2 ].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			writes[ 2 ].pBufferInfo = &viewUboInfo;

			writes[ 3 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[ 3 ].dstSet = vkClustered.viewDataSets[ s ][ v ];
			writes[ 3 ].dstBinding = 1u;
			writes[ 3 ].descriptorCount = 1u;
			writes[ 3 ].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			writes[ 3 ].pBufferInfo = &lightsInfo;

			writes[ 4 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[ 4 ].dstSet = vkClustered.viewDataSets[ s ][ v ];
			writes[ 4 ].dstBinding = 2u;
			writes[ 4 ].descriptorCount = 1u;
			writes[ 4 ].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			writes[ 4 ].pBufferInfo = &shadowsInfo;

			writes[ 5 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[ 5 ].dstSet = vkClustered.viewDataSets[ s ][ v ];
			writes[ 5 ].dstBinding = 3u;
			writes[ 5 ].descriptorCount = 1u;
			writes[ 5 ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			writes[ 5 ].pBufferInfo = &compBitsInfo;

			writes[ 6 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[ 6 ].dstSet = vkClustered.viewDataSets[ s ][ v ];
			writes[ 6 ].dstBinding = 4u;
			writes[ 6 ].descriptorCount = 1u;
			writes[ 6 ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			writes[ 6 ].pBufferInfo = &drawsInfo;

			vkUpdateDescriptorSets( vkCtx.device, 7u, writes, 0u, NULL );
		}
	}

	vkClustered.initialized = true;
	common->Printf( "Vulkan: Clustered Forward+ ready (%ux%ux%u clusters, asyncCompute=%d, bindless=%u)\n",
			VK_CLUSTERED_TILES_X, VK_CLUSTERED_TILES_Y, VK_CLUSTERED_SLICES_Z,
			vkCtx.dedicatedComputeQueueActive ? 1 : 0,
			vkCtx.maxBindlessSampledImages );
	return true;
}

static bool VK_Clustered_EnsureIndirectInit( void ) {
	if ( vkClustered.indirectInitialized ) {
		return true;
	}
	if ( vkClustered.indirectInitFailed || !vkClustered.initialized || vkCtx.device == VK_NULL_HANDLE ) {
		return false;
	}
	if ( vkCtx.maxBindlessSampledImages < 1024u ) {
		vkClustered.indirectInitFailed = true;
		return false;
	}
	if ( VK_GpuDriven_GetClusteredIndirectVert() == VK_NULL_HANDLE
			|| VK_GpuDriven_GetClusteredClassicIndirectFrag( false ) == VK_NULL_HANDLE
			|| VK_GpuDriven_GetClusteredClassicIndirectFrag( true ) == VK_NULL_HANDLE
			|| VK_GpuDriven_GetClusteredPBRIndirectFrag( false ) == VK_NULL_HANDLE
			|| VK_GpuDriven_GetClusteredPBRIndirectFrag( true ) == VK_NULL_HANDLE ) {
		vkClustered.indirectInitFailed = true;
		return false;
	}

	auto failIndirect = []( const char *reason ) -> bool {
		common->Warning( "Vulkan: Clustered Forward+ GPU-driven indirect init failed (%s); falling back to direct clustered draws", reason );
		if ( vkCtx.device != VK_NULL_HANDLE ) {
			if ( vkClustered.indirectGraphicsPipelineLayout != VK_NULL_HANDLE ) {
				vkDestroyPipelineLayout( vkCtx.device, vkClustered.indirectGraphicsPipelineLayout, NULL );
				vkClustered.indirectGraphicsPipelineLayout = VK_NULL_HANDLE;
			}
			if ( vkClustered.indirectPool != VK_NULL_HANDLE ) {
				vkDestroyDescriptorPool( vkCtx.device, vkClustered.indirectPool, NULL );
				vkClustered.indirectPool = VK_NULL_HANDLE;
			}
			if ( vkClustered.indirectSetLayout != VK_NULL_HANDLE ) {
				vkDestroyDescriptorSetLayout( vkCtx.device, vkClustered.indirectSetLayout, NULL );
				vkClustered.indirectSetLayout = VK_NULL_HANDLE;
			}
			if ( vkClustered.emptySetLayout != VK_NULL_HANDLE ) {
				vkDestroyDescriptorSetLayout( vkCtx.device, vkClustered.emptySetLayout, NULL );
				vkClustered.emptySetLayout = VK_NULL_HANDLE;
			}
		}
		for ( int s = 0; s < VK_FRAMES_IN_FLIGHT; ++s ) {
			VK_Clustered_DestroyBuffer( vkClustered.indirectMetaBuffers[ s ] );
		}
		vkClustered.indirectInitFailed = true;
		return false;
	};

	// Set 0 layout: binding 0 = indirect meta SSBO, binding 1 = bindless surface sampler2D[512].
	{
		VkDescriptorSetLayoutBinding bindings[ 2 ];
		memset( bindings, 0, sizeof( bindings ) );
		bindings[ 0 ].binding = 0u;
		bindings[ 0 ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[ 0 ].descriptorCount = 1u;
		bindings[ 0 ].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		bindings[ 1 ].binding = 1u;
		bindings[ 1 ].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		bindings[ 1 ].descriptorCount = VK_CLUSTERED_INDIRECT_MAX_TEXTURES;
		bindings[ 1 ].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

		VkDescriptorBindingFlags bflags[ 2 ] = {
			0u,
			VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
		};
		VkDescriptorSetLayoutBindingFlagsCreateInfo bfci;
		memset( &bfci, 0, sizeof( bfci ) );
		bfci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
		bfci.bindingCount = 2u;
		bfci.pBindingFlags = bflags;

		VkDescriptorSetLayoutCreateInfo dslci;
		memset( &dslci, 0, sizeof( dslci ) );
		dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dslci.pNext = &bfci;
		dslci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
		dslci.bindingCount = 2u;
		dslci.pBindings = bindings;
		if ( vkCreateDescriptorSetLayout( vkCtx.device, &dslci, NULL, &vkClustered.indirectSetLayout ) != VK_SUCCESS ) {
			return failIndirect( "indirectSetLayout" );
		}
	}
	{
		VkDescriptorSetLayoutCreateInfo emptyCi;
		memset( &emptyCi, 0, sizeof( emptyCi ) );
		emptyCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		if ( vkCreateDescriptorSetLayout( vkCtx.device, &emptyCi, NULL, &vkClustered.emptySetLayout ) != VK_SUCCESS ) {
			return failIndirect( "emptySetLayout" );
		}
	}
	{
		VkDescriptorSetLayout setLayouts[ 6 ] = {
			vkClustered.indirectSetLayout,
			vkClustered.emptySetLayout,
			vkClustered.emptySetLayout,
			vkClustered.emptySetLayout,
			vkClustered.viewDataSetLayout,
			vkClustered.bindlessSetLayout
		};
		VkPipelineLayoutCreateInfo plci;
		memset( &plci, 0, sizeof( plci ) );
		plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		plci.setLayoutCount = 6u;
		plci.pSetLayouts = setLayouts;
		if ( vkCreatePipelineLayout( vkCtx.device, &plci, NULL, &vkClustered.indirectGraphicsPipelineLayout ) != VK_SUCCESS ) {
			return failIndirect( "indirectGraphicsPipelineLayout" );
		}
	}

	const uint32_t totalSlices = static_cast<uint32_t>( VK_FRAMES_IN_FLIGHT ) * VK_CLUSTERED_MAX_VIEWS_PER_FRAME;
	{
		VkDescriptorPoolSize poolSizes[ 2 ];
		poolSizes[ 0 ].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		poolSizes[ 0 ].descriptorCount = totalSlices;
		poolSizes[ 1 ].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		poolSizes[ 1 ].descriptorCount = totalSlices * VK_CLUSTERED_INDIRECT_MAX_TEXTURES;

		VkDescriptorPoolCreateInfo dpci;
		memset( &dpci, 0, sizeof( dpci ) );
		dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
		dpci.maxSets = totalSlices;
		dpci.poolSizeCount = 2u;
		dpci.pPoolSizes = poolSizes;
		if ( vkCreateDescriptorPool( vkCtx.device, &dpci, NULL, &vkClustered.indirectPool ) != VK_SUCCESS ) {
			return failIndirect( "indirectPool" );
		}
	}

	for ( int s = 0; s < VK_FRAMES_IN_FLIGHT; ++s ) {
		if ( !VK_Clustered_CreateBuffer( vkClustered.indirectMetaBuffers[ s ],
				VK_CLUSTERED_MAX_DRAWS_PER_SLOT * sizeof( vkClusteredIndirectMetaGpu_t ),
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, "ClusteredIndirectMeta" ) ) {
			return failIndirect( "indirectMetaBuffer" );
		}
		VkDescriptorSetLayout layouts[ VK_CLUSTERED_MAX_VIEWS_PER_FRAME ];
		for ( uint32_t v = 0u; v < VK_CLUSTERED_MAX_VIEWS_PER_FRAME; ++v ) {
			layouts[ v ] = vkClustered.indirectSetLayout;
		}
		VkDescriptorSetAllocateInfo dsai;
		memset( &dsai, 0, sizeof( dsai ) );
		dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		dsai.descriptorPool = vkClustered.indirectPool;
		dsai.descriptorSetCount = VK_CLUSTERED_MAX_VIEWS_PER_FRAME;
		dsai.pSetLayouts = layouts;
		if ( vkAllocateDescriptorSets( vkCtx.device, &dsai, vkClustered.indirectSets[ s ] ) != VK_SUCCESS ) {
			return failIndirect( "indirectSets" );
		}
		for ( uint32_t v = 0u; v < VK_CLUSTERED_MAX_VIEWS_PER_FRAME; ++v ) {
			VkDescriptorBufferInfo metaInfo = {
				vkClustered.indirectMetaBuffers[ s ].buffer,
				0u,
				vkClustered.indirectMetaBuffers[ s ].size
			};
			VkWriteDescriptorSet w;
			memset( &w, 0, sizeof( w ) );
			w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w.dstSet = vkClustered.indirectSets[ s ][ v ];
			w.dstBinding = 0u;
			w.descriptorCount = 1u;
			w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			w.pBufferInfo = &metaInfo;
			vkUpdateDescriptorSets( vkCtx.device, 1u, &w, 0u, NULL );
		}
	}

	vkClustered.indirectInitialized = true;
	return true;
}

void VK_Clustered_BeginFrame( int slot ) {
	if ( slot >= 0 && slot < VK_FRAMES_IN_FLIGHT ) {
		vkClustered.viewsUsedInSlot[ slot ] = 0u;
		vkClustered.drawsUsedInSlot[ slot ] = 0u;
	}
	vkClusteredAutomatic.decided = false;
}

void VK_Clustered_Shutdown( void ) {
	vkClusteredAutomatic = vkClusteredAutomatic_t();
	if ( vkCtx.device != VK_NULL_HANDLE ) {
		if ( vkClustered.computePipeline != VK_NULL_HANDLE ) {
			vkDestroyPipeline( vkCtx.device, vkClustered.computePipeline, NULL );
		}
		if ( vkClustered.computePipelineLayout != VK_NULL_HANDLE ) {
			vkDestroyPipelineLayout( vkCtx.device, vkClustered.computePipelineLayout, NULL );
		}
		if ( vkClustered.graphicsPipelineLayout != VK_NULL_HANDLE ) {
			vkDestroyPipelineLayout( vkCtx.device, vkClustered.graphicsPipelineLayout, NULL );
		}
		if ( vkClustered.indirectGraphicsPipelineLayout != VK_NULL_HANDLE ) {
			vkDestroyPipelineLayout( vkCtx.device, vkClustered.indirectGraphicsPipelineLayout, NULL );
		}
		if ( vkClustered.fixedPool != VK_NULL_HANDLE ) {
			vkDestroyDescriptorPool( vkCtx.device, vkClustered.fixedPool, NULL );
		}
		if ( vkClustered.bindlessPool != VK_NULL_HANDLE ) {
			vkDestroyDescriptorPool( vkCtx.device, vkClustered.bindlessPool, NULL );
		}
		if ( vkClustered.indirectPool != VK_NULL_HANDLE ) {
			vkDestroyDescriptorPool( vkCtx.device, vkClustered.indirectPool, NULL );
		}
		if ( vkClustered.computeSetLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkClustered.computeSetLayout, NULL );
		}
		if ( vkClustered.viewDataSetLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkClustered.viewDataSetLayout, NULL );
		}
		if ( vkClustered.bindlessSetLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkClustered.bindlessSetLayout, NULL );
		}
		if ( vkClustered.indirectSetLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkClustered.indirectSetLayout, NULL );
		}
		if ( vkClustered.emptySetLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkClustered.emptySetLayout, NULL );
		}
		if ( vkClustered.binCompModule != VK_NULL_HANDLE ) {
			vkDestroyShaderModule( vkCtx.device, vkClustered.binCompModule, NULL );
		}
		if ( vkClustered.vertModule != VK_NULL_HANDLE ) {
			vkDestroyShaderModule( vkCtx.device, vkClustered.vertModule, NULL );
		}
		if ( vkClustered.classicFragModule != VK_NULL_HANDLE ) {
			vkDestroyShaderModule( vkCtx.device, vkClustered.classicFragModule, NULL );
		}
		if ( vkClustered.classicHdrFragModule != VK_NULL_HANDLE ) {
			vkDestroyShaderModule( vkCtx.device, vkClustered.classicHdrFragModule, NULL );
		}
		if ( vkClustered.pbrFragModule != VK_NULL_HANDLE ) {
			vkDestroyShaderModule( vkCtx.device, vkClustered.pbrFragModule, NULL );
		}
		if ( vkClustered.pbrHdrFragModule != VK_NULL_HANDLE ) {
			vkDestroyShaderModule( vkCtx.device, vkClustered.pbrHdrFragModule, NULL );
		}
	}
	for ( int s = 0; s < VK_FRAMES_IN_FLIGHT; ++s ) {
		VK_Clustered_DestroyBuffer( vkClustered.binInputBuffers[ s ] );
		VK_Clustered_DestroyBuffer( vkClustered.clusterBitsBuffers[ s ] );
		VK_Clustered_DestroyBuffer( vkClustered.viewUboBuffers[ s ] );
		VK_Clustered_DestroyBuffer( vkClustered.lightsBuffers[ s ] );
		VK_Clustered_DestroyBuffer( vkClustered.shadowsBuffers[ s ] );
		VK_Clustered_DestroyBuffer( vkClustered.drawsBuffers[ s ] );
		VK_Clustered_DestroyBuffer( vkClustered.indirectMetaBuffers[ s ] );
	}
	memset( &vkClustered, 0, sizeof( vkClustered ) );
}

/*
===============================================================================

	Phase 1: Light admission & GPU compute cluster binning

===============================================================================
*/

// Mirrors VK_Interactions_DrawLights' stencil-need classifier so any light that
// needs stencil shadow volumes or hybrid stencil supplements stays on classic
// multipass cleanly without changing a single shadow decision.
static bool VK_Clustered_LightNeedsStencil( const viewLight_t *vLight,
		const vkShadowLightState_t *shadowState,
		const vkShadowPassState_t *localShadowState,
		const vkShadowPassState_t *globalShadowState,
		bool stencilFallbackAvailable ) {
	const int incompleteMapMask =
			vLight->shadowMapIncompleteMapMask
			| vLight->shadowMapPrelightMapMissingMask;
	const int incompleteStencilMask =
			vLight->shadowMapIncompleteStencilMask
			| ( vLight->shadowMapPrelightStencilRequiredMask
				& ~vLight->shadowMapPrelightStencilReadyMask );
	const int hybridIncompleteMask =
			vLight->shadowMapHybridIncompleteMask
			| vLight->shadowMapPrelightMapMissingMask;
	const bool hasGlobalStencilSupplement = vLight->globalShadowMapStencilSupplements != NULL;
	const bool hasLocalStencilSupplement = vLight->localShadowMapStencilSupplements != NULL;
	const bool hasGlobalCasters = vLight->globalShadows != NULL
			|| vLight->globalShadowMapCasters != NULL
			|| vLight->globalShadowMapDynamicCasters != NULL;
	const bool hasLocalCasters = vLight->localShadows != NULL
			|| vLight->localShadowMapCasters != NULL
			|| vLight->localShadowMapDynamicCasters != NULL;
	const bool shadowingEnabled = r_shadows.GetBool()
			&& vLight->lightShader->LightCastsShadows()
			&& ( vLight->lightDef == NULL || !vLight->lightDef->parms.noShadows )
			&& !( vLight->shadowMapFade >= 0.999f )
			&& ( hasGlobalCasters || hasLocalCasters || incompleteMapMask != 0 );
	if ( !shadowingEnabled ) {
		return false;
	}
	const bool localNeeds = vLight->localInteractions != NULL
			&& ( hasGlobalCasters || ( incompleteMapMask & SHADOWMAP_RECEIVER_MASK_LOCAL ) != 0 );
	const bool globalNeeds = vLight->globalInteractions != NULL
			&& ( hasGlobalCasters || hasLocalCasters || ( incompleteMapMask & SHADOWMAP_RECEIVER_MASK_GLOBAL ) != 0 );
	const bool transNeeds = vLight->translucentInteractions != NULL
			&& ( hasGlobalCasters || hasLocalCasters || ( incompleteMapMask & SHADOWMAP_RECEIVER_MASK_GLOBAL ) != 0 )
			&& ( globalShadowState != NULL
				? r_shadowMapTranslucentReceivers.GetBool()
				: r_stencilTranslucentShadows.GetBool() );

	const bool localMapSupp = localNeeds && localShadowState != NULL
			&& ( incompleteMapMask & SHADOWMAP_RECEIVER_MASK_LOCAL ) != 0;
	const bool globalMapSupp = globalNeeds && globalShadowState != NULL
			&& ( incompleteMapMask & SHADOWMAP_RECEIVER_MASK_GLOBAL ) != 0;
	const bool transMapSupp = transNeeds && globalShadowState != NULL
			&& ( incompleteMapMask & SHADOWMAP_RECEIVER_MASK_GLOBAL ) != 0;

	const bool localFallback = localNeeds && localShadowState == NULL;
	const bool globalFallback = ( globalNeeds && globalShadowState == NULL )
			|| ( transNeeds && globalShadowState == NULL );

	const bool localNeedsStencil = localFallback || localMapSupp;
	const bool globalNeedsStencil = globalFallback || globalMapSupp || transMapSupp;
	if ( !localNeedsStencil && !globalNeedsStencil ) {
		return false;
	}

	const bool localStencilComplete = localMapSupp
			? ( ( hybridIncompleteMask & SHADOWMAP_RECEIVER_MASK_LOCAL ) == 0 && hasGlobalStencilSupplement )
			: ( ( incompleteStencilMask & SHADOWMAP_RECEIVER_MASK_LOCAL ) == 0 );
	const bool globalStencilComplete = ( globalMapSupp || transMapSupp )
			? ( ( hybridIncompleteMask & SHADOWMAP_RECEIVER_MASK_GLOBAL ) == 0
				&& ( hasGlobalStencilSupplement || hasLocalStencilSupplement ) )
			: ( ( incompleteStencilMask & SHADOWMAP_RECEIVER_MASK_GLOBAL ) == 0 );
	const bool localEmpty = localFallback && localStencilComplete && vLight->globalShadows == NULL;
	const bool globalEmpty = globalFallback && globalStencilComplete
			&& vLight->globalShadows == NULL && vLight->localShadows == NULL;
	const bool localPartial = localFallback && !localStencilComplete && vLight->globalShadows != NULL;
	const bool globalPartial = globalFallback && !globalMapSupp && !transMapSupp
			&& !globalStencilComplete && ( vLight->globalShadows != NULL || vLight->localShadows != NULL );

	const bool localStencil = localNeedsStencil && !localEmpty
			&& ( localStencilComplete || localPartial ) && stencilFallbackAvailable;
	const bool globalStencil = globalNeedsStencil && !globalEmpty
			&& ( globalStencilComplete || globalPartial ) && stencilFallbackAvailable;
	(void)shadowState;
	return localStencil || globalStencil;
}

// How far from the eye the lit surfaces of a view reach, with some room for an
// animated one that leaves its bounds.
static float VK_Clustered_FarthestSurface( const viewDef_t *viewDef ) {
	float farthest = 0.0f;
	for ( int i = 0; i < viewDef->numDrawSurfs; ++i ) {
		const drawSurf_t *surf = viewDef->drawSurfs[ i ];
		if ( surf == NULL || surf->geo == NULL || surf->space == NULL || surf->geo->bounds.IsCleared()
				|| surf->material == NULL || !surf->material->ReceivesLighting() ) {
			continue;
		}
		float eyeMin = 0.0f, eyeMax = 0.0f;
		VK_Clustered_ComputeWorldBoxEyeDepthBounds( surf->space->modelViewMatrix,
				surf->geo->bounds[ 0 ].ToFloatPtr(), surf->geo->bounds[ 1 ].ToFloatPtr(), eyeMin, eyeMax );
		farthest = Max( farthest, eyeMax );
	}
	return farthest + 64.0f;
}

bool VK_Clustered_PrepareAndKickBinning( const viewDef_t *viewDef,
		bool stencilFallbackAvailable, bool rtShadowsActive,
		vkClusteredViewPlan_t &plan ) {
	plan.Reset();
	if ( rtShadowsActive || !VK_Clustered_ViewRequested( viewDef ) ) {
		return false;
	}
	if ( !VK_Clustered_EnsureInit() ) {
		return false;
	}
	const int slot = VK_Exec_ActiveFrameSlot();
	if ( slot < 0 || slot >= VK_FRAMES_IN_FLIGHT ) {
		return false;
	}
	if ( vkClustered.viewsUsedInSlot[ slot ] >= VK_CLUSTERED_MAX_VIEWS_PER_FRAME ) {
		std::lock_guard<std::mutex> lock( vkClusteredStatsMutex );
		vkClusteredStats.viewsFallback++;
		return false;
	}

	const int vpW = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int vpH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	if ( vpW <= 0 || vpH <= 0 ) {
		return false;
	}

	float invModelView[ 16 ];
	if ( !VK_Clustered_InvertMatrix4x4( viewDef->worldSpace.modelViewMatrix, invModelView ) ) {
		std::lock_guard<std::mutex> lock( vkClusteredStatsMutex );
		vkClusteredStats.viewsFallback++;
		return false;
	}

	const uint32_t viewSlice = vkClustered.viewsUsedInSlot[ slot ];
	unsigned char *binBase = static_cast<unsigned char *>( vkClustered.binInputBuffers[ slot ].mapped )
			+ viewSlice * vkClustered.binInputSliceStride;
	vkClusteredBinParams_t *binParams = reinterpret_cast<vkClusteredBinParams_t *>( binBase );
	vkClusteredBinLight_t *binLights = reinterpret_cast<vkClusteredBinLight_t *>(
			binBase + sizeof( vkClusteredBinParams_t ) );

	float maxLightDepth = 2048.0f;
	float farthestLight = 0.0f;
	int admittedStages = 0;
	int fallbackLights = 0;

	for ( const viewLight_t *vLight = viewDef->viewLights; vLight != NULL; vLight = vLight->next ) {
		if ( vLight->lightShader == NULL || vLight->lightShader->IsFogLight()
				|| vLight->lightShader->IsBlendLight() ) {
			continue;
		}
		if ( vLight->localInteractions == NULL && vLight->globalInteractions == NULL
				&& vLight->translucentInteractions == NULL ) {
			continue;
		}
		if ( vLight->falloffImage == NULL || vLight->shaderRegisters == NULL ) {
			++fallbackLights;
			continue;
		}

		const vkShadowLightState_t *shadowState = VK_ShadowMap_LightState( vLight );
		const vkShadowPassState_t *localPass = shadowState != NULL
				? VK_ShadowMap_PassState( shadowState, VK_SHADOW_RECEIVER_LOCAL ) : NULL;
		const vkShadowPassState_t *globalPass = shadowState != NULL
				? VK_ShadowMap_PassState( shadowState, VK_SHADOW_RECEIVER_GLOBAL ) : NULL;

		if ( VK_Clustered_LightNeedsStencil( vLight, shadowState, localPass, globalPass,
				stencilFallbackAvailable ) ) {
			++fallbackLights;
			continue;
		}

		// Count active stages on this light shader.
		const idMaterial *lightShader = vLight->lightShader;
		const float *lightRegs = vLight->shaderRegisters;
		const int numStages = lightShader->GetNumStages();
		int activeStageIndices[ 16 ];
		int activeStageCount = 0;
		bool stagesSupported = true;
		for ( int s = 0; s < numStages; ++s ) {
			const shaderStage_t *st = lightShader->GetStage( s );
			if ( st == NULL || !lightRegs[ st->conditionRegister ] ) {
				continue;
			}
			if ( st->texture.image == NULL || activeStageCount >= 16 ) {
				stagesSupported = false;
				break;
			}
			activeStageIndices[ activeStageCount++ ] = s;
		}
		if ( !stagesSupported || activeStageCount == 0
				|| admittedStages + activeStageCount > static_cast<int>( VK_CLUSTERED_MAX_LIGHTS ) ) {
			++fallbackLights;
			continue;
		}

		// Build conservative compute-binning volume for this light.
		vkClusteredBinLight_t bl;
		memset( &bl, 0, sizeof( bl ) );
		if ( r_useScissor.GetBool() && !vLight->scissorRect.IsEmpty() ) {
			VK_Clustered_ComputeScissorTileBounds(
					vLight->scissorRect.x1, vLight->scissorRect.y1,
					vLight->scissorRect.x2, vLight->scissorRect.y2,
					vpW, vpH, VK_CLUSTERED_TILES_X, VK_CLUSTERED_TILES_Y,
					bl.tileMinMax );
		} else {
			bl.tileMinMax[ 0 ] = 0u;
			bl.tileMinMax[ 1 ] = 0u;
			bl.tileMinMax[ 2 ] = VK_CLUSTERED_TILES_X - 1u;
			bl.tileMinMax[ 3 ] = VK_CLUSTERED_TILES_Y - 1u;
		}

		const srfTriangles_t *frustumTris = vLight->frustumTris != NULL
				? vLight->frustumTris
				: ( vLight->lightDef != NULL ? vLight->lightDef->frustumTris : NULL );
		if ( vLight->lightDef != NULL && frustumTris != NULL && !frustumTris->bounds.IsCleared() ) {
			float eyeMin = 0.0f, eyeMax = 0.0f;
			VK_Clustered_ComputeWorldBoxEyeDepthBounds(
					viewDef->worldSpace.modelViewMatrix,
					frustumTris->bounds[ 0 ].ToFloatPtr(),
					frustumTris->bounds[ 1 ].ToFloatPtr(),
					eyeMin, eyeMax );
			bl.eyeDepthAndFlags[ 0 ] = eyeMin;
			bl.eyeDepthAndFlags[ 1 ] = eyeMax;
			bl.eyeDepthAndFlags[ 2 ] = 0.0f;
			if ( eyeMax > maxLightDepth && eyeMax < 65536.0f ) {
				maxLightDepth = eyeMax;
			}
			farthestLight = Max( farthestLight, eyeMax );
			for ( int p = 0; p < 6; ++p ) {
				VK_Clustered_TransformWorldPlaneToEye( invModelView,
						vLight->lightDef->frustum[ p ].ToFloatPtr(),
						bl.frustumPlanesEye[ p ] );
			}
		} else {
			bl.eyeDepthAndFlags[ 0 ] = -1.0e6f;
			bl.eyeDepthAndFlags[ 1 ] = 1.0e6f;
			bl.eyeDepthAndFlags[ 2 ] = 1.0f; // fullVolume
			farthestLight = 1.0e6f;
		}

		plan.ownedViewLights.Append( vLight );
		for ( int k = 0; k < activeStageCount; ++k ) {
			binLights[ admittedStages ] = bl;
			plan.lightStageOwners[ admittedStages ] = vLight;
			plan.lightStageIndices[ admittedStages ] = activeStageIndices[ k ];
			plan.lightStageActive[ admittedStages ] = true;
			++admittedStages;
		}
	}

	if ( admittedStages == 0 ) {
		std::lock_guard<std::mutex> lock( vkClusteredStatsMutex );
		vkClusteredStats.viewsFallback++;
		vkClusteredStats.fallbackLightsTotal += static_cast<uint64_t>( fallbackLights );
		return false;
	}

	float nearZ = 2.0f;
	float farZ = idMath::ClampFloat( 2048.0f, 32768.0f, maxLightDepth + 128.0f );
	if ( VK_Clustered_Tuned( VK_CLUSTERED_TUNE_DEPTH_SPAN ) ) {
		VK_Clustered_ChooseDepthSpan( farthestLight, VK_Clustered_FarthestSurface( viewDef ), nearZ, farZ );
	}

	memset( binParams, 0, sizeof( *binParams ) );
	binParams->gridDims[ 0 ] = VK_CLUSTERED_TILES_X;
	binParams->gridDims[ 1 ] = VK_CLUSTERED_TILES_Y;
	binParams->gridDims[ 2 ] = VK_CLUSTERED_SLICES_Z;
	binParams->gridDims[ 3 ] = static_cast<uint32_t>( admittedStages );
	binParams->depthParams[ 0 ] = nearZ;
	binParams->depthParams[ 1 ] = farZ;
	binParams->depthParams[ 2 ] = std::log( farZ / nearZ );
	binParams->depthParams[ 3 ] = farZ / nearZ;
	binParams->projParams[ 0 ] = viewDef->projectionMatrix[ 0 ];
	binParams->projParams[ 1 ] = viewDef->projectionMatrix[ 5 ];
	binParams->projParams[ 2 ] = viewDef->projectionMatrix[ 8 ];
	binParams->projParams[ 3 ] = viewDef->projectionMatrix[ 9 ];
	binParams->extraParams[ 0 ] = 0.5f;

	const VkDeviceSize flushOffset = viewSlice * vkClustered.binInputSliceStride;
	const VkDeviceSize flushBytes = sizeof( vkClusteredBinParams_t )
			+ static_cast<VkDeviceSize>( admittedStages ) * sizeof( vkClusteredBinLight_t );
	if ( vmaFlushAllocation( vkCtx.allocator, vkClustered.binInputBuffers[ slot ].allocation,
			flushOffset, flushBytes ) != VK_SUCCESS ) {
		plan.Reset();
		return false;
	}

	const uint32_t groupCountX = ( VK_CLUSTERED_NUM_CLUSTERS + VK_CLUSTERED_COMPUTE_WORKGROUP_SIZE - 1u )
			/ VK_CLUSTERED_COMPUTE_WORKGROUP_SIZE;

	bool dispatchedAsync = false;
	if ( r_vkClusteredAsyncCompute.GetBool() && VK_Device_AsyncComputeActive() ) {
		VkCommandBuffer asyncCmd = VK_Device_BeginAsyncComputeCmd( slot );
		if ( asyncCmd != VK_NULL_HANDLE ) {
			VkBufferMemoryBarrier2 hostToCompute;
			memset( &hostToCompute, 0, sizeof( hostToCompute ) );
			hostToCompute.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
			hostToCompute.srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
			hostToCompute.srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT;
			hostToCompute.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			hostToCompute.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
			hostToCompute.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			hostToCompute.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			hostToCompute.buffer = vkClustered.binInputBuffers[ slot ].buffer;
			hostToCompute.offset = flushOffset;
			hostToCompute.size = flushBytes;

			VkDependencyInfo dep;
			memset( &dep, 0, sizeof( dep ) );
			dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
			dep.bufferMemoryBarrierCount = 1u;
			dep.pBufferMemoryBarriers = &hostToCompute;
			vkCmdPipelineBarrier2( asyncCmd, &dep );

			vkCmdBindPipeline( asyncCmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkClustered.computePipeline );
			vkCmdBindDescriptorSets( asyncCmd, VK_PIPELINE_BIND_POINT_COMPUTE,
					vkClustered.computePipelineLayout, 0u, 1u,
					&vkClustered.computeSets[ slot ][ viewSlice ], 0u, NULL );
			vkCmdDispatch( asyncCmd, groupCountX, 1u, 1u );

			const uint64_t sigVal = VK_Device_SubmitAsyncComputeCmd( slot, asyncCmd,
					0u, 0u,
					VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
					VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
					"async.clusteredLightBin",
					true,
					VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
					false );
			if ( sigVal != 0u ) {
				VK_Device_NoteAsyncComputeStat( 7 );
				dispatchedAsync = true;
			} else if ( vkCtx.presentationBlocked ) {
				plan.Reset();
				return false;
			}
		}
	}

	if ( !dispatchedAsync ) {
		// Single-queue adapter (e.g. Intel Iris Xe) or async compute disabled:
		// suspend main rendering ONCE before VK_ShadowMap_RenderAtlas so shadow
		// rendering incurs zero extra dynamic-rendering splits.
		VkCommandBuffer gfxCmd = VK_Exec_SuspendRendering();
		if ( gfxCmd == VK_NULL_HANDLE ) {
			plan.Reset();
			return false;
		}
		VkBufferMemoryBarrier2 hostToCompute;
		memset( &hostToCompute, 0, sizeof( hostToCompute ) );
		hostToCompute.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
		hostToCompute.srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
		hostToCompute.srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT;
		hostToCompute.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		hostToCompute.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
		hostToCompute.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		hostToCompute.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		hostToCompute.buffer = vkClustered.binInputBuffers[ slot ].buffer;
		hostToCompute.offset = flushOffset;
		hostToCompute.size = flushBytes;

		VkDependencyInfo depIn;
		memset( &depIn, 0, sizeof( depIn ) );
		depIn.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
		depIn.bufferMemoryBarrierCount = 1u;
		depIn.pBufferMemoryBarriers = &hostToCompute;
		vkCmdPipelineBarrier2( gfxCmd, &depIn );

		{
			vkGpuPhaseScope binTiming( gfxCmd, VK_GPU_PHASE_CLUSTERED_BIN, VK_Clustered_MainView( viewDef ) );
			vkDebugLabelScope binLabel( gfxCmd, "Clustered.LightBin", 0.35f, 0.80f, 0.95f, 1.0f );
			vkCmdBindPipeline( gfxCmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkClustered.computePipeline );
			vkCmdBindDescriptorSets( gfxCmd, VK_PIPELINE_BIND_POINT_COMPUTE,
					vkClustered.computePipelineLayout, 0u, 1u,
					&vkClustered.computeSets[ slot ][ viewSlice ], 0u, NULL );
			vkCmdDispatch( gfxCmd, groupCountX, 1u, 1u );
		}

		VkBufferMemoryBarrier2 computeToFrag;
		memset( &computeToFrag, 0, sizeof( computeToFrag ) );
		computeToFrag.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
		computeToFrag.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		computeToFrag.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		computeToFrag.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
		computeToFrag.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
		computeToFrag.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		computeToFrag.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		computeToFrag.buffer = vkClustered.clusterBitsBuffers[ slot ].buffer;
		computeToFrag.offset = viewSlice * vkClustered.clusterBitsSliceStride;
		computeToFrag.size = vkClustered.clusterBitsSliceStride;

		VkDependencyInfo depOut;
		memset( &depOut, 0, sizeof( depOut ) );
		depOut.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
		depOut.bufferMemoryBarrierCount = 1u;
		depOut.pBufferMemoryBarriers = &computeToFrag;
		vkCmdPipelineBarrier2( gfxCmd, &depOut );
	}

	vkClustered.viewsUsedInSlot[ slot ] = viewSlice + 1u;
	plan.active = true;
	plan.slot = slot;
	plan.viewSlice = static_cast<int>( viewSlice );
	plan.lightCount = admittedStages;
	plan.asyncComputeUsed = dispatchedAsync;
	plan.inlineComputeDispatched = !dispatchedAsync;
	plan.nearZ = nearZ;
	plan.farZ = farZ;

	{
		std::lock_guard<std::mutex> lock( vkClusteredStatsMutex );
		if ( dispatchedAsync ) {
			vkClusteredStats.asyncBinDispatches++;
		} else {
			vkClusteredStats.inlineBinDispatches++;
		}
		vkClusteredStats.fallbackLightsTotal += static_cast<uint64_t>( fallbackLights );
	}
	return true;
}

/*
===============================================================================

	Phase 2: Bindless descriptors, surface deduplication & single-pass draw

===============================================================================
*/

static void VK_Clustered_FillMomentParams( float params[ 4 ], const float opaqueFilterRadius ) {
	params[ 0 ] = r_shadowMapTranslucentDensity.GetFloat();
	params[ 1 ] = r_shadowMapTranslucentMinVariance.GetFloat();
	params[ 2 ] = r_shadowMapTranslucentBleedReduction.GetFloat();
	const float radius = r_shadowMapTranslucentFilterRadius.GetFloat();
	params[ 3 ] = radius >= 0.0f ? radius : opaqueFilterRadius;
}

struct vkClusteredBindlessTable_t {
	VkDescriptorImageInfo	cookies[ VK_CLUSTERED_MAX_COOKIES ];
	unsigned int			cookieHandles[ VK_CLUSTERED_MAX_COOKIES ];
	uint32_t				cookieCount;

	VkDescriptorImageInfo	projCompare[ VK_CLUSTERED_MAX_PROJ_MAPS ];
	VkDescriptorImageInfo	projRaw[ VK_CLUSTERED_MAX_PROJ_MAPS ];
	VkImageView				projViews[ VK_CLUSTERED_MAX_PROJ_MAPS ];
	uint32_t				projCount;

	VkDescriptorImageInfo	pointCompare[ VK_CLUSTERED_MAX_POINT_CUBES ];
	VkDescriptorImageInfo	pointRaw[ VK_CLUSTERED_MAX_POINT_CUBES ];
	VkImageView				pointViews[ VK_CLUSTERED_MAX_POINT_CUBES ];
	uint32_t				pointCount;

	void Reset( void ) {
		cookieCount = 0u;
		projCount = 0u;
		pointCount = 0u;
	}

	int RegisterCookie( idImage *img ) {
		// Loads an image whose file has not been read yet, as the draw path
		// does for a surface's maps. Without one the light goes to the classic
		// pass, which draws it the same way.
		img = VK_Exec_ResidentImage( img, NULL );
		if ( img == NULL ) {
			return -1;
		}
		const unsigned int handle = img->GetDeviceHandle();
		for ( uint32_t i = 0u; i < cookieCount; ++i ) {
			if ( cookieHandles[ i ] == handle ) {
				return static_cast<int>( i );
			}
		}
		if ( cookieCount >= VK_CLUSTERED_MAX_COOKIES ) {
			return -1;
		}
		// A plain 2D image the executor can sample; the check never loads.
		if ( VK_Exec_ImageDescriptor( handle, true ) == VK_NULL_HANDLE ) {
			return -1;
		}
		const vkImageEntry_t *entry = VK_Image_GetEntry( handle );
		if ( entry == NULL || !entry->inUse || entry->isCube
				|| entry->viewType != VK_IMAGE_VIEW_TYPE_2D
				|| entry->view == VK_NULL_HANDLE || entry->sampler == VK_NULL_HANDLE
				|| entry->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ) {
			return -1;
		}
		const uint32_t idx = cookieCount++;
		cookieHandles[ idx ] = handle;
		cookies[ idx ].sampler = entry->sampler;
		cookies[ idx ].imageView = entry->view;
		cookies[ idx ].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		return static_cast<int>( idx );
	}

	int RegisterProjShadowMap( const vkShadowPassSampleResources_t &res ) {
		if ( res.isCube || res.sampleView == VK_NULL_HANDLE ) {
			return -1;
		}
		for ( uint32_t i = 0u; i < projCount; ++i ) {
			if ( projViews[ i ] == res.sampleView ) {
				return static_cast<int>( i );
			}
		}
		if ( projCount >= VK_CLUSTERED_MAX_PROJ_MAPS ) {
			return -1;
		}
		const uint32_t idx = projCount++;
		projViews[ idx ] = res.sampleView;
		projCompare[ idx ].sampler = res.compareSampler;
		projCompare[ idx ].imageView = res.sampleView;
		projCompare[ idx ].imageLayout = res.imageLayout;
		projRaw[ idx ].sampler = res.rawSampler;
		projRaw[ idx ].imageView = res.sampleView;
		projRaw[ idx ].imageLayout = res.imageLayout;
		return static_cast<int>( idx );
	}

	int RegisterPointShadowCube( const vkShadowPassSampleResources_t &res ) {
		if ( !res.isCube || res.sampleView == VK_NULL_HANDLE ) {
			return -1;
		}
		for ( uint32_t i = 0u; i < pointCount; ++i ) {
			if ( pointViews[ i ] == res.sampleView ) {
				return static_cast<int>( i );
			}
		}
		if ( pointCount >= VK_CLUSTERED_MAX_POINT_CUBES ) {
			return -1;
		}
		const uint32_t idx = pointCount++;
		pointViews[ idx ] = res.sampleView;
		pointCompare[ idx ].sampler = res.compareSampler;
		pointCompare[ idx ].imageView = res.sampleView;
		pointCompare[ idx ].imageLayout = res.imageLayout;
		pointRaw[ idx ].sampler = res.rawSampler;
		pointRaw[ idx ].imageView = res.sampleView;
		pointRaw[ idx ].imageLayout = res.imageLayout;
		return static_cast<int>( idx );
	}
};

static int VK_Clustered_PackShadowRecord( const viewDef_t *viewDef,
		const vkShadowLightState_t *state, const vkShadowPassState_t *passState,
		vkClusteredBindlessTable_t &bindless,
		vkClusteredShadowGpu_t *shadowRecords, uint32_t &shadowCount,
		vkClusteredShadowTraits_t *shadowTraits ) {
	if ( state == NULL || passState == NULL || !passState->valid ) {
		return -1;
	}
	if ( shadowCount >= VK_CLUSTERED_MAX_SHADOWS ) {
		return -1;
	}
	vkShadowPassSampleResources_t res;
	if ( !VK_ShadowMap_GetPassSampleResources( state, passState, res ) ) {
		return -1;
	}

	vkClusteredShadowGpu_t rec;
	memset( &rec, 0, sizeof( rec ) );

	if ( state->pointLight ) {
		const int cubeSlot = bindless.RegisterPointShadowCube( res );
		if ( cubeSlot < 0 ) {
			return -1;
		}
		rec.shadowRow0[ 0 ][ 0 ] = state->pointLightOrigin[ 0 ];
		rec.shadowRow0[ 0 ][ 1 ] = state->pointLightOrigin[ 1 ];
		rec.shadowRow0[ 0 ][ 2 ] = state->pointLightOrigin[ 2 ];
		rec.shadowRow0[ 0 ][ 3 ] = state->pointFar;

		rec.shadowRow0[ 1 ][ 0 ] = state->constantBias;
		rec.shadowRow0[ 1 ][ 1 ] = state->normalBias;
		rec.shadowRow0[ 1 ][ 2 ] = state->texelDepthBias;
		rec.shadowRow0[ 1 ][ 3 ] = state->normalOffsetWorld;

		rec.shadowRow0[ 2 ][ 0 ] = Max( 0.0f, r_shadowMapPointFilterRadius.GetFloat() );
		rec.shadowRow0[ 2 ][ 1 ] = static_cast<float>( idMath::ClampInt( 1, 13, r_shadowMapPointFilterTaps.GetInteger() ) );
		rec.shadowRow0[ 2 ][ 2 ] = static_cast<float>( idMath::ClampInt( 0, 2, r_shadowMapPointFilterMode.GetInteger() ) );
		rec.shadowRow0[ 2 ][ 3 ] = 2.0f / static_cast<float>( Max( 1, state->tileSize ) );

		rec.shadowRow0[ 3 ][ 0 ] = r_shadowMapPointDepthCompare.GetBool() ? 1.0f : 0.0f;
		rec.shadowRow0[ 3 ][ 1 ] = VK_Interactions_ShadowBlueNoisePhase( viewDef );
		rec.shadowRow0[ 3 ][ 2 ] = state->vLight != NULL
				? idMath::ClampFloat( 0.0f, 1.0f, state->vLight->shadowMapFade ) : 0.0f;
		rec.shadowRow0[ 3 ][ 3 ] = 0.0f;

		if ( passState->momentValid ) {
			memcpy( rec.shadowRow1[ 0 ], passState->momentAtlas, sizeof( rec.shadowRow1[ 0 ] ) );
			VK_Clustered_FillMomentParams( rec.shadowRow1[ 1 ], rec.shadowRow0[ 2 ][ 0 ] );
		}
		rec.meta[ 0 ] = VK_CLUSTERED_SHADOW_KIND_POINT;
		rec.meta[ 1 ] = static_cast<uint32_t>( cubeSlot );
		const uint32_t outIdx = shadowCount++;
		shadowRecords[ outIdx ] = rec;
		shadowTraits[ outIdx ].kind = VK_CLUSTERED_SHADOW_KIND_POINT;
		shadowTraits[ outIdx ].filter = VK_Clustered_ClassifyPointFilter( rec.shadowRow0[ 3 ][ 0 ] > 0.5f,
				rec.shadowRow0[ 2 ][ 0 ], rec.shadowRow0[ 2 ][ 1 ], rec.shadowRow0[ 2 ][ 2 ], rec.shadowRow0[ 2 ][ 3 ] );
		if ( !VK_Clustered_Tuned( VK_CLUSTERED_TUNE_POINT_KERNELS )
				&& shadowTraits[ outIdx ].filter != VK_CLUSTERED_POINT_FILTER_GRID ) {
			shadowTraits[ outIdx ].filter = VK_CLUSTERED_POINT_FILTER_GENERAL;
		}
		shadowTraits[ outIdx ].moments = passState->momentValid;
		return static_cast<int>( outIdx );
	}

	const int projSlot = bindless.RegisterProjShadowMap( res );
	if ( projSlot < 0 ) {
		return -1;
	}
	const shadowMapProjectedLightState_t &projected = state->projectedState;
	const int cascadeCount = idMath::ClampInt( 1, SHADOWMAP_PROJECTED_MAX_CASCADES, projected.cascadeCount );
	for ( int c = 0; c < cascadeCount; ++c ) {
		memcpy( rec.shadowRow0[ c ], projected.clipPlanes[ c ][ 0 ].ToFloatPtr(), sizeof( rec.shadowRow0[ 0 ] ) );
		memcpy( rec.shadowRow1[ c ], projected.clipPlanes[ c ][ 1 ].ToFloatPtr(), sizeof( rec.shadowRow1[ 0 ] ) );
		memcpy( rec.shadowRow2[ c ], projected.clipPlanes[ c ][ 2 ].ToFloatPtr(), sizeof( rec.shadowRow2[ 0 ] ) );
		memcpy( rec.shadowRow3[ c ], projected.clipPlanes[ c ][ 3 ].ToFloatPtr(), sizeof( rec.shadowRow3[ 0 ] ) );
	}
	memcpy( rec.atlasRects, passState->atlasRects, sizeof( rec.atlasRects ) );
	memcpy( rec.splitDepths, projected.splitDepths, sizeof( rec.splitDepths ) );
	memcpy( rec.cascadeBiasScale, projected.biasScale, sizeof( rec.cascadeBiasScale ) );
	R_ShadowMapProjectedTexelDepthSteps( projected, rec.texelDepthStep );

	const float normalOffsetScale = Max( 0.0f, r_shadowMapNormalOffsetScale.GetFloat() );
	const bool distantNormalOffsetDepth = r_shadowMapDistantNormalOffsetDepth.GetBool();
	for ( int c = 0; c < SHADOWMAP_PROJECTED_MAX_CASCADES; ++c ) {
		rec.normalOffsetWorld[ c ] = R_ShadowMapProjectedNormalOffsetWorld(
				projected, c, normalOffsetScale, distantNormalOffsetDepth );
	}

	rec.biasParams[ 0 ] = r_shadowMapBias.GetFloat();
	rec.biasParams[ 1 ] = r_shadowMapNormalBias.GetFloat();
	rec.biasParams[ 2 ] = idMath::ClampFloat( 0.0f, 0.5f, r_shadowMapCascadeBlend.GetFloat() );
	rec.biasParams[ 3 ] = static_cast<float>( cascadeCount );

	const bool residentMap = passState->residentSet != VK_NULL_HANDLE && passState->invMapSize > 0.0f;
	rec.texelSize[ 0 ] = residentMap ? passState->invMapSize : state->invAtlasSize[ 0 ];
	rec.texelSize[ 1 ] = residentMap ? passState->invMapSize : state->invAtlasSize[ 1 ];
	rec.texelSize[ 2 ] = Max( 0.0f, r_shadowMapTexelBiasScale.GetFloat() );
	rec.texelSize[ 3 ] = static_cast<float>( projected.wholeLightCascade + 1 );

	const shadowMapProjectedFilterSettings_t filterSettings =
			R_ShadowMapProjectedFilterSettings( state->vLight );
	rec.filterParams[ 0 ] = filterSettings.filterRadius;
	rec.filterParams[ 1 ] = static_cast<float>( filterSettings.filterTaps );
	rec.filterParams[ 2 ] = static_cast<float>( filterSettings.filterMode );
	rec.filterParams[ 3 ] = VK_Interactions_ProjectedTapCompare(
			r_shadowMapDepthCompare.GetBool(), filterSettings.filterMode );

	rec.pcssParams[ 0 ] = ( filterSettings.filterMode == 3 )
			? VK_Interactions_ShadowBlueNoisePhase( viewDef )
			: filterSettings.pcssLightRadius;
	rec.pcssParams[ 1 ] = filterSettings.pcssMaxRadius;
	rec.pcssParams[ 2 ] = filterSettings.effectiveFilterRadius;
	rec.pcssParams[ 3 ] = VK_Interactions_PcssFlagAndSun(
			r_shadowMapReceiverPlaneBias.GetBool(), filterSettings.sunPenumbraTan );

	rec.unionAndFade[ 0 ] = state->vLight != NULL
			? idMath::ClampFloat( 0.0f, 1.0f, state->vLight->shadowMapFade ) : 0.0f;
	if ( passState->unionLocalDepth ) {
		const vkShadowPassState_t &local = state->passes[ VK_SHADOW_RECEIVER_LOCAL ];
		rec.unionAndFade[ 2 ] = local.atlasRects[ 0 ][ 0 ] - passState->atlasRects[ 0 ][ 0 ];
		rec.unionAndFade[ 3 ] = local.atlasRects[ 0 ][ 1 ] - passState->atlasRects[ 0 ][ 1 ];
	}
	if ( passState->momentValid ) {
		memcpy( rec.momentAtlas, passState->momentAtlas, sizeof( rec.momentAtlas ) );
		VK_Clustered_FillMomentParams( rec.momentParams, filterSettings.filterRadius );
	}
	const bool hasUnion = ( rec.unionAndFade[ 2 ] != 0.0f || rec.unionAndFade[ 3 ] != 0.0f );
	uint32_t projFilter = VK_CLUSTERED_PROJ_FILTER_GENERAL;
	if ( filterSettings.filterMode == 2 && rec.filterParams[ 3 ] > 1.5f ) {
		projFilter = ( !hasUnion && filterSettings.filterTaps > 5 && filterSettings.filterTaps <= 9 )
				? VK_CLUSTERED_PROJ_FILTER_PCSS9 : VK_CLUSTERED_PROJ_FILTER_PCSS13;
	} else if ( filterSettings.filterMode < 2 && rec.filterParams[ 3 ] > 0.5f && rec.filterParams[ 3 ] < 1.5f && !hasUnion ) {
		projFilter = VK_CLUSTERED_PROJ_FILTER_POISSON;
	}
	rec.meta[ 0 ] = VK_CLUSTERED_SHADOW_KIND_PROJECTED;
	rec.meta[ 1 ] = static_cast<uint32_t>( projSlot );

	const uint32_t outIdx = shadowCount++;
	shadowRecords[ outIdx ] = rec;
	shadowTraits[ outIdx ].kind = VK_CLUSTERED_SHADOW_KIND_PROJECTED;
	shadowTraits[ outIdx ].filter = projFilter;
	shadowTraits[ outIdx ].moments = passState->momentValid;
	return static_cast<int>( outIdx );
}

// Per-view deduplicated surface table keyed primarily on (space, baseGeo, material)
// via srfTriangles_t::ambientSurface, with unique (space, ambientCache, material) fallback.
struct vkClusteredSurfEntry_t {
	const drawSurf_t *		surf;
	const srfTriangles_t *	baseGeo;
	bool					ambiguousGeo;
	bool					ambiguousCache;
	bool					touched;
	bool					isTranslucent;
	bool					hasShadowedLight;
	bool					hasMoments;
	bool					hasAmbientLight;
	bool					hasDirectLight;
	bool					anyClippedLink;
	uint32_t				projFilters;	// bit per VK_CLUSTERED_PROJ_FILTER_* its lights use
	uint32_t				pointFilters;	// bit per VK_CLUSTERED_POINT_FILTER_* its lights use
	vkClusteredLinkBounds_t	bounds;
	const drawSurf_t *		soleLink;		// the light's own surface while it is the only one
	int						firstLink;		// into vkClusteredLinks, -1 = none
	uint32_t				lightMask[ VK_CLUSTERED_MASK_WORDS ];
	uint32_t				localShadowMask[ VK_CLUSTERED_MASK_WORDS ];
};

struct vkClusteredDrawItem_t {
	const drawSurf_t *	surf;
	VkPipeline			pipeline;
	VkPipeline			indirectPipeline;
	VkDescriptorSet		sets[ 4 ];
	unsigned int		imageHandles[ 4 ];
	VkBuffer			vertBuf;
	VkDeviceSize		vertOff;
	VkBuffer			idxBuf;
	VkDeviceSize		idxOff;
	uint32_t			drawIndexCount;
	int					rawIndexCount;
	int					rawVertCount;
	VkRect2D			scissor;
	VkCullModeFlags		cullMode;
	VkCompareOp			depthCompareOp;
	bool				weaponDepthRange;
	bool				mirrored;
	bool				depthBiasEnable;
	float				depthBiasConst;
	bool				depthBoundsEnable;
	float				depthBoundsMin;
	float				depthBoundsMax;
	bool				isNativePBR;
	bool				isShadowed;
	vkClusteredPush_t	push;
};

// One light on one surface, chained per surface.
struct vkClusteredLink_t {
	const drawSurf_t *	surf;
	int					lightIndex;		// into the plan's ownedViewLights
	int					chainKind;
	int					next;
};

static idList<vkClusteredLink_t> vkClusteredLinks;
static idList<vkClusteredSurfEntry_t> vkClusteredSurfTable;
static idList<int> vkClusteredSurfGeoBuckets;
static idList<int> vkClusteredSurfBuckets;
static idList<int> vkClusteredTouchedSurfs;
static idList<vkClusteredDrawItem_t> vkClusteredDrawItems;

static uint32_t VK_Clustered_HashSurfPtrKey( const viewEntity_t *space, const void *ptr,
		const idMaterial *material ) {
	uint64_t h = reinterpret_cast<uintptr_t>( space );
	h ^= ( reinterpret_cast<uintptr_t>( ptr ) * 0x9e3779b97f4a7c15ULL );
	h ^= ( reinterpret_cast<uintptr_t>( material ) * 0xbf58476d1ce4e5b9ULL );
	h ^= ( h >> 30 );
	h *= 0xbf58476d1ce4e5b9ULL;
	h ^= ( h >> 27 );
	return static_cast<uint32_t>( h );
}

/*
====================
VK_Clustered_EstimateSaving

What the lights of a view would save if their surfaces were drawn once each, in
the pixels of the cost model. It has to answer before the depth pass, so it
works from the light chains alone: the rectangles and triangle counts the
classic pass would draw with. Surfaces that KeepMultipassSurfaces would hand
back count for nothing.
====================
*/
struct vkClusteredEstimate_t {
	const viewEntity_t *	space;
	const void *			vertices;
	const idMaterial *		material;
	int						rect[ 4 ];
	float					linkPixels;
	float					loopPixels;
	int						links;
};
static idList<vkClusteredEstimate_t> vkClusteredEstimates;
static idList<int> vkClusteredEstimateBuckets;

static float VK_Clustered_EstimateSaving( const viewDef_t *viewDef, vkClusteredSurfaceCost_t &total ) {
	total = vkClusteredSurfaceCost_t();
	int links = 0;
	auto forEachLink = [&]( auto &&visit ) {
		for ( const viewLight_t *vLight = viewDef->viewLights; vLight != NULL; vLight = vLight->next ) {
			if ( vLight->lightShader == NULL || vLight->lightShader->IsFogLight()
					|| vLight->lightShader->IsBlendLight() || vLight->falloffImage == NULL ) {
				continue;
			}
			const drawSurf_t *chains[ 3 ] = { vLight->localInteractions, vLight->globalInteractions,
					r_skipTranslucent.GetBool() ? NULL : vLight->translucentInteractions };
			for ( const drawSurf_t *chain : chains ) {
				for ( const drawSurf_t *ls = chain; ls != NULL; ls = ls->nextOnLight ) {
					if ( ls->geo != NULL && ls->geo->numIndexes > 0 && ls->geo->ambientCache != NULL
							&& !ls->scissorRect.IsEmpty() ) {
						visit( ls );
					}
				}
			}
		}
	};
	forEachLink( [&]( const drawSurf_t * ) { ++links; } );
	if ( links < 2 ) {
		return 0.0f;
	}
	int buckets = 64;
	while ( buckets < links * 2 ) {
		buckets *= 2;
	}
	vkClusteredEstimates.SetNum( 0, false );
	vkClusteredEstimateBuckets.SetNum( buckets, false );
	memset( vkClusteredEstimateBuckets.Ptr(), 0xFF, buckets * sizeof( int ) );

	forEachLink( [&]( const drawSurf_t *ls ) {
		uint32_t slot = VK_Clustered_HashSurfPtrKey( ls->space, ls->geo->ambientCache, ls->material ) & ( buckets - 1 );
		int index;
		while ( ( index = vkClusteredEstimateBuckets[ slot ] ) >= 0 ) {
			const vkClusteredEstimate_t &seen = vkClusteredEstimates[ index ];
			if ( seen.space == ls->space && seen.vertices == ls->geo->ambientCache && seen.material == ls->material ) {
				break;
			}
			slot = ( slot + 1u ) & ( buckets - 1 );
		}
		const idScreenRect &r = ls->scissorRect;
		if ( index < 0 ) {
			vkClusteredEstimate_t added = {};
			added.space = ls->space;
			added.vertices = ls->geo->ambientCache;
			added.material = ls->material;
			added.rect[ 0 ] = r.x1;
			added.rect[ 1 ] = r.y1;
			added.rect[ 2 ] = r.x2;
			added.rect[ 3 ] = r.y2;
			index = vkClusteredEstimates.Append( added );
			vkClusteredEstimateBuckets[ slot ] = index;
		}
		vkClusteredEstimate_t &e = vkClusteredEstimates[ index ];
		e.rect[ 0 ] = Min( e.rect[ 0 ], static_cast<int>( r.x1 ) );
		e.rect[ 1 ] = Min( e.rect[ 1 ], static_cast<int>( r.y1 ) );
		e.rect[ 2 ] = Max( e.rect[ 2 ], static_cast<int>( r.x2 ) );
		e.rect[ 3 ] = Max( e.rect[ 3 ], static_cast<int>( r.y2 ) );
		const float pixels = static_cast<float>( r.x2 - r.x1 + 1 ) * static_cast<float>( r.y2 - r.y1 + 1 );
		const srfTriangles_t *whole = ls->geo->ambientSurface;
		const float share = whole != NULL && whole->numIndexes > ls->geo->numIndexes
				? static_cast<float>( ls->geo->numIndexes ) / static_cast<float>( whole->numIndexes ) : 1.0f;
		e.linkPixels += pixels * share;
		e.loopPixels += pixels;
		++e.links;
	} );

	const float minOverlap = r_vkClusteredMinOverlap.GetFloat();
	float saving = 0.0f;
	for ( int i = 0; i < vkClusteredEstimates.Num(); ++i ) {
		const vkClusteredEstimate_t &e = vkClusteredEstimates[ i ];
		vkClusteredSurfaceCost_t cost;
		cost.litPixels = static_cast<float>( e.rect[ 2 ] - e.rect[ 0 ] + 1 ) * static_cast<float>( e.rect[ 3 ] - e.rect[ 1 ] + 1 );
		cost.linkPixels = e.linkPixels;
		cost.loopPixels = e.loopPixels;
		cost.links = e.links;
		total.litPixels += cost.litPixels;
		total.linkPixels += cost.linkPixels;
		total.loopPixels += cost.loopPixels;
		total.links += cost.links;
		if ( minOverlap > 0.0f && cost.linkPixels <= minOverlap * cost.litPixels ) {
			continue;
		}
		saving += VK_Clustered_SurfaceSaving( VK_CLUSTERED_COST_MODEL, cost );
	}
	return saving;
}

static bool VK_Clustered_AutomaticWants( const viewDef_t *viewDef ) {
	if ( !VK_Clustered_MainView( viewDef ) || VK_RayTracing_ActiveMode() > 0 ) {
		return false;
	}
	vkClusteredAutomatic_t &automatic = vkClusteredAutomatic;
	if ( !automatic.decided ) {
		automatic.decided = true;
		automatic.cost = VK_CLUSTERED_COST_MODEL.view;
		automatic.saving = VK_Clustered_EstimateSaving( viewDef, automatic.total );
		automatic.wanted = automatic.governor.Frame( automatic.cost, automatic.saving );
		automatic.running = automatic.wanted && automatic.pipelinesReady;
	}
	return automatic.running;
}

static bool VK_Clustered_UseSubgroups( void ) {
	const int wanted = r_vkClusteredSubgroup.GetInteger();
	return wanted > 0 || ( wanted < 0 && vkCtx.deviceProperties.vendorID != 0x10DEu );
}

// The specialization every draw of a view shares.
static uint32_t VK_Clustered_ViewSpecFlags( bool contactShadows, bool debugView ) {
	const VkFormat colorFormat = VK_Exec_ActiveColorFormat();
	const bool eightBits = colorFormat == VK_FORMAT_B8G8R8A8_UNORM || colorFormat == VK_FORMAT_R8G8B8A8_UNORM;
	return ( ( eightBits && VK_Clustered_Tuned( VK_CLUSTERED_TUNE_PASS_ROUNDING ) ) ? VK_CLUSTERED_SPEC_PASS_ROUNDING : 0u )
			| ( contactShadows ? VK_CLUSTERED_SPEC_CONTACT_SHADOWS : 0u )
			| ( ( !debugView && VK_Clustered_Tuned( VK_CLUSTERED_TUNE_DISCARD_UNLIT ) )
				? VK_CLUSTERED_SPEC_DISCARD_UNLIT : 0u )
			| ( VK_Clustered_UseSubgroups() ? VK_CLUSTERED_SPEC_USE_SUBGROUP : 0u );
}

// The variant that draws every surface: each filter and effect chosen at run time.
static const uint32_t VK_CLUSTERED_SPEC_GENERAL = VK_CLUSTERED_SPEC_PROJ_SHADOW | VK_CLUSTERED_SPEC_POINT_SHADOW
		| VK_CLUSTERED_SPEC_MOMENTS | VK_CLUSTERED_SPEC_CONTACT_SHADOWS | VK_CLUSTERED_SPEC_EXTRAS
		| VK_CLUSTERED_SPEC_LIGHT_SHAPING;

static VkPipeline VK_Clustered_Pipeline( bool usePBR, bool indirect, uint32_t flags,
		uint32_t projFilter, uint32_t pointFilter, uint32_t debugMode, bool background ) {
	if ( indirect ) {
		return VK_Exec_CreateClusteredInteractionPipeline(
				VK_GpuDriven_GetClusteredIndirectVert(),
				usePBR ? VK_GpuDriven_GetClusteredPBRIndirectFrag( false ) : VK_GpuDriven_GetClusteredClassicIndirectFrag( false ),
				usePBR ? VK_GpuDriven_GetClusteredPBRIndirectFrag( true ) : VK_GpuDriven_GetClusteredClassicIndirectFrag( true ),
				vkClustered.indirectGraphicsPipelineLayout, usePBR,
				flags, projFilter, pointFilter, debugMode, true, background );
	}
	return VK_Exec_CreateClusteredInteractionPipeline(
			vkClustered.vertModule,
			usePBR ? vkClustered.pbrFragModule : vkClustered.classicFragModule,
			usePBR ? vkClustered.pbrHdrFragModule : vkClustered.classicHdrFragModule,
			vkClustered.graphicsPipelineLayout, usePBR,
			flags, projFilter, pointFilter, debugMode, false, background );
}

/*
====================
VK_Clustered_WarmAutomatic

The automatic mode may not cost a hitch when it starts. So once it would pay,
the general pipelines for the view's target are built in the background, and it
starts when they are ready; where it never pays it allocates nothing. Called
with that target active, from every main view that lights classically.
====================
*/
void VK_Clustered_WarmAutomatic( const viewDef_t *viewDef ) {
	vkClusteredAutomatic_t &automatic = vkClusteredAutomatic;
	if ( r_vkClusteredForwardPlus.GetInteger() != 1 || !automatic.decided || !automatic.wanted
			|| !VK_Clustered_MainView( viewDef ) || !VK_Clustered_EnsureInit() ) {
		return;
	}
	const uint32_t flags = VK_CLUSTERED_SPEC_GENERAL
			| VK_Clustered_ViewSpecFlags( true, false );
	const bool indirect = VK_GpuDriven_Active() && VK_Clustered_EnsureIndirectInit();
	bool ready = true;
	for ( int variant = 0; variant < ( indirect ? 4 : 2 ); ++variant ) {
		ready = VK_Clustered_Pipeline( ( variant & 1 ) != 0, variant >= 2, flags, VK_CLUSTERED_PROJ_FILTER_GENERAL,
				VK_CLUSTERED_POINT_FILTER_GENERAL, 0u, true ) != VK_NULL_HANDLE && ready;
	}
	automatic.pipelinesReady = ready;
}

static bool VK_Clustered_ResolveFallbackBlackEntry( VkDescriptorImageInfo &outInfo ) {
	if ( globalImages == NULL || globalImages->blackImage == NULL ) {
		return false;
	}
	const unsigned int h = globalImages->blackImage->GetDeviceHandle();
	if ( VK_Exec_ImageDescriptor( h, true ) == VK_NULL_HANDLE ) {
		return false;
	}
	const vkImageEntry_t *entry = VK_Image_GetEntry( h );
	if ( entry == NULL || entry->view == VK_NULL_HANDLE || entry->sampler == VK_NULL_HANDLE ) {
		return false;
	}
	outInfo.sampler = entry->sampler;
	outInfo.imageView = entry->view;
	outInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	return true;
}

// Where a surface may be drawn at all, in the view's own pixels.
static idScreenRect VK_Clustered_SurfaceRect( const viewDef_t *viewDef, const drawSurf_t *surf ) {
	return ( r_useScissor.GetBool() && !surf->scissorRect.IsEmpty() ) ? surf->scissorRect : viewDef->scissor;
}

/*
====================
VK_Clustered_KeepMultipassSurfaces

One draw for all the lights of a surface pays where their areas overlap: the
surface is shaded once instead of once per light. Where they do not, the shared
draw covers the same pixels with a costlier shader, so those surfaces go back
to the classic pass, light by light. Returns the number of links moved.
====================
*/
static int VK_Clustered_KeepMultipassSurfaces( const viewDef_t *viewDef, vkClusteredViewPlan_t &plan, int &surfaces ) {
	surfaces = 0;
	const float minOverlap = r_vkClusteredMinOverlap.GetFloat();
	if ( minOverlap <= 0.0f || r_vkClusteredDebug.GetInteger() > 0 ) {
		return 0;
	}
	int moved = 0;
	int kept = 0;
	for ( int ti = 0; ti < vkClusteredTouchedSurfs.Num(); ++ti ) {
		vkClusteredSurfEntry_t &ent = vkClusteredSurfTable[ vkClusteredTouchedSurfs[ ti ] ];
		bool classic = ent.bounds.count == 1 && minOverlap >= 1.0f;
		if ( !classic && ent.bounds.count > 1 ) {
			const idScreenRect surfRect = VK_Clustered_SurfaceRect( viewDef, ent.surf );
			int rect[ 4 ] = { surfRect.x1, surfRect.y1, surfRect.x2, surfRect.y2 };
			if ( VK_Clustered_LinkBoundsNarrow( ent.bounds, rect ) ) {
				const float litPixels = VK_Clustered_SharedPixels( rect, rect[ 0 ], rect[ 1 ], rect[ 2 ], rect[ 3 ] );
				float linkPixels = 0.0f;
				for ( int li = ent.firstLink; li >= 0; li = vkClusteredLinks[ li ].next ) {
					const drawSurf_t *ls = vkClusteredLinks[ li ].surf;
					float pixels = ( !r_useScissor.GetBool() || ls->scissorRect.IsEmpty() ) ? litPixels
							: VK_Clustered_SharedPixels( rect, ls->scissorRect.x1, ls->scissorRect.y1,
								ls->scissorRect.x2, ls->scissorRect.y2 );
					if ( ls->pbrLightGeo == NULL && ls->geo->numIndexes < ent.surf->geo->numIndexes ) {
						pixels *= static_cast<float>( ls->geo->numIndexes ) / static_cast<float>( ent.surf->geo->numIndexes );
					}
					linkPixels += pixels;
				}
				classic = linkPixels <= minOverlap * litPixels;
			}
		}
		if ( !classic ) {
			vkClusteredTouchedSurfs[ kept++ ] = vkClusteredTouchedSurfs[ ti ];
			continue;
		}
		ent.touched = false;
		++surfaces;
		for ( int li = ent.firstLink; li >= 0; li = vkClusteredLinks[ li ].next ) {
			const vkClusteredLink_t &link = vkClusteredLinks[ li ];
			vkClusteredFallbackSurf_t fb;
			fb.vLight = plan.ownedViewLights[ link.lightIndex ];
			fb.surf = link.surf;
			fb.chainKind = link.chainKind;
			fb.lightIndex = link.lightIndex;
			plan.residualSurfaces.Append( fb );
			++moved;
		}
	}
	vkClusteredTouchedSurfs.SetNum( kept, false );
	return moved;
}

bool VK_Clustered_DrawPreparedView( const viewDef_t *viewDef,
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
		int &outNativePBRDrawCount ) {
	outDrawCount = 0;
	outShadowDrawCount = 0;
	outShadowLightCount = 0;
	outNativePBRDrawCount = 0;

	if ( !plan.active || viewDef == NULL || !vkClustered.initialized ) {
		return false;
	}
	const int slot = plan.slot;
	const uint32_t viewSlice = static_cast<uint32_t>( plan.viewSlice );
	if ( slot < 0 || slot >= VK_FRAMES_IN_FLIGHT || viewSlice >= VK_CLUSTERED_MAX_VIEWS_PER_FRAME ) {
		plan.active = false;
		return false;
	}

	// Ensure main rendering scope is active (inline compute or cached-only shadow
	// passes may have left it suspended).
	if ( !VK_Exec_MainRenderingScopeOpen() ) {
		if ( !VK_Exec_BeginMainRendering( false ) ) {
			plan.active = false;
			return false;
		}
	}

	VkDescriptorImageInfo blackFallbackInfo;
	if ( !VK_Clustered_ResolveFallbackBlackEntry( blackFallbackInfo ) ) {
		plan.active = false;
		return false;
	}

	const VkDescriptorSet specTableSet = VK_Exec_ImageDescriptor(
			globalImages->specularTableImage->GetDeviceHandle(), true );
	if ( specTableSet == VK_NULL_HANDLE ) {
		plan.active = false;
		return false;
	}

	const int fbHeight = VK_Exec_ActiveFramebufferHeight();
	const int vpX = viewDef->viewport.x1;
	const int vpYGL = viewDef->viewport.y1;
	const int vpW = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int vpH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	if ( vpW <= 0 || vpH <= 0 ) {
		plan.active = false;
		return false;
	}

	// 1. Pack lights + shadow records + bindless cookies/shadow views.
	//    Any light whose shadow pass was dropped by VK_ShadowMap_RenderAtlas or
	//    whose cookies/shadow descriptors exceed bindless capacity is cleanly
	//    dropped back to classic multipass.
	vkClusteredLightGpu_t *lightsDst = reinterpret_cast<vkClusteredLightGpu_t *>(
			static_cast<unsigned char *>( vkClustered.lightsBuffers[ slot ].mapped )
			+ viewSlice * vkClustered.lightsSliceStride );
	vkClusteredShadowGpu_t *shadowsDst = reinterpret_cast<vkClusteredShadowGpu_t *>(
			static_cast<unsigned char *>( vkClustered.shadowsBuffers[ slot ].mapped )
			+ viewSlice * vkClustered.shadowsSliceStride );

	static vkClusteredBindlessTable_t bindless;
	bindless.Reset();
	uint32_t shadowCount = 0u;
	bool viewHasAmbientLight = false;
	// What the fragment shader needs for each shadow record, and the records of
	// each light, kept here because the mapped record buffer is write-combined.
	vkClusteredShadowTraits_t shadowTraits[ VK_CLUSTERED_MAX_SHADOWS ];
	int lightLocalShadow[ VK_CLUSTERED_MAX_LIGHTS ];
	int lightGlobalShadow[ VK_CLUSTERED_MAX_LIGHTS ];
	bool lightIsAmbient[ VK_CLUSTERED_MAX_LIGHTS ];
	memset( lightIsAmbient, 0, sizeof( lightIsAmbient ) );

	// Process lights grouped by unique viewLight_t owner so shadow descriptors
	// and cookie checks are atomic per viewLight_t.
	for ( int i = 0; i < plan.lightCount; ) {
		const viewLight_t *vLight = plan.lightStageOwners[ i ];
		int groupEnd = i + 1;
		while ( groupEnd < plan.lightCount && plan.lightStageOwners[ groupEnd ] == vLight ) {
			++groupEnd;
		}
		if ( vLight == NULL || !plan.lightStageActive[ i ] ) {
			i = groupEnd;
			continue;
		}

		// Verify final post-RenderAtlas shadow state for this light.
		// Snapshot bindless/shadow state so a partial lightDrop rolls back atomically.
		const uint32_t savedShadowCount = shadowCount;
		const uint32_t savedCookieCount = bindless.cookieCount;
		const uint32_t savedProjCount = bindless.projCount;
		const uint32_t savedPointCount = bindless.pointCount;

		int localShadowIdx = -1;
		int globalShadowIdx = -1;
		bool lightDrop = false;

		const bool hasGlobalCasters = vLight->globalShadows != NULL
				|| vLight->globalShadowMapCasters != NULL
				|| vLight->globalShadowMapDynamicCasters != NULL;
		const bool hasLocalCasters = vLight->localShadows != NULL
				|| vLight->localShadowMapCasters != NULL
				|| vLight->localShadowMapDynamicCasters != NULL;
		const bool wantsShadow = r_shadows.GetBool()
				&& vLight->lightShader->LightCastsShadows()
				&& ( vLight->lightDef == NULL || !vLight->lightDef->parms.noShadows )
				&& !( vLight->shadowMapFade >= 0.999f )
				&& ( hasGlobalCasters || hasLocalCasters );

		if ( wantsShadow && shadowPassPrepared ) {
			const vkShadowLightState_t *shState = VK_ShadowMap_LightState( vLight );
			const vkShadowPassState_t *localPass = shState != NULL
					? VK_ShadowMap_PassState( shState, VK_SHADOW_RECEIVER_LOCAL ) : NULL;
			const vkShadowPassState_t *globalPass = shState != NULL
					? VK_ShadowMap_PassState( shState, VK_SHADOW_RECEIVER_GLOBAL ) : NULL;

			if ( vLight->localInteractions != NULL && hasGlobalCasters ) {
				if ( localPass == NULL ) {
					lightDrop = true;
				} else {
					localShadowIdx = VK_Clustered_PackShadowRecord( viewDef, shState, localPass,
							bindless, shadowsDst, shadowCount, shadowTraits );
					if ( localShadowIdx < 0 ) {
						lightDrop = true;
					}
				}
			}
			if ( !lightDrop && ( vLight->globalInteractions != NULL
					|| ( vLight->translucentInteractions != NULL && r_shadowMapTranslucentReceivers.GetBool() ) ) ) {
				if ( globalPass == NULL ) {
					lightDrop = true;
				} else if ( localPass != NULL && localShadowIdx >= 0
						&& globalPass == localPass ) {
					globalShadowIdx = localShadowIdx;
				} else {
					globalShadowIdx = VK_Clustered_PackShadowRecord( viewDef, shState, globalPass,
							bindless, shadowsDst, shadowCount, shadowTraits );
					if ( globalShadowIdx < 0 ) {
						lightDrop = true;
					}
				}
			}
		} else if ( wantsShadow && !shadowPassPrepared ) {
			// Shadow atlas render failed: drop shadowed light to classic fallback.
			lightDrop = true;
		}

		const int falloffCookieIdx = !lightDrop ? bindless.RegisterCookie( vLight->falloffImage ) : -1;
		if ( falloffCookieIdx < 0 ) {
			lightDrop = true;
		}

		int projCookieIndices[ 16 ];
		bool projClampZero[ 16 ];
		if ( !lightDrop ) {
			for ( int k = i; k < groupEnd; ++k ) {
				const shaderStage_t *st = vLight->lightShader->GetStage( plan.lightStageIndices[ k ] );
				idImage *projImg = vLight->profileImage != NULL ? vLight->profileImage : ( st != NULL ) ? st->texture.image : NULL;
				const int pIdx = ( projImg != NULL ) ? bindless.RegisterCookie( projImg ) : -1;
				if ( pIdx < 0 ) {
					lightDrop = true;
					break;
				}
				projCookieIndices[ k - i ] = pIdx;
				projClampZero[ k - i ] = ( projImg->GetRepeat() == TR_CLAMP_TO_ZERO );
			}
		}

		if ( lightDrop ) {
			shadowCount = savedShadowCount;
			bindless.cookieCount = savedCookieCount;
			bindless.projCount = savedProjCount;
			bindless.pointCount = savedPointCount;
			plan.DropLight( vLight );
			i = groupEnd;
			continue;
		}
		if ( localShadowIdx >= 0 || globalShadowIdx >= 0 ) {
			++outShadowLightCount;
		}

		const bool isAmbient = vLight->lightShader->IsAmbientLight();
		if ( isAmbient ) {
			viewHasAmbientLight = true;
		}
		uint32_t baseLightFlags = 0u;
		if ( isAmbient ) { baseLightFlags |= VK_CLUSTERED_LIGHT_FLAG_AMBIENT; }
		if ( vLight->noSpecular ) { baseLightFlags |= VK_CLUSTERED_LIGHT_FLAG_NO_SPECULAR; }
		if ( vLight->parallel ) { baseLightFlags |= VK_CLUSTERED_LIGHT_FLAG_PARALLEL; }
		if ( vLight->pointLight ) { baseLightFlags |= VK_CLUSTERED_LIGHT_FLAG_POINT; }
		if ( vLight->lightShader->LightEffectsBackSides() ) {
			baseLightFlags |= VK_CLUSTERED_LIGHT_FLAG_BACKSIDES;
		}
		if ( R_LightDrawsByDirection( vLight ) ) { baseLightFlags |= VK_CLUSTERED_LIGHT_FLAG_BY_DIRECTION; }
		if ( vLight->falloffImage != NULL && vLight->falloffImage->GetRepeat() == TR_CLAMP_TO_ZERO ) {
			baseLightFlags |= VK_CLUSTERED_LIGHT_FLAG_FALLOFF_CLAMP_ZERO;
		}
		if ( vLight->lightShader->LightCastsShadows() && !isAmbient
				&& ( vLight->lightDef == NULL || !vLight->lightDef->parms.noShadows )
				&& contactShadowsViewActive ) {
			baseLightFlags |= VK_CLUSTERED_LIGHT_FLAG_CONTACT_SHADOW;
		}

		float csLightView[ 4 ] = { 0.0f, 0.0f, 0.0f, 0.0f };
		if ( ( baseLightFlags & VK_CLUSTERED_LIGHT_FLAG_CONTACT_SHADOW ) != 0u ) {
			idVec3 lightPosOrDir = vLight->globalLightOrigin;
			if ( vLight->parallel ) {
				const idVec3 refOrigin = vLight->lightDef != NULL
						? vLight->lightDef->parms.origin : viewDef->renderView.vieworg;
				lightPosOrDir = vLight->globalLightOrigin - refOrigin;
			}
			openq4::material_lighting::ContactShadowsPackViewLight(
					viewDef->worldSpace.modelViewMatrix,
					lightPosOrDir.ToFloatPtr(),
					vLight->parallel,
					csLightView );
		}

		// Pixel-exact GL bottom-left scissor rectangle for this light.
		float scissorPx[ 4 ];
		if ( r_useScissor.GetBool() && !vLight->scissorRect.IsEmpty() ) {
			scissorPx[ 0 ] = static_cast<float>( vpX + vLight->scissorRect.x1 );
			scissorPx[ 1 ] = static_cast<float>( vpYGL + vLight->scissorRect.y1 );
			scissorPx[ 2 ] = static_cast<float>( vpX + vLight->scissorRect.x2 );
			scissorPx[ 3 ] = static_cast<float>( vpYGL + vLight->scissorRect.y2 );
		} else {
			scissorPx[ 0 ] = static_cast<float>( vpX );
			scissorPx[ 1 ] = static_cast<float>( vpYGL );
			scissorPx[ 2 ] = static_cast<float>( vpX + vpW - 1 );
			scissorPx[ 3 ] = static_cast<float>( vpYGL + vpH - 1 );
		}

		const float *lightRegs = vLight->shaderRegisters;
		const uint32_t shPacked = static_cast<uint32_t>( localShadowIdx + 1 )
				| ( static_cast<uint32_t>( globalShadowIdx + 1 ) << 16u );

		for ( int k = i; k < groupEnd; ++k ) {
			const shaderStage_t *st = vLight->lightShader->GetStage( plan.lightStageIndices[ k ] );
			idPlane worldProj[ 4 ];
			for ( int p = 0; p < 4; ++p ) {
				worldProj[ p ] = vLight->lightProject[ p ];
			}
			if ( st->texture.hasMatrix && vLight->profileImage == NULL ) {
				float texMat[ 16 ];
				RB_GetShaderTextureMatrix( lightRegs, &st->texture, texMat );
				RB_BakeTextureMatrixIntoTexgen( worldProj, texMat );
			}

			uint32_t stageLightFlags = baseLightFlags;
			if ( projClampZero[ k - i ] ) {
				stageLightFlags |= VK_CLUSTERED_LIGHT_FLAG_PROJ_CLAMP_ZERO;
			}

			vkClusteredLightGpu_t &lg = lightsDst[ k ];
			memset( &lg, 0, sizeof( lg ) );
			lg.worldOriginRadius[ 0 ] = vLight->globalLightOrigin.x;
			lg.worldOriginRadius[ 1 ] = vLight->globalLightOrigin.y;
			lg.worldOriginRadius[ 2 ] = vLight->globalLightOrigin.z;
			lg.colorAndFlags[ 0 ] = backEnd.lightScale * lightRegs[ st->color.registers[ 0 ] ];
			lg.colorAndFlags[ 1 ] = backEnd.lightScale * lightRegs[ st->color.registers[ 1 ] ];
			lg.colorAndFlags[ 2 ] = backEnd.lightScale * lightRegs[ st->color.registers[ 2 ] ];
			lg.colorAndFlags[ 3 ] = lightRegs[ st->color.registers[ 3 ] ];
			memcpy( lg.lightProjS, worldProj[ 0 ].ToFloatPtr(), sizeof( lg.lightProjS ) );
			memcpy( lg.lightProjT, worldProj[ 1 ].ToFloatPtr(), sizeof( lg.lightProjT ) );
			memcpy( lg.lightProjQ, worldProj[ 2 ].ToFloatPtr(), sizeof( lg.lightProjQ ) );
			memcpy( lg.lightFalloffS, worldProj[ 3 ].ToFloatPtr(), sizeof( lg.lightFalloffS ) );
			memcpy( lg.scissorPx, scissorPx, sizeof( lg.scissorPx ) );
			memcpy( lg.csLightView, csLightView, sizeof( lg.csLightView ) );
			lg.meta[ 0 ] = static_cast<uint32_t>( falloffCookieIdx )
					| ( static_cast<uint32_t>( projCookieIndices[ k - i ] ) << 16u );
			lg.meta[ 1 ] = shPacked;
			lg.meta[ 2 ] = stageLightFlags;
			lg.meta[ 3 ] = static_cast<uint32_t>( vLight->lightShader->Spectrum() );

			lightLocalShadow[ k ] = localShadowIdx;
			lightGlobalShadow[ k ] = globalShadowIdx;
			lightIsAmbient[ k ] = isAmbient;
		}
		i = groupEnd;
	}

	if ( plan.ownedViewLights.Num() == 0 ) {
		plan.active = false;
		return false;
	}

	// 2. Build open-addressed lookup table over viewDef->drawSurfs for exact
	//    surface deduplication and portal/area/entity/localShadow mask linking.
	const int numDrawSurfs = viewDef->numDrawSurfs;
	drawSurf_t **drawSurfs = (drawSurf_t **)viewDef->drawSurfs;
	int bucketCap = 64;
	while ( bucketCap < numDrawSurfs * 2 ) {
		bucketCap <<= 1;
	}
	const uint32_t bucketMask = static_cast<uint32_t>( bucketCap - 1 );
	vkClusteredSurfGeoBuckets.SetNum( bucketCap, false );
	memset( vkClusteredSurfGeoBuckets.Ptr(), 0xff, static_cast<size_t>( bucketCap ) * sizeof( int ) );
	vkClusteredSurfBuckets.SetNum( bucketCap, false );
	memset( vkClusteredSurfBuckets.Ptr(), 0xff, static_cast<size_t>( bucketCap ) * sizeof( int ) );
	vkClusteredSurfTable.SetNum( 0, false );
	vkClusteredTouchedSurfs.SetNum( 0, false );
	vkClusteredLinks.SetNum( 0, false );

	for ( int si = 0; si < numDrawSurfs; ++si ) {
		const drawSurf_t *ds = drawSurfs[ si ];
		if ( ds == NULL || ds->geo == NULL || ds->space == NULL || ds->material == NULL
				|| ds->shaderRegisters == NULL ) {
			continue;
		}
		if ( ds->geo->ambientCache == NULL || ds->geo->numIndexes <= 0
				|| ( ds->geo->indexes == NULL && ds->geo->indexCache == NULL ) ) {
			continue;
		}
		if ( !ds->material->ReceivesLighting() ) {
			continue;
		}
		if ( VK_Interactions_IsPBRTransparentOwned( ds )
				|| VK_Interactions_MaterialNeedsAuthoredOrCustom( ds ) ) {
			continue;
		}
		// Reject rare separate-AO non-ORM PBR surfaces when view contains an
		// ambient light so Set 3 never conflicts between roughness and AO.
		if ( viewHasAmbientLight && ds->material->HasPBR() ) {
			vkClusteredPBRDirectInfo_t pbrCheck;
			if ( VK_Interactions_ExtractClusteredPBR( ds, pbrCheck, false )
					&& pbrCheck.eligible && pbrCheck.aoImage != NULL
					&& ( pbrCheck.dataFlags & 1 ) == 0 ) {
				continue;
			}
		}

		const srfTriangles_t *baseGeo = ( ds->geo->ambientSurface != NULL )
				? ds->geo->ambientSurface : ds->geo;

		// Primary insert on (space, baseGeo, material).
		int entryIdx = -1;
		uint32_t geoSlot = VK_Clustered_HashSurfPtrKey( ds->space, baseGeo, ds->material ) & bucketMask;
		for ( int probe = 0; probe < bucketCap; ++probe ) {
			const int existing = vkClusteredSurfGeoBuckets[ geoSlot ];
			if ( existing < 0 ) {
				entryIdx = vkClusteredSurfTable.Num();
				vkClusteredSurfEntry_t &ent = vkClusteredSurfTable.Alloc();
				memset( &ent, 0, sizeof( ent ) );
				ent.surf = ds;
				ent.baseGeo = baseGeo;
				ent.firstLink = -1;
				ent.isTranslucent = ( ds->material->Coverage() == MC_TRANSLUCENT );
				vkClusteredSurfGeoBuckets[ geoSlot ] = entryIdx;
				break;
			}
			vkClusteredSurfEntry_t &e = vkClusteredSurfTable[ existing ];
			if ( e.surf->space == ds->space
					&& e.baseGeo == baseGeo
					&& e.surf->material == ds->material ) {
				e.ambiguousGeo = true;
				entryIdx = existing;
				break;
			}
			geoSlot = ( geoSlot + 1u ) & bucketMask;
		}
		if ( entryIdx < 0 ) {
			continue;
		}

		// Secondary index on (space, ambientCache, material) for deforms without ambientSurface.
		uint32_t slotIdx = VK_Clustered_HashSurfPtrKey( ds->space, ds->geo->ambientCache, ds->material ) & bucketMask;
		for ( int probe = 0; probe < bucketCap; ++probe ) {
			const int existing = vkClusteredSurfBuckets[ slotIdx ];
			if ( existing < 0 ) {
				vkClusteredSurfBuckets[ slotIdx ] = entryIdx;
				break;
			}
			vkClusteredSurfEntry_t &e = vkClusteredSurfTable[ existing ];
			if ( e.surf->space == ds->space
					&& e.surf->geo->ambientCache == ds->geo->ambientCache
					&& e.surf->material == ds->material ) {
				e.ambiguousCache = true;
				vkClusteredSurfTable[ entryIdx ].ambiguousCache = true;
				break;
			}
			slotIdx = ( slotIdx + 1u ) & bucketMask;
		}
	}

	auto findSurfEntry = [&]( const drawSurf_t *lightSurf, bool wantTranslucent ) -> int {
		if ( lightSurf == NULL || lightSurf->geo == NULL || lightSurf->space == NULL
				|| lightSurf->material == NULL || lightSurf->geo->ambientCache == NULL ) {
			return -1;
		}
		const srfTriangles_t *baseGeo = ( lightSurf->geo->ambientSurface != NULL )
				? lightSurf->geo->ambientSurface : lightSurf->geo;
		uint32_t geoSlot = VK_Clustered_HashSurfPtrKey(
				lightSurf->space, baseGeo, lightSurf->material ) & bucketMask;
		for ( int probe = 0; probe < bucketCap; ++probe ) {
			const int idx = vkClusteredSurfGeoBuckets[ geoSlot ];
			if ( idx < 0 ) {
				break;
			}
			const vkClusteredSurfEntry_t &e = vkClusteredSurfTable[ idx ];
			if ( e.surf->space == lightSurf->space
					&& e.baseGeo == baseGeo
					&& e.surf->material == lightSurf->material ) {
				if ( e.ambiguousGeo || e.isTranslucent != wantTranslucent
						|| e.surf->shaderRegisters != lightSurf->shaderRegisters ) {
					return -1;
				}
				return idx;
			}
			geoSlot = ( geoSlot + 1u ) & bucketMask;
		}
		uint32_t slotIdx = VK_Clustered_HashSurfPtrKey(
				lightSurf->space, lightSurf->geo->ambientCache, lightSurf->material ) & bucketMask;
		for ( int probe = 0; probe < bucketCap; ++probe ) {
			const int idx = vkClusteredSurfBuckets[ slotIdx ];
			if ( idx < 0 ) {
				return -1;
			}
			const vkClusteredSurfEntry_t &e = vkClusteredSurfTable[ idx ];
			if ( e.surf->space == lightSurf->space
					&& e.surf->geo->ambientCache == lightSurf->geo->ambientCache
					&& e.surf->material == lightSurf->material ) {
				if ( e.ambiguousCache || e.ambiguousGeo || e.isTranslucent != wantTranslucent
						|| e.surf->shaderRegisters != lightSurf->shaderRegisters ) {
					return -1;
				}
				return idx;
			}
			slotIdx = ( slotIdx + 1u ) & bucketMask;
		}
		return -1;
	};

	// Without per-draw filters every shadowed draw compiles for all the
	// records of the view.
	uint32_t viewProjFilters = 0u;
	uint32_t viewPointFilters = 0u;
	bool viewHasMoments = false;
	for ( uint32_t s = 0u; s < shadowCount; ++s ) {
		if ( shadowTraits[ s ].kind == VK_CLUSTERED_SHADOW_KIND_POINT ) {
			viewPointFilters |= 1u << shadowTraits[ s ].filter;
		} else {
			viewProjFilters |= 1u << shadowTraits[ s ].filter;
		}
		viewHasMoments = viewHasMoments || shadowTraits[ s ].moments;
	}
	const bool perDrawFilters = VK_Clustered_Tuned( VK_CLUSTERED_TUNE_DRAW_FILTERS );
	const bool translucentShadows = r_shadowMapTranslucentReceivers.GetBool();

	uint64_t multipassLinksReplaced = 0u;
	for ( int i = 0; i < plan.lightCount; ) {
		const viewLight_t *vLight = plan.lightStageOwners[ i ];
		int groupEnd = i + 1;
		while ( groupEnd < plan.lightCount && plan.lightStageOwners[ groupEnd ] == vLight ) {
			++groupEnd;
		}
		if ( vLight == NULL || !plan.lightStageActive[ i ] ) {
			i = groupEnd;
			continue;
		}

		const int ownedIndex = plan.OwnedLightIndex( vLight );
		auto linkChain = [&]( const drawSurf_t *chain, int chainKind ) {
			const bool wantTrans = ( chainKind == 2 );
			for ( const drawSurf_t *ls = chain; ls != NULL; ls = ls->nextOnLight ) {
				const int entIdx = findSurfEntry( ls, wantTrans );
				if ( entIdx < 0 ) {
					vkClusteredFallbackSurf_t fb;
					fb.vLight = vLight;
					fb.surf = ls;
					fb.chainKind = chainKind;
					fb.lightIndex = ownedIndex;
					plan.residualSurfaces.Append( fb );
					continue;
				}
				vkClusteredSurfEntry_t &ent = vkClusteredSurfTable[ entIdx ];
				if ( !ent.touched ) {
					ent.touched = true;
					vkClusteredTouchedSurfs.Append( entIdx );
				}
				if ( ls->geo->numIndexes < ent.surf->geo->numIndexes ) {
					ent.anyClippedLink = true;
				}
				vkClusteredLink_t link;
				link.surf = ls;
				link.lightIndex = ownedIndex;
				link.chainKind = chainKind;
				link.next = ent.firstLink;
				ent.firstLink = vkClusteredLinks.Append( link );
				ent.soleLink = ent.bounds.count == 0 ? ls : NULL;
				VK_Clustered_LinkBoundsAdd( ent.bounds,
						ls->scissorRect.x1, ls->scissorRect.y1, ls->scissorRect.x2, ls->scissorRect.y2,
						vLight->scissorRect.zmin, vLight->scissorRect.zmax );
				// Every stage of a light shares its records, and the surface
				// reads the one for its ownership class.
				const int shadowIdx = chainKind == 0 ? lightLocalShadow[ i ]
						: ( chainKind == 1 || translucentShadows ) ? lightGlobalShadow[ i ] : -1;
				if ( shadowIdx >= 0 ) {
					const vkClusteredShadowTraits_t &traits = shadowTraits[ shadowIdx ];
					ent.hasShadowedLight = true;
					ent.hasMoments = ent.hasMoments || traits.moments;
					if ( traits.kind == VK_CLUSTERED_SHADOW_KIND_POINT ) {
						ent.pointFilters |= 1u << traits.filter;
					} else {
						ent.projFilters |= 1u << traits.filter;
					}
				}
				for ( int k = i; k < groupEnd; ++k ) {
					const uint32_t word = static_cast<uint32_t>( k ) >> 5u;
					const uint32_t bitMask = 1u << ( static_cast<uint32_t>( k ) & 31u );
					ent.lightMask[ word ] |= bitMask;
					if ( chainKind == 0 ) {
						ent.localShadowMask[ word ] |= bitMask;
					}
					if ( lightIsAmbient[ k ] ) { ent.hasAmbientLight = true; }
					else { ent.hasDirectLight = true; }
				}
				++multipassLinksReplaced;
			}
		};

		linkChain( vLight->localInteractions, 0 );
		linkChain( vLight->globalInteractions, 1 );
		if ( !r_skipTranslucent.GetBool() ) {
			linkChain( vLight->translucentInteractions, 2 );
		}
		i = groupEnd;
	}

	uint64_t surfacesByLinks[ 4 ] = { 0u, 0u, 0u, 0u };
	for ( int ti = 0; ti < vkClusteredTouchedSurfs.Num(); ++ti ) {
		const int links = vkClusteredSurfTable[ vkClusteredTouchedSurfs[ ti ] ].bounds.count;
		surfacesByLinks[ links <= 2 ? links - 1 : links <= 4 ? 2 : 3 ]++;
	}
	int surfacesToClassic = 0;
	multipassLinksReplaced -= static_cast<uint64_t>(
			VK_Clustered_KeepMultipassSurfaces( viewDef, plan, surfacesToClassic ) );
	plan.GroupResiduals();

	// 3. Emit per-surface clustered draw records (decomposing multi-stage
	//    classic bump/diffuse/specular tuples identically to VK_CreateSingleDrawInteractions).
	vkClusteredDrawGpu_t *drawsBase = reinterpret_cast<vkClusteredDrawGpu_t *>(
			vkClustered.drawsBuffers[ slot ].mapped );
	const uint32_t drawsStart = vkClustered.drawsUsedInSlot[ slot ];
	uint32_t drawsCursor = drawsStart;

	vkClusteredDrawItems.SetNum( 0, false );
	const bool lowerOrigin = VK_Exec_ActiveLowerOrigin();
	const bool decalViewOn = ( decalMaskImg != NULL );
	const bool enhancedCvar = r_enhancedMaterials.GetBool();
	const bool pbrDisplayReferred = VK_HDRScene_DisplayReferredTarget();
	const bool pbrSpecAA = r_vkPBRSpecularAA.GetBool();
	const bool pbrDebugActive = ( r_pbrDebug.GetInteger() != 0 );

	const uint32_t specDebugMode = ( r_vkClusteredDebug.GetInteger() > 0 ) ? 1u : 0u;
	const uint32_t baseSpecViewFlags = VK_Clustered_ViewSpecFlags( contactShadowsViewActive, specDebugMode != 0u );
	const bool automaticMode = r_vkClusteredForwardPlus.GetInteger() == 1;
	const bool wantIndirect = VK_GpuDriven_Active()
			&& !viewDef->isSubview && !viewDef->isMirror && !viewDef->obliqueNearPlane
			&& ( viewDef->renderFlags & ( RF_PORTAL_SKY | RF_INDEPENDENT_VIEW ) ) == 0
			&& !vkCtx.pipelineStatisticsEnabled
			&& VK_Clustered_EnsureIndirectInit();

	// Pipelines this view has already resolved. A view uses a handful, so a
	// linear search beats a keyed table; past the limit, further draws take the
	// general filters, which one pipeline per shadow kind covers.
	struct vkClusteredPipeEntry_t {
		uint32_t	flags;
		uint32_t	projFilter;
		uint32_t	pointFilter;
		bool		usePBR;
		bool		indirect;
		VkPipeline	pipeline;
	};
	static const int MAX_VIEW_VARIANTS = 24;
	static const int MAX_TIGHT_VARIANTS = 14;
	vkClusteredPipeEntry_t viewPipes[ MAX_VIEW_VARIANTS ];
	int viewPipeCount = 0;

	auto resolvePipeline = [&]( bool usePBR, bool indirect, uint32_t flags,
			uint32_t projFilter, uint32_t pointFilter ) -> VkPipeline {
		for ( int pass = 0; pass < 2; ++pass ) {
			for ( int i = 0; i < viewPipeCount; ++i ) {
				const vkClusteredPipeEntry_t &e = viewPipes[ i ];
				if ( e.flags == flags && e.projFilter == projFilter && e.pointFilter == pointFilter
						&& e.usePBR == usePBR && e.indirect == indirect ) {
					return e.pipeline;
				}
			}
			if ( viewPipeCount < MAX_TIGHT_VARIANTS ) {
				break;
			}
			if ( ( flags & VK_CLUSTERED_SPEC_PROJ_SHADOW ) != 0u ) { projFilter = VK_CLUSTERED_PROJ_FILTER_GENERAL; }
			if ( ( flags & VK_CLUSTERED_SPEC_POINT_SHADOW ) != 0u ) { pointFilter = VK_CLUSTERED_POINT_FILTER_GENERAL; }
		}
		VkPipeline pipe = VK_Clustered_Pipeline( usePBR, indirect, flags, projFilter, pointFilter,
				specDebugMode, automaticMode );
		if ( pipe == VK_NULL_HANDLE && automaticMode ) {
			// The worker has it now; the general one draws the same picture meanwhile.
			pipe = VK_Clustered_Pipeline( usePBR, indirect,
					VK_CLUSTERED_SPEC_GENERAL | VK_Clustered_ViewSpecFlags( true, specDebugMode != 0u ),
					VK_CLUSTERED_PROJ_FILTER_GENERAL, VK_CLUSTERED_POINT_FILTER_GENERAL, specDebugMode, false );
		}
		if ( pipe != VK_NULL_HANDLE && viewPipeCount < MAX_VIEW_VARIANTS ) {
			vkClusteredPipeEntry_t &e = viewPipes[ viewPipeCount++ ];
			e.flags = flags;
			e.projFilter = projFilter;
			e.pointFilter = pointFilter;
			e.usePBR = usePBR;
			e.indirect = indirect;
			e.pipeline = pipe;
		}
		return pipe;
	};

	const bool linkBounds = VK_Clustered_Tuned( VK_CLUSTERED_TUNE_LINK_BOUNDS );
	const bool soleLinkGeo = VK_Clustered_Tuned( VK_CLUSTERED_TUNE_SOLE_LINK_GEO );
	const bool depthBoundsWanted = linkBounds && vkCtx.depthBoundsSupported
			&& r_useDepthBoundsTest.GetBool() && r_interactionDepthBounds.GetBool()
			&& !viewDef->obliqueNearPlane;

	auto appendSurfaceDraws = [&]( bool translucentPass ) -> bool {
		for ( int ti = 0; ti < vkClusteredTouchedSurfs.Num(); ++ti ) {
			const vkClusteredSurfEntry_t &ent = vkClusteredSurfTable[ vkClusteredTouchedSurfs[ ti ] ];
			if ( ent.ambiguousGeo || ent.isTranslucent != translucentPass ) {
				continue;
			}
			const drawSurf_t *surf = ent.surf;
			const idMaterial *mat = surf->material;
			const float *surfRegs = surf->shaderRegisters;

			vkClusteredPBRDirectInfo_t pbr;
			bool isPBR = false;
			if ( mat->HasPBR() ) {
				memset( &pbr, 0, sizeof( pbr ) );
				isPBR = VK_Interactions_ExtractClusteredPBR( surf, pbr, true ) && pbr.eligible;
			}

			const bool weaponRange = VK_UsesWeaponDepthRange( surf->space );
			idScreenRect surfRect = VK_Clustered_SurfaceRect( viewDef, surf );
			// The weapon keeps its own scissor: it projects with another field
			// of view than the one the light rectangles were made with.
			if ( linkBounds && r_useScissor.GetBool() && !weaponRange ) {
				int rect[ 4 ] = { surfRect.x1, surfRect.y1, surfRect.x2, surfRect.y2 };
				if ( !VK_Clustered_LinkBoundsNarrow( ent.bounds, rect ) ) {
					continue;
				}
				surfRect.x1 = static_cast<short>( rect[ 0 ] );
				surfRect.y1 = static_cast<short>( rect[ 1 ] );
				surfRect.x2 = static_cast<short>( rect[ 2 ] );
				surfRect.y2 = static_cast<short>( rect[ 3 ] );
			}
			float boundsMin = 0.0f, boundsMax = 1.0f;
			const bool depthBounds = depthBoundsWanted && !translucentPass
					&& ent.bounds.depthUsable
					&& !surf->space->weaponDepthHack && surf->space->modelDepthHack == 0.0f
					&& VK_Clustered_InteractionDepthBounds( ent.bounds.depthMin, ent.bounds.depthMax,
						boundsMin, boundsMax );

			// With one light, its own triangles are the ones the front end found
			// in that light. A native PBR surface may carry a second list that
			// keeps triangles its normal map can still light, so it stays whole.
			const srfTriangles_t *drawGeo = surf->geo;
			if ( soleLinkGeo && ent.soleLink != NULL && ent.soleLink->geo->numIndexes > 0
					&& ent.soleLink->pbrLightGeo == NULL
					&& ( ent.soleLink->geo->indexes != NULL || ent.soleLink->geo->indexCache != NULL ) ) {
				drawGeo = ent.soleLink->geo;
			}
			VkBuffer vb = VK_NULL_HANDLE, ib = VK_NULL_HANDLE;
			VkDeviceSize vbo = 0, ibo = 0;
			if ( !VK_Exec_ResolveTriGeometry( slot, drawGeo, vb, vbo, ib, ibo ) ) {
				continue;
			}

			float mvp[ 16 ];
			VK_BuildSurfMVP( viewDef, surf, mvp );
			const VkRect2D scissor = VK_Exec_ComputeScissorRect( viewDef, surfRect, fbHeight, lowerOrigin );
			const bool mirrored = VK_Exec_SurfaceMirrored( surf );

			VkCullModeFlags cullMode;
			switch ( mat->GetCullType() ) {
				case CT_TWO_SIDED: cullMode = VK_CULL_MODE_NONE; break;
				case CT_BACK_SIDED: cullMode = viewDef->isMirror ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT; break;
				default: cullMode = viewDef->isMirror ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT; break;
			}
			const bool polyOffset = mat->TestMaterialFlag( MF_POLYGONOFFSET );
			const float biasConst = polyOffset ? ( r_offsetUnits.GetFloat() * mat->GetPolygonOffset() ) : 0.0f;

			// Shared space/transform fields for all tuples of this surface.
			vkClusteredDrawGpu_t baseRec;
			memset( &baseRec, 0, sizeof( baseRec ) );
			const float *mm = surf->space->modelMatrix;
			for ( int c = 0; c < 4; ++c ) {
				baseRec.modelRow0[ c ] = mm[ c * 4 + 0 ];
				baseRec.modelRow1[ c ] = mm[ c * 4 + 1 ];
				baseRec.modelRow2[ c ] = mm[ c * 4 + 2 ];
			}
			VK_Clustered_ComputeNormalRows( mm, baseRec.normalRow0, baseRec.normalRow1, baseRec.normalRow2 );
			const float *mv = surf->space->modelViewMatrix;
			baseRec.viewDepthRow[ 0 ] = -mv[ 2 ];
			baseRec.viewDepthRow[ 1 ] = -mv[ 6 ];
			baseRec.viewDepthRow[ 2 ] = -mv[ 10 ];
			baseRec.viewDepthRow[ 3 ] = -mv[ 14 ];
			memcpy( baseRec.lightMask, ent.lightMask, sizeof( baseRec.lightMask ) );
			memcpy( baseRec.localShadowMask, ent.localShadowMask, sizeof( baseRec.localShadowMask ) );

			const bool skinSSS = R_SkinSubsurfaceActiveForMaterial( mat );
			const bool celBanded = !isPBR && R_CelShadingSurfaceActive( surf );
			const bool enhanced = !isPBR && enhancedCvar && VK_Interactions_EnhancedSurfaceEligible( surf );

			uint32_t baseFlags = 0u;
			if ( isPBR ) { baseFlags |= VK_CLUSTERED_DRAW_FLAG_PBR; }
			if ( translucentPass ) { baseFlags |= VK_CLUSTERED_DRAW_FLAG_TRANSLUCENT; }
			if ( enhanced ) { baseFlags |= VK_CLUSTERED_DRAW_FLAG_ENHANCED; }
			if ( skinSSS ) { baseFlags |= VK_CLUSTERED_DRAW_FLAG_SKIN_SSS; }
			if ( decalViewOn ) { baseFlags |= VK_CLUSTERED_DRAW_FLAG_DECAL_SURFACE; }
			if ( contactShadowsViewActive ) { baseFlags |= VK_CLUSTERED_DRAW_FLAG_CONTACT_SHADOWS; }
			const idRenderEntityLocal *entDef = surf->space->entityDef;
			const bool entityIncludesBackFaces = entDef != NULL
					&& ( entDef->parms.noSelfShadow || entDef->parms.noShadow );
			if ( r_lightAllBackFaces.GetBool() || mat->ReceivesLightingOnBackSides()
					|| mat->GetCullType() == CT_TWO_SIDED || entityIncludesBackFaces
					|| weaponRange || !ent.anyClippedLink || drawGeo != surf->geo ) {
				baseFlags |= VK_CLUSTERED_DRAW_FLAG_BACKSIDES;
			}
			if ( isPBR && pbrDebugActive ) { baseFlags |= VK_CLUSTERED_DRAW_FLAG_PBR_DEBUG; }
			if ( weaponRange ) { baseFlags |= VK_CLUSTERED_DRAW_FLAG_WEAPON_DEPTH; }
			if ( celBanded ) { baseFlags |= VK_CLUSTERED_DRAW_FLAG_CEL_BANDED; }
			if ( VK_Clustered_IsNonOrthonormalModelMatrix( mm ) ) {
				baseFlags |= VK_CLUSTERED_DRAW_FLAG_NON_ORTHO;
			}

			if ( celBanded ) {
				baseRec.celParams[ 0 ] = 1.0f;
				baseRec.celParams[ 1 ] = static_cast<float>( R_CelBandCount() );
				baseRec.celParams[ 2 ] = r_celShadingSpecular.GetBool() ? 1.0f : 0.0f;
				baseRec.celParams[ 3 ] = R_CelBandSoftness();
			}
			baseRec.vcAndSurfaceParams[ 2 ] = weaponRange ? 2.0f : 1.0f;
			baseRec.vcAndSurfaceParams[ 3 ] = pbrDisplayReferred ? 1.0f : 0.0f;
			baseRec.flagsAndMeta[ 1 ] = static_cast<uint32_t>( mat->Spectrum() );
			baseRec.flagsAndMeta[ 2 ] = pbrSpecAA ? 1u : 0u;

			// Helper to emit one (bump, diffuse, specular) tuple draw.
			struct tupleState_t {
				idImage *	bumpImage;
				idImage *	diffuseImage;
				idImage *	specularImage;
				idVec4		bumpMatrix[ 2 ];
				idVec4		diffuseMatrix[ 2 ];
				idVec4		specularMatrix[ 2 ];
				float		diffuseColor[ 4 ];
				float		specularColor[ 4 ];
				idVec4		flatDiffuseParams;
				stageVertexColor_t vertexColor;
			} tup;
			memset( &tup, 0, sizeof( tup ) );
			tup.vertexColor = SVC_IGNORE;

			auto emitTuple = [&]( bool allowPBRTuple ) -> bool {
				if ( tup.bumpImage == NULL ) {
					return true;
				}
				idImage *bumpImg = ( r_skipBump.GetBool() ) ? globalImages->flatNormalMap : tup.bumpImage;
				idImage *diffImg = ( tup.diffuseImage == NULL || r_skipDiffuse.GetBool() )
						? globalImages->blackImage : tup.diffuseImage;
				idImage *specImg = ( tup.specularImage == NULL || r_skipSpecular.GetBool() )
						? globalImages->blackImage : tup.specularImage;
				float dCol[ 4 ] = { tup.diffuseColor[ 0 ], tup.diffuseColor[ 1 ], tup.diffuseColor[ 2 ], tup.diffuseColor[ 3 ] };
				float sCol[ 4 ] = { tup.specularColor[ 0 ], tup.specularColor[ 1 ], tup.specularColor[ 2 ], tup.specularColor[ 3 ] };
				if ( specImg == globalImages->blackImage ) {
					sCol[ 0 ] = sCol[ 1 ] = sCol[ 2 ] = sCol[ 3 ] = 0.0f;
				}
				const bool hasDiff = ( dCol[ 0 ] > 0.0f || dCol[ 1 ] > 0.0f || dCol[ 2 ] > 0.0f )
						&& diffImg != globalImages->blackImage;
				const bool hasSpec = ( sCol[ 0 ] > 0.0f || sCol[ 1 ] > 0.0f || sCol[ 2 ] > 0.0f )
						&& specImg != globalImages->blackImage;
				if ( !hasDiff && !hasSpec ) {
					return true;
				}
				if ( drawsCursor >= VK_CLUSTERED_MAX_DRAWS_PER_SLOT ) {
					return false;
				}

				const bool usePBR = allowPBRTuple && isPBR;
				int pbrDataFlags = usePBR ? pbr.dataFlags : 0;
				idImage *pbrDataImg = usePBR ? pbr.dataImage : NULL;
				idImage *screenAO = NULL;
				bool screenAOFlip = false;
				if ( usePBR && ent.hasAmbientLight && !ent.hasDirectLight
						&& pbr.aoImage != NULL && ( pbr.dataFlags & 1 ) == 0 ) {
					pbrDataFlags = ( pbr.dataFlags & ~4 ) | 16;
					pbrDataImg = pbr.aoImage;
				}
				if ( usePBR && ent.hasAmbientLight && pbr.metallicImage == NULL
						&& !translucentPass
						&& VK_Interactions_PostProcessSSAOField( viewDef, &screenAO, &screenAOFlip ) ) {
					pbrDataFlags |= 32 | ( screenAOFlip ? 64 : 0 );
				}

				unsigned int handle0 = globalImages->specularTableImage->GetDeviceHandle();
				VkDescriptorSet set0 = specTableSet;
				if ( usePBR && pbr.metallicImage != NULL ) {
					handle0 = pbr.metallicImage->GetDeviceHandle();
					set0 = VK_Exec_ImageDescriptorMemoized( 0, handle0, true );
				} else if ( screenAO != NULL ) {
					handle0 = screenAO->GetDeviceHandle();
					set0 = VK_Exec_ImageDescriptorMemoized( 0, handle0, true );
				}
				const unsigned int handle1 = VK_Exec_ResidentImage( usePBR ? pbr.normalImage : bumpImg, globalImages->flatNormalMap )->GetDeviceHandle();
				const unsigned int handle2 = VK_Exec_ResidentImage( usePBR ? pbr.albedoImage : diffImg, globalImages->whiteImage )->GetDeviceHandle();
				const unsigned int handle3 = VK_Exec_ResidentImage( usePBR ? pbrDataImg : specImg,
						usePBR ? pbrDataImg : globalImages->blackImage )->GetDeviceHandle();
				VkDescriptorSet set1 = VK_Exec_ImageDescriptorMemoized( 1, handle1, true );
				VkDescriptorSet set2 = VK_Exec_ImageDescriptorMemoized( 2, handle2, true );
				VkDescriptorSet set3 = VK_Exec_ImageDescriptorMemoized( 3, handle3, true );
				if ( set0 == VK_NULL_HANDLE || set1 == VK_NULL_HANDLE
						|| set2 == VK_NULL_HANDLE || set3 == VK_NULL_HANDLE ) {
					return true;
				}

				vkClusteredDrawGpu_t rec = baseRec;
				memcpy( rec.bumpMatrixS, tup.bumpMatrix[ 0 ].ToFloatPtr(), sizeof( rec.bumpMatrixS ) );
				memcpy( rec.bumpMatrixT, tup.bumpMatrix[ 1 ].ToFloatPtr(), sizeof( rec.bumpMatrixT ) );
				memcpy( rec.diffuseMatrixS, tup.diffuseMatrix[ 0 ].ToFloatPtr(), sizeof( rec.diffuseMatrixS ) );
				memcpy( rec.diffuseMatrixT, tup.diffuseMatrix[ 1 ].ToFloatPtr(), sizeof( rec.diffuseMatrixT ) );
				memcpy( rec.specularMatrixS, tup.specularMatrix[ 0 ].ToFloatPtr(), sizeof( rec.specularMatrixS ) );
				memcpy( rec.specularMatrixT, tup.specularMatrix[ 1 ].ToFloatPtr(), sizeof( rec.specularMatrixT ) );
				memcpy( rec.diffuseColor, dCol, sizeof( rec.diffuseColor ) );
				memcpy( rec.specularColor, sCol, sizeof( rec.specularColor ) );
				memcpy( rec.flatDiffuseParams, tup.flatDiffuseParams.ToFloatPtr(), sizeof( rec.flatDiffuseParams ) );

				switch ( tup.vertexColor ) {
					case SVC_MODULATE:
						rec.vcAndSurfaceParams[ 0 ] = 1.0f;
						rec.vcAndSurfaceParams[ 1 ] = 0.0f;
						break;
					case SVC_INVERSE_MODULATE:
						rec.vcAndSurfaceParams[ 0 ] = -1.0f;
						rec.vcAndSurfaceParams[ 1 ] = 1.0f;
						break;
					default:
						rec.vcAndSurfaceParams[ 0 ] = 0.0f;
						rec.vcAndSurfaceParams[ 1 ] = 1.0f;
						break;
				}
				uint32_t dFlags = baseFlags;
				if ( !usePBR ) {
					dFlags &= ~( VK_CLUSTERED_DRAW_FLAG_PBR | VK_CLUSTERED_DRAW_FLAG_PBR_DEBUG );
				}
				if ( tup.flatDiffuseParams[ 0 ] > 0.0f ) {
					dFlags |= VK_CLUSTERED_DRAW_FLAG_FLAT_DIFFUSE;
				}
				rec.flagsAndMeta[ 0 ] = dFlags;
				if ( usePBR ) {
					rec.pbrMaterialParams[ 0 ] = pbr.metallic;
					rec.pbrMaterialParams[ 1 ] = pbr.roughness;
					rec.pbrMaterialParams[ 2 ] = pbr.normalScale;
					rec.pbrMaterialParams[ 3 ] = pbr.ao;
					rec.pbrParallaxParams[ 0 ] = pbr.parallaxScale;
					rec.pbrParallaxParams[ 1 ] = pbr.parallaxBias;
					rec.pbrParallaxParams[ 2 ] = static_cast<float>( pbr.parallaxMaxSamples );
					rec.pbrParallaxParams[ 3 ] = pbr.parallaxSelfShadow ? 1.0f : 0.0f;
					rec.pbrParallaxFade[ 0 ] = pbr.parallaxFadeStart;
					rec.pbrParallaxFade[ 1 ] = pbr.parallaxFadeEnd;
					rec.pbrParallaxFade[ 2 ] = static_cast<float>( pbrDataFlags );
					rec.pbrParallaxFade[ 3 ] = static_cast<float>( pbr.normalFormat );
				}

				const bool tupleHasExtras = enhanced || skinSSS || decalViewOn || celBanded
						|| ( tup.flatDiffuseParams[ 0 ] > 0.0f );
				uint32_t specFlags = baseSpecViewFlags;
				if ( tupleHasExtras ) { specFlags |= VK_CLUSTERED_SPEC_EXTRAS; }
				if ( skinSSS || celBanded ) { specFlags |= VK_CLUSTERED_SPEC_LIGHT_SHAPING; }
				if ( ent.projFilters != 0u ) { specFlags |= VK_CLUSTERED_SPEC_PROJ_SHADOW; }
				if ( ent.pointFilters != 0u ) { specFlags |= VK_CLUSTERED_SPEC_POINT_SHADOW; }
				if ( ( ent.projFilters | ent.pointFilters ) != 0u
						&& ( perDrawFilters ? ent.hasMoments : viewHasMoments ) ) {
					specFlags |= VK_CLUSTERED_SPEC_MOMENTS;
				}
				const uint32_t projFilter = ent.projFilters == 0u ? 0u
						: VK_Clustered_ResolveProjFilter( perDrawFilters ? ent.projFilters : viewProjFilters );
				const uint32_t pointFilter = ent.pointFilters == 0u ? 0u
						: VK_Clustered_ResolvePointFilter( perDrawFilters ? ent.pointFilters : viewPointFilters );
				VkPipeline chosenPipe = resolvePipeline( usePBR, false, specFlags, projFilter, pointFilter );
				if ( chosenPipe == VK_NULL_HANDLE ) {
					return false;
				}
				VkPipeline chosenIndirectPipe = ( wantIndirect && !translucentPass && !weaponRange && !polyOffset )
						? resolvePipeline( usePBR, true, specFlags, projFilter, pointFilter )
						: VK_NULL_HANDLE;

				const uint32_t drawIdx = drawsCursor++;
				drawsBase[ drawIdx ] = rec;

				vkClusteredDrawItem_t &item = vkClusteredDrawItems.Alloc();
				item.surf = surf;
				item.pipeline = chosenPipe;
				item.indirectPipeline = chosenIndirectPipe;
				item.sets[ 0 ] = set0;
				item.sets[ 1 ] = set1;
				item.sets[ 2 ] = set2;
				item.sets[ 3 ] = set3;
				item.imageHandles[ 0 ] = handle0;
				item.imageHandles[ 1 ] = handle1;
				item.imageHandles[ 2 ] = handle2;
				item.imageHandles[ 3 ] = handle3;
				item.vertBuf = vb;
				item.vertOff = vbo;
				item.idxBuf = ib;
				item.idxOff = ibo;
				item.drawIndexCount = VK_Device_DrawIndexCount( drawGeo->numIndexes );
				item.rawIndexCount = drawGeo->numIndexes;
				item.rawVertCount = drawGeo->numVerts;
				item.scissor = scissor;
				item.cullMode = cullMode;
				item.depthCompareOp = translucentPass ? VK_COMPARE_OP_LESS_OR_EQUAL : VK_COMPARE_OP_EQUAL;
				item.weaponDepthRange = weaponRange;
				item.mirrored = mirrored;
				item.depthBiasEnable = polyOffset;
				item.depthBiasConst = biasConst;
				item.depthBoundsEnable = depthBounds;
				item.depthBoundsMin = boundsMin;
				item.depthBoundsMax = boundsMax;
				item.isNativePBR = usePBR;
				item.isShadowed = ent.hasShadowedLight;
				memcpy( item.push.mvp, mvp, sizeof( item.push.mvp ) );
				item.push.drawIndex = drawIdx;
				item.push.drawFlags = dFlags;
				item.push.pad0 = 0u;
				item.push.pad1 = 0u;
				return true;
			};

			const int stageCount = mat->GetNumStages();
			for ( int s = 0; s < stageCount; ++s ) {
				const shaderStage_t *st = mat->GetStage( s );
				switch ( st->lighting ) {
					case SL_AMBIENT:
						break;
					case SL_BUMP:
						if ( !surfRegs[ st->conditionRegister ] ) break;
						if ( !emitTuple( false ) ) return false;
						tup.diffuseImage = NULL;
						tup.specularImage = NULL;
						tup.flatDiffuseParams.Zero();
						VK_Interactions_SetDrawInteraction( st, surfRegs, &tup.bumpImage, tup.bumpMatrix, NULL );
						break;
					case SL_DIFFUSE:
						if ( !surfRegs[ st->conditionRegister ] ) break;
						if ( tup.diffuseImage != NULL ) {
							if ( !emitTuple( false ) ) return false;
						}
						VK_Interactions_SetDrawInteraction( st, surfRegs, &tup.diffuseImage,
								tup.diffuseMatrix, tup.diffuseColor );
						RB_ApplyFlatDiffuseStage( surf, &tup.diffuseImage,
								tup.diffuseColor, tup.flatDiffuseParams );
						tup.vertexColor = st->vertexColor;
						break;
					case SL_SPECULAR:
						if ( !surfRegs[ st->conditionRegister ] ) break;
						if ( tup.specularImage != NULL ) {
							if ( !emitTuple( false ) ) return false;
						}
						VK_Interactions_SetDrawInteraction( st, surfRegs, &tup.specularImage,
								tup.specularMatrix, tup.specularColor );
						tup.vertexColor = st->vertexColor;
						break;
				}
			}
			if ( !emitTuple( isPBR ) ) {
				return false;
			}
		}
		return true;
	};

	if ( !appendSurfaceDraws( false ) ) {
		plan.active = false;
		plan.ownedViewLights.SetNum( 0, false );
		plan.residualSurfaces.SetNum( 0, false );
		std::lock_guard<std::mutex> lock( vkClusteredStatsMutex );
		vkClusteredStats.viewsFallback++;
		return false;
	}
	const int opaqueDrawCount = vkClusteredDrawItems.Num();
	if ( opaqueDrawCount > 1 ) {
		std::stable_sort( vkClusteredDrawItems.Ptr(), vkClusteredDrawItems.Ptr() + opaqueDrawCount,
				[]( const vkClusteredDrawItem_t &a, const vkClusteredDrawItem_t &b ) {
					return a.pipeline < b.pipeline;
				} );
	}
	if ( !r_skipTranslucent.GetBool() && !appendSurfaceDraws( true ) ) {
		// Per-slot draw ring capacity exceeded: cleanly abort clustered for this
		// view and let classic multipass draw every light!
		plan.active = false;
		plan.ownedViewLights.SetNum( 0, false );
		plan.residualSurfaces.SetNum( 0, false );
		std::lock_guard<std::mutex> lock( vkClusteredStatsMutex );
		vkClusteredStats.viewsFallback++;
		return false;
	}

	vkClustered.drawsUsedInSlot[ slot ] = drawsCursor;

	// 4. Write View UBO, flush host-mapped buffers, and update Set 4 aux + Set 5 bindless sets.
	vkClusteredViewParams_t *viewUbo = reinterpret_cast<vkClusteredViewParams_t *>(
			static_cast<unsigned char *>( vkClustered.viewUboBuffers[ slot ].mapped )
			+ viewSlice * vkClustered.viewUboSliceStride );
	memset( viewUbo, 0, sizeof( *viewUbo ) );
	viewUbo->gridDims[ 0 ] = VK_CLUSTERED_TILES_X;
	viewUbo->gridDims[ 1 ] = VK_CLUSTERED_TILES_Y;
	viewUbo->gridDims[ 2 ] = VK_CLUSTERED_SLICES_Z;
	viewUbo->gridDims[ 3 ] = static_cast<uint32_t>( plan.lightCount );
	viewUbo->depthParams[ 0 ] = plan.nearZ;
	viewUbo->depthParams[ 1 ] = plan.farZ;
	viewUbo->depthParams[ 2 ] = 1.0f / Max( 1.0e-5f, std::log( plan.farZ / plan.nearZ ) );
	viewUbo->depthParams[ 3 ] = 1.0f / Max( 0.01f, plan.nearZ );
	viewUbo->viewportInfo[ 0 ] = static_cast<float>( vpX );
	viewUbo->viewportInfo[ 1 ] = static_cast<float>( vpYGL );
	viewUbo->viewportInfo[ 2 ] = static_cast<float>( VK_CLUSTERED_TILES_X ) / static_cast<float>( vpW );
	viewUbo->viewportInfo[ 3 ] = static_cast<float>( VK_CLUSTERED_TILES_Y ) / static_cast<float>( vpH );
	viewUbo->viewOriginFb[ 0 ] = viewDef->renderView.vieworg.x;
	viewUbo->viewOriginFb[ 1 ] = viewDef->renderView.vieworg.y;
	viewUbo->viewOriginFb[ 2 ] = viewDef->renderView.vieworg.z;
	viewUbo->viewOriginFb[ 3 ] = static_cast<float>( fbHeight );
	viewUbo->ambientDirAndFlags[ 0 ] = ambientDir[ 0 ];
	viewUbo->ambientDirAndFlags[ 1 ] = ambientDir[ 1 ];
	viewUbo->ambientDirAndFlags[ 2 ] = ambientDir[ 2 ];
	viewUbo->ambientDirAndFlags[ 3 ] = lowerOrigin ? 1.0f : 0.0f;

	if ( contactShadowsViewActive ) {
		memcpy( viewUbo->csProj, contactShadowsProj, sizeof( viewUbo->csProj ) );
		memcpy( viewUbo->csDepth, contactShadowsDepth, sizeof( viewUbo->csDepth ) );
		memcpy( viewUbo->csViewport, contactShadowsViewport, sizeof( viewUbo->csViewport ) );
		memcpy( viewUbo->csDepthRect, contactShadowsDepthRect, sizeof( viewUbo->csDepthRect ) );
		viewUbo->csParams0[ 0 ] = idMath::ClampFloat( 0.0f, 1.0f, r_contactShadowsStrength.GetFloat() );
		viewUbo->csParams0[ 1 ] = idMath::ClampFloat( 1.0f, 64.0f, r_contactShadowsLength.GetFloat() );
		viewUbo->csParams0[ 2 ] = idMath::ClampFloat( 0.5f, 32.0f, r_contactShadowsThickness.GetFloat() );
		viewUbo->csParams0[ 3 ] = static_cast<float>( idMath::ClampInt( 4, 16, r_contactShadowsSteps.GetInteger() ) );
		viewUbo->csParams1[ 0 ] = idMath::ClampFloat( 0.0f, 1.0f, r_contactShadowsSoftness.GetFloat() );
		viewUbo->csParams1[ 1 ] = idMath::ClampFloat( 0.0f, 4.0f, r_contactShadowsBias.GetFloat() );
		viewUbo->csParams1[ 2 ] = 1.0f / Max( 64.0f, r_contactShadowsFadeDist.GetFloat() );
	}
	if ( r_skinSubsurface.GetBool() ) {
		viewUbo->sssParams[ 0 ] = 1.0f;
		viewUbo->sssParams[ 1 ] = idMath::ClampFloat( 0.0f, 1.0f, r_skinSubsurfaceWrap.GetFloat() );
		viewUbo->sssParams[ 2 ] = idMath::ClampFloat( 0.0f, 1.0f, r_skinSubsurfaceScatter.GetFloat() );
		viewUbo->sssParams[ 3 ] = idMath::ClampFloat( 0.0f, 1.0f, r_skinSubsurfaceShadowTint.GetFloat() );
	}
	if ( decalViewOn ) {
		viewUbo->decalParams[ 0 ] = 1.0f;
		viewUbo->decalParams[ 1 ] = idMath::ClampFloat( 0.50f, 1.0f, r_decalMatteRoughness.GetFloat() );
		viewUbo->decalParams[ 2 ] = idMath::ClampFloat( 0.0f, 1.0f, r_decalMatteSpecDamp.GetFloat() );
		viewUbo->decalParams[ 3 ] = idMath::ClampFloat( 0.04f, 0.50f, r_decalBloodRoughness.GetFloat() );
	}
	viewUbo->enhancedParams[ 0 ] = Max( 0.0f, r_enhancedMaterialSpecularBoost.GetFloat() );
	viewUbo->enhancedParams[ 1 ] = idMath::ClampFloat( 0.0f, 1.0f, r_enhancedMaterialFresnel.GetFloat() );
	viewUbo->enhancedParams[ 2 ] = idMath::ClampFloat( 0.5f, 2.0f, r_enhancedMaterialNormalScale.GetFloat() );
	viewUbo->enhancedParams[ 3 ] = static_cast<float>( r_vkClusteredDebug.GetInteger() );

	const uint32_t maskWords = static_cast<uint32_t>( ( plan.lightCount + 31 ) / 32 );
	viewUbo->globalFlags[ 0 ] = r_shadowMapTranslucentReceivers.GetBool() ? 1u : 0u;
	viewUbo->globalFlags[ 1 ] = contactShadowsViewActive ? 1u : 0u;
	viewUbo->globalFlags[ 2 ] = decalViewOn ? 1u : 0u;
	viewUbo->globalFlags[ 3 ] = ( maskWords > VK_CLUSTERED_MASK_WORDS ) ? VK_CLUSTERED_MASK_WORDS : maskWords;

	(void)vmaFlushAllocation( vkCtx.allocator, vkClustered.viewUboBuffers[ slot ].allocation,
			viewSlice * vkClustered.viewUboSliceStride, sizeof( vkClusteredViewParams_t ) );
	(void)vmaFlushAllocation( vkCtx.allocator, vkClustered.lightsBuffers[ slot ].allocation,
			viewSlice * vkClustered.lightsSliceStride,
			static_cast<VkDeviceSize>( plan.lightCount ) * sizeof( vkClusteredLightGpu_t ) );
	if ( shadowCount > 0u ) {
		(void)vmaFlushAllocation( vkCtx.allocator, vkClustered.shadowsBuffers[ slot ].allocation,
				viewSlice * vkClustered.shadowsSliceStride,
				static_cast<VkDeviceSize>( shadowCount ) * sizeof( vkClusteredShadowGpu_t ) );
	}
	if ( drawsCursor > drawsStart ) {
		(void)vmaFlushAllocation( vkCtx.allocator, vkClustered.drawsBuffers[ slot ].allocation,
				static_cast<VkDeviceSize>( drawsStart ) * sizeof( vkClusteredDrawGpu_t ),
				static_cast<VkDeviceSize>( drawsCursor - drawsStart ) * sizeof( vkClusteredDrawGpu_t ) );
	}

	// Update Set 4 fixed auxiliary image bindings (5..10).
	VkDescriptorImageInfo auxInfos[ 6 ];
	for ( int a = 0; a < 6; ++a ) {
		auxInfos[ a ] = blackFallbackInfo;
	}
	if ( contactShadowsViewActive && globalImages->currentDepthImage != NULL ) {
		const vkImageEntry_t *dEnt = VK_Image_GetEntry( globalImages->currentDepthImage->GetDeviceHandle() );
		if ( dEnt != NULL && dEnt->view != VK_NULL_HANDLE && dEnt->sampler != VK_NULL_HANDLE ) {
			auxInfos[ 0 ].sampler = dEnt->sampler;
			auxInfos[ 0 ].imageView = dEnt->view;
			auxInfos[ 0 ].imageLayout = dEnt->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
					? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
					: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}
	}
	if ( decalMaskImg != NULL ) {
		const vkImageEntry_t *mEnt = VK_Image_GetEntry( decalMaskImg->GetDeviceHandle() );
		if ( mEnt != NULL && mEnt->view != VK_NULL_HANDLE && mEnt->sampler != VK_NULL_HANDLE ) {
			auxInfos[ 1 ].sampler = mEnt->sampler;
			auxInfos[ 1 ].imageView = mEnt->view;
			auxInfos[ 1 ].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}
	}
	VkImageView momentViews[ 3 ] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
	VkSampler momentSampler = VK_NULL_HANDLE;
	VkImageView blueNoiseView = VK_NULL_HANDLE;
	VkSampler blueNoiseSampler = VK_NULL_HANDLE;
	if ( VK_ShadowMap_GetSharedAuxResources( momentViews, momentSampler, blueNoiseView, blueNoiseSampler ) ) {
		for ( int m = 0; m < 3; ++m ) {
			auxInfos[ 2 + m ].sampler = momentSampler;
			auxInfos[ 2 + m ].imageView = momentViews[ m ];
			auxInfos[ 2 + m ].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}
		auxInfos[ 5 ].sampler = blueNoiseSampler;
		auxInfos[ 5 ].imageView = blueNoiseView;
		auxInfos[ 5 ].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	VkWriteDescriptorSet writes[ 11 ];
	uint32_t writeCount = 0u;
	for ( uint32_t b = 0u; b < 6u; ++b ) {
		VkWriteDescriptorSet &w = writes[ writeCount++ ];
		memset( &w, 0, sizeof( w ) );
		w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w.dstSet = vkClustered.viewDataSets[ slot ][ viewSlice ];
		w.dstBinding = 5u + b;
		w.descriptorCount = 1u;
		w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w.pImageInfo = &auxInfos[ b ];
	}
	if ( bindless.cookieCount > 0u ) {
		VkWriteDescriptorSet &w = writes[ writeCount++ ];
		memset( &w, 0, sizeof( w ) );
		w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w.dstSet = vkClustered.bindlessSets[ slot ][ viewSlice ];
		w.dstBinding = 0u;
		w.descriptorCount = bindless.cookieCount;
		w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w.pImageInfo = bindless.cookies;
	}
	if ( bindless.projCount > 0u ) {
		VkWriteDescriptorSet &w1 = writes[ writeCount++ ];
		memset( &w1, 0, sizeof( w1 ) );
		w1.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w1.dstSet = vkClustered.bindlessSets[ slot ][ viewSlice ];
		w1.dstBinding = 1u;
		w1.descriptorCount = bindless.projCount;
		w1.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w1.pImageInfo = bindless.projCompare;

		VkWriteDescriptorSet &w2 = writes[ writeCount++ ];
		memset( &w2, 0, sizeof( w2 ) );
		w2.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w2.dstSet = vkClustered.bindlessSets[ slot ][ viewSlice ];
		w2.dstBinding = 2u;
		w2.descriptorCount = bindless.projCount;
		w2.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w2.pImageInfo = bindless.projRaw;
	}
	if ( bindless.pointCount > 0u ) {
		VkWriteDescriptorSet &w3 = writes[ writeCount++ ];
		memset( &w3, 0, sizeof( w3 ) );
		w3.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w3.dstSet = vkClustered.bindlessSets[ slot ][ viewSlice ];
		w3.dstBinding = 3u;
		w3.descriptorCount = bindless.pointCount;
		w3.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w3.pImageInfo = bindless.pointCompare;

		VkWriteDescriptorSet &w4 = writes[ writeCount++ ];
		memset( &w4, 0, sizeof( w4 ) );
		w4.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w4.dstSet = vkClustered.bindlessSets[ slot ][ viewSlice ];
		w4.dstBinding = 4u;
		w4.descriptorCount = bindless.pointCount;
		w4.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w4.pImageInfo = bindless.pointRaw;
	}
	vkUpdateDescriptorSets( vkCtx.device, writeCount, writes, 0u, NULL );

	// 5. Record clustered draws:
	//    5a. GPU-driven Hi-Z + Multi-Draw Indirect (REN-16) for eligible opaque full-scissor
	//        draws using Set 0 bindless surface textures + current-frame Hi-Z culling.
	//    5b. Parallel secondary command buffers (or inline primary) for remaining draws
	//        (weapon, translucents, tight scissors, polygon offset, or overflow).
	vkGpuPhaseScope drawTiming( VK_Exec_ActiveCmd(), VK_GPU_PHASE_CLUSTERED_DRAW, VK_Clustered_MainView( viewDef ) );
	int mdiDrawCount = 0;
	int mdiShadowDrawCount = 0;
	int mdiNativePBRDrawCount = 0;

	const int minClusteredMdi = ( r_occlusionCulling.GetInteger() == 1 )
			? Max( 4, r_occlusionMinSurfaces.GetInteger() ) : 4;
	if ( wantIndirect && opaqueDrawCount >= minClusteredMdi ) {
		const VkRect2D viewScissor = VK_Exec_ComputeScissorRect( viewDef, viewDef->scissor, fbHeight, lowerOrigin );
		const VkFrontFace canonicalFront = VK_Exec_CanonicalFrontFace();
		const VkFrontFace flippedFront = ( canonicalFront == VK_FRONT_FACE_CLOCKWISE )
				? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;

		struct vkClMdiBucket_t {
			VkPipeline		pipeline;
			VkBuffer		vertBuf;
			VkBuffer		idxBuf;
			VkCullModeFlags	cullMode;
			bool			mirrored;
			uint32_t		firstCandidate;
			uint32_t		candidateCount;
		};
		struct vkClMdiItem_t {
			int				srcIndex;
			uint32_t		bucketIdx;
			uint32_t		texIndices[ 4 ];
		};

		static idList<vkClMdiItem_t> mdiItems;
		static idList<vkClusteredDrawItem_t> directItems;
		static idList<vkGpuDrivenCandidate_t> mdiCands;
		mdiItems.SetNum( 0, false );
		directItems.SetNum( 0, false );

		vkClMdiBucket_t mdiBuckets[ VK_GPU_DRIVEN_MAX_BATCHES ];
		uint32_t mdiBucketCount = 0u;

		VkDescriptorImageInfo surfTexInfos[ VK_CLUSTERED_INDIRECT_MAX_TEXTURES ];
		uint32_t surfTexCount = 0u;

		auto findOrAddSurfTex = [&]( unsigned int handle ) -> int {
			const vkImageEntry_t *ent = VK_Image_GetEntry( handle );
			if ( ent == NULL || ent->view == VK_NULL_HANDLE || ent->sampler == VK_NULL_HANDLE ) {
				return -1;
			}
			const VkImageLayout layout = ( ent->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL )
					? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
					: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			for ( uint32_t t = 0u; t < surfTexCount; ++t ) {
				if ( surfTexInfos[ t ].imageView == ent->view
						&& surfTexInfos[ t ].sampler == ent->sampler
						&& surfTexInfos[ t ].imageLayout == layout ) {
					return static_cast<int>( t );
				}
			}
			if ( surfTexCount >= VK_CLUSTERED_INDIRECT_MAX_TEXTURES ) {
				return -1;
			}
			const uint32_t idx = surfTexCount++;
			surfTexInfos[ idx ].sampler = ent->sampler;
			surfTexInfos[ idx ].imageView = ent->view;
			surfTexInfos[ idx ].imageLayout = layout;
			return static_cast<int>( idx );
		};

		auto findOrAddBucket = [&]( VkPipeline pipe, VkBuffer vb, VkBuffer ib,
				VkCullModeFlags cull, bool mir ) -> int {
			for ( uint32_t b = 0u; b < mdiBucketCount; ++b ) {
				if ( mdiBuckets[ b ].pipeline == pipe
						&& mdiBuckets[ b ].vertBuf == vb
						&& mdiBuckets[ b ].idxBuf == ib
						&& mdiBuckets[ b ].cullMode == cull
						&& mdiBuckets[ b ].mirrored == mir ) {
					return static_cast<int>( b );
				}
			}
			if ( mdiBucketCount >= VK_GPU_DRIVEN_MAX_BATCHES ) {
				return -1;
			}
			const uint32_t b = mdiBucketCount++;
			mdiBuckets[ b ].pipeline = pipe;
			mdiBuckets[ b ].vertBuf = vb;
			mdiBuckets[ b ].idxBuf = ib;
			mdiBuckets[ b ].cullMode = cull;
			mdiBuckets[ b ].mirrored = mir;
			mdiBuckets[ b ].firstCandidate = 0u;
			mdiBuckets[ b ].candidateCount = 0u;
			return static_cast<int>( b );
		};

		for ( int i = 0; i < vkClusteredDrawItems.Num(); ++i ) {
			const vkClusteredDrawItem_t &d = vkClusteredDrawItems[ i ];
			const bool eligible = ( i < opaqueDrawCount )
					&& d.indirectPipeline != VK_NULL_HANDLE
					&& d.surf != NULL && d.surf->geo != NULL && d.surf->space != NULL
					&& !d.surf->geo->bounds.IsCleared()
					&& d.depthCompareOp == VK_COMPARE_OP_EQUAL
					&& !d.weaponDepthRange
					&& !d.depthBiasEnable
					&& d.scissor.extent.width > 0u
					&& d.scissor.extent.height > 0u
					&& ( d.vertOff % sizeof( idDrawVert ) ) == 0u
					&& ( d.idxOff % sizeof( glIndex_t ) ) == 0u
					&& ( d.vertOff / sizeof( idDrawVert ) ) <= static_cast<VkDeviceSize>( INT32_MAX )
					&& ( d.idxOff / sizeof( glIndex_t ) ) <= static_cast<VkDeviceSize>( UINT32_MAX )
					&& static_cast<uint32_t>( mdiItems.Num() ) < VK_GPU_DRIVEN_MAX_CANDIDATES;
			if ( !eligible ) {
				directItems.Append( d );
				continue;
			}

			const uint32_t savedTexCount = surfTexCount;
			uint32_t tIdx[ 4 ] = { 0u, 0u, 0u, 0u };
			bool texOk = true;
			for ( int t = 0; t < 4; ++t ) {
				const int slotTex = findOrAddSurfTex( d.imageHandles[ t ] );
				if ( slotTex < 0 ) {
					texOk = false;
					break;
				}
				tIdx[ t ] = static_cast<uint32_t>( slotTex );
			}
			if ( !texOk ) {
				surfTexCount = savedTexCount;
				directItems.Append( d );
				continue;
			}

			const int bIdx = findOrAddBucket( d.indirectPipeline, d.vertBuf, d.idxBuf, d.cullMode, d.mirrored );
			if ( bIdx < 0 ) {
				directItems.Append( d );
				continue;
			}

			vkClMdiItem_t mi;
			mi.srcIndex = i;
			mi.bucketIdx = static_cast<uint32_t>( bIdx );
			memcpy( mi.texIndices, tIdx, sizeof( tIdx ) );
			mdiItems.Append( mi );
		}

		const uint32_t mdiCount = static_cast<uint32_t>( mdiItems.Num() );
		if ( mdiCount >= 4u && mdiBucketCount > 0u ) {
			if ( mdiBucketCount > 1u ) {
				std::stable_sort( mdiItems.Ptr(), mdiItems.Ptr() + mdiCount,
						[]( const vkClMdiItem_t &a, const vkClMdiItem_t &b ) {
							return a.bucketIdx < b.bucketIdx;
						} );
			}

			const bool hasCurrHiZ = VK_GpuDriven_EnsureCurrentHiZ( viewDef, false );
			vkClusteredIndirectMetaGpu_t *metaBase = reinterpret_cast<vkClusteredIndirectMetaGpu_t *>(
					vkClustered.indirectMetaBuffers[ slot ].mapped );

			mdiCands.SetNum( static_cast<int>( mdiCount ), false );
			int mdiIndexesSum = 0;
			int mdiVertsSum = 0;
			int mdiPbrSum = 0;
			int mdiShadowSum = 0;

			for ( uint32_t i = 0u; i < mdiCount; ++i ) {
				const vkClMdiItem_t &mi = mdiItems[ i ];
				const vkClusteredDrawItem_t &d = vkClusteredDrawItems[ mi.srcIndex ];
				const uint32_t b = mi.bucketIdx;
				if ( mdiBuckets[ b ].candidateCount == 0u ) {
					mdiBuckets[ b ].firstCandidate = i;
				}
				mdiBuckets[ b ].candidateCount++;

				vkClusteredIndirectMetaGpu_t &meta = metaBase[ d.push.drawIndex ];
				memcpy( meta.mvp, d.push.mvp, sizeof( meta.mvp ) );
				memcpy( meta.texIndices, mi.texIndices, sizeof( meta.texIndices ) );
				meta.scissorRect[ 0 ] = static_cast<float>( d.scissor.offset.x );
				meta.scissorRect[ 1 ] = static_cast<float>( d.scissor.offset.y );
				meta.scissorRect[ 2 ] = static_cast<float>( d.scissor.offset.x )
						+ static_cast<float>( d.scissor.extent.width );
				meta.scissorRect[ 3 ] = static_cast<float>( d.scissor.offset.y )
						+ static_cast<float>( d.scissor.extent.height );

				float wMin[ 3 ], wMax[ 3 ];
				VK_GpuDriven_TransformBounds(
						d.surf->space->modelMatrix,
						d.surf->geo->bounds[ 0 ].ToFloatPtr(),
						d.surf->geo->bounds[ 1 ].ToFloatPtr(),
						wMin, wMax );
				const float pad = 1.0f;
				vkGpuDrivenCandidate_t &cand = mdiCands[ i ];
				cand.boundsMin[ 0 ] = wMin[ 0 ] - pad;
				cand.boundsMin[ 1 ] = wMin[ 1 ] - pad;
				cand.boundsMin[ 2 ] = wMin[ 2 ] - pad;
				const uint32_t drawIndex = d.push.drawIndex;
				memcpy( &cand.boundsMin[ 3 ], &drawIndex, sizeof( uint32_t ) );
				cand.boundsMax[ 0 ] = wMax[ 0 ] + pad;
				cand.boundsMax[ 1 ] = wMax[ 1 ] + pad;
				cand.boundsMax[ 2 ] = wMax[ 2 ] + pad;
				memcpy( &cand.boundsMax[ 3 ], &b, sizeof( uint32_t ) );
				cand.indexCount = d.drawIndexCount;
				cand.firstIndex = static_cast<uint32_t>( d.idxOff / sizeof( glIndex_t ) );
				cand.vertexOffset = static_cast<int32_t>( d.vertOff / sizeof( idDrawVert ) );
				cand.flags = VK_GPU_DRIVEN_CAND_FLAG_ALLOW_FRUSTUM
						| ( hasCurrHiZ ? VK_GPU_DRIVEN_CAND_FLAG_ALLOW_HIZ : 0u );

				mdiIndexesSum += d.rawIndexCount;
				mdiVertsSum += d.rawVertCount;
				if ( d.isNativePBR ) { ++mdiPbrSum; }
				if ( d.isShadowed ) { ++mdiShadowSum; }
			}

			if ( drawsCursor > drawsStart ) {
				(void)vmaFlushAllocation( vkCtx.allocator, vkClustered.indirectMetaBuffers[ slot ].allocation,
						static_cast<VkDeviceSize>( drawsStart ) * sizeof( vkClusteredIndirectMetaGpu_t ),
						static_cast<VkDeviceSize>( drawsCursor - drawsStart ) * sizeof( vkClusteredIndirectMetaGpu_t ) );
			}
			if ( surfTexCount > 0u ) {
				VkWriteDescriptorSet texWrite;
				memset( &texWrite, 0, sizeof( texWrite ) );
				texWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				texWrite.dstSet = vkClustered.indirectSets[ slot ][ viewSlice ];
				texWrite.dstBinding = 1u;
				texWrite.descriptorCount = surfTexCount;
				texWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				texWrite.pImageInfo = surfTexInfos;
				vkUpdateDescriptorSets( vkCtx.device, 1u, &texWrite, 0u, NULL );
			}

			vkGpuDrivenIndirectBatchIn_t batchIns[ VK_GPU_DRIVEN_MAX_BATCHES ];
			vkGpuDrivenIndirectBatchOut_t batchOuts[ VK_GPU_DRIVEN_MAX_BATCHES ];
			for ( uint32_t b = 0u; b < mdiBucketCount; ++b ) {
				batchIns[ b ].firstCandidate = mdiBuckets[ b ].firstCandidate;
				batchIns[ b ].candidateCount = mdiBuckets[ b ].candidateCount;
			}

			float worldVP[ 16 ];
			bool clipZeroToOne = false;
			VK_GpuDriven_BuildWorldVP( viewDef, worldVP, clipZeroToOne );

			if ( VK_GpuDriven_CullSinglePhase( slot, viewDef, worldVP, clipZeroToOne,
					hasCurrHiZ, true, mdiCands.Ptr(), mdiCount,
					batchIns, mdiBucketCount, batchOuts ) ) {
				if ( !VK_Exec_MainRenderingScopeOpen() ) {
					(void)VK_Exec_BeginMainRendering( false );
				}
				VkCommandBuffer cmd = VK_Exec_ActiveCmd();
				if ( cmd != VK_NULL_HANDLE ) {
					vkDebugLabelScope label( cmd, "Clustered.Interactions.GPUDrivenMDI", 0.35f, 0.90f, 0.55f, 1.0f );
					VK_Exec_InvalidateStateCache();
					vkCmdSetDepthTestEnable( cmd, VK_TRUE );
					vkCmdSetDepthWriteEnable( cmd, VK_FALSE );
					vkCmdSetDepthCompareOp( cmd, VK_COMPARE_OP_EQUAL );
					vkCmdSetStencilTestEnable( cmd, VK_FALSE );
					vkCmdSetDepthBiasEnable( cmd, VK_FALSE );
					if ( vkCtx.depthBoundsSupported ) {
						vkCmdSetDepthBoundsTestEnable( cmd, VK_FALSE );
					}
					VkViewport vp;
					vp.x = static_cast<float>( vpX );
					vp.y = static_cast<float>( lowerOrigin ? vpYGL : fbHeight - vpYGL );
					vp.width = static_cast<float>( vpW );
					vp.height = lowerOrigin ? static_cast<float>( vpH ) : -static_cast<float>( vpH );
					vp.minDepth = 0.0f;
					vp.maxDepth = 1.0f;
					vkCmdSetViewport( cmd, 0, 1, &vp );
					vkCmdSetScissorClamped( cmd, 0, 1, &viewScissor );

					const VkPipelineLayout indLayout = vkClustered.indirectGraphicsPipelineLayout;
					const VkDescriptorSet indSet0 = vkClustered.indirectSets[ slot ][ viewSlice ];
					const VkDescriptorSet indSharedSets[ 2 ] = {
						vkClustered.viewDataSets[ slot ][ viewSlice ],
						vkClustered.bindlessSets[ slot ][ viewSlice ]
					};
					vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, indLayout,
							0u, 1u, &indSet0, 0u, NULL );
					vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, indLayout,
							4u, 2u, indSharedSets, 0u, NULL );

					VkPipeline boundPipe = VK_NULL_HANDLE;
					VkBuffer boundVB = VK_NULL_HANDLE, boundIB = VK_NULL_HANDLE;
					VkCullModeFlags boundCull = (VkCullModeFlags)~0u;
					VkFrontFace boundFront = (VkFrontFace)~0u;
					const VkDeviceSize zeroOff = 0u;

					for ( uint32_t b = 0u; b < mdiBucketCount; ++b ) {
						const vkClMdiBucket_t &bk = mdiBuckets[ b ];
						if ( bk.candidateCount == 0u ) {
							continue;
						}
						if ( bk.pipeline != boundPipe ) {
							boundPipe = bk.pipeline;
							vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, boundPipe );
						}
						if ( bk.vertBuf != boundVB ) {
							boundVB = bk.vertBuf;
							vkCmdBindVertexBuffers( cmd, 0u, 1u, &boundVB, &zeroOff );
						}
						if ( bk.idxBuf != boundIB ) {
							boundIB = bk.idxBuf;
							vkCmdBindIndexBuffer( cmd, boundIB, 0u, VK_INDEX_TYPE_UINT32 );
						}
						if ( bk.cullMode != boundCull ) {
							boundCull = bk.cullMode;
							vkCmdSetCullMode( cmd, boundCull );
						}
						const VkFrontFace wantFront = bk.mirrored ? flippedFront : canonicalFront;
						if ( wantFront != boundFront ) {
							boundFront = wantFront;
							vkCmdSetFrontFace( cmd, boundFront );
						}
						VK_GpuDriven_IssueIndirectBatch( cmd, batchOuts[ b ] );
					}
					if ( boundFront != canonicalFront ) {
						vkCmdSetFrontFace( cmd, canonicalFront );
					}
					VK_Exec_InvalidateStateCache();

					backEnd.pc.c_drawElements += static_cast<int>( mdiBucketCount );
					backEnd.pc.c_drawIndexes += mdiIndexesSum;
					backEnd.pc.c_drawVertexes += mdiVertsSum;
					VK_Exec_PassTraceNoteDraw();

					mdiDrawCount = static_cast<int>( mdiBucketCount );
					mdiShadowDrawCount = mdiShadowSum;
					mdiNativePBRDrawCount = mdiPbrSum;

					// Replace draw items list with only the residual non-MDI draws.
					vkClusteredDrawItems.SetNum( directItems.Num(), false );
					if ( directItems.Num() > 0 ) {
						memcpy( vkClusteredDrawItems.Ptr(), directItems.Ptr(),
								static_cast<size_t>( directItems.Num() ) * sizeof( vkClusteredDrawItem_t ) );
					}
				}
			} else if ( !VK_Exec_MainRenderingScopeOpen() ) {
				(void)VK_Exec_BeginMainRendering( false );
			}
		}
	}

	const int totalDraws = vkClusteredDrawItems.Num();
	if ( totalDraws > 0 ) {
		VkViewport baseViewport;
		baseViewport.x = static_cast<float>( vpX );
		baseViewport.y = static_cast<float>( lowerOrigin ? vpYGL : fbHeight - vpYGL );
		baseViewport.width = static_cast<float>( vpW );
		baseViewport.height = lowerOrigin ? static_cast<float>( vpH ) : -static_cast<float>( vpH );
		baseViewport.minDepth = 0.0f;
		baseViewport.maxDepth = 1.0f;

		const float offsetFactor = r_offsetFactor.GetFloat();
		const VkFrontFace canonicalFront = VK_Exec_CanonicalFrontFace();
		const VkFrontFace flippedFront = ( canonicalFront == VK_FRONT_FACE_CLOCKWISE )
				? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
		const VkPipelineLayout gfxLayout = vkClustered.graphicsPipelineLayout;
		const VkDescriptorSet sharedSets[ 2 ] = {
			vkClustered.viewDataSets[ slot ][ viewSlice ],
			vkClustered.bindlessSets[ slot ][ viewSlice ]
		};

		auto recordRange = [&]( VkCommandBuffer targetCmd, int first, int end, bool isSecondary,
				int &locDraws, int &locIndexes, int &locVerts, int &locPBR, int &locShadow ) {
			if ( isSecondary ) {
				VK_Device_SeedSecondaryDynamicState( targetCmd, canonicalFront, VK_CULL_MODE_NONE,
						VK_TRUE, VK_FALSE, VK_COMPARE_OP_EQUAL );
			} else {
				VK_Exec_InvalidateStateCache();
				vkCmdSetDepthTestEnable( targetCmd, VK_TRUE );
				vkCmdSetDepthWriteEnable( targetCmd, VK_FALSE );
				vkCmdSetStencilTestEnable( targetCmd, VK_FALSE );
				vkCmdSetFrontFace( targetCmd, canonicalFront );
				vkCmdSetDepthBiasEnable( targetCmd, VK_FALSE );
				if ( vkCtx.depthBoundsSupported ) {
					vkCmdSetDepthBoundsTestEnable( targetCmd, VK_FALSE );
				}
			}
			VkViewport vp = baseViewport;
			vp.maxDepth = 1.0f;
			vkCmdSetViewport( targetCmd, 0, 1, &vp );

			// Bind Set 4 (per-view clustered data) and Set 5 (bindless cookies & shadows) ONCE.
			vkCmdBindDescriptorSets( targetCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfxLayout,
					4u, 2u, sharedSets, 0u, NULL );

			VkPipeline boundPipe = VK_NULL_HANDLE;
			VkBuffer boundVB = VK_NULL_HANDLE, boundIB = VK_NULL_HANDLE;
			VkDeviceSize boundVBO = 0, boundIBO = 0;
			VkRect2D boundScissor = {};
			bool boundScissorValid = false;
			bool boundWeaponRange = false;
			bool boundMirrored = false;
			VkCullModeFlags boundCull = (VkCullModeFlags)~0u;
			VkCompareOp boundDepthOp = (VkCompareOp)~0u;
			bool boundBiasEnable = false;
			float boundBiasConst = 0.0f;
			bool boundBoundsEnable = false;
			float boundBoundsMin = 0.0f, boundBoundsMax = 1.0f;
			VkDescriptorSet boundMatSets[ 4 ] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };

			locDraws = 0; locIndexes = 0; locVerts = 0; locPBR = 0; locShadow = 0;
			for ( int i = first; i < end; ++i ) {
				const vkClusteredDrawItem_t &d = vkClusteredDrawItems[ i ];
				if ( d.pipeline != boundPipe ) {
					boundPipe = d.pipeline;
					vkCmdBindPipeline( targetCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, boundPipe );
				}
				if ( d.vertBuf != boundVB || d.vertOff != boundVBO ) {
					boundVB = d.vertBuf; boundVBO = d.vertOff;
					vkCmdBindVertexBuffers( targetCmd, 0, 1, &boundVB, &boundVBO );
				}
				if ( d.idxBuf != boundIB || d.idxOff != boundIBO ) {
					boundIB = d.idxBuf; boundIBO = d.idxOff;
					vkCmdBindIndexBuffer( targetCmd, boundIB, boundIBO, VK_INDEX_TYPE_UINT32 );
				}
				if ( !boundScissorValid || d.scissor.offset.x != boundScissor.offset.x
						|| d.scissor.offset.y != boundScissor.offset.y
						|| d.scissor.extent.width != boundScissor.extent.width
						|| d.scissor.extent.height != boundScissor.extent.height ) {
					boundScissor = d.scissor;
					boundScissorValid = true;
					vkCmdSetScissorClamped( targetCmd, 0, 1, &boundScissor );
				}
				if ( d.weaponDepthRange != boundWeaponRange ) {
					boundWeaponRange = d.weaponDepthRange;
					vp.maxDepth = boundWeaponRange ? 0.5f : 1.0f;
					vkCmdSetViewport( targetCmd, 0, 1, &vp );
				}
				if ( d.mirrored != boundMirrored ) {
					boundMirrored = d.mirrored;
					vkCmdSetFrontFace( targetCmd, boundMirrored ? flippedFront : canonicalFront );
				}
				if ( d.cullMode != boundCull ) {
					boundCull = d.cullMode;
					vkCmdSetCullMode( targetCmd, boundCull );
				}
				if ( d.depthCompareOp != boundDepthOp ) {
					boundDepthOp = d.depthCompareOp;
					vkCmdSetDepthCompareOp( targetCmd, boundDepthOp );
				}
				if ( d.depthBiasEnable != boundBiasEnable
						|| ( d.depthBiasEnable && d.depthBiasConst != boundBiasConst ) ) {
					boundBiasEnable = d.depthBiasEnable;
					boundBiasConst = d.depthBiasConst;
					vkCmdSetDepthBiasEnable( targetCmd, boundBiasEnable ? VK_TRUE : VK_FALSE );
					if ( boundBiasEnable ) {
						vkCmdSetDepthBias( targetCmd, boundBiasConst, 0.0f, offsetFactor );
					}
				}

				// depthBoundsEnable is only ever set on a device that has it.
				if ( d.depthBoundsEnable != boundBoundsEnable ) {
					boundBoundsEnable = d.depthBoundsEnable;
					vkCmdSetDepthBoundsTestEnable( targetCmd, boundBoundsEnable ? VK_TRUE : VK_FALSE );
				}
				if ( boundBoundsEnable && ( d.depthBoundsMin != boundBoundsMin
						|| d.depthBoundsMax != boundBoundsMax ) ) {
					boundBoundsMin = d.depthBoundsMin;
					boundBoundsMax = d.depthBoundsMax;
					vkCmdSetDepthBounds( targetCmd, boundBoundsMin, boundBoundsMax );
				}

				// Bind only the contiguous changed range of material sets 0..3.
				int firstDiff = 0;
				while ( firstDiff < 4 && boundMatSets[ firstDiff ] == d.sets[ firstDiff ] ) {
					++firstDiff;
				}
				if ( firstDiff < 4 ) {
					int lastDiff = 3;
					while ( lastDiff > firstDiff && boundMatSets[ lastDiff ] == d.sets[ lastDiff ] ) {
						--lastDiff;
					}
					const uint32_t count = static_cast<uint32_t>( lastDiff - firstDiff + 1 );
					vkCmdBindDescriptorSets( targetCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfxLayout,
							static_cast<uint32_t>( firstDiff ), count, d.sets + firstDiff, 0u, NULL );
					for ( int s = firstDiff; s <= lastDiff; ++s ) {
						boundMatSets[ s ] = d.sets[ s ];
					}
				}

				vkCmdPushConstants( targetCmd, gfxLayout,
						VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
						0u, sizeof( d.push ), &d.push );
				vkCmdDrawIndexed( targetCmd, d.drawIndexCount, 1u, 0u, 0, 0u );
				++locDraws;
				locIndexes += d.rawIndexCount;
				locVerts += d.rawVertCount;
				if ( d.isNativePBR ) { ++locPBR; }
				if ( d.isShadowed ) { ++locShadow; }
			}

			if ( !isSecondary ) {
				if ( boundMirrored ) vkCmdSetFrontFace( targetCmd, canonicalFront );
				if ( boundBiasEnable ) vkCmdSetDepthBiasEnable( targetCmd, VK_FALSE );
				if ( boundBoundsEnable ) vkCmdSetDepthBoundsTestEnable( targetCmd, VK_FALSE );
				if ( boundWeaponRange ) {
					vp.maxDepth = 1.0f;
					vkCmdSetViewport( targetCmd, 0, 1, &vp );
				}
			}
		};

		const int baseMinDraws = VK_Device_ParallelRecordMinDraws();
		const int minDraws = ( VK_Exec_ActiveSampleCount() > VK_SAMPLE_COUNT_1_BIT )
				? ( baseMinDraws * 2 ) : baseMinDraws;
		const int maxWorkers = VK_Device_ParallelRecordMaxWorkers();
		vkParallelBucketRange_t buckets[ VK_MAX_PARALLEL_RECORD_WORKERS ];
		const int bucketCount = ( allowParallelRecord && !vkCtx.pipelineStatisticsEnabled )
				? VK_ParallelRecord_ComputeBuckets( totalDraws, minDraws, maxWorkers, buckets ) : 0;

		VkCommandBufferInheritanceRenderingInfo inheritRender;
		VkFormat inheritColorFormats[ 5 ];
		VkCommandBuffer secCmds[ VK_MAX_PARALLEL_RECORD_WORKERS ];
		const bool useParallel = bucketCount >= 2
				&& VK_Exec_FillMainSecondaryInheritance( inheritRender, inheritColorFormats )
				&& VK_Device_AcquireWorkerSecondaryCmds( slot, bucketCount, secCmds );

		bool parallelSucceeded = false;
		if ( useParallel ) {
			struct vkClusteredWorkerCtx_t {
				const vkParallelBucketRange_t *buckets;
				const VkCommandBuffer *secCmds;
				VkCommandBufferInheritanceRenderingInfo inheritRender;
				decltype( &recordRange ) recordFn;
				int ok[ VK_MAX_PARALLEL_RECORD_WORKERS ];
				int draws[ VK_MAX_PARALLEL_RECORD_WORKERS ];
				int indexes[ VK_MAX_PARALLEL_RECORD_WORKERS ];
				int verts[ VK_MAX_PARALLEL_RECORD_WORKERS ];
				int pbr[ VK_MAX_PARALLEL_RECORD_WORKERS ];
				int shadow[ VK_MAX_PARALLEL_RECORD_WORKERS ];
			} wctx;
			memset( &wctx, 0, sizeof( wctx ) );
			wctx.buckets = buckets;
			wctx.secCmds = secCmds;
			wctx.inheritRender = inheritRender;
			wctx.recordFn = &recordRange;

			common->RunFrameParallelForNamed( bucketCount,
				[]( const idFrameJobContext &job ) {
					vkClusteredWorkerCtx_t *c = static_cast<vkClusteredWorkerCtx_t *>( job.data );
					for ( int b = job.rangeStart; b < job.rangeEnd; ++b ) {
						VkCommandBuffer scmd = c->secCmds[ b ];
						VkCommandBufferInheritanceInfo inheritInfo;
						VkCommandBufferBeginInfo beginInfo;
						VK_ParallelRecord_BuildInheritance( c->inheritRender, inheritInfo, beginInfo );
						if ( vkBeginCommandBuffer( scmd, &beginInfo ) != VK_SUCCESS ) {
							c->ok[ b ] = 0;
							continue;
						}
						const int first = c->buckets[ b ].first;
						const int end = first + c->buckets[ b ].count;
						( *c->recordFn )( scmd, first, end, true,
								c->draws[ b ], c->indexes[ b ], c->verts[ b ],
								c->pbr[ b ], c->shadow[ b ] );
						c->ok[ b ] = ( vkEndCommandBuffer( scmd ) == VK_SUCCESS ) ? 1 : 0;
					}
				}, &wctx, 1, JOB_LANE_FOREGROUND, "VkClusteredSec", JOB_TRACE_CAT_VULKAN );

			bool allOk = true;
			for ( int b = 0; b < bucketCount; ++b ) {
				if ( !wctx.ok[ b ] ) { allOk = false; break; }
			}
			if ( allOk && VK_Exec_BeginMainRenderingSecondary() ) {
				VkCommandBuffer primaryCmd = VK_Exec_ActiveCmd();
				{
					vkDebugLabelScope label( primaryCmd, "Clustered.Interactions.Parallel", 0.95f, 0.72f, 0.20f, 1.0f );
					vkCmdExecuteCommands( primaryCmd, static_cast<uint32_t>( bucketCount ), secCmds );
				}
				VK_Exec_EndMainRenderingSecondary();
				(void)VK_Exec_BeginMainRendering( false );
				int sumDraws = 0, sumIdx = 0, sumVerts = 0, sumPBR = 0, sumShadow = 0;
				for ( int b = 0; b < bucketCount; ++b ) {
					sumDraws += wctx.draws[ b ];
					sumIdx += wctx.indexes[ b ];
					sumVerts += wctx.verts[ b ];
					sumPBR += wctx.pbr[ b ];
					sumShadow += wctx.shadow[ b ];
				}
				if ( sumDraws > 0 ) {
					backEnd.pc.c_drawElements += sumDraws;
					backEnd.pc.c_drawIndexes += sumIdx;
					backEnd.pc.c_drawVertexes += sumVerts;
					VK_Exec_PassTraceNoteDraw();
				}
				VK_Device_RecordParallelPassStats( VK_PARALLEL_PASS_INTERACTIONS, bucketCount, sumDraws );
				outDrawCount = sumDraws;
				outShadowDrawCount = sumShadow;
				outNativePBRDrawCount = sumPBR;
				parallelSucceeded = true;
				std::lock_guard<std::mutex> lock( vkClusteredStatsMutex );
				vkClusteredStats.parallelPasses++;
			} else {
				VK_Device_NoteParallelFallback( true );
			}
		}

		if ( !parallelSucceeded ) {
			if ( !VK_Exec_MainRenderingScopeOpen() ) {
				(void)VK_Exec_BeginMainRendering( false );
			}
			VkCommandBuffer cmd = VK_Exec_ActiveCmd();
			int sumDraws = 0, sumIdx = 0, sumVerts = 0, sumPBR = 0, sumShadow = 0;
			{
				vkDebugLabelScope label( cmd, "Clustered.Interactions", 0.95f, 0.72f, 0.20f, 1.0f );
				recordRange( cmd, 0, totalDraws, false, sumDraws, sumIdx, sumVerts, sumPBR, sumShadow );
			}
			if ( sumDraws > 0 ) {
				backEnd.pc.c_drawElements += sumDraws;
				backEnd.pc.c_drawIndexes += sumIdx;
				backEnd.pc.c_drawVertexes += sumVerts;
				VK_Exec_PassTraceNoteDraw();
			}
			outDrawCount = sumDraws;
			outShadowDrawCount = sumShadow;
			outNativePBRDrawCount = sumPBR;
		}
		VK_Exec_InvalidateStateCache();
	}
	drawTiming.End();

	outDrawCount += mdiDrawCount;
	outShadowDrawCount += mdiShadowDrawCount;
	outNativePBRDrawCount += mdiNativePBRDrawCount;

	{
		std::lock_guard<std::mutex> lock( vkClusteredStatsMutex );
		vkClusteredStats.viewsClustered++;
		vkClusteredStats.clusteredLightsTotal += static_cast<uint64_t>( plan.lightCount );
		vkClusteredStats.clusteredDrawsTotal += static_cast<uint64_t>( outDrawCount );
		vkClusteredStats.multipassLinksReplaced += multipassLinksReplaced;
		vkClusteredStats.residualSurfacesTotal += static_cast<uint64_t>( plan.residualSurfaces.Num() );
		for ( int b = 0; b < 4; ++b ) {
			vkClusteredStats.surfacesByLinks[ b ] += surfacesByLinks[ b ];
		}
		vkClusteredStats.surfacesToClassic += static_cast<uint64_t>( surfacesToClassic );
		if ( static_cast<uint32_t>( plan.lightCount ) > vkClusteredStats.peakLightsPerView ) {
			vkClusteredStats.peakLightsPerView = static_cast<uint32_t>( plan.lightCount );
		}
		if ( static_cast<uint32_t>( outDrawCount ) > vkClusteredStats.peakDrawsPerView ) {
			vkClusteredStats.peakDrawsPerView = static_cast<uint32_t>( outDrawCount );
		}
		if ( bindless.cookieCount > vkClusteredStats.peakCookiesPerView ) {
			vkClusteredStats.peakCookiesPerView = bindless.cookieCount;
		}
		if ( bindless.projCount > vkClusteredStats.peakProjMapsPerView ) {
			vkClusteredStats.peakProjMapsPerView = bindless.projCount;
		}
		if ( bindless.pointCount > vkClusteredStats.peakPointCubesPerView ) {
			vkClusteredStats.peakPointCubesPerView = bindless.pointCount;
		}
	}

	if ( !vkClustered.loggedFirstClusteredPass && outDrawCount > 0 ) {
		vkClustered.loggedFirstClusteredPass = true;
		common->Printf( "Vulkan: Clustered Forward+ active (%d draws for %llu light-surface links across %d lights, bin=%s, cookies=%u projMaps=%u pointCubes=%u residual=%d)\n",
				outDrawCount,
				static_cast<unsigned long long>( multipassLinksReplaced ),
				plan.lightCount,
				plan.asyncComputeUsed ? "asyncCompute" : "inlineCompute",
				bindless.cookieCount, bindless.projCount, bindless.pointCount,
				plan.residualSurfaces.Num() );
	}
	return true;
}

void VK_Clustered_PrintInfo( bool reset ) {
	vkClusteredStats_t copy;
	{
		std::lock_guard<std::mutex> lock( vkClusteredStatsMutex );
		copy = vkClusteredStats;
		if ( reset ) {
			vkClusteredStats.Reset();
		}
	}
	const double avgReduction = ( copy.clusteredDrawsTotal > 0u )
			? ( static_cast<double>( copy.multipassLinksReplaced ) / static_cast<double>( copy.clusteredDrawsTotal ) )
			: 0.0;
	common->Printf(
			"Vulkan Clustered Forward+: mode=%d automatic(running=%d ready=%d links=%d surfaces=%d megapixels=%.1f/%.1f/%.1f saving=%.0f cost=%.0f) available=%d init=%d asyncCvar=%d dedicatedQueue=%d bindlessCap=%u\n"
			"  views(clustered=%llu fallback=%llu) bin(async=%llu inline=%llu) parallelPasses=%llu\n"
			"  lights(clustered=%llu fallback=%llu peak=%u) draws=%llu replacedLinks=%llu (%.2fx draw reduction) residual=%llu\n"
			"  litSurfaces(1 light=%llu 2=%llu 3-4=%llu 5+=%llu keptMultipass=%llu)\n"
			"  peaks(draws=%u cookies=%u/%u projMaps=%u/%u pointCubes=%u/%u)\n",
			r_vkClusteredForwardPlus.GetInteger(),
			vkClusteredAutomatic.running ? 1 : 0,
			vkClusteredAutomatic.pipelinesReady ? 1 : 0,
			vkClusteredAutomatic.total.links,
			vkClusteredEstimates.Num(),
			vkClusteredAutomatic.total.litPixels * 1.0e-6f,
			vkClusteredAutomatic.total.linkPixels * 1.0e-6f,
			vkClusteredAutomatic.total.loopPixels * 1.0e-6f,
			vkClusteredAutomatic.saving,
			vkClusteredAutomatic.cost,
			VK_Clustered_Available() ? 1 : 0,
			vkClustered.initialized ? 1 : 0,
			r_vkClusteredAsyncCompute.GetBool() ? 1 : 0,
			vkCtx.dedicatedComputeQueueActive ? 1 : 0,
			vkCtx.maxBindlessSampledImages,
			static_cast<unsigned long long>( copy.viewsClustered ),
			static_cast<unsigned long long>( copy.viewsFallback ),
			static_cast<unsigned long long>( copy.asyncBinDispatches ),
			static_cast<unsigned long long>( copy.inlineBinDispatches ),
			static_cast<unsigned long long>( copy.parallelPasses ),
			static_cast<unsigned long long>( copy.clusteredLightsTotal ),
			static_cast<unsigned long long>( copy.fallbackLightsTotal ),
			copy.peakLightsPerView,
			static_cast<unsigned long long>( copy.clusteredDrawsTotal ),
			static_cast<unsigned long long>( copy.multipassLinksReplaced ),
			avgReduction,
			static_cast<unsigned long long>( copy.residualSurfacesTotal ),
			static_cast<unsigned long long>( copy.surfacesByLinks[ 0 ] ),
			static_cast<unsigned long long>( copy.surfacesByLinks[ 1 ] ),
			static_cast<unsigned long long>( copy.surfacesByLinks[ 2 ] ),
			static_cast<unsigned long long>( copy.surfacesByLinks[ 3 ] ),
			static_cast<unsigned long long>( copy.surfacesToClassic ),
			copy.peakDrawsPerView,
			copy.peakCookiesPerView, VK_CLUSTERED_MAX_COOKIES,
			copy.peakProjMapsPerView, VK_CLUSTERED_MAX_PROJ_MAPS,
			copy.peakPointCubesPerView, VK_CLUSTERED_MAX_POINT_CUBES );
}

#endif /* OPENQ4_RENDERER_VK_MODULE */
