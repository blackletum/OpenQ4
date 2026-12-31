// Copyright (C) 2026 DarkMatter Productions
//

#ifdef OPENQ4_RENDERER_VK_MODULE

#include "../../idlib/precompiled.h"
#pragma hdrstop

#include "../tr_local.h"
#include "../ShadowMapProjected.h"
#include "../VolumetricLighting.h"

#undef snprintf
#undef vsnprintf
#include <chrono>
#include <cstring>

#include "volk.h"
#include "vk_mem_alloc.h"

#include "VulkanDevice.h"
#include "vk_Image.h"
#include "vk_ExecutorHooks.h"
#include "vk_ShadowMap.h"
#include "vk_VolumetricCompute.h"
#include "shaders/volumetric_compute_spv.h"

// Off: on a GeForce RTX 4060 the draws march faster than the dispatch does.
static idCVar r_vkVolumetricCompute( "r_vkVolumetricCompute", "0", CVAR_RENDERER | CVAR_BOOL,
	"march a view's volumetric lights in one compute dispatch instead of one draw per light, which r_vkAsyncComputeVolumetrics can move to the compute queue; 0 draws them" );

// Views of one frame that march by compute; mirrors and splitscreen included.
static const uint32_t VK_VOLUMETRIC_VIEWS = 8u;
static const VkDeviceSize VK_VOLUMETRIC_VIEW_MARCH_BYTES = VK_VOLUMETRIC_MAX_MARCHES * sizeof( vkVolumetricMarchGpu_t );
static const VkDeviceSize VK_VOLUMETRIC_VIEW_SHADOW_BYTES = VK_VOLUMETRIC_MAX_SHADOWS * sizeof( vkVolumetricShadowGpu_t );
// where a descriptor may start on any device
static_assert( VK_VOLUMETRIC_VIEW_MARCH_BYTES % 256u == 0u && VK_VOLUMETRIC_VIEW_SHADOW_BYTES % 256u == 0u,
	"a view's records must start at a descriptor offset" );
static const VkFormat VK_VOLUMETRIC_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;

typedef struct vkVolumetricTargetImage_s {
	VkImage			image;
	VkImageView		view;
	VmaAllocation	allocation;
	int				width;
	int				height;
} vkVolumetricTargetImage_t;

typedef struct vkVolumetricRecords_s {
	VkBuffer		buffer;
	VmaAllocation	allocation;
	unsigned char *	mapped;
} vkVolumetricRecords_t;

// volumetric_march.comp VolumetricViewConstants
typedef struct vkVolumetricViewPush_s {
	float			depthRow[ 4 ];
	int32_t			targetSize[ 2 ];
	uint32_t		marchCount;
	uint32_t		targets;
} vkVolumetricViewPush_t;

static struct {
	bool					initialized;
	bool					failed;
	VkShaderModule			module;
	VkDescriptorSetLayout	setLayout;
	VkPipelineLayout		pipelineLayout;
	VkPipeline				pipeline;
	VkSampler				sampler;
	VkDescriptorPool		pool;
	VkDescriptorSet			sets[ VK_FRAMES_IN_FLIGHT ][ VK_VOLUMETRIC_VIEWS ];
	VkDescriptorSet			targetSets[ VK_FRAMES_IN_FLIGHT ][ VK_VOLUMETRIC_VIEWS ][ 2 ];
	vkVolumetricRecords_t	marches[ VK_FRAMES_IN_FLIGHT ];
	vkVolumetricRecords_t	shadows[ VK_FRAMES_IN_FLIGHT ];
	vkVolumetricTargetImage_t targets[ VOLUMETRIC_TARGET_SLOTS ][ 2 ];
	uint32_t				viewsUsed[ VK_FRAMES_IN_FLIGHT ];
	// the view being gathered
	int						slot;
	uint32_t				view;
	uint32_t				marchCount;
	uint32_t				shadowCount;
	uint32_t				mapCount;
	uint32_t				cubeCount;
	bool					sharedMaps;		// the compute queue may read every shadow map so far
	const idImage *			unsharedImage;	// ... and every light image but this one
	VkDescriptorImageInfo	maps[ VK_VOLUMETRIC_MAX_MAPS ];
	VkDescriptorImageInfo	cubes[ VK_VOLUMETRIC_MAX_CUBES ];
} vkVolCompute;

static struct {
	uint64_t				graphicsViews;
	uint64_t				asyncViews;
	uint64_t				marches;
	uint64_t				overBudget;		// left to the raster path
	uint64_t				noImage;		// ... for a light image only a draw can bind
	uint64_t				unshared;		// kept off the compute queue by an image it may not read
	uint64_t				noBatch;		// kept off it by a used up submit budget
} vkVolComputeStats;

static void VK_VolumetricCompute_DestroyTarget( vkVolumetricTargetImage_t &target, bool deferred ) {
	if ( target.image != VK_NULL_HANDLE ) {
		if ( deferred ) {
			VK_Device_DeferDestroy( target.image, target.view, VK_NULL_HANDLE, target.allocation );
		} else {
			vkDestroyImageView( vkCtx.device, target.view, NULL );
			vmaDestroyImage( vkCtx.allocator, target.image, target.allocation );
		}
	}
	memset( &target, 0, sizeof( target ) );
}

static void VK_VolumetricCompute_DestroyRecords( vkVolumetricRecords_t &records ) {
	if ( records.buffer != VK_NULL_HANDLE ) {
		vmaDestroyBuffer( vkCtx.allocator, records.buffer, records.allocation );
	}
	memset( &records, 0, sizeof( records ) );
}

void VK_VolumetricCompute_Shutdown( void ) {
	if ( vkCtx.device != VK_NULL_HANDLE ) {
		for ( int i = 0; i < VOLUMETRIC_TARGET_SLOTS; i++ ) {
			VK_VolumetricCompute_DestroyTarget( vkVolCompute.targets[ i ][ 0 ], false );
			VK_VolumetricCompute_DestroyTarget( vkVolCompute.targets[ i ][ 1 ], false );
		}
		for ( int i = 0; i < VK_FRAMES_IN_FLIGHT; i++ ) {
			VK_VolumetricCompute_DestroyRecords( vkVolCompute.marches[ i ] );
			VK_VolumetricCompute_DestroyRecords( vkVolCompute.shadows[ i ] );
		}
		if ( vkVolCompute.pipeline != VK_NULL_HANDLE ) {
			vkDestroyPipeline( vkCtx.device, vkVolCompute.pipeline, NULL );
		}
		if ( vkVolCompute.pipelineLayout != VK_NULL_HANDLE ) {
			vkDestroyPipelineLayout( vkCtx.device, vkVolCompute.pipelineLayout, NULL );
		}
		if ( vkVolCompute.pool != VK_NULL_HANDLE ) {
			vkDestroyDescriptorPool( vkCtx.device, vkVolCompute.pool, NULL );
		}
		if ( vkVolCompute.setLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkVolCompute.setLayout, NULL );
		}
		if ( vkVolCompute.sampler != VK_NULL_HANDLE ) {
			vkDestroySampler( vkCtx.device, vkVolCompute.sampler, NULL );
		}
		if ( vkVolCompute.module != VK_NULL_HANDLE ) {
			vkDestroyShaderModule( vkCtx.device, vkVolCompute.module, NULL );
		}
	}
	memset( &vkVolCompute, 0, sizeof( vkVolCompute ) );
}

static bool VK_VolumetricCompute_CreateRecords( vkVolumetricRecords_t &records, VkDeviceSize bytes, const char *name ) {
	VkBufferCreateInfo bci;
	memset( &bci, 0, sizeof( bci ) );
	bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bci.size = bytes;
	bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	uint32_t queueFamilies[ 2 ] = { 0u, 0u };
	VK_Device_ApplyAsyncComputeBufferSharing( bci, queueFamilies );
	VmaAllocationCreateInfo aci;
	memset( &aci, 0, sizeof( aci ) );
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VmaAllocationInfo info;
	memset( &info, 0, sizeof( info ) );
	if ( vmaCreateBuffer( vkCtx.allocator, &bci, &aci, &records.buffer, &records.allocation, &info ) != VK_SUCCESS ) {
		memset( &records, 0, sizeof( records ) );
		return false;
	}
	records.mapped = static_cast<unsigned char *>( info.pMappedData );
	VK_Debug_SetObjectName( VK_OBJECT_TYPE_BUFFER, (uint64_t)records.buffer, name );
	return records.mapped != NULL;
}

static const char *VK_VolumetricCompute_Create( void ) {
	VkShaderModuleCreateInfo smci;
	memset( &smci, 0, sizeof( smci ) );
	smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	smci.codeSize = vk_volumetric_march_comp_spv_size;
	smci.pCode = reinterpret_cast<const uint32_t *>( vk_volumetric_march_comp_spv );
	if ( vkCreateShaderModule( vkCtx.device, &smci, NULL, &vkVolCompute.module ) != VK_SUCCESS ) {
		return "shader module";
	}

	// 0 depth, 1 and 2 the targets, 3 and 4 the records, 5 and 6 the maps
	VkDescriptorSetLayoutBinding bindings[ 7 ];
	VkDescriptorBindingFlags bindingFlags[ 7 ];
	memset( bindings, 0, sizeof( bindings ) );
	memset( bindingFlags, 0, sizeof( bindingFlags ) );
	for ( uint32_t i = 0u; i < 7u; i++ ) {
		bindings[ i ].binding = i;
		bindings[ i ].descriptorType = i == 1u || i == 2u ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
			: i == 3u || i == 4u ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		bindings[ i ].descriptorCount = i == 5u ? VK_VOLUMETRIC_MAX_MAPS : i == 6u ? VK_VOLUMETRIC_MAX_CUBES : 1u;
		bindings[ i ].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	}
	// Update after bind only for its larger limits: a set is written once, before
	// it is bound.
	bindingFlags[ 5 ] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
	bindingFlags[ 6 ] = bindingFlags[ 5 ];
	VkDescriptorSetLayoutBindingFlagsCreateInfo bfci;
	memset( &bfci, 0, sizeof( bfci ) );
	bfci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
	bfci.bindingCount = 7u;
	bfci.pBindingFlags = bindingFlags;
	VkDescriptorSetLayoutCreateInfo dslci;
	memset( &dslci, 0, sizeof( dslci ) );
	dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	dslci.pNext = &bfci;
	dslci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
	dslci.bindingCount = 7u;
	dslci.pBindings = bindings;
	if ( vkCreateDescriptorSetLayout( vkCtx.device, &dslci, NULL, &vkVolCompute.setLayout ) != VK_SUCCESS ) {
		return "descriptor set layout";
	}

	VkPushConstantRange range;
	range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	range.offset = 0u;
	range.size = sizeof( vkVolumetricViewPush_t );
	VkPipelineLayoutCreateInfo plci;
	memset( &plci, 0, sizeof( plci ) );
	plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	plci.setLayoutCount = 1u;
	plci.pSetLayouts = &vkVolCompute.setLayout;
	plci.pushConstantRangeCount = 1u;
	plci.pPushConstantRanges = &range;
	if ( vkCreatePipelineLayout( vkCtx.device, &plci, NULL, &vkVolCompute.pipelineLayout ) != VK_SUCCESS ) {
		return "pipeline layout";
	}

	VkComputePipelineCreateInfo cpci;
	memset( &cpci, 0, sizeof( cpci ) );
	cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	cpci.flags = VK_PipelineExec_CreateFlags();
	cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	cpci.stage.module = vkVolCompute.module;
	cpci.stage.pName = "main";
	cpci.layout = vkVolCompute.pipelineLayout;
	const auto start = std::chrono::steady_clock::now();
	if ( vkCreateComputePipelines( vkCtx.device, VK_PipelineExec_ShouldBypassCache() ? VK_NULL_HANDLE : vkCtx.pipelineCache,
			1u, &cpci, NULL, &vkVolCompute.pipeline ) != VK_SUCCESS ) {
		return "compute pipeline";
	}
	const uint64 elapsed = static_cast<uint64>( std::chrono::duration_cast<std::chrono::microseconds>(
		std::chrono::steady_clock::now() - start ).count() );
	VK_Device_RecordPipelineCreation( elapsed );
	VK_PipelineExec_Capture( vkVolCompute.pipeline, "volumetric_march.comp", true, elapsed, cpci.flags );
	VK_Debug_SetObjectName( VK_OBJECT_TYPE_PIPELINE, (uint64_t)vkVolCompute.pipeline, "VolumetricMarch" );

	VkSamplerCreateInfo sci;
	memset( &sci, 0, sizeof( sci ) );
	sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	if ( vkCreateSampler( vkCtx.device, &sci, NULL, &vkVolCompute.sampler ) != VK_SUCCESS ) {
		return "sampler";
	}

	const uint32_t views = VK_FRAMES_IN_FLIGHT * VK_VOLUMETRIC_VIEWS;
	VkDescriptorPoolSize sizes[ 3 ];
	sizes[ 0 ].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	sizes[ 0 ].descriptorCount = views * ( 1u + VK_VOLUMETRIC_MAX_MAPS + VK_VOLUMETRIC_MAX_CUBES + 2u );
	sizes[ 1 ].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	sizes[ 1 ].descriptorCount = views * 2u;
	sizes[ 2 ].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	sizes[ 2 ].descriptorCount = views * 2u;
	VkDescriptorPoolCreateInfo dpci;
	memset( &dpci, 0, sizeof( dpci ) );
	dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
	dpci.maxSets = views * 3u;
	dpci.poolSizeCount = 3u;
	dpci.pPoolSizes = sizes;
	if ( vkCreateDescriptorPool( vkCtx.device, &dpci, NULL, &vkVolCompute.pool ) != VK_SUCCESS ) {
		return "descriptor pool";
	}
	const VkDescriptorSetLayout targetLayout = VK_Exec_SingleImageSetLayout();
	const VkDescriptorSetLayout layouts[ 3 ] = { vkVolCompute.setLayout, targetLayout, targetLayout };
	for ( int slot = 0; slot < VK_FRAMES_IN_FLIGHT; slot++ ) {
		for ( uint32_t view = 0u; view < VK_VOLUMETRIC_VIEWS; view++ ) {
			VkDescriptorSet sets[ 3 ];
			VkDescriptorSetAllocateInfo dsai;
			memset( &dsai, 0, sizeof( dsai ) );
			dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			dsai.descriptorPool = vkVolCompute.pool;
			dsai.descriptorSetCount = 3u;
			dsai.pSetLayouts = layouts;
			if ( vkAllocateDescriptorSets( vkCtx.device, &dsai, sets ) != VK_SUCCESS ) {
				return "descriptor sets";
			}
			vkVolCompute.sets[ slot ][ view ] = sets[ 0 ];
			vkVolCompute.targetSets[ slot ][ view ][ 0 ] = sets[ 1 ];
			vkVolCompute.targetSets[ slot ][ view ][ 1 ] = sets[ 2 ];
		}
		if ( !VK_VolumetricCompute_CreateRecords( vkVolCompute.marches[ slot ],
				VK_VOLUMETRIC_VIEWS * VK_VOLUMETRIC_VIEW_MARCH_BYTES, "VolumetricMarches" )
				|| !VK_VolumetricCompute_CreateRecords( vkVolCompute.shadows[ slot ],
				VK_VOLUMETRIC_VIEWS * VK_VOLUMETRIC_VIEW_SHADOW_BYTES, "VolumetricShadows" ) ) {
			return "record buffer";
		}
	}
	return NULL;
}

bool VK_VolumetricCompute_Available( void ) {
	// one descriptor for the depth beside the arrays
	return r_vkVolumetricCompute.GetBool() && !vkVolCompute.failed
		&& vkCtx.device != VK_NULL_HANDLE && vkCtx.descriptorIndexingEnabled
		&& vkCtx.maxBindlessSampledImages > VK_VOLUMETRIC_MAX_MAPS + VK_VOLUMETRIC_MAX_CUBES;
}

// The slot's fences and compute batches are retired: its records are free.
void VK_VolumetricCompute_BeginFrame( int slot ) {
	if ( slot >= 0 && slot < VK_FRAMES_IN_FLIGHT ) {
		vkVolCompute.viewsUsed[ slot ] = 0u;
	}
}

bool VK_VolumetricCompute_BeginView( void ) {
	const int slot = VK_Exec_ActiveFrameSlot();
	if ( !VK_VolumetricCompute_Available() || slot < 0 || slot >= VK_FRAMES_IN_FLIGHT
			|| VK_Exec_SingleImageSetLayout() == VK_NULL_HANDLE ) {
		return false;
	}
	if ( !vkVolCompute.initialized ) {
		const char *failure = VK_VolumetricCompute_Create();
		if ( failure != NULL ) {
			common->Warning( "Vulkan: no compute march for volumetric lighting (%s); drawing it", failure );
			VK_VolumetricCompute_Shutdown();
			vkVolCompute.failed = true;
			return false;
		}
		vkVolCompute.initialized = true;
	}
	if ( vkVolCompute.viewsUsed[ slot ] >= VK_VOLUMETRIC_VIEWS ) {
		vkVolComputeStats.overBudget++;
		return false;
	}
	vkVolCompute.slot = slot;
	vkVolCompute.view = vkVolCompute.viewsUsed[ slot ];
	vkVolCompute.marchCount = 0u;
	vkVolCompute.shadowCount = 0u;
	vkVolCompute.mapCount = 0u;
	vkVolCompute.cubeCount = 0u;
	vkVolCompute.sharedMaps = true;
	vkVolCompute.unsharedImage = NULL;
	return true;
}

// The view's part of the slot's record buffers.
static VkDeviceSize VK_VolumetricCompute_MarchOffset( void ) {
	return vkVolCompute.view * VK_VOLUMETRIC_VIEW_MARCH_BYTES;
}

static VkDeviceSize VK_VolumetricCompute_ShadowOffset( void ) {
	return vkVolCompute.view * VK_VOLUMETRIC_VIEW_SHADOW_BYTES;
}

// The element of a map array that holds this view, appended when it is new.
static int VK_VolumetricCompute_Map( VkDescriptorImageInfo *maps, uint32_t &count, uint32_t capacity,
		VkImageView view, VkSampler sampler, VkImageLayout layout ) {
	for ( uint32_t i = 0u; i < count; i++ ) {
		if ( maps[ i ].imageView == view && maps[ i ].sampler == sampler ) {
			return (int)i;
		}
	}
	if ( count >= capacity ) {
		return -1;
	}
	maps[ count ].sampler = sampler;
	maps[ count ].imageView = view;
	maps[ count ].imageLayout = layout;
	return (int)count++;
}

static int VK_VolumetricCompute_ShadowMap( const vkShadowPassSampleResources_t &map ) {
	return map.isCube
		? VK_VolumetricCompute_Map( vkVolCompute.cubes, vkVolCompute.cubeCount, VK_VOLUMETRIC_MAX_CUBES,
			map.sampleView, map.rawSampler, map.imageLayout )
		: VK_VolumetricCompute_Map( vkVolCompute.maps, vkVolCompute.mapCount, VK_VOLUMETRIC_MAX_MAPS,
			map.sampleView, map.rawSampler, map.imageLayout );
}

int VK_VolumetricCompute_AddShadow( const vkVolumetricShadowBlock_t &block,
		const vkShadowPassSampleResources_t &map, const vkShadowPassSampleResources_t *movers ) {
	const uint32_t record = vkVolCompute.shadowCount;
	const int mapIndex = VK_VolumetricCompute_ShadowMap( map );
	const int moversIndex = movers != NULL ? VK_VolumetricCompute_ShadowMap( *movers ) : 0;
	if ( record >= VK_VOLUMETRIC_MAX_SHADOWS || mapIndex < 0 || moversIndex < 0 ) {
		vkVolComputeStats.overBudget++;
		return -1;
	}
	vkVolumetricShadowGpu_t gpu;
	gpu.block = block;
	gpu.maps[ 0 ] = (uint32_t)mapIndex;
	gpu.maps[ 1 ] = (uint32_t)moversIndex;
	gpu.maps[ 2 ] = gpu.maps[ 3 ] = 0u;
	memcpy( vkVolCompute.shadows[ vkVolCompute.slot ].mapped + VK_VolumetricCompute_ShadowOffset() + record * sizeof( gpu ), &gpu, sizeof( gpu ) );
	vkVolCompute.sharedMaps &= VK_Device_ShadowMapsSharedWithCompute();
	vkVolCompute.shadowCount++;
	return (int)record;
}

static const int VK_VOLUMETRIC_NO_IMAGE = -2;

static int VK_VolumetricCompute_LightImage( idImage *image ) {
	// loads the image when it is not resident yet, like a draw's binding
	if ( image == NULL || VK_Exec_ImageDescriptor( image->GetDeviceHandle(), true ) == VK_NULL_HANDLE ) {
		return VK_VOLUMETRIC_NO_IMAGE;
	}
	const vkImageEntry_t *entry = VK_Image_GetEntry( image->GetDeviceHandle() );
	if ( entry == NULL || entry->viewType != VK_IMAGE_VIEW_TYPE_2D || entry->view == VK_NULL_HANDLE
			|| entry->sampler == VK_NULL_HANDLE || entry->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ) {
		return VK_VOLUMETRIC_NO_IMAGE;
	}
	if ( !entry->sharedWithCompute && vkVolCompute.unsharedImage == NULL ) {
		vkVolCompute.unsharedImage = image;
	}
	return VK_VolumetricCompute_Map( vkVolCompute.maps, vkVolCompute.mapCount, VK_VOLUMETRIC_MAX_MAPS,
		entry->view, entry->sampler, entry->layout );
}

bool VK_VolumetricCompute_AddMarch( const vkVolumetricBlock_t &block, const vkVolumetricPush_t &fog,
		const int rect[ 4 ], idImage *light, idImage *falloff, uint32_t shadowKind, int shadow ) {
	const uint32_t record = vkVolCompute.marchCount;
	const int lightIndex = VK_VolumetricCompute_LightImage( light );
	const int falloffIndex = VK_VolumetricCompute_LightImage( falloff );
	if ( lightIndex == VK_VOLUMETRIC_NO_IMAGE || falloffIndex == VK_VOLUMETRIC_NO_IMAGE ) {
		vkVolComputeStats.noImage++;
		return false;
	}
	if ( record >= VK_VOLUMETRIC_MAX_MARCHES || lightIndex < 0 || falloffIndex < 0 ) {
		vkVolComputeStats.overBudget++;
		return false;
	}
	vkVolumetricMarchGpu_t gpu;
	gpu.block = block;
	gpu.fog = fog;
	memcpy( gpu.rect, rect, sizeof( gpu.rect ) );
	gpu.refs[ 0 ] = (uint32_t)lightIndex;
	gpu.refs[ 1 ] = (uint32_t)falloffIndex;
	gpu.refs[ 2 ] = (uint32_t)Max( shadow, 0 );
	gpu.refs[ 3 ] = shadowKind;
	memcpy( vkVolCompute.marches[ vkVolCompute.slot ].mapped + VK_VolumetricCompute_MarchOffset() + record * sizeof( gpu ), &gpu, sizeof( gpu ) );
	vkVolCompute.marchCount++;
	return true;
}

static bool VK_VolumetricCompute_EnsureTarget( vkVolumetricTargetImage_t &target, int width, int height ) {
	if ( target.image != VK_NULL_HANDLE && target.width == width && target.height == height ) {
		return true;
	}
	VK_VolumetricCompute_DestroyTarget( target, true );
	R_Volumetric_NoteTargetAllocation();
	VkImageCreateInfo ici;
	memset( &ici, 0, sizeof( ici ) );
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_VOLUMETRIC_FORMAT;
	ici.extent.width = (uint32_t)width;
	ici.extent.height = (uint32_t)height;
	ici.extent.depth = 1u;
	ici.mipLevels = 1u;
	ici.arrayLayers = 1u;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	uint32_t queueFamilies[ 2 ] = { 0u, 0u };
	VK_Device_ApplyAsyncComputeImageSharing( ici, queueFamilies );
	VmaAllocationCreateInfo aci;
	memset( &aci, 0, sizeof( aci ) );
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	if ( vmaCreateImage( vkCtx.allocator, &ici, &aci, &target.image, &target.allocation, NULL ) != VK_SUCCESS ) {
		memset( &target, 0, sizeof( target ) );
		return false;
	}
	VkImageViewCreateInfo ivci;
	memset( &ivci, 0, sizeof( ivci ) );
	ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	ivci.image = target.image;
	ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ivci.format = VK_VOLUMETRIC_FORMAT;
	ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	ivci.subresourceRange.levelCount = 1u;
	ivci.subresourceRange.layerCount = 1u;
	if ( vkCreateImageView( vkCtx.device, &ivci, NULL, &target.view ) != VK_SUCCESS ) {
		vmaDestroyImage( vkCtx.allocator, target.image, target.allocation );
		memset( &target, 0, sizeof( target ) );
		return false;
	}
	VK_Debug_SetObjectName( VK_OBJECT_TYPE_IMAGE, (uint64_t)target.image, "VolumetricMarchTarget" );
	target.width = width;
	target.height = height;
	return true;
}

static void VK_VolumetricCompute_WriteSets( const vkImageEntry_t &depth, const vkVolumetricTargetImage_t *targets, int targetMask ) {
	const int slot = vkVolCompute.slot;
	const VkDescriptorSet set = vkVolCompute.sets[ slot ][ vkVolCompute.view ];
	VkDescriptorImageInfo depthInfo;
	depthInfo.sampler = vkVolCompute.sampler;
	depthInfo.imageView = depth.view;
	depthInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	VkDescriptorImageInfo storage[ 2 ], sampled[ 2 ];
	VkDescriptorBufferInfo records[ 2 ];
	VkWriteDescriptorSet writes[ 9 ];
	memset( writes, 0, sizeof( writes ) );
	uint32_t count = 0u;
	auto add = [&]( VkDescriptorSet dst, uint32_t binding, VkDescriptorType type, uint32_t descriptors,
			const VkDescriptorImageInfo *images, const VkDescriptorBufferInfo *buffers ) {
		VkWriteDescriptorSet &write = writes[ count++ ];
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.dstSet = dst;
		write.dstBinding = binding;
		write.descriptorCount = descriptors;
		write.descriptorType = type;
		write.pImageInfo = images;
		write.pBufferInfo = buffers;
	};
	add( set, 0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, &depthInfo, NULL );
	for ( uint32_t i = 0u; i < 2u; i++ ) {
		// A view without fog, or without haze, does not write that target; the
		// binding still has to name an image.
		const vkVolumetricTargetImage_t &target = targets[ ( targetMask & ( 1 << i ) ) != 0 ? i : 1u - i ];
		storage[ i ].sampler = VK_NULL_HANDLE;
		storage[ i ].imageView = target.view;
		storage[ i ].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
		sampled[ i ].sampler = vkVolCompute.sampler;
		sampled[ i ].imageView = target.view;
		sampled[ i ].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		records[ i ].buffer = i == 0u ? vkVolCompute.marches[ slot ].buffer : vkVolCompute.shadows[ slot ].buffer;
		records[ i ].offset = i == 0u ? VK_VolumetricCompute_MarchOffset() : VK_VolumetricCompute_ShadowOffset();
		records[ i ].range = i == 0u ? VK_VOLUMETRIC_VIEW_MARCH_BYTES : VK_VOLUMETRIC_VIEW_SHADOW_BYTES;
		add( set, 1u + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, &storage[ i ], NULL );
		add( set, 3u + i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, NULL, &records[ i ] );
		add( vkVolCompute.targetSets[ slot ][ vkVolCompute.view ][ i ], 0u,
			VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, &sampled[ i ], NULL );
	}
	if ( vkVolCompute.mapCount > 0u ) {
		add( set, 5u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, vkVolCompute.mapCount, vkVolCompute.maps, NULL );
	}
	if ( vkVolCompute.cubeCount > 0u ) {
		add( set, 6u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, vkVolCompute.cubeCount, vkVolCompute.cubes, NULL );
	}
	vkUpdateDescriptorSets( vkCtx.device, count, writes, 0u, NULL );
}

// The targets' way in and out of the dispatch. global adds a dependency for
// everything else the dispatch reads, which the graphics queue needs around
// it; on the compute queue the semaphores carry that.
static void VK_VolumetricCompute_Barrier( VkCommandBuffer cmd, const vkVolumetricTargetImage_t *targets, int targetMask,
		bool before, bool global ) {
	VkImageMemoryBarrier2 images[ 2 ];
	memset( images, 0, sizeof( images ) );
	uint32_t count = 0u;
	for ( int i = 0; i < 2; i++ ) {
		if ( ( targetMask & ( 1 << i ) ) == 0 ) {
			continue;
		}
		VkImageMemoryBarrier2 &barrier = images[ count++ ];
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
		// Before: behind the composite that read the target last, which a
		// barrier orders on the graphics queue and a semaphore, waited for by
		// the compute stage, on the other.
		barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
			| ( before && global ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : 0u );
		barrier.srcAccessMask = before ? 0u : VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		barrier.dstStageMask = before || !global ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
			: VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
		barrier.dstAccessMask = before ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
			: global ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0u;
		barrier.oldLayout = before ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
		barrier.newLayout = before ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = targets[ i ].image;
		barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		barrier.subresourceRange.levelCount = 1u;
		barrier.subresourceRange.layerCount = 1u;
	}
	// The maps' own barriers know only the fragment shader. Before: their
	// writes reach the compute shader. After: a later write waits for its reads.
	VkMemoryBarrier2 memory;
	memset( &memory, 0, sizeof( memory ) );
	memory.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
	const VkPipelineStageFlags2 writers = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
	memory.srcStageMask = before ? writers : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	memory.srcAccessMask = before ? VK_ACCESS_2_MEMORY_WRITE_BIT : 0u;
	memory.dstStageMask = before ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : writers;
	memory.dstAccessMask = before ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0u;
	VkDependencyInfo dep;
	memset( &dep, 0, sizeof( dep ) );
	dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
	dep.memoryBarrierCount = global ? 1u : 0u;
	dep.pMemoryBarriers = &memory;
	dep.imageMemoryBarrierCount = count;
	dep.pImageMemoryBarriers = images;
	vkCmdPipelineBarrier2( cmd, &dep );
}

static void VK_VolumetricCompute_Record( VkCommandBuffer cmd, const vkVolumetricTargetImage_t *targets, int targetMask,
		const vkVolumetricViewPush_t &push, bool graphicsQueue ) {
	vkDebugLabelScope label( cmd, "VolumetricMarch", 0.55f, 0.70f, 0.90f, 1.0f );
	VK_VolumetricCompute_Barrier( cmd, targets, targetMask, true, graphicsQueue );
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkVolCompute.pipeline );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkVolCompute.pipelineLayout, 0u, 1u,
		&vkVolCompute.sets[ vkVolCompute.slot ][ vkVolCompute.view ], 0u, NULL );
	vkCmdPushConstants( cmd, vkVolCompute.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof( push ), &push );
	vkCmdDispatch( cmd, ( (uint32_t)push.targetSize[ 0 ] + 7u ) / 8u, ( (uint32_t)push.targetSize[ 1 ] + 7u ) / 8u, 1u );
	VK_VolumetricCompute_Barrier( cmd, targets, targetMask, false, graphicsQueue );
}

// Hands the view to the compute queue behind everything recorded so far.
static bool VK_VolumetricCompute_Submit( const vkVolumetricTargetImage_t *targets, int targetMask,
		const vkVolumetricViewPush_t &push, uint64_t &asyncValue ) {
	const int slot = vkVolCompute.slot;
	if ( !vkVolCompute.sharedMaps || vkVolCompute.unsharedImage != NULL ) {
		if ( vkVolComputeStats.unshared++ == 0u ) {
			common->DPrintf( "Vulkan: the volumetric march stays on the graphics queue for %s\n",
				vkVolCompute.unsharedImage != NULL ? vkVolCompute.unsharedImage->GetName() : "the shadow maps" );
		}
		return false;
	}
	// One split now and one where the composite waits. Without the second the
	// whole shading of the view would wait instead.
	if ( !VK_AsyncCompute_SplitsLeft( vkCtx.asyncComputeSlots[ slot ], 2u ) ) {
		vkVolComputeStats.noBatch++;
		return false;
	}
	VkCommandBuffer cmd = VK_Device_BeginAsyncComputeCmd( slot );
	if ( cmd == VK_NULL_HANDLE ) {
		vkVolComputeStats.noBatch++;
		return false;
	}
	uint64_t graphicsValue = 0u;
	if ( !VK_Exec_FlushGraphicsSegmentForAsyncCompute( true, graphicsValue ) ) {
		(void)vkEndCommandBuffer( cmd );
		vkVolComputeStats.noBatch++;
		return false;
	}
	VK_VolumetricCompute_Record( cmd, targets, targetMask, push, false );
	// On the timeline of async SSAO: both wait for the graphics queue and are
	// waited for in the order they are submitted, so the later value covers the
	// earlier one.
	asyncValue = VK_Device_SubmitAsyncComputeCmd( slot, cmd, graphicsValue, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0u, "async.volumetricMarch", false, 0u, true );
	if ( asyncValue == 0u ) {
		return false;
	}
	VK_Device_SetLastSSAOComputeValue( slot, asyncValue );
	VK_Device_NoteAsyncComputeStat( 8 );
	return true;
}

bool VK_VolumetricCompute_Dispatch( idImage *depth, const float depthRow[ 4 ], int targetWidth, int targetHeight,
		int pool, int targets, bool async, uint64_t &asyncValue ) {
	asyncValue = 0u;
	const int slot = vkVolCompute.slot;
	if ( depth == NULL || vkVolCompute.marchCount == 0u || targets == 0 || pool < 0 || pool >= VOLUMETRIC_TARGET_SLOTS ) {
		return false;
	}
	vkVolumetricTargetImage_t *images = vkVolCompute.targets[ pool ];
	for ( int i = 0; i < 2; i++ ) {
		if ( ( targets & ( 1 << i ) ) != 0 && !VK_VolumetricCompute_EnsureTarget( images[ i ], targetWidth, targetHeight ) ) {
			return false;
		}
	}
	VK_Exec_TransitionImageForSampling( depth );
	const vkImageEntry_t *depthEntry = VK_Image_GetEntry( depth->GetDeviceHandle() );
	if ( depthEntry == NULL || depthEntry->view == VK_NULL_HANDLE
			|| depthEntry->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ) {
		return false;
	}
	vkVolumetricViewPush_t push;
	memcpy( push.depthRow, depthRow, sizeof( push.depthRow ) );
	push.targetSize[ 0 ] = targetWidth;
	push.targetSize[ 1 ] = targetHeight;
	push.marchCount = vkVolCompute.marchCount;
	push.targets = (uint32_t)targets;
	if ( vmaFlushAllocation( vkCtx.allocator, vkVolCompute.marches[ slot ].allocation,
			VK_VolumetricCompute_MarchOffset(), push.marchCount * sizeof( vkVolumetricMarchGpu_t ) ) != VK_SUCCESS
			|| ( vkVolCompute.shadowCount > 0u && vmaFlushAllocation( vkCtx.allocator, vkVolCompute.shadows[ slot ].allocation,
			VK_VolumetricCompute_ShadowOffset(),
			vkVolCompute.shadowCount * sizeof( vkVolumetricShadowGpu_t ) ) != VK_SUCCESS ) ) {
		return false;
	}
	VK_VolumetricCompute_WriteSets( *depthEntry, images, targets );

	const bool submitted = async && VK_VolumetricCompute_Submit( images, targets, push, asyncValue );
	if ( !submitted ) {
		if ( async || vkCtx.presentationBlocked ) {
			// The caller comes back for the graphics queue once the view is shaded.
			return false;
		}
		const VkCommandBuffer cmd = VK_Exec_SuspendRendering();
		if ( cmd == VK_NULL_HANDLE ) {
			return false;
		}
		VK_VolumetricCompute_Record( cmd, images, targets, push, true );
		vkVolComputeStats.graphicsViews++;
	} else {
		vkVolComputeStats.asyncViews++;
	}
	vkVolComputeStats.marches += push.marchCount;
	vkVolCompute.viewsUsed[ slot ]++;
	return true;
}

VkDescriptorSet VK_VolumetricCompute_TargetSet( int target ) {
	return vkVolCompute.targetSets[ vkVolCompute.slot ][ vkVolCompute.view ][ target == VK_VOLUMETRIC_TARGET_FOG ? 1 : 0 ];
}

void VK_VolumetricCompute_PrintInfo( bool reset ) {
	common->Printf( "Vulkan volumetric march: compute=%d views(graphics=%llu async=%llu) marches=%llu fallbacks(budget=%llu image=%llu unshared=%llu noBatch=%llu)\n",
		VK_VolumetricCompute_Available() ? 1 : 0,
		static_cast<unsigned long long>( vkVolComputeStats.graphicsViews ),
		static_cast<unsigned long long>( vkVolComputeStats.asyncViews ),
		static_cast<unsigned long long>( vkVolComputeStats.marches ),
		static_cast<unsigned long long>( vkVolComputeStats.overBudget ),
		static_cast<unsigned long long>( vkVolComputeStats.noImage ),
		static_cast<unsigned long long>( vkVolComputeStats.unshared ),
		static_cast<unsigned long long>( vkVolComputeStats.noBatch ) );
	if ( reset ) {
		memset( &vkVolComputeStats, 0, sizeof( vkVolComputeStats ) );
	}
}

#endif /* OPENQ4_RENDERER_VK_MODULE */
