// Copyright (C) 2026 DarkMatter Productions
//

#ifdef OPENQ4_RENDERER_VK_MODULE

#include "../../idlib/precompiled.h"
#pragma hdrstop

#include "../tr_local.h"
#include "../OcclusionCulling.h"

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
#include <cstring>

#include "volk.h"
#include "vk_mem_alloc.h"

#include "VulkanDevice.h"
#include "vk_Image.h"
#include "vk_ExecutorHooks.h"
#include "vk_GpuDriven.h"
#include "shaders/gpu_driven_shaders_spv.h"

// Helpers defined in vk_GuiExecutor.cpp / vk_PostProcess.cpp
extern int VK_PostProcess_DepthFillPhase( const drawSurf_t *surf, int captures );

namespace {

struct vkGpuDrivenBuffer_t {
	VkBuffer		buffer;
	VmaAllocation	allocation;
	void *			mapped;
	VkDeviceSize	size;
};

struct vkGpuDrivenHiZPyramid_t {
	VkImage			image;
	VmaAllocation	allocation;
	VkImageView		fullView;
	VkImageView		mipViews[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ];
	VkImageLayout	mipLayouts[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ];
	uint32_t		width0;
	uint32_t		height0;
	uint32_t		vpWidth;
	uint32_t		vpHeight;
	uint32_t		mipCount;
	uint64_t		generation;
};

struct vkGpuDrivenSourceDepth_t {
	VkImage			image;
	VmaAllocation	allocation;
	VkImageView		sampledView;
	VkImageView		attachView;
	VkImageLayout	layout;
	VkFormat		format;
	uint32_t		width;
	uint32_t		height;
};

struct vkGpuDrivenEyeHistory_t {
	bool			prevValid;
	int				prevSlot;
	int				prevFrameCount;
	uint32_t		prevVpWidth;
	uint32_t		prevVpHeight;
	float			prevVP[ 16 ];
	float			prevViewOrg[ 3 ];

	// Current view Hi-Z state (valid for the active viewDef after Hi-Z build).
	const viewDef_t *currViewDef;
	int				currSlot;
	int				currFrameCount;
	uint32_t		currVpWidth;
	uint32_t		currVpHeight;
	float			currVP[ 16 ];
	bool			currValid;
};

struct vkGpuDrivenDepthBucket_t {
	VkBuffer		vertBuffer;
	VkBuffer		idxBuffer;
	VkCullModeFlags	cullMode;
	VkFrontFace		frontFace;
	VkRect2D		scissor;
	uint32_t		firstCandidate;
	uint32_t		candidateCount;
};

struct vkGpuDrivenActiveDepthState_t {
	bool			active;
	bool			usedPrevHiZ;
	bool			twoPhase;
	bool			clipZeroToOne;
	int				slot;
	int				eye;
	uint32_t		vpWidth;
	uint32_t		vpHeight;
	float			currVP[ 16 ];
	float			prevVP[ 16 ];
	uint32_t		candidateCount;
	uint32_t		phase1PassIdx;
	uint32_t		phase1CandBase;
	uint32_t		phase1CmdBase;
	uint32_t		phase1CountBase;
	vkGpuDrivenDepthBucket_t buckets[ VK_GPU_DRIVEN_MAX_BATCHES ];
	uint32_t		bucketCount;
	uint32_t		fallbackCount;
};

struct vkGpuDrivenState_t {
	bool					initialized;
	bool					initFailed;
	bool					loggedFirstUse;

	VkShaderModule			hizCompModule;
	VkShaderModule			cullCompModule;
	VkShaderModule			depthVertModule;
	VkShaderModule			depthFragModule;
	VkShaderModule			shadowVertModule;
	VkShaderModule			shadowFragModule;
	VkShaderModule			clusteredIndirectVertModule;
	VkShaderModule			clusteredClassicIndirectFragModule;
	VkShaderModule			clusteredClassicHdrIndirectFragModule;
	VkShaderModule			clusteredPbrIndirectFragModule;
	VkShaderModule			clusteredPbrHdrIndirectFragModule;

	VkSampler				pointClampSampler;

	VkDescriptorSetLayout	hizSetLayout;
	VkPipelineLayout		hizPipelineLayout;
	VkPipeline				hizPipeline;

	VkDescriptorSetLayout	cullSetLayout;
	VkPipelineLayout		cullPipelineLayout;
	VkPipeline				cullPipeline;

	VkDescriptorSetLayout	drawDataSetLayout;
	VkPipelineLayout		depthPipelineLayout;
	VkPipelineLayout		shadowPipelineLayout;
	VkPipeline				shadowPipeline[ 2 ];
	VkFormat				shadowPipelineFormat[ 2 ];

	VkDescriptorPool		descriptorPool;

	VkDeviceSize			viewUboStride;
	uint32_t				candElemAlign;
	uint32_t				batchElemAlign;
	uint32_t				cmdElemAlign;
	uint32_t				candCap;
	uint32_t				batchCap;
	uint32_t				cmdCap;
	vkGpuDrivenBuffer_t		viewUboBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenBuffer_t		candidateBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenBuffer_t		batchRangeBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenBuffer_t		depthDrawDataBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenBuffer_t		shadowDrawDataBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenBuffer_t		indirectCmdBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenBuffer_t		drawCountBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenBuffer_t		phase2QueueBuffers[ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenBuffer_t		statsBuffers[ VK_FRAMES_IN_FLIGHT ];

	VkDescriptorSet			hizSets[ VK_GPU_DRIVEN_MAX_EYES ][ VK_FRAMES_IN_FLIGHT ][ VK_GPU_DRIVEN_MAX_HIZ_PASSES ];
	uint64_t				hizBoundPyrGen[ VK_GPU_DRIVEN_MAX_EYES ][ VK_FRAMES_IN_FLIGHT ];
	VkImageView				hizBoundSrcView[ VK_GPU_DRIVEN_MAX_EYES ][ VK_FRAMES_IN_FLIGHT ];
	VkDescriptorSet			cullSets[ VK_FRAMES_IN_FLIGHT ][ VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT ];
	VkDescriptorSet			depthDrawSets[ VK_FRAMES_IN_FLIGHT ];
	VkDescriptorSet			shadowDrawSets[ VK_FRAMES_IN_FLIGHT ];

	vkGpuDrivenHiZPyramid_t		hizPyramids[ VK_GPU_DRIVEN_MAX_EYES ][ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenSourceDepth_t	sourceDepths[ VK_GPU_DRIVEN_MAX_EYES ][ VK_FRAMES_IN_FLIGHT ];
	vkGpuDrivenEyeHistory_t		eyeHistory[ VK_GPU_DRIVEN_MAX_EYES ];

	// Per-slot linear cursors reset in VK_GpuDriven_BeginFrame(slot).
	uint32_t				passesUsed[ VK_FRAMES_IN_FLIGHT ];
	uint32_t				candidatesUsed[ VK_FRAMES_IN_FLIGHT ];
	uint32_t				batchesUsed[ VK_FRAMES_IN_FLIGHT ];
	uint32_t				indirectCmdsUsed[ VK_FRAMES_IN_FLIGHT ];
	uint32_t				depthDrawsUsed[ VK_FRAMES_IN_FLIGHT ];
	uint32_t				shadowDrawsUsed[ VK_FRAMES_IN_FLIGHT ];
	bool					statsDirty[ VK_FRAMES_IN_FLIGHT ];

	uint64_t				hizGenerationCounter;
	vkGpuDrivenActiveDepthState_t activeDepth;
};

static vkGpuDrivenState_t vkGpuDriven;

static inline bool VK_GpuDriven_UseIndirectCount( void ) {
	return vkCtx.drawIndirectCountSupported && r_occlusionIndirectCount.GetBool();
}

static VkDeviceSize VK_GpuDriven_AlignUp( VkDeviceSize v, VkDeviceSize align ) {
	if ( align <= 1u ) {
		return v;
	}
	return ( v + align - 1u ) & ~( align - 1u );
}

static bool VK_GpuDriven_FormatHasStencil( VkFormat fmt ) {
	return fmt == VK_FORMAT_D16_UNORM_S8_UINT
			|| fmt == VK_FORMAT_D24_UNORM_S8_UINT
			|| fmt == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

static void VK_GpuDriven_DestroyBuffer( vkGpuDrivenBuffer_t &b ) {
	if ( b.buffer != VK_NULL_HANDLE && vkCtx.allocator != NULL ) {
		vmaDestroyBuffer( vkCtx.allocator, b.buffer, b.allocation );
	}
	memset( &b, 0, sizeof( b ) );
}

static bool VK_GpuDriven_CreateBuffer( vkGpuDrivenBuffer_t &out, VkDeviceSize bytes,
		VkBufferUsageFlags usage, bool hostVisible, bool hostReadback, const char *name ) {
	memset( &out, 0, sizeof( out ) );
	VkBufferCreateInfo bci;
	memset( &bci, 0, sizeof( bci ) );
	bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bci.size = bytes;
	bci.usage = usage;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	VmaAllocationCreateInfo aci;
	memset( &aci, 0, sizeof( aci ) );
	if ( hostReadback ) {
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	} else if ( hostVisible ) {
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	} else {
		aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	}

	VmaAllocationInfo info;
	memset( &info, 0, sizeof( info ) );
	if ( vmaCreateBuffer( vkCtx.allocator, &bci, &aci, &out.buffer, &out.allocation, &info ) != VK_SUCCESS ) {
		return false;
	}
	out.mapped = ( hostVisible || hostReadback ) ? info.pMappedData : NULL;
	out.size = bytes;
	if ( ( hostVisible || hostReadback ) && out.mapped == NULL ) {
		VK_GpuDriven_DestroyBuffer( out );
		return false;
	}
	VK_Debug_SetObjectName( VK_OBJECT_TYPE_BUFFER, (uint64_t)out.buffer, name );
	return true;
}

static VkShaderModule VK_GpuDriven_CreateShaderModule( const unsigned char *code, unsigned int size, const char *name ) {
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

static void VK_GpuDriven_RetireHiZPyramid( vkGpuDrivenHiZPyramid_t &pyr, bool immediate ) {
	if ( immediate ) {
		for ( uint32_t m = 0u; m < VK_GPU_DRIVEN_MAX_HIZ_MIPS; ++m ) {
			if ( pyr.mipViews[ m ] != VK_NULL_HANDLE && vkCtx.device != VK_NULL_HANDLE ) {
				vkDestroyImageView( vkCtx.device, pyr.mipViews[ m ], NULL );
			}
		}
		if ( pyr.fullView != VK_NULL_HANDLE && vkCtx.device != VK_NULL_HANDLE ) {
			vkDestroyImageView( vkCtx.device, pyr.fullView, NULL );
		}
		if ( pyr.image != VK_NULL_HANDLE && vkCtx.allocator != NULL ) {
			vmaDestroyImage( vkCtx.allocator, pyr.image, pyr.allocation );
		}
	} else {
		for ( uint32_t m = 0u; m < VK_GPU_DRIVEN_MAX_HIZ_MIPS; ++m ) {
			if ( pyr.mipViews[ m ] != VK_NULL_HANDLE ) {
				VK_Device_DeferDestroy( VK_NULL_HANDLE, pyr.mipViews[ m ], VK_NULL_HANDLE, VK_NULL_HANDLE );
			}
		}
		if ( pyr.image != VK_NULL_HANDLE || pyr.fullView != VK_NULL_HANDLE ) {
			VK_Device_DeferDestroy( pyr.image, pyr.fullView, VK_NULL_HANDLE, pyr.allocation );
		}
	}
	memset( &pyr, 0, sizeof( pyr ) );
}

static void VK_GpuDriven_RetireSourceDepth( vkGpuDrivenSourceDepth_t &sd, bool immediate ) {
	if ( immediate ) {
		if ( sd.sampledView != VK_NULL_HANDLE && vkCtx.device != VK_NULL_HANDLE ) {
			vkDestroyImageView( vkCtx.device, sd.sampledView, NULL );
		}
		if ( sd.attachView != VK_NULL_HANDLE && vkCtx.device != VK_NULL_HANDLE ) {
			vkDestroyImageView( vkCtx.device, sd.attachView, NULL );
		}
		if ( sd.image != VK_NULL_HANDLE && vkCtx.allocator != NULL ) {
			vmaDestroyImage( vkCtx.allocator, sd.image, sd.allocation );
		}
	} else {
		if ( sd.sampledView != VK_NULL_HANDLE ) {
			VK_Device_DeferDestroy( VK_NULL_HANDLE, sd.sampledView, VK_NULL_HANDLE, VK_NULL_HANDLE );
		}
		if ( sd.image != VK_NULL_HANDLE || sd.attachView != VK_NULL_HANDLE ) {
			VK_Device_DeferDestroy( sd.image, sd.attachView, VK_NULL_HANDLE, sd.allocation );
		}
	}
	memset( &sd, 0, sizeof( sd ) );
}

static bool VK_GpuDriven_EnsureHiZPyramid( int eye, int slot, uint32_t vpWidth, uint32_t vpHeight ) {
	if ( eye < 0 || eye >= static_cast<int>( VK_GPU_DRIVEN_MAX_EYES )
			|| slot < 0 || slot >= VK_FRAMES_IN_FLIGHT
			|| vpWidth == 0u || vpHeight == 0u ) {
		return false;
	}
	uint32_t w0 = 0u, h0 = 0u;
	vkGpuDrivenHiZLevel_t levels[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ];
	const uint32_t mipCount = VK_GpuDriven_ComputePow2HiZ( vpWidth, vpHeight, w0, h0, levels );
	if ( mipCount == 0u ) {
		return false;
	}

	vkGpuDrivenHiZPyramid_t &pyr = vkGpuDriven.hizPyramids[ eye ][ slot ];
	if ( pyr.image != VK_NULL_HANDLE && pyr.width0 == w0 && pyr.height0 == h0 && pyr.mipCount == mipCount ) {
		pyr.vpWidth = vpWidth;
		pyr.vpHeight = vpHeight;
		return true;
	}

	if ( pyr.image != VK_NULL_HANDLE ) {
		VK_GpuDriven_RetireHiZPyramid( pyr, false );
	}

	VkImageCreateInfo ici;
	memset( &ici, 0, sizeof( ici ) );
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R32_SFLOAT;
	ici.extent.width = w0;
	ici.extent.height = h0;
	ici.extent.depth = 1u;
	ici.mipLevels = mipCount;
	ici.arrayLayers = 1u;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo aci;
	memset( &aci, 0, sizeof( aci ) );
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

	if ( vmaCreateImage( vkCtx.allocator, &ici, &aci, &pyr.image, &pyr.allocation, NULL ) != VK_SUCCESS ) {
		memset( &pyr, 0, sizeof( pyr ) );
		return false;
	}
	VK_Debug_SetObjectName( VK_OBJECT_TYPE_IMAGE, (uint64_t)pyr.image,
			va( "vk.gpuDriven.hiz[%d][%d]", eye, slot ) );

	VkImageViewCreateInfo vci;
	memset( &vci, 0, sizeof( vci ) );
	vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vci.image = pyr.image;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = VK_FORMAT_R32_SFLOAT;
	vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vci.subresourceRange.baseMipLevel = 0u;
	vci.subresourceRange.levelCount = mipCount;
	vci.subresourceRange.baseArrayLayer = 0u;
	vci.subresourceRange.layerCount = 1u;
	if ( vkCreateImageView( vkCtx.device, &vci, NULL, &pyr.fullView ) != VK_SUCCESS ) {
		VK_GpuDriven_RetireHiZPyramid( pyr, false );
		return false;
	}

	for ( uint32_t m = 0u; m < mipCount; ++m ) {
		vci.subresourceRange.baseMipLevel = m;
		vci.subresourceRange.levelCount = 1u;
		if ( vkCreateImageView( vkCtx.device, &vci, NULL, &pyr.mipViews[ m ] ) != VK_SUCCESS ) {
			VK_GpuDriven_RetireHiZPyramid( pyr, false );
			return false;
		}
		pyr.mipLayouts[ m ] = VK_IMAGE_LAYOUT_UNDEFINED;
	}

	pyr.width0 = w0;
	pyr.height0 = h0;
	pyr.vpWidth = vpWidth;
	pyr.vpHeight = vpHeight;
	pyr.mipCount = mipCount;
	pyr.generation = ++vkGpuDriven.hizGenerationCounter;
	return true;
}

static bool VK_GpuDriven_EnsureSourceDepth( int eye, int slot, VkFormat format, uint32_t width, uint32_t height ) {
	if ( eye < 0 || eye >= static_cast<int>( VK_GPU_DRIVEN_MAX_EYES )
			|| slot < 0 || slot >= VK_FRAMES_IN_FLIGHT || format == VK_FORMAT_UNDEFINED
			|| width == 0u || height == 0u ) {
		return false;
	}
	vkGpuDrivenSourceDepth_t &sd = vkGpuDriven.sourceDepths[ eye ][ slot ];
	if ( sd.image != VK_NULL_HANDLE && sd.format == format && sd.width == width && sd.height == height ) {
		return true;
	}
	if ( sd.image != VK_NULL_HANDLE ) {
		VK_GpuDriven_RetireSourceDepth( sd, false );
	}

	VkImageCreateInfo ici;
	memset( &ici, 0, sizeof( ici ) );
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = format;
	ici.extent.width = width;
	ici.extent.height = height;
	ici.extent.depth = 1u;
	ici.mipLevels = 1u;
	ici.arrayLayers = 1u;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
			| VK_IMAGE_USAGE_TRANSFER_DST_BIT
			| VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo aci;
	memset( &aci, 0, sizeof( aci ) );
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

	if ( vmaCreateImage( vkCtx.allocator, &ici, &aci, &sd.image, &sd.allocation, NULL ) != VK_SUCCESS ) {
		memset( &sd, 0, sizeof( sd ) );
		return false;
	}
	VK_Debug_SetObjectName( VK_OBJECT_TYPE_IMAGE, (uint64_t)sd.image,
			va( "vk.gpuDriven.srcDepth[%d]", slot ) );

	VkImageViewCreateInfo vci;
	memset( &vci, 0, sizeof( vci ) );
	vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vci.image = sd.image;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = format;
	vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	vci.subresourceRange.levelCount = 1u;
	vci.subresourceRange.layerCount = 1u;
	if ( vkCreateImageView( vkCtx.device, &vci, NULL, &sd.sampledView ) != VK_SUCCESS ) {
		VK_GpuDriven_RetireSourceDepth( sd, false );
		return false;
	}

	vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT
			| ( VK_GpuDriven_FormatHasStencil( format ) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u );
	if ( vkCreateImageView( vkCtx.device, &vci, NULL, &sd.attachView ) != VK_SUCCESS ) {
		VK_GpuDriven_RetireSourceDepth( sd, false );
		return false;
	}

	sd.layout = VK_IMAGE_LAYOUT_UNDEFINED;
	sd.format = format;
	sd.width = width;
	sd.height = height;
	return true;
}

static bool VK_GpuDriven_EnsureInit( void ) {
	if ( vkGpuDriven.initialized ) {
		return true;
	}
	if ( vkGpuDriven.initFailed || !VK_GpuDriven_Available() ) {
		return false;
	}

	auto failInit = [&]( const char *reason ) -> bool {
		common->Warning( "Vulkan: GPU-driven visibility initialization failed (%s); falling back to classic path", reason );
		VK_GpuDriven_Shutdown();
		vkGpuDriven.initFailed = true;
		return false;
	};

	vkGpuDriven.hizCompModule = VK_GpuDriven_CreateShaderModule(
			vk_hiz_downsample_comp_spv, vk_hiz_downsample_comp_spv_size, "hiz_downsample.comp" );
	vkGpuDriven.cullCompModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_cull_comp_spv, vk_gpu_cull_comp_spv_size, "gpu_cull.comp" );
	vkGpuDriven.depthVertModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_depth_indirect_vert_spv, vk_gpu_depth_indirect_vert_spv_size, "gpu_depth_indirect.vert" );
	vkGpuDriven.depthFragModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_depth_indirect_frag_spv, vk_gpu_depth_indirect_frag_spv_size, "gpu_depth_indirect.frag" );
	vkGpuDriven.shadowVertModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_shadow_indirect_vert_spv, vk_gpu_shadow_indirect_vert_spv_size, "gpu_shadow_indirect.vert" );
	vkGpuDriven.shadowFragModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_shadow_indirect_frag_spv, vk_gpu_shadow_indirect_frag_spv_size, "gpu_shadow_indirect.frag" );
	vkGpuDriven.clusteredIndirectVertModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_clustered_indirect_vert_spv, vk_gpu_clustered_indirect_vert_spv_size, "gpu_clustered_indirect.vert" );
	vkGpuDriven.clusteredClassicIndirectFragModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_clustered_classic_indirect_frag_spv, vk_gpu_clustered_classic_indirect_frag_spv_size, "gpu_clustered_classic_indirect.frag" );
	vkGpuDriven.clusteredClassicHdrIndirectFragModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_clustered_classic_hdr_indirect_frag_spv, vk_gpu_clustered_classic_hdr_indirect_frag_spv_size, "gpu_clustered_classic_hdr_indirect.frag" );
	vkGpuDriven.clusteredPbrIndirectFragModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_clustered_pbr_indirect_frag_spv, vk_gpu_clustered_pbr_indirect_frag_spv_size, "gpu_clustered_pbr_indirect.frag" );
	vkGpuDriven.clusteredPbrHdrIndirectFragModule = VK_GpuDriven_CreateShaderModule(
			vk_gpu_clustered_pbr_hdr_indirect_frag_spv, vk_gpu_clustered_pbr_hdr_indirect_frag_spv_size, "gpu_clustered_pbr_hdr_indirect.frag" );

	if ( vkGpuDriven.hizCompModule == VK_NULL_HANDLE
			|| vkGpuDriven.cullCompModule == VK_NULL_HANDLE
			|| vkGpuDriven.depthVertModule == VK_NULL_HANDLE
			|| vkGpuDriven.depthFragModule == VK_NULL_HANDLE
			|| vkGpuDriven.shadowVertModule == VK_NULL_HANDLE
			|| vkGpuDriven.shadowFragModule == VK_NULL_HANDLE
			|| vkGpuDriven.clusteredIndirectVertModule == VK_NULL_HANDLE
			|| vkGpuDriven.clusteredClassicIndirectFragModule == VK_NULL_HANDLE
			|| vkGpuDriven.clusteredClassicHdrIndirectFragModule == VK_NULL_HANDLE
			|| vkGpuDriven.clusteredPbrIndirectFragModule == VK_NULL_HANDLE
			|| vkGpuDriven.clusteredPbrHdrIndirectFragModule == VK_NULL_HANDLE ) {
		return failInit( "shader modules" );
	}

	// Point-clamp sampler for exact texelFetch Hi-Z reads.
	{
		VkSamplerCreateInfo sci;
		memset( &sci, 0, sizeof( sci ) );
		sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		sci.magFilter = VK_FILTER_NEAREST;
		sci.minFilter = VK_FILTER_NEAREST;
		sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sci.maxLod = VK_LOD_CLAMP_NONE;
		if ( vkCreateSampler( vkCtx.device, &sci, NULL, &vkGpuDriven.pointClampSampler ) != VK_SUCCESS ) {
			return failInit( "point clamp sampler" );
		}
	}

	// 1. Hi-Z Downsample layout & compute pipeline (5-mip-per-dispatch LDS pyramid).
	{
		VkDescriptorSetLayoutBinding bindings[ 1u + VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS ];
		memset( bindings, 0, sizeof( bindings ) );
		bindings[ 0 ].binding = 0u;
		bindings[ 0 ].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		bindings[ 0 ].descriptorCount = 1u;
		bindings[ 0 ].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		for ( uint32_t k = 0u; k < VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS; ++k ) {
			bindings[ 1u + k ].binding = 1u + k;
			bindings[ 1u + k ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
			bindings[ 1u + k ].descriptorCount = 1u;
			bindings[ 1u + k ].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		}

		VkDescriptorSetLayoutCreateInfo dslci;
		memset( &dslci, 0, sizeof( dslci ) );
		dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dslci.bindingCount = 1u + VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS;
		dslci.pBindings = bindings;
		if ( vkCreateDescriptorSetLayout( vkCtx.device, &dslci, NULL, &vkGpuDriven.hizSetLayout ) != VK_SUCCESS ) {
			return failInit( "Hi-Z set layout" );
		}

		VkPushConstantRange pcr;
		pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		pcr.offset = 0u;
		pcr.size = sizeof( vkGpuDrivenHiZPush_t );

		VkPipelineLayoutCreateInfo plci;
		memset( &plci, 0, sizeof( plci ) );
		plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		plci.setLayoutCount = 1u;
		plci.pSetLayouts = &vkGpuDriven.hizSetLayout;
		plci.pushConstantRangeCount = 1u;
		plci.pPushConstantRanges = &pcr;
		if ( vkCreatePipelineLayout( vkCtx.device, &plci, NULL, &vkGpuDriven.hizPipelineLayout ) != VK_SUCCESS ) {
			return failInit( "Hi-Z pipeline layout" );
		}

		VkComputePipelineCreateInfo cpci;
		memset( &cpci, 0, sizeof( cpci ) );
		cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		cpci.stage.module = vkGpuDriven.hizCompModule;
		cpci.stage.pName = "main";
		cpci.layout = vkGpuDriven.hizPipelineLayout;
		const auto t0 = std::chrono::steady_clock::now();
		const VkResult hizRes = vkCreateComputePipelines( vkCtx.device, vkCtx.pipelineCache, 1u, &cpci, NULL, &vkGpuDriven.hizPipeline );
		const uint64 hizUs = static_cast<uint64>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - t0 ).count() );
		if ( hizRes != VK_SUCCESS ) {
			return failInit( "Hi-Z compute pipeline" );
		}
		VK_Device_RecordPipelineCreation( hizUs );
	}

	// 2. GPU Cull layout & compute pipeline.
	{
		VkDescriptorSetLayoutBinding bindings[ 8 ];
		memset( bindings, 0, sizeof( bindings ) );
		bindings[ 0 ].binding = 0u;
		bindings[ 0 ].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		bindings[ 0 ].descriptorCount = 1u;
		bindings[ 0 ].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		for ( uint32_t b = 1u; b <= 6u; ++b ) {
			bindings[ b ].binding = b;
			bindings[ b ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			bindings[ b ].descriptorCount = 1u;
			bindings[ b ].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		}
		bindings[ 7 ].binding = 7u;
		bindings[ 7 ].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		bindings[ 7 ].descriptorCount = 1u;
		bindings[ 7 ].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

		VkDescriptorSetLayoutCreateInfo dslci;
		memset( &dslci, 0, sizeof( dslci ) );
		dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dslci.bindingCount = 8u;
		dslci.pBindings = bindings;
		if ( vkCreateDescriptorSetLayout( vkCtx.device, &dslci, NULL, &vkGpuDriven.cullSetLayout ) != VK_SUCCESS ) {
			return failInit( "cull set layout" );
		}

		VkPipelineLayoutCreateInfo plci;
		memset( &plci, 0, sizeof( plci ) );
		plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		plci.setLayoutCount = 1u;
		plci.pSetLayouts = &vkGpuDriven.cullSetLayout;
		if ( vkCreatePipelineLayout( vkCtx.device, &plci, NULL, &vkGpuDriven.cullPipelineLayout ) != VK_SUCCESS ) {
			return failInit( "cull pipeline layout" );
		}

		VkComputePipelineCreateInfo cpci;
		memset( &cpci, 0, sizeof( cpci ) );
		cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		cpci.stage.module = vkGpuDriven.cullCompModule;
		cpci.stage.pName = "main";
		cpci.layout = vkGpuDriven.cullPipelineLayout;
		const auto t0 = std::chrono::steady_clock::now();
		const VkResult cullRes = vkCreateComputePipelines( vkCtx.device, vkCtx.pipelineCache, 1u, &cpci, NULL, &vkGpuDriven.cullPipeline );
		const uint64 cullUs = static_cast<uint64>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - t0 ).count() );
		if ( cullRes != VK_SUCCESS ) {
			return failInit( "cull compute pipeline" );
		}
		VK_Device_RecordPipelineCreation( cullUs );
	}

	// 3. DrawData SSBO layout for depth & shadow indirect graphics pipelines.
	{
		VkDescriptorSetLayoutBinding b;
		memset( &b, 0, sizeof( b ) );
		b.binding = 0u;
		b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		b.descriptorCount = 1u;
		b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

		VkDescriptorSetLayoutCreateInfo dslci;
		memset( &dslci, 0, sizeof( dslci ) );
		dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dslci.bindingCount = 1u;
		dslci.pBindings = &b;
		if ( vkCreateDescriptorSetLayout( vkCtx.device, &dslci, NULL, &vkGpuDriven.drawDataSetLayout ) != VK_SUCCESS ) {
			return failInit( "drawData set layout" );
		}

		VkPipelineLayoutCreateInfo plci;
		memset( &plci, 0, sizeof( plci ) );
		plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		plci.setLayoutCount = 1u;
		plci.pSetLayouts = &vkGpuDriven.drawDataSetLayout;
		if ( vkCreatePipelineLayout( vkCtx.device, &plci, NULL, &vkGpuDriven.depthPipelineLayout ) != VK_SUCCESS
				|| vkCreatePipelineLayout( vkCtx.device, &plci, NULL, &vkGpuDriven.shadowPipelineLayout ) != VK_SUCCESS ) {
			return failInit( "indirect graphics pipeline layouts" );
		}
	}

	// 4. Per-slot GPU buffers (with strict minStorageBufferOffsetAlignment element strides).
	const VkDeviceSize uboAlign = Max( static_cast<VkDeviceSize>( 256u ),
			vkCtx.deviceProperties.limits.minUniformBufferOffsetAlignment );
	const VkDeviceSize ssboAlign = Max( static_cast<VkDeviceSize>( 64u ),
			vkCtx.deviceProperties.limits.minStorageBufferOffsetAlignment );
	auto elemAlignFor = []( VkDeviceSize elemBytes, VkDeviceSize byteAlign ) -> uint32_t {
		if ( byteAlign <= 1u || elemBytes == 0u ) {
			return 1u;
		}
		VkDeviceSize a = elemBytes, b = byteAlign;
		while ( b != 0u ) {
			const VkDeviceSize t = a % b;
			a = b;
			b = t;
		}
		return static_cast<uint32_t>( byteAlign / a );
	};
	vkGpuDriven.candElemAlign = elemAlignFor( sizeof( vkGpuDrivenCandidate_t ), ssboAlign );
	// batchesUsed indexes both batchRangeBuffers (16B/elem) and drawCountBuffers (4B/elem).
	vkGpuDriven.batchElemAlign = Max(
			elemAlignFor( sizeof( vkGpuDrivenBatchRange_t ), ssboAlign ),
			elemAlignFor( sizeof( uint32_t ), ssboAlign ) );
	vkGpuDriven.cmdElemAlign = elemAlignFor( sizeof( vkGpuDrivenIndirectCmd_t ), ssboAlign );

	vkGpuDriven.candCap = VK_GPU_DRIVEN_MAX_CANDIDATES + VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT * vkGpuDriven.candElemAlign;
	vkGpuDriven.batchCap = VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT * Max( VK_GPU_DRIVEN_MAX_BATCHES, vkGpuDriven.batchElemAlign );
	vkGpuDriven.cmdCap = 2u * VK_GPU_DRIVEN_MAX_CANDIDATES + VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT * vkGpuDriven.cmdElemAlign;

	vkGpuDriven.viewUboStride = VK_GpuDriven_AlignUp( sizeof( vkGpuDrivenCullViewUniforms_t ), uboAlign );
	const VkDeviceSize viewUboBytes = vkGpuDriven.viewUboStride * VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT;
	const VkDeviceSize candidateBytes = VK_GpuDriven_AlignUp(
			static_cast<VkDeviceSize>( vkGpuDriven.candCap ) * sizeof( vkGpuDrivenCandidate_t ), ssboAlign );
	const VkDeviceSize batchBytes = VK_GpuDriven_AlignUp(
			static_cast<VkDeviceSize>( vkGpuDriven.batchCap ) * sizeof( vkGpuDrivenBatchRange_t ), ssboAlign );
	const VkDeviceSize depthDrawBytes = VK_GpuDriven_AlignUp(
			static_cast<VkDeviceSize>( VK_GPU_DRIVEN_MAX_CANDIDATES ) * sizeof( vkGpuDrivenDepthDrawData_t ), ssboAlign );
	const VkDeviceSize shadowDrawBytes = VK_GpuDriven_AlignUp(
			static_cast<VkDeviceSize>( VK_GPU_DRIVEN_MAX_CANDIDATES ) * sizeof( vkGpuDrivenShadowDrawData_t ), ssboAlign );
	const VkDeviceSize indirectCmdBytes = VK_GpuDriven_AlignUp(
			static_cast<VkDeviceSize>( vkGpuDriven.cmdCap ) * sizeof( vkGpuDrivenIndirectCmd_t ), ssboAlign );
	const VkDeviceSize drawCountBytes = VK_GpuDriven_AlignUp(
			static_cast<VkDeviceSize>( vkGpuDriven.batchCap ) * sizeof( uint32_t ), ssboAlign );
	const VkDeviceSize phase2QueueBytes = VK_GpuDriven_AlignUp(
			static_cast<VkDeviceSize>( 1u + VK_GPU_DRIVEN_MAX_CANDIDATES ) * sizeof( uint32_t ), ssboAlign );
	const VkDeviceSize statsBytes = VK_GpuDriven_AlignUp( sizeof( vkGpuDrivenStatsGpu_t ), ssboAlign );

	for ( int s = 0; s < VK_FRAMES_IN_FLIGHT; ++s ) {
		if ( !VK_GpuDriven_CreateBuffer( vkGpuDriven.viewUboBuffers[ s ], viewUboBytes,
					VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, false, va( "vk.gpuDriven.viewUbo[%d]", s ) )
				|| !VK_GpuDriven_CreateBuffer( vkGpuDriven.candidateBuffers[ s ], candidateBytes,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, va( "vk.gpuDriven.candidates[%d]", s ) )
				|| !VK_GpuDriven_CreateBuffer( vkGpuDriven.batchRangeBuffers[ s ], batchBytes,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, va( "vk.gpuDriven.batches[%d]", s ) )
				|| !VK_GpuDriven_CreateBuffer( vkGpuDriven.depthDrawDataBuffers[ s ], depthDrawBytes,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, va( "vk.gpuDriven.depthDraws[%d]", s ) )
				|| !VK_GpuDriven_CreateBuffer( vkGpuDriven.shadowDrawDataBuffers[ s ], shadowDrawBytes,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, va( "vk.gpuDriven.shadowDraws[%d]", s ) )
				|| !VK_GpuDriven_CreateBuffer( vkGpuDriven.indirectCmdBuffers[ s ], indirectCmdBytes,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
					false, false, va( "vk.gpuDriven.indirectCmds[%d]", s ) )
				|| !VK_GpuDriven_CreateBuffer( vkGpuDriven.drawCountBuffers[ s ], drawCountBytes,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
					false, false, va( "vk.gpuDriven.drawCounts[%d]", s ) )
				|| !VK_GpuDriven_CreateBuffer( vkGpuDriven.phase2QueueBuffers[ s ], phase2QueueBytes,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
					false, false, va( "vk.gpuDriven.phase2Queue[%d]", s ) )
				|| !VK_GpuDriven_CreateBuffer( vkGpuDriven.statsBuffers[ s ], statsBytes,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
					false, true, va( "vk.gpuDriven.stats[%d]", s ) ) ) {
			return failInit( "per-slot GPU buffers" );
		}
		memset( vkGpuDriven.statsBuffers[ s ].mapped, 0, sizeof( vkGpuDrivenStatsGpu_t ) );
		(void)vmaFlushAllocation( vkCtx.allocator, vkGpuDriven.statsBuffers[ s ].allocation,
				0u, sizeof( vkGpuDrivenStatsGpu_t ) );
	}

	// 5. Descriptor pool & pre-allocated per-slot descriptor sets.
	{
		const uint32_t totalHizSets = VK_GPU_DRIVEN_MAX_EYES * VK_FRAMES_IN_FLIGHT * VK_GPU_DRIVEN_MAX_HIZ_PASSES;
		const uint32_t totalCullSets = VK_FRAMES_IN_FLIGHT * VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT;
		const uint32_t totalDrawSets = VK_FRAMES_IN_FLIGHT * 2u;

		VkDescriptorPoolSize poolSizes[ 4 ];
		poolSizes[ 0 ].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		poolSizes[ 0 ].descriptorCount = totalCullSets;
		poolSizes[ 1 ].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		poolSizes[ 1 ].descriptorCount = totalCullSets * 6u + totalDrawSets;
		poolSizes[ 2 ].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		poolSizes[ 2 ].descriptorCount = totalHizSets + totalCullSets;
		poolSizes[ 3 ].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		poolSizes[ 3 ].descriptorCount = totalHizSets * VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS;

		VkDescriptorPoolCreateInfo dpci;
		memset( &dpci, 0, sizeof( dpci ) );
		dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		dpci.maxSets = totalHizSets + totalCullSets + totalDrawSets;
		dpci.poolSizeCount = 4u;
		dpci.pPoolSizes = poolSizes;
		if ( vkCreateDescriptorPool( vkCtx.device, &dpci, NULL, &vkGpuDriven.descriptorPool ) != VK_SUCCESS ) {
			return failInit( "descriptor pool" );
		}

		for ( int s = 0; s < VK_FRAMES_IN_FLIGHT; ++s ) {
			VkDescriptorSetLayout hizLayouts[ VK_GPU_DRIVEN_MAX_HIZ_PASSES ];
			for ( uint32_t p = 0u; p < VK_GPU_DRIVEN_MAX_HIZ_PASSES; ++p ) {
				hizLayouts[ p ] = vkGpuDriven.hizSetLayout;
			}
			VkDescriptorSetAllocateInfo dsai;
			memset( &dsai, 0, sizeof( dsai ) );
			dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			dsai.descriptorPool = vkGpuDriven.descriptorPool;
			for ( uint32_t e = 0u; e < VK_GPU_DRIVEN_MAX_EYES; ++e ) {
				dsai.descriptorSetCount = VK_GPU_DRIVEN_MAX_HIZ_PASSES;
				dsai.pSetLayouts = hizLayouts;
				if ( vkAllocateDescriptorSets( vkCtx.device, &dsai, vkGpuDriven.hizSets[ e ][ s ] ) != VK_SUCCESS ) {
					return failInit( "Hi-Z descriptor sets" );
				}
				vkGpuDriven.hizBoundPyrGen[ e ][ s ] = 0u;
				vkGpuDriven.hizBoundSrcView[ e ][ s ] = VK_NULL_HANDLE;
			}

			VkDescriptorSetLayout cullLayouts[ VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT ];
			for ( uint32_t p = 0u; p < VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT; ++p ) {
				cullLayouts[ p ] = vkGpuDriven.cullSetLayout;
			}
			dsai.descriptorSetCount = VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT;
			dsai.pSetLayouts = cullLayouts;
			if ( vkAllocateDescriptorSets( vkCtx.device, &dsai, vkGpuDriven.cullSets[ s ] ) != VK_SUCCESS ) {
				return failInit( "cull descriptor sets" );
			}

			VkDescriptorSetLayout drawLayouts[ 2 ] = { vkGpuDriven.drawDataSetLayout, vkGpuDriven.drawDataSetLayout };
			VkDescriptorSet drawOut[ 2 ] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
			dsai.descriptorSetCount = 2u;
			dsai.pSetLayouts = drawLayouts;
			if ( vkAllocateDescriptorSets( vkCtx.device, &dsai, drawOut ) != VK_SUCCESS ) {
				return failInit( "drawData descriptor sets" );
			}
			vkGpuDriven.depthDrawSets[ s ] = drawOut[ 0 ];
			vkGpuDriven.shadowDrawSets[ s ] = drawOut[ 1 ];

			// Static writes for depth & shadow drawData descriptor sets.
			VkDescriptorBufferInfo dbInfos[ 2 ];
			dbInfos[ 0 ].buffer = vkGpuDriven.depthDrawDataBuffers[ s ].buffer;
			dbInfos[ 0 ].offset = 0u;
			dbInfos[ 0 ].range = VK_WHOLE_SIZE;
			dbInfos[ 1 ].buffer = vkGpuDriven.shadowDrawDataBuffers[ s ].buffer;
			dbInfos[ 1 ].offset = 0u;
			dbInfos[ 1 ].range = VK_WHOLE_SIZE;

			VkWriteDescriptorSet writes[ 2 ];
			memset( writes, 0, sizeof( writes ) );
			for ( int i = 0; i < 2; ++i ) {
				writes[ i ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				writes[ i ].dstSet = drawOut[ i ];
				writes[ i ].dstBinding = 0u;
				writes[ i ].descriptorCount = 1u;
				writes[ i ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
				writes[ i ].pBufferInfo = &dbInfos[ i ];
			}
			vkUpdateDescriptorSets( vkCtx.device, 2u, writes, 0u, NULL );
		}
	}

	vkGpuDriven.initialized = true;
	return true;
}

static bool VK_GpuDriven_EnsureShadowPipeline( bool withStencil ) {
	const int idx = withStencil ? 1 : 0;
	if ( vkGpuDriven.shadowPipeline[ idx ] != VK_NULL_HANDLE
			&& vkGpuDriven.shadowPipelineFormat[ idx ] == vkCtx.shadowDepthFormat ) {
		return true;
	}
	if ( vkGpuDriven.shadowPipeline[ idx ] != VK_NULL_HANDLE ) {
		vkDestroyPipeline( vkCtx.device, vkGpuDriven.shadowPipeline[ idx ], NULL );
		vkGpuDriven.shadowPipeline[ idx ] = VK_NULL_HANDLE;
	}
	if ( vkCtx.shadowDepthFormat == VK_FORMAT_UNDEFINED ) {
		return false;
	}

	VkPipelineShaderStageCreateInfo stages[ 2 ];
	memset( stages, 0, sizeof( stages ) );
	stages[ 0 ].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[ 0 ].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[ 0 ].module = vkGpuDriven.shadowVertModule;
	stages[ 0 ].pName = "main";
	stages[ 1 ].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[ 1 ].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[ 1 ].module = vkGpuDriven.shadowFragModule;
	stages[ 1 ].pName = "main";

	VkVertexInputBindingDescription vBind;
	vBind.binding = 0u;
	vBind.stride = sizeof( idDrawVert );
	vBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

	VkVertexInputAttributeDescription vAttr;
	vAttr.location = 0u;
	vAttr.binding = 0u;
	vAttr.format = VK_FORMAT_R32G32B32_SFLOAT;
	vAttr.offset = offsetof( idDrawVert, xyz );

	VkPipelineVertexInputStateCreateInfo vi;
	memset( &vi, 0, sizeof( vi ) );
	vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vi.vertexBindingDescriptionCount = 1u;
	vi.pVertexBindingDescriptions = &vBind;
	vi.vertexAttributeDescriptionCount = 1u;
	vi.pVertexAttributeDescriptions = &vAttr;

	VkPipelineInputAssemblyStateCreateInfo ia;
	memset( &ia, 0, sizeof( ia ) );
	ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	VkPipelineViewportStateCreateInfo vp;
	memset( &vp, 0, sizeof( vp ) );
	vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	vp.viewportCount = 1u;
	vp.scissorCount = 1u;

	VkPipelineViewportDepthClipControlCreateInfoEXT clipCtrl;
	memset( &clipCtrl, 0, sizeof( clipCtrl ) );
	if ( vkCtx.depthClipNegativeOneToOne ) {
		clipCtrl.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT;
		clipCtrl.negativeOneToOne = VK_TRUE;
		vp.pNext = &clipCtrl;
	}

	VkPipelineRasterizationStateCreateInfo rs;
	memset( &rs, 0, sizeof( rs ) );
	rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rs.depthClampEnable = vkCtx.depthClampSupported ? VK_TRUE : VK_FALSE;
	rs.polygonMode = VK_POLYGON_MODE_FILL;
	rs.lineWidth = 1.0f;

	VkPipelineMultisampleStateCreateInfo ms;
	memset( &ms, 0, sizeof( ms ) );
	ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineDepthStencilStateCreateInfo ds;
	memset( &ds, 0, sizeof( ds ) );
	ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	ds.depthTestEnable = VK_TRUE;
	ds.depthWriteEnable = VK_TRUE;
	ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

	VkPipelineColorBlendStateCreateInfo cb;
	memset( &cb, 0, sizeof( cb ) );
	cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;

	static const VkDynamicState dynStates[] = {
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
		VK_DYNAMIC_STATE_CULL_MODE,
		VK_DYNAMIC_STATE_FRONT_FACE,
		VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
		VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_BIAS
	};
	VkPipelineDynamicStateCreateInfo dyn;
	memset( &dyn, 0, sizeof( dyn ) );
	dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dyn.dynamicStateCount = static_cast<uint32_t>( sizeof( dynStates ) / sizeof( dynStates[ 0 ] ) );
	dyn.pDynamicStates = dynStates;

	VkPipelineRenderingCreateInfo rend;
	memset( &rend, 0, sizeof( rend ) );
	rend.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
	rend.depthAttachmentFormat = vkCtx.shadowDepthFormat;
	rend.stencilAttachmentFormat = withStencil ? vkCtx.shadowDepthFormat : VK_FORMAT_UNDEFINED;

	VkGraphicsPipelineCreateInfo gpci;
	memset( &gpci, 0, sizeof( gpci ) );
	gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	gpci.pNext = &rend;
	gpci.stageCount = 2u;
	gpci.pStages = stages;
	gpci.pVertexInputState = &vi;
	gpci.pInputAssemblyState = &ia;
	gpci.pViewportState = &vp;
	gpci.pRasterizationState = &rs;
	gpci.pMultisampleState = &ms;
	gpci.pDepthStencilState = &ds;
	gpci.pColorBlendState = &cb;
	gpci.pDynamicState = &dyn;
	gpci.layout = vkGpuDriven.shadowPipelineLayout;

	const auto t0 = std::chrono::steady_clock::now();
	const VkResult shadowRes = vkCreateGraphicsPipelines( vkCtx.device, vkCtx.pipelineCache, 1u, &gpci, NULL, &vkGpuDriven.shadowPipeline[ idx ] );
	const uint64 shadowUs = static_cast<uint64>(
			std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - t0 ).count() );
	if ( shadowRes != VK_SUCCESS ) {
		vkGpuDriven.shadowPipeline[ idx ] = VK_NULL_HANDLE;
		return false;
	}
	VK_Device_RecordPipelineCreation( shadowUs );
	vkGpuDriven.shadowPipelineFormat[ idx ] = vkCtx.shadowDepthFormat;
	return true;
}

// Record 5-mip-per-dispatch LDS Hi-Z downsample compute dispatches (outside dynamic rendering).
// Source depth image must already be in SHADER_READ_ONLY_OPTIMAL.
static bool VK_GpuDriven_RecordBuildHiZ( VkCommandBuffer cmd, int eye, int slot,
		VkImageView srcDepthView, uint32_t vpX, uint32_t vpYGL, uint32_t vpW, uint32_t vpH,
		uint32_t activeFbHeight, bool lowerOrigin ) {
	if ( !VK_GpuDriven_EnsureHiZPyramid( eye, slot, vpW, vpH ) ) {
		return false;
	}
	vkGpuDrivenHiZPyramid_t &pyr = vkGpuDriven.hizPyramids[ eye ][ slot ];

	// Transition all mips of this slot's Hi-Z pyramid to GENERAL for storage writes.
	{
		bool uniformLayout = true;
		const VkImageLayout firstLayout = pyr.mipLayouts[ 0 ];
		for ( uint32_t m = 1u; m < pyr.mipCount; ++m ) {
			if ( pyr.mipLayouts[ m ] != firstLayout ) {
				uniformLayout = false;
				break;
			}
		}
		if ( uniformLayout ) {
			VkImageMemoryBarrier2 b;
			memset( &b, 0, sizeof( b ) );
			b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
			b.srcStageMask = ( firstLayout == VK_IMAGE_LAYOUT_UNDEFINED )
					? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			b.srcAccessMask = ( firstLayout == VK_IMAGE_LAYOUT_UNDEFINED )
					? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
			b.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			b.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
			b.oldLayout = firstLayout;
			b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
			b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = pyr.image;
			b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			b.subresourceRange.baseMipLevel = 0u;
			b.subresourceRange.levelCount = pyr.mipCount;
			b.subresourceRange.layerCount = 1u;
			VkDependencyInfo dep;
			memset( &dep, 0, sizeof( dep ) );
			dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
			dep.imageMemoryBarrierCount = 1u;
			dep.pImageMemoryBarriers = &b;
			vkCmdPipelineBarrier2( cmd, &dep );
			for ( uint32_t m = 0u; m < pyr.mipCount; ++m ) {
				pyr.mipLayouts[ m ] = VK_IMAGE_LAYOUT_GENERAL;
			}
		} else {
			VkImageMemoryBarrier2 barriers[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ];
			memset( barriers, 0, sizeof( barriers ) );
			for ( uint32_t m = 0u; m < pyr.mipCount; ++m ) {
				VkImageMemoryBarrier2 &b = barriers[ m ];
				b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
				b.srcStageMask = ( pyr.mipLayouts[ m ] == VK_IMAGE_LAYOUT_UNDEFINED )
						? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
				b.srcAccessMask = ( pyr.mipLayouts[ m ] == VK_IMAGE_LAYOUT_UNDEFINED )
						? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
				b.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
				b.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
				b.oldLayout = pyr.mipLayouts[ m ];
				b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
				b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b.image = pyr.image;
				b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				b.subresourceRange.baseMipLevel = m;
				b.subresourceRange.levelCount = 1u;
				b.subresourceRange.layerCount = 1u;
				pyr.mipLayouts[ m ] = VK_IMAGE_LAYOUT_GENERAL;
			}
			VkDependencyInfo dep;
			memset( &dep, 0, sizeof( dep ) );
			dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
			dep.imageMemoryBarrierCount = pyr.mipCount;
			dep.pImageMemoryBarriers = barriers;
			vkCmdPipelineBarrier2( cmd, &dep );
		}
	}

	// Update per-pass Hi-Z descriptor sets ONLY when the pyramid or source depth view
	// actually changed (zero per-frame vkUpdateDescriptorSets overhead in steady state!).
	if ( vkGpuDriven.hizBoundPyrGen[ eye ][ slot ] != pyr.generation
			|| vkGpuDriven.hizBoundSrcView[ eye ][ slot ] != srcDepthView ) {
		for ( uint32_t pass = 0u; pass < VK_GPU_DRIVEN_MAX_HIZ_PASSES; ++pass ) {
			const uint32_t baseMip = pass * VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS;
			if ( baseMip >= pyr.mipCount ) {
				break;
			}
			VkDescriptorImageInfo imgInfos[ 1u + VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS ];
			VkWriteDescriptorSet writes[ 1u + VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS ];
			memset( writes, 0, sizeof( writes ) );

			imgInfos[ 0 ].sampler = vkGpuDriven.pointClampSampler;
			imgInfos[ 0 ].imageView = ( pass == 0u ) ? srcDepthView : pyr.mipViews[ baseMip - 1u ];
			imgInfos[ 0 ].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			writes[ 0 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[ 0 ].dstSet = vkGpuDriven.hizSets[ eye ][ slot ][ pass ];
			writes[ 0 ].dstBinding = 0u;
			writes[ 0 ].descriptorCount = 1u;
			writes[ 0 ].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			writes[ 0 ].pImageInfo = &imgInfos[ 0 ];

			const VkImageView tailView = pyr.mipViews[ pyr.mipCount - 1u ];
			for ( uint32_t k = 0u; k < VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS; ++k ) {
				const uint32_t m = baseMip + k;
				imgInfos[ 1u + k ].sampler = VK_NULL_HANDLE;
				imgInfos[ 1u + k ].imageView = ( m < pyr.mipCount ) ? pyr.mipViews[ m ] : tailView;
				imgInfos[ 1u + k ].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
				writes[ 1u + k ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				writes[ 1u + k ].dstSet = vkGpuDriven.hizSets[ eye ][ slot ][ pass ];
				writes[ 1u + k ].dstBinding = 1u + k;
				writes[ 1u + k ].descriptorCount = 1u;
				writes[ 1u + k ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
				writes[ 1u + k ].pImageInfo = &imgInfos[ 1u + k ];
			}
			vkUpdateDescriptorSets( vkCtx.device, 1u + VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS, writes, 0u, NULL );
		}
		vkGpuDriven.hizBoundPyrGen[ eye ][ slot ] = pyr.generation;
		vkGpuDriven.hizBoundSrcView[ eye ][ slot ] = srcDepthView;
	}

	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkGpuDriven.hizPipeline );

	const int32_t vpOffX = static_cast<int32_t>( vpX );
	const int32_t vpOffY = lowerOrigin
			? static_cast<int32_t>( vpYGL )
			: static_cast<int32_t>( activeFbHeight > ( vpYGL + vpH ) ? ( activeFbHeight - vpYGL - vpH ) : 0u );

	for ( uint32_t pass = 0u; pass < VK_GPU_DRIVEN_MAX_HIZ_PASSES; ++pass ) {
		const uint32_t baseMip = pass * VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS;
		if ( baseMip >= pyr.mipCount ) {
			break;
		}
		const uint32_t numOut = Min( VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS, pyr.mipCount - baseMip );
		const uint32_t dstW = ( pyr.width0 >> baseMip ) > 0u ? ( pyr.width0 >> baseMip ) : 1u;
		const uint32_t dstH = ( pyr.height0 >> baseMip ) > 0u ? ( pyr.height0 >> baseMip ) : 1u;

		vkGpuDrivenHiZPush_t push;
		if ( pass == 0u ) {
			push.srcWidth = static_cast<int32_t>( vpW );
			push.srcHeight = static_cast<int32_t>( vpH );
			push.srcMip = -1;
			push.flipY = lowerOrigin ? 1 : 0;
			push.vpOffsetX = vpOffX;
			push.vpOffsetY = vpOffY;
		} else {
			const uint32_t prevW = ( pyr.width0 >> ( baseMip - 1u ) ) > 0u ? ( pyr.width0 >> ( baseMip - 1u ) ) : 1u;
			const uint32_t prevH = ( pyr.height0 >> ( baseMip - 1u ) ) > 0u ? ( pyr.height0 >> ( baseMip - 1u ) ) : 1u;
			push.srcWidth = static_cast<int32_t>( prevW );
			push.srcHeight = static_cast<int32_t>( prevH );
			push.srcMip = 0; // reading single-mip mipViews[baseMip - 1]
			push.flipY = 0;
			push.vpOffsetX = 0;
			push.vpOffsetY = 0;
		}
		push.dstWidth = static_cast<int32_t>( dstW );
		push.dstHeight = static_cast<int32_t>( dstH );
		push.numOutMips = static_cast<int32_t>( numOut );

		vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkGpuDriven.hizPipelineLayout,
				0u, 1u, &vkGpuDriven.hizSets[ eye ][ slot ][ pass ], 0u, NULL );
		vkCmdPushConstants( cmd, vkGpuDriven.hizPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
				0u, sizeof( push ), &push );
		vkCmdDispatch( cmd, ( dstW + 15u ) / 16u, ( dstH + 15u ) / 16u, 1u );

		// Single range barrier transitioning all `numOut` written mips GENERAL -> SHADER_READ_ONLY_OPTIMAL.
		VkImageMemoryBarrier2 barrier;
		memset( &barrier, 0, sizeof( barrier ) );
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
		barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
		barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = pyr.image;
		barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		barrier.subresourceRange.baseMipLevel = baseMip;
		barrier.subresourceRange.levelCount = numOut;
		barrier.subresourceRange.layerCount = 1u;
		for ( uint32_t k = 0u; k < numOut; ++k ) {
			pyr.mipLayouts[ baseMip + k ] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}

		VkDependencyInfo dep;
		memset( &dep, 0, sizeof( dep ) );
		dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
		dep.imageMemoryBarrierCount = 1u;
		dep.pImageMemoryBarriers = &barrier;
		vkCmdPipelineBarrier2( cmd, &dep );
	}
	return true;
}

static bool VK_GpuDriven_CaptureAndBuildHiZForView( const viewDef_t *viewDef, int eye, int slot ) {
	if ( viewDef == NULL || slot < 0 || slot >= VK_FRAMES_IN_FLIGHT ) {
		return false;
	}
	const VkFormat activeDepthFmt = VK_Exec_ActiveDepthFormat();
	const uint32_t activeW = static_cast<uint32_t>( Max( 0, VK_Exec_ActiveFramebufferWidth() ) );
	const uint32_t activeH = static_cast<uint32_t>( Max( 0, VK_Exec_ActiveFramebufferHeight() ) );
	const uint32_t vpW = static_cast<uint32_t>( Max( 0, viewDef->viewport.x2 - viewDef->viewport.x1 + 1 ) );
	const uint32_t vpH = static_cast<uint32_t>( Max( 0, viewDef->viewport.y2 - viewDef->viewport.y1 + 1 ) );
	if ( activeDepthFmt == VK_FORMAT_UNDEFINED || activeW == 0u || activeH == 0u || vpW == 0u || vpH == 0u ) {
		return false;
	}
	if ( VK_Exec_ActiveSampleCount() > VK_SAMPLE_COUNT_1_BIT && !vkCtx.depthResolveMaxSupported ) {
		return false;
	}
	if ( !VK_GpuDriven_EnsureSourceDepth( eye, slot, activeDepthFmt, activeW, activeH ) ) {
		return false;
	}

	vkGpuDrivenSourceDepth_t &sd = vkGpuDriven.sourceDepths[ eye ][ slot ];
	bool lowerOrigin = false;
	uint32_t capturedW = 0u, capturedH = 0u;
	if ( !VK_Exec_CaptureConservativeHiZDepth( sd.image, sd.attachView, sd.format, sd.width, sd.height,
			sd.layout, lowerOrigin, capturedW, capturedH ) ) {
		return false;
	}

	VkCommandBuffer cmd = VK_Exec_ActiveCmd();
	if ( cmd == VK_NULL_HANDLE ) {
		return false;
	}
	const uint32_t vpX = static_cast<uint32_t>( Max( 0, static_cast<int>( viewDef->viewport.x1 ) ) );
	const uint32_t vpYGL = static_cast<uint32_t>( Max( 0, static_cast<int>( viewDef->viewport.y1 ) ) );
	if ( !VK_GpuDriven_RecordBuildHiZ( cmd, eye, slot, sd.sampledView,
			vpX, vpYGL, vpW, vpH, capturedH, lowerOrigin ) ) {
		return false;
	}

	vkGpuDrivenEyeHistory_t &hist = vkGpuDriven.eyeHistory[ eye ];
	bool clipZeroToOne = false;
	VK_GpuDriven_BuildWorldVP( viewDef, hist.currVP, clipZeroToOne );
	hist.currViewDef = viewDef;
	hist.currSlot = slot;
	hist.currFrameCount = backEnd.frameCount;
	hist.currVpWidth = vpW;
	hist.currVpHeight = vpH;
	hist.currValid = true;
	return true;
}

static VkImageView VK_GpuDriven_FallbackHiZView( void ) {
	if ( globalImages != NULL && globalImages->whiteImage != NULL ) {
		VK_Exec_TransitionImageForSampling( globalImages->whiteImage );
		const vkImageEntry_t *ent = VK_Image_GetEntry( globalImages->whiteImage->GetDeviceHandle() );
		if ( ent != NULL && ent->view != VK_NULL_HANDLE ) {
			return ent->view;
		}
	}
	return VK_NULL_HANDLE;
}

static void VK_GpuDriven_RecordCullDispatch(
		VkCommandBuffer cmd,
		int slot,
		uint32_t passIdx,
		const vkGpuDrivenCullViewUniforms_t &ubo,
		uint32_t candOffset,
		uint32_t candCount,
		uint32_t batchOffset,
		uint32_t batchCount,
		uint32_t indirectCmdOffset,
		uint32_t indirectCmdCapacity,
		uint32_t drawCountOffset,
		VkImageView hizView,
		bool clearCounts,
		bool clearPhase2Queue,
		bool clearIndirectCmds ) {
	// Write UBO slice and flush.
	const VkDeviceSize uboOff = static_cast<VkDeviceSize>( passIdx ) * vkGpuDriven.viewUboStride;
	memcpy( static_cast<unsigned char *>( vkGpuDriven.viewUboBuffers[ slot ].mapped ) + uboOff,
			&ubo, sizeof( ubo ) );
	(void)vmaFlushAllocation( vkCtx.allocator, vkGpuDriven.viewUboBuffers[ slot ].allocation,
			uboOff, sizeof( ubo ) );

	// Clear GPU-side atomic counters / indirect buffers as needed.
	bool didFill = false;
	if ( clearCounts && batchCount > 0u ) {
		vkCmdFillBuffer( cmd, vkGpuDriven.drawCountBuffers[ slot ].buffer,
				static_cast<VkDeviceSize>( drawCountOffset ) * sizeof( uint32_t ),
				static_cast<VkDeviceSize>( batchCount ) * sizeof( uint32_t ), 0u );
		didFill = true;
	}
	if ( clearPhase2Queue ) {
		vkCmdFillBuffer( cmd, vkGpuDriven.phase2QueueBuffers[ slot ].buffer, 0u, sizeof( uint32_t ), 0u );
		didFill = true;
	}
	if ( clearIndirectCmds && indirectCmdCapacity > 0u ) {
		vkCmdFillBuffer( cmd, vkGpuDriven.indirectCmdBuffers[ slot ].buffer,
				static_cast<VkDeviceSize>( indirectCmdOffset ) * sizeof( vkGpuDrivenIndirectCmd_t ),
				static_cast<VkDeviceSize>( indirectCmdCapacity ) * sizeof( vkGpuDrivenIndirectCmd_t ), 0u );
		didFill = true;
	}
	if ( didFill ) {
		VkMemoryBarrier2 fillBar;
		memset( &fillBar, 0, sizeof( fillBar ) );
		fillBar.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
		fillBar.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		fillBar.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		fillBar.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		fillBar.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		VkDependencyInfo dep;
		memset( &dep, 0, sizeof( dep ) );
		dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
		dep.memoryBarrierCount = 1u;
		dep.pMemoryBarriers = &fillBar;
		vkCmdPipelineBarrier2( cmd, &dep );
	}

	VkImageView boundHiZ = ( hizView != VK_NULL_HANDLE ) ? hizView : VK_GpuDriven_FallbackHiZView();
	VkDescriptorSet set = vkGpuDriven.cullSets[ slot ][ passIdx ];

	VkDescriptorBufferInfo bInfos[ 7 ];
	bInfos[ 0 ].buffer = vkGpuDriven.viewUboBuffers[ slot ].buffer;
	bInfos[ 0 ].offset = uboOff;
	bInfos[ 0 ].range = sizeof( vkGpuDrivenCullViewUniforms_t );

	bInfos[ 1 ].buffer = vkGpuDriven.candidateBuffers[ slot ].buffer;
	bInfos[ 1 ].offset = static_cast<VkDeviceSize>( candOffset ) * sizeof( vkGpuDrivenCandidate_t );
	bInfos[ 1 ].range = Max( static_cast<VkDeviceSize>( sizeof( vkGpuDrivenCandidate_t ) ),
			static_cast<VkDeviceSize>( candCount ) * sizeof( vkGpuDrivenCandidate_t ) );

	bInfos[ 2 ].buffer = vkGpuDriven.batchRangeBuffers[ slot ].buffer;
	bInfos[ 2 ].offset = static_cast<VkDeviceSize>( batchOffset ) * sizeof( vkGpuDrivenBatchRange_t );
	bInfos[ 2 ].range = Max( static_cast<VkDeviceSize>( sizeof( vkGpuDrivenBatchRange_t ) ),
			static_cast<VkDeviceSize>( batchCount ) * sizeof( vkGpuDrivenBatchRange_t ) );

	bInfos[ 3 ].buffer = vkGpuDriven.indirectCmdBuffers[ slot ].buffer;
	bInfos[ 3 ].offset = static_cast<VkDeviceSize>( indirectCmdOffset ) * sizeof( vkGpuDrivenIndirectCmd_t );
	bInfos[ 3 ].range = Max( static_cast<VkDeviceSize>( sizeof( vkGpuDrivenIndirectCmd_t ) ),
			static_cast<VkDeviceSize>( indirectCmdCapacity ) * sizeof( vkGpuDrivenIndirectCmd_t ) );

	bInfos[ 4 ].buffer = vkGpuDriven.drawCountBuffers[ slot ].buffer;
	bInfos[ 4 ].offset = static_cast<VkDeviceSize>( drawCountOffset ) * sizeof( uint32_t );
	bInfos[ 4 ].range = Max( static_cast<VkDeviceSize>( sizeof( uint32_t ) ),
			static_cast<VkDeviceSize>( batchCount ) * sizeof( uint32_t ) );

	bInfos[ 5 ].buffer = vkGpuDriven.phase2QueueBuffers[ slot ].buffer;
	bInfos[ 5 ].offset = 0u;
	bInfos[ 5 ].range = VK_WHOLE_SIZE;

	bInfos[ 6 ].buffer = vkGpuDriven.statsBuffers[ slot ].buffer;
	bInfos[ 6 ].offset = 0u;
	bInfos[ 6 ].range = sizeof( vkGpuDrivenStatsGpu_t );

	VkDescriptorImageInfo hizImgInfo;
	hizImgInfo.sampler = vkGpuDriven.pointClampSampler;
	hizImgInfo.imageView = boundHiZ;
	hizImgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	VkWriteDescriptorSet writes[ 8 ];
	memset( writes, 0, sizeof( writes ) );
	writes[ 0 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[ 0 ].dstSet = set;
	writes[ 0 ].dstBinding = 0u;
	writes[ 0 ].descriptorCount = 1u;
	writes[ 0 ].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	writes[ 0 ].pBufferInfo = &bInfos[ 0 ];
	for ( uint32_t b = 1u; b <= 6u; ++b ) {
		writes[ b ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[ b ].dstSet = set;
		writes[ b ].dstBinding = b;
		writes[ b ].descriptorCount = 1u;
		writes[ b ].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		writes[ b ].pBufferInfo = &bInfos[ b ];
	}
	writes[ 7 ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[ 7 ].dstSet = set;
	writes[ 7 ].dstBinding = 7u;
	writes[ 7 ].descriptorCount = 1u;
	writes[ 7 ].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	writes[ 7 ].pImageInfo = &hizImgInfo;
	vkUpdateDescriptorSets( vkCtx.device, 8u, writes, 0u, NULL );

	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkGpuDriven.cullPipeline );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkGpuDriven.cullPipelineLayout,
			0u, 1u, &set, 0u, NULL );
	const uint32_t groups = ( candCount + VK_GPU_DRIVEN_WORKGROUP_SIZE - 1u ) / VK_GPU_DRIVEN_WORKGROUP_SIZE;
	vkCmdDispatch( cmd, groups, 1u, 1u );

	// Make indirect commands and draw counts visible to indirect draw + vertex stages
	// and phase2Queue visible to Phase 2 compute.
	VkMemoryBarrier2 postBar;
	memset( &postBar, 0, sizeof( postBar ) );
	postBar.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
	postBar.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	postBar.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
	postBar.dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT
			| VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
			| VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	postBar.dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT
			| VK_ACCESS_2_SHADER_STORAGE_READ_BIT
			| VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
	VkDependencyInfo dep;
	memset( &dep, 0, sizeof( dep ) );
	dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
	dep.memoryBarrierCount = 1u;
	dep.pMemoryBarriers = &postBar;
	vkCmdPipelineBarrier2( cmd, &dep );

	vkGpuDriven.statsDirty[ slot ] = true;
}

} // namespace

extern void VK_FixupClipSpaceZ( float dst[ 16 ], const float src[ 16 ] );

void VK_GpuDriven_BuildWorldVP( const viewDef_t *viewDef, float outVP[ 16 ], bool &outClipZeroToOne ) {
	float vpGL[ 16 ];
	myGlMultMatrix( viewDef->worldSpace.modelViewMatrix, viewDef->projectionMatrix, vpGL );
	VK_FixupClipSpaceZ( outVP, vpGL );
	outClipZeroToOne = !vkCtx.depthClipNegativeOneToOne;
}

bool VK_GpuDriven_Available( void ) {
	return vkCtx.initialized
			&& vkCtx.device != VK_NULL_HANDLE
			&& vkCtx.multiDrawIndirectSupported
			&& vkCtx.drawIndirectFirstInstanceSupported
			&& !vkGpuDriven.initFailed;
}

bool VK_GpuDriven_Active( void ) {
	return r_occlusionCulling.GetInteger() > 0
			&& r_occlusionGpuDriven.GetBool()
			&& VK_GpuDriven_Available();
}

void VK_GpuDriven_BeginFrame( int slot ) {
	if ( slot < 0 || slot >= VK_FRAMES_IN_FLIGHT ) {
		return;
	}
	// Fence for `slot` has ALREADY been waited on: read back prior frame's GPU
	// stats with zero pipeline stall, then zero stats buffer for the new frame.
	if ( vkGpuDriven.initialized && vkGpuDriven.statsDirty[ slot ]
			&& vkGpuDriven.statsBuffers[ slot ].mapped != NULL ) {
		(void)vmaInvalidateAllocation( vkCtx.allocator, vkGpuDriven.statsBuffers[ slot ].allocation,
				0u, sizeof( vkGpuDrivenStatsGpu_t ) );
		vkGpuDrivenStatsGpu_t s;
		memcpy( &s, vkGpuDriven.statsBuffers[ slot ].mapped, sizeof( s ) );
		R_Occlusion_ReportGpuReadbackDeltas(
				s.counters[ VK_GPU_DRIVEN_STAT_FRUSTUM_CULLED ],
				s.counters[ VK_GPU_DRIVEN_STAT_PHASE1_PASSED ],
				s.counters[ VK_GPU_DRIVEN_STAT_PHASE1_HIZ_OCCLUDED ],
				s.counters[ VK_GPU_DRIVEN_STAT_PHASE2_RESCUED ],
				s.counters[ VK_GPU_DRIVEN_STAT_PHASE2_CONFIRMED ],
				s.counters[ VK_GPU_DRIVEN_STAT_TRIS_SUBMITTED ],
				s.counters[ VK_GPU_DRIVEN_STAT_TRIS_CULLED ],
				s.counters[ VK_GPU_DRIVEN_STAT_CLUSTERED_HIZ_CULLED ] );
		memset( vkGpuDriven.statsBuffers[ slot ].mapped, 0, sizeof( vkGpuDrivenStatsGpu_t ) );
		(void)vmaFlushAllocation( vkCtx.allocator, vkGpuDriven.statsBuffers[ slot ].allocation,
				0u, sizeof( vkGpuDrivenStatsGpu_t ) );
		vkGpuDriven.statsDirty[ slot ] = false;
	}
	vkGpuDriven.passesUsed[ slot ] = 0u;
	vkGpuDriven.candidatesUsed[ slot ] = 0u;
	vkGpuDriven.batchesUsed[ slot ] = 0u;
	vkGpuDriven.indirectCmdsUsed[ slot ] = 0u;
	vkGpuDriven.depthDrawsUsed[ slot ] = 0u;
	vkGpuDriven.shadowDrawsUsed[ slot ] = 0u;
	vkGpuDriven.activeDepth.active = false;
	for ( uint32_t e = 0u; e < VK_GPU_DRIVEN_MAX_EYES; ++e ) {
		vkGpuDriven.eyeHistory[ e ].currValid = false;
		vkGpuDriven.eyeHistory[ e ].currViewDef = NULL;
	}
}

void VK_GpuDriven_InvalidateHistory( void ) {
	for ( uint32_t e = 0u; e < VK_GPU_DRIVEN_MAX_EYES; ++e ) {
		vkGpuDriven.eyeHistory[ e ].prevValid = false;
		vkGpuDriven.eyeHistory[ e ].currValid = false;
		vkGpuDriven.eyeHistory[ e ].currViewDef = NULL;
	}
	vkGpuDriven.activeDepth.active = false;
}

void VK_GpuDriven_Shutdown( void ) {
	if ( vkCtx.device != VK_NULL_HANDLE ) {
		for ( int sp = 0; sp < 2; ++sp ) {
			if ( vkGpuDriven.shadowPipeline[ sp ] != VK_NULL_HANDLE ) {
				vkDestroyPipeline( vkCtx.device, vkGpuDriven.shadowPipeline[ sp ], NULL );
			}
		}
		if ( vkGpuDriven.hizPipeline != VK_NULL_HANDLE ) {
			vkDestroyPipeline( vkCtx.device, vkGpuDriven.hizPipeline, NULL );
		}
		if ( vkGpuDriven.cullPipeline != VK_NULL_HANDLE ) {
			vkDestroyPipeline( vkCtx.device, vkGpuDriven.cullPipeline, NULL );
		}
		if ( vkGpuDriven.hizPipelineLayout != VK_NULL_HANDLE ) {
			vkDestroyPipelineLayout( vkCtx.device, vkGpuDriven.hizPipelineLayout, NULL );
		}
		if ( vkGpuDriven.cullPipelineLayout != VK_NULL_HANDLE ) {
			vkDestroyPipelineLayout( vkCtx.device, vkGpuDriven.cullPipelineLayout, NULL );
		}
		if ( vkGpuDriven.depthPipelineLayout != VK_NULL_HANDLE ) {
			vkDestroyPipelineLayout( vkCtx.device, vkGpuDriven.depthPipelineLayout, NULL );
		}
		if ( vkGpuDriven.shadowPipelineLayout != VK_NULL_HANDLE ) {
			vkDestroyPipelineLayout( vkCtx.device, vkGpuDriven.shadowPipelineLayout, NULL );
		}
		if ( vkGpuDriven.hizSetLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkGpuDriven.hizSetLayout, NULL );
		}
		if ( vkGpuDriven.cullSetLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkGpuDriven.cullSetLayout, NULL );
		}
		if ( vkGpuDriven.drawDataSetLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkGpuDriven.drawDataSetLayout, NULL );
		}
		if ( vkGpuDriven.descriptorPool != VK_NULL_HANDLE ) {
			vkDestroyDescriptorPool( vkCtx.device, vkGpuDriven.descriptorPool, NULL );
		}
		if ( vkGpuDriven.pointClampSampler != VK_NULL_HANDLE ) {
			vkDestroySampler( vkCtx.device, vkGpuDriven.pointClampSampler, NULL );
		}
		VkShaderModule mods[] = {
			vkGpuDriven.hizCompModule,
			vkGpuDriven.cullCompModule,
			vkGpuDriven.depthVertModule,
			vkGpuDriven.depthFragModule,
			vkGpuDriven.shadowVertModule,
			vkGpuDriven.shadowFragModule,
			vkGpuDriven.clusteredIndirectVertModule,
			vkGpuDriven.clusteredClassicIndirectFragModule,
			vkGpuDriven.clusteredClassicHdrIndirectFragModule,
			vkGpuDriven.clusteredPbrIndirectFragModule,
			vkGpuDriven.clusteredPbrHdrIndirectFragModule
		};
		for ( VkShaderModule m : mods ) {
			if ( m != VK_NULL_HANDLE ) {
				vkDestroyShaderModule( vkCtx.device, m, NULL );
			}
		}
	}
	for ( int s = 0; s < VK_FRAMES_IN_FLIGHT; ++s ) {
		VK_GpuDriven_DestroyBuffer( vkGpuDriven.viewUboBuffers[ s ] );
		VK_GpuDriven_DestroyBuffer( vkGpuDriven.candidateBuffers[ s ] );
		VK_GpuDriven_DestroyBuffer( vkGpuDriven.batchRangeBuffers[ s ] );
		VK_GpuDriven_DestroyBuffer( vkGpuDriven.depthDrawDataBuffers[ s ] );
		VK_GpuDriven_DestroyBuffer( vkGpuDriven.shadowDrawDataBuffers[ s ] );
		VK_GpuDriven_DestroyBuffer( vkGpuDriven.indirectCmdBuffers[ s ] );
		VK_GpuDriven_DestroyBuffer( vkGpuDriven.drawCountBuffers[ s ] );
		VK_GpuDriven_DestroyBuffer( vkGpuDriven.phase2QueueBuffers[ s ] );
		VK_GpuDriven_DestroyBuffer( vkGpuDriven.statsBuffers[ s ] );
		for ( uint32_t e = 0u; e < VK_GPU_DRIVEN_MAX_EYES; ++e ) {
			VK_GpuDriven_RetireSourceDepth( vkGpuDriven.sourceDepths[ e ][ s ], true );
			VK_GpuDriven_RetireHiZPyramid( vkGpuDriven.hizPyramids[ e ][ s ], true );
		}
	}
	memset( &vkGpuDriven, 0, sizeof( vkGpuDriven ) );
}

bool VK_GpuDriven_ViewHasCurrentHiZ( const viewDef_t *viewDef ) {
	if ( viewDef == NULL || !vkGpuDriven.initialized ) {
		return false;
	}
	const int eye = idMath::ClampInt( 0, static_cast<int>( VK_GPU_DRIVEN_MAX_EYES ) - 1, VK_Exec_ActiveVREye() );
	const vkGpuDrivenEyeHistory_t &hist = vkGpuDriven.eyeHistory[ eye ];
	return hist.currValid && hist.currViewDef == viewDef && hist.currFrameCount == backEnd.frameCount;
}

bool VK_GpuDriven_PrepareDepthPhase(
		int slot,
		const viewDef_t *viewDef,
		drawSurf_t **drawSurfs,
		int numDrawSurfs,
		int fbWidth,
		int fbHeight,
		const VkViewport &baseViewport,
		int fillPhase,
		int worldDepthCaptures,
		bool filterPhase,
		bool snapshotOnlyPhase,
		idList<int> &outFallbackSurfs,
		int &outHandledSurfaces ) {
	(void)fbWidth;
	(void)fbHeight;
	(void)baseViewport;
	outFallbackSurfs.SetNum( 0, false );
	outHandledSurfaces = 0;
	vkGpuDriven.activeDepth.active = false;

	if ( !VK_GpuDriven_Active() || viewDef == NULL || drawSurfs == NULL || numDrawSurfs <= 0 ) {
		return false;
	}
	if ( slot < 0 || slot >= VK_FRAMES_IN_FLIGHT || r_showOverDraw.GetBool() || vkCtx.pipelineStatisticsEnabled ) {
		return false;
	}
	// Run GPU-driven MDI on the primary world opaque phase:
	// - When SSAO world depth capture is active: fillPhase == 1 (all world opaque geometry)
	// - When no world depth captures: fillPhase == 3 (the single unified depth fill pass)
	const bool isMainOpaquePhase = ( worldDepthCaptures != 0 ) ? ( fillPhase == 1 ) : ( fillPhase == 3 );
	if ( !isMainOpaquePhase || snapshotOnlyPhase ) {
		return false;
	}
	// Mirrors & oblique subviews keep classic depth fill so oblique clip planes & direct
	// mirror sort-ordering remain untouched.
	if ( viewDef->isSubview || viewDef->isMirror || viewDef->obliqueNearPlane
			|| ( viewDef->renderFlags & ( RF_PORTAL_SKY | RF_INDEPENDENT_VIEW ) ) != 0 ) {
		return false;
	}
	if ( !VK_GpuDriven_EnsureInit() ) {
		return false;
	}

	const uint32_t vpW = static_cast<uint32_t>( Max( 0, viewDef->viewport.x2 - viewDef->viewport.x1 + 1 ) );
	const uint32_t vpH = static_cast<uint32_t>( Max( 0, viewDef->viewport.y2 - viewDef->viewport.y1 + 1 ) );
	if ( vpW == 0u || vpH == 0u ) {
		return false;
	}

	const VkFrontFace canonicalFront = VK_Exec_CanonicalFrontFace();
	const VkFrontFace flippedFront = ( canonicalFront == VK_FRONT_FACE_CLOCKWISE )
			? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
	const bool useScissor = r_useScissor.GetBool();
	const bool lowerOrigin = VK_Exec_ActiveLowerOrigin();
	const VkRect2D viewScissor = VK_Exec_ComputeScissorRect( viewDef, viewDef->scissor, fbHeight, lowerOrigin );

	struct depthTempItem_t {
		const drawSurf_t *	surf;
		VkBuffer			vb;
		VkBuffer			ib;
		uint32_t			firstIndex;
		int32_t				vertexOffset;
		uint32_t			indexCount;
		VkCullModeFlags		cullMode;
		VkFrontFace			frontFace;
		uint32_t			bucketIdx;
	};
	static idList<depthTempItem_t> tempItems;
	tempItems.SetNum( 0, false );

	vkGpuDrivenActiveDepthState_t &ad = vkGpuDriven.activeDepth;
	ad.bucketCount = 0u;

	auto findOrAddBucket = [&]( VkBuffer vb, VkBuffer ib, VkCullModeFlags cullMode,
			VkFrontFace frontFace, const VkRect2D &scissor ) -> int {
		for ( uint32_t b = 0u; b < ad.bucketCount; ++b ) {
			const vkGpuDrivenDepthBucket_t &bk = ad.buckets[ b ];
			if ( bk.vertBuffer == vb && bk.idxBuffer == ib
					&& bk.cullMode == cullMode && bk.frontFace == frontFace
					&& bk.scissor.offset.x == scissor.offset.x
					&& bk.scissor.offset.y == scissor.offset.y
					&& bk.scissor.extent.width == scissor.extent.width
					&& bk.scissor.extent.height == scissor.extent.height ) {
				return static_cast<int>( b );
			}
		}
		if ( ad.bucketCount >= VK_GPU_DRIVEN_MAX_BATCHES ) {
			return -1;
		}
		const uint32_t idx = ad.bucketCount++;
		ad.buckets[ idx ].vertBuffer = vb;
		ad.buckets[ idx ].idxBuffer = ib;
		ad.buckets[ idx ].cullMode = cullMode;
		ad.buckets[ idx ].frontFace = frontFace;
		ad.buckets[ idx ].scissor = scissor;
		ad.buckets[ idx ].firstCandidate = 0u;
		ad.buckets[ idx ].candidateCount = 0u;
		return static_cast<int>( idx );
	};

	const uint32_t maxNewCands = ( vkGpuDriven.candidatesUsed[ slot ] < vkGpuDriven.candCap )
			? ( vkGpuDriven.candCap - vkGpuDriven.candidatesUsed[ slot ] ) : 0u;
	const uint32_t maxNewDepthDraws = ( vkGpuDriven.depthDrawsUsed[ slot ] < VK_GPU_DRIVEN_MAX_CANDIDATES )
			? ( VK_GPU_DRIVEN_MAX_CANDIDATES - vkGpuDriven.depthDrawsUsed[ slot ] ) : 0u;
	const uint32_t availCap = Min( maxNewCands, maxNewDepthDraws );
	if ( availCap < 8u || vkGpuDriven.passesUsed[ slot ] + 2u > VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT ) {
		return false;
	}

	for ( int surfNum = 0; surfNum < numDrawSurfs; ++surfNum ) {
		const drawSurf_t *ds = drawSurfs[ surfNum ];
		if ( ds == NULL ) {
			continue;
		}
		if ( filterPhase && VK_PostProcess_DepthFillPhase( ds, worldDepthCaptures ) != fillPhase ) {
			continue;
		}
		const idMaterial *shader = ds->material;
		const srfTriangles_t *tri = ds->geo;
		if ( shader == NULL || tri == NULL || !shader->IsDrawn()
				|| tri->numIndexes <= 0 || tri->indexes == NULL
				|| shader->Coverage() == MC_TRANSLUCENT || tri->ambientCache == NULL ) {
			continue;
		}
		// Check stage condition registers (same contract as VK_Exec_FillDepthSurface).
		const float *regs = ds->shaderRegisters;
		const int stageCount = shader->GetNumStages();
		int activeStage = 0;
		for ( ; activeStage < stageCount; ++activeStage ) {
			const shaderStage_t *pStage = shader->GetStage( activeStage );
			if ( regs == NULL || regs[ pStage->conditionRegister ] != 0.0f ) {
				break;
			}
		}
		if ( activeStage == stageCount ) {
			continue;
		}

		// Eligible for solid opaque MDI iff:
		// - MC_OPAQUE (zero alpha test / zero discard)
		// - Not subview, not polygon-offset, not weapon/model depth hack
		// - Non-empty scissor (portal/entity scissors are fillrate optimizations;
		//   in primary non-mirror/non-subview passes hardware depth testing + Hi-Z
		//   enforce exact visibility across behind-portal and entity geometry)
		// - Valid non-cleared local bounds
		const bool nonEmptyScissor = !useScissor || !ds->scissorRect.IsEmpty();
		const bool mdiCandidate = shader->Coverage() == MC_OPAQUE
				&& shader->GetSort() != SS_SUBVIEW
				&& !shader->TestMaterialFlag( MF_POLYGONOFFSET )
				&& ds->space != NULL
				&& !VK_UsesWeaponDepthRange( ds->space )
				&& ds->space->modelDepthHack == 0.0f
				&& nonEmptyScissor
				&& !tri->bounds.IsCleared()
				&& static_cast<uint32_t>( tempItems.Num() ) < availCap;

		if ( !mdiCandidate ) {
			outFallbackSurfs.Append( surfNum );
			continue;
		}

		VkBuffer vb = VK_NULL_HANDLE, ib = VK_NULL_HANDLE;
		VkDeviceSize vbo = 0u, ibo = 0u;
		if ( !VK_Exec_ResolveTriGeometry( slot, tri, vb, vbo, ib, ibo ) ) {
			continue;
		}
		if ( ( vbo % sizeof( idDrawVert ) ) != 0u || ( ibo % sizeof( glIndex_t ) ) != 0u
				|| ( vbo / sizeof( idDrawVert ) ) > static_cast<VkDeviceSize>( INT32_MAX ) ) {
			outFallbackSurfs.Append( surfNum );
			continue;
		}

		VkCullModeFlags cullMode = VK_CULL_MODE_FRONT_BIT;
		switch ( shader->GetCullType() ) {
			case CT_TWO_SIDED: cullMode = VK_CULL_MODE_NONE; break;
			case CT_BACK_SIDED: cullMode = VK_CULL_MODE_BACK_BIT; break;
			default: cullMode = VK_CULL_MODE_FRONT_BIT; break;
		}
		// Surface mirroring check (negative modelMatrix determinant).
		const float *m = ds->space->modelMatrix;
		const float det = m[ 0 ] * ( m[ 5 ] * m[ 10 ] - m[ 6 ] * m[ 9 ] )
				- m[ 1 ] * ( m[ 4 ] * m[ 10 ] - m[ 6 ] * m[ 8 ] )
				+ m[ 2 ] * ( m[ 4 ] * m[ 9 ] - m[ 5 ] * m[ 8 ] );
		const VkFrontFace frontFace = ( det < 0.0f ) ? flippedFront : canonicalFront;

		const VkRect2D surfScissor = useScissor
				? VK_Exec_ComputeScissorRect( viewDef, ds->scissorRect, fbHeight, lowerOrigin )
				: viewScissor;
		if ( surfScissor.extent.width == 0u || surfScissor.extent.height == 0u ) {
			outFallbackSurfs.Append( surfNum );
			continue;
		}

		const int bIdx = findOrAddBucket( vb, ib, cullMode, frontFace, surfScissor );
		if ( bIdx < 0 ) {
			outFallbackSurfs.Append( surfNum );
			continue;
		}

		depthTempItem_t item;
		item.surf = ds;
		item.vb = vb;
		item.ib = ib;
		item.firstIndex = static_cast<uint32_t>( ibo / sizeof( glIndex_t ) );
		item.vertexOffset = static_cast<int32_t>( vbo / sizeof( idDrawVert ) );
		item.indexCount = VK_Device_DrawIndexCount( tri->numIndexes );
		item.cullMode = cullMode;
		item.frontFace = frontFace;
		item.bucketIdx = static_cast<uint32_t>( bIdx );
		tempItems.Append( item );
	}

	const uint32_t numMdi = static_cast<uint32_t>( tempItems.Num() );
	const uint32_t minMdi = ( r_occlusionCulling.GetInteger() == 1 )
			? static_cast<uint32_t>( Max( 4, r_occlusionMinSurfaces.GetInteger() ) ) : 4u;
	if ( numMdi < minMdi ) {
		// Too few opaque MDI surfaces in this phase (or auto-skipped tight indoor room); classic loop is cheaper.
		outFallbackSurfs.SetNum( 0, false );
		return false;
	}
	const uint32_t alignedBatchStep = static_cast<uint32_t>( VK_GpuDriven_AlignUp( ad.bucketCount, vkGpuDriven.batchElemAlign ) );
	const uint32_t alignedCmdStep = static_cast<uint32_t>( VK_GpuDriven_AlignUp( numMdi, vkGpuDriven.cmdElemAlign ) );
	const uint32_t alignedCandStep = static_cast<uint32_t>( VK_GpuDriven_AlignUp( numMdi, vkGpuDriven.candElemAlign ) );
	if ( vkGpuDriven.candidatesUsed[ slot ] + alignedCandStep > vkGpuDriven.candCap
			|| vkGpuDriven.batchesUsed[ slot ] + alignedBatchStep * 2u > vkGpuDriven.batchCap
			|| vkGpuDriven.indirectCmdsUsed[ slot ] + alignedCmdStep * 2u > vkGpuDriven.cmdCap ) {
		outFallbackSurfs.SetNum( 0, false );
		return false;
	}

	// Sort items by bucketIdx so each bucket occupies a contiguous range in candidates[] & outCmds[].
	if ( ad.bucketCount > 1u ) {
		std::stable_sort( tempItems.Ptr(), tempItems.Ptr() + numMdi,
				[]( const depthTempItem_t &a, const depthTempItem_t &b ) {
					return a.bucketIdx < b.bucketIdx;
				} );
	}

	const uint32_t candBase = vkGpuDriven.candidatesUsed[ slot ];
	const uint32_t drawDataBase = vkGpuDriven.depthDrawsUsed[ slot ];
	const uint32_t batchBase = vkGpuDriven.batchesUsed[ slot ];
	const uint32_t cmdBase = vkGpuDriven.indirectCmdsUsed[ slot ];
	const uint32_t passIdx = vkGpuDriven.passesUsed[ slot ];

	vkGpuDrivenCandidate_t *candDst = static_cast<vkGpuDrivenCandidate_t *>( vkGpuDriven.candidateBuffers[ slot ].mapped ) + candBase;
	vkGpuDrivenDepthDrawData_t *drawDst = static_cast<vkGpuDrivenDepthDrawData_t *>( vkGpuDriven.depthDrawDataBuffers[ slot ].mapped ) + drawDataBase;
	vkGpuDrivenBatchRange_t *batchDst = static_cast<vkGpuDrivenBatchRange_t *>( vkGpuDriven.batchRangeBuffers[ slot ].mapped ) + batchBase;

	for ( uint32_t b = 0u; b < ad.bucketCount; ++b ) {
		ad.buckets[ b ].firstCandidate = 0u;
		ad.buckets[ b ].candidateCount = 0u;
	}

	for ( uint32_t i = 0u; i < numMdi; ++i ) {
		const depthTempItem_t &it = tempItems[ i ];
		const uint32_t b = it.bucketIdx;
		if ( ad.buckets[ b ].candidateCount == 0u ) {
			ad.buckets[ b ].firstCandidate = i;
		}
		ad.buckets[ b ].candidateCount++;

		vkGpuDrivenDepthDrawData_t &dd = drawDst[ i ];
		VK_BuildSurfMVP( viewDef, it.surf, dd.mvp );
		dd.colorParams[ 0 ] = 0.0f;
		dd.colorParams[ 1 ] = 0.0f;
		dd.colorParams[ 2 ] = 0.0f;
		dd.colorParams[ 3 ] = 1.0f;

		float wMin[ 3 ], wMax[ 3 ];
		VK_GpuDriven_TransformBounds(
				it.surf->space->modelMatrix,
				it.surf->geo->bounds[ 0 ].ToFloatPtr(),
				it.surf->geo->bounds[ 1 ].ToFloatPtr(),
				wMin, wMax );
		const float pad = 1.0f;
		vkGpuDrivenCandidate_t &c = candDst[ i ];
		c.boundsMin[ 0 ] = wMin[ 0 ] - pad;
		c.boundsMin[ 1 ] = wMin[ 1 ] - pad;
		c.boundsMin[ 2 ] = wMin[ 2 ] - pad;
		const uint32_t drawIndex = drawDataBase + i;
		memcpy( &c.boundsMin[ 3 ], &drawIndex, sizeof( uint32_t ) );
		c.boundsMax[ 0 ] = wMax[ 0 ] + pad;
		c.boundsMax[ 1 ] = wMax[ 1 ] + pad;
		c.boundsMax[ 2 ] = wMax[ 2 ] + pad;
		memcpy( &c.boundsMax[ 3 ], &b, sizeof( uint32_t ) );
		c.indexCount = it.indexCount;
		c.firstIndex = it.firstIndex;
		c.vertexOffset = it.vertexOffset;
		c.flags = VK_GPU_DRIVEN_CAND_FLAG_ALLOW_FRUSTUM | VK_GPU_DRIVEN_CAND_FLAG_ALLOW_HIZ;
	}

	uint32_t runningOffset = 0u;
	for ( uint32_t b = 0u; b < ad.bucketCount; ++b ) {
		batchDst[ b ].outCmdOffset = runningOffset;
		batchDst[ b ].maxCmds = ad.buckets[ b ].candidateCount;
		batchDst[ b ].firstCandidate = ad.buckets[ b ].firstCandidate;
		batchDst[ b ].reserved = 0u;
		runningOffset += ad.buckets[ b ].candidateCount;
	}

	(void)vmaFlushAllocation( vkCtx.allocator, vkGpuDriven.candidateBuffers[ slot ].allocation,
			static_cast<VkDeviceSize>( candBase ) * sizeof( vkGpuDrivenCandidate_t ),
			static_cast<VkDeviceSize>( numMdi ) * sizeof( vkGpuDrivenCandidate_t ) );
	(void)vmaFlushAllocation( vkCtx.allocator, vkGpuDriven.depthDrawDataBuffers[ slot ].allocation,
			static_cast<VkDeviceSize>( drawDataBase ) * sizeof( vkGpuDrivenDepthDrawData_t ),
			static_cast<VkDeviceSize>( numMdi ) * sizeof( vkGpuDrivenDepthDrawData_t ) );
	(void)vmaFlushAllocation( vkCtx.allocator, vkGpuDriven.batchRangeBuffers[ slot ].allocation,
			static_cast<VkDeviceSize>( batchBase ) * sizeof( vkGpuDrivenBatchRange_t ),
			static_cast<VkDeviceSize>( ad.bucketCount ) * sizeof( vkGpuDrivenBatchRange_t ) );

	// Determine whether previous frame's Hi-Z pyramid is valid for Phase 1 reprojection.
	// Only reproject against prevHiZ when two-phase rescue is enabled AND current-frame
	// Hi-Z capture is supported (so Phase 2 can ALWAYS rescue disoccluded geometry with
	// zero popping!). When r_occlusionTwoPhase == 0, Depth Prepass runs frustum-only MDI
	// and builds exact current-frame Hi-Z for Clustered Forward+ single-phase culling.
	const int eye = idMath::ClampInt( 0, static_cast<int>( VK_GPU_DRIVEN_MAX_EYES ) - 1, VK_Exec_ActiveVREye() );
	const vkGpuDrivenEyeHistory_t &hist = vkGpuDriven.eyeHistory[ eye ];
	bool clipZeroToOne = false;
	VK_GpuDriven_BuildWorldVP( viewDef, ad.currVP, clipZeroToOne );

	const bool canBuildHiZ = ( VK_Exec_ActiveSampleCount() == VK_SAMPLE_COUNT_1_BIT || vkCtx.depthResolveMaxSupported );
	const bool wantTwoPhase = r_occlusionTwoPhase.GetBool() && canBuildHiZ;

	bool usePrevHiZ = false;
	VkImageView prevHiZView = VK_NULL_HANDLE;
	uint32_t prevHiZW0 = 0u, prevHiZH0 = 0u, prevHiZMips = 0u;
	if ( wantTwoPhase && hist.prevValid && hist.prevVpWidth == vpW && hist.prevVpHeight == vpH
			&& hist.prevFrameCount + 1 == backEnd.frameCount
			&& hist.prevSlot >= 0 && hist.prevSlot < VK_FRAMES_IN_FLIGHT ) {
		const float dx = viewDef->renderView.vieworg.x - hist.prevViewOrg[ 0 ];
		const float dy = viewDef->renderView.vieworg.y - hist.prevViewOrg[ 1 ];
		const float dz = viewDef->renderView.vieworg.z - hist.prevViewOrg[ 2 ];
		if ( dx * dx + dy * dy + dz * dz < 1024.0f * 1024.0f ) {
			const vkGpuDrivenHiZPyramid_t &prevPyr = vkGpuDriven.hizPyramids[ eye ][ hist.prevSlot ];
			if ( prevPyr.image != VK_NULL_HANDLE && prevPyr.fullView != VK_NULL_HANDLE
					&& prevPyr.vpWidth == vpW && prevPyr.vpHeight == vpH ) {
				usePrevHiZ = true;
				prevHiZView = prevPyr.fullView;
				prevHiZW0 = prevPyr.width0;
				prevHiZH0 = prevPyr.height0;
				prevHiZMips = prevPyr.mipCount;
				memcpy( ad.prevVP, hist.prevVP, sizeof( ad.prevVP ) );
			}
		}
	}
	if ( !usePrevHiZ ) {
		memcpy( ad.prevVP, ad.currVP, sizeof( ad.prevVP ) );
	}

	const bool twoPhase = usePrevHiZ;
	const bool useIndirectCount = VK_GpuDriven_UseIndirectCount();

	vkGpuDrivenCullViewUniforms_t ubo;
	memset( &ubo, 0, sizeof( ubo ) );
	memcpy( ubo.currVP, ad.currVP, sizeof( ubo.currVP ) );
	memcpy( ubo.prevVP, ad.prevVP, sizeof( ubo.prevVP ) );
	VK_GpuDriven_ExtractFrustumPlanes( ad.currVP, clipZeroToOne, ubo.frustumPlanes );
	ubo.viewportDims[ 0 ] = static_cast<float>( vpW );
	ubo.viewportDims[ 1 ] = static_cast<float>( vpH );
	ubo.viewportDims[ 2 ] = static_cast<float>( prevHiZW0 );
	ubo.viewportDims[ 3 ] = static_cast<float>( prevHiZH0 );
	ubo.hizParams[ 0 ] = static_cast<float>( prevHiZMips );
	ubo.hizParams[ 1 ] = usePrevHiZ ? 1.0f : 0.0f;
	ubo.hizParams[ 2 ] = static_cast<float>( VK_GPU_DRIVEN_MODE_PHASE1 );
	ubo.hizParams[ 3 ] = idMath::ClampFloat( 0.0f, 0.02f, r_occlusionDepthBias.GetFloat() );
	ubo.cullCounts[ 0 ] = numMdi;
	ubo.cullCounts[ 1 ] = ad.bucketCount;
	ubo.cullCounts[ 2 ] = ( clipZeroToOne ? VK_GPU_DRIVEN_VIEW_FLAG_CLIP_ZERO_TO_ONE : 0u )
			| ( useIndirectCount ? VK_GPU_DRIVEN_VIEW_FLAG_INDIRECT_COUNT : 0u )
			| ( twoPhase ? VK_GPU_DRIVEN_VIEW_FLAG_TWO_PHASE : 0u );

	// Suspend dynamic rendering to run Phase 1 compute cull, then resume for drawing.
	VkCommandBuffer cmd = VK_Exec_SuspendRendering();
	if ( cmd == VK_NULL_HANDLE ) {
		outFallbackSurfs.SetNum( 0, false );
		return false;
	}
	VK_GpuDriven_RecordCullDispatch( cmd, slot, passIdx, ubo,
			candBase, numMdi, batchBase, ad.bucketCount,
			cmdBase, numMdi, batchBase, prevHiZView,
			true, twoPhase, !useIndirectCount );
	if ( !VK_Exec_BeginMainRendering( false ) ) {
		outFallbackSurfs.SetNum( 0, false );
		return false;
	}

	ad.active = true;
	ad.usedPrevHiZ = usePrevHiZ;
	ad.twoPhase = twoPhase;
	ad.clipZeroToOne = clipZeroToOne;
	ad.slot = slot;
	ad.eye = eye;
	ad.vpWidth = vpW;
	ad.vpHeight = vpH;
	ad.candidateCount = numMdi;
	ad.phase1PassIdx = passIdx;
	ad.phase1CandBase = candBase;
	ad.phase1CmdBase = cmdBase;
	ad.phase1CountBase = batchBase;
	ad.fallbackCount = static_cast<uint32_t>( outFallbackSurfs.Num() );

	// Advance slot cursors for Phase 1 (aligned to minStorageBufferOffsetAlignment).
	vkGpuDriven.passesUsed[ slot ] += 1u;
	vkGpuDriven.candidatesUsed[ slot ] += alignedCandStep;
	vkGpuDriven.depthDrawsUsed[ slot ] += numMdi;
	vkGpuDriven.batchesUsed[ slot ] += alignedBatchStep;
	vkGpuDriven.indirectCmdsUsed[ slot ] += alignedCmdStep;

	outHandledSurfaces = static_cast<int>( numMdi );
	if ( !vkGpuDriven.loggedFirstUse ) {
		vkGpuDriven.loggedFirstUse = true;
		common->Printf( "Vulkan: REN-16 GPU-driven Hi-Z & Multi-Draw Indirect active (indirectCount=%d twoPhase=%d)\n",
				useIndirectCount ? 1 : 0, r_occlusionTwoPhase.GetBool() ? 1 : 0 );
	}
	return true;
}

static void VK_GpuDriven_DrawDepthBuckets( VkCommandBuffer cmd, int slot,
		const VkViewport &baseViewport, const VkRect2D &viewScissor,
		bool snapshotOnlyPhase, uint32_t cmdBase, uint32_t countBase ) {
	const vkGpuDrivenActiveDepthState_t &ad = vkGpuDriven.activeDepth;
	VkPipeline pipe = VK_Exec_CreateGpuDrivenDepthPipeline(
			vkGpuDriven.depthVertModule, vkGpuDriven.depthFragModule,
			vkGpuDriven.depthPipelineLayout, snapshotOnlyPhase );
	if ( pipe == VK_NULL_HANDLE ) {
		return;
	}

	VK_Exec_InvalidateStateCache();
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vkGpuDriven.depthPipelineLayout,
			0u, 1u, &vkGpuDriven.depthDrawSets[ slot ], 0u, NULL );
	VkViewport worldViewport = baseViewport;
	worldViewport.minDepth = 0.0f;
	worldViewport.maxDepth = 1.0f;
	vkCmdSetViewport( cmd, 0, 1, &worldViewport );
	vkCmdSetScissorClamped( cmd, 0, 1, &viewScissor );
	vkCmdSetDepthTestEnable( cmd, VK_TRUE );
	vkCmdSetDepthWriteEnable( cmd, VK_TRUE );
	vkCmdSetDepthCompareOp( cmd, VK_COMPARE_OP_LESS_OR_EQUAL );
	vkCmdSetDepthBiasEnable( cmd, VK_FALSE );
	vkCmdSetStencilTestEnable( cmd, VK_FALSE );
	if ( vkCtx.depthBoundsSupported ) {
		vkCmdSetDepthBoundsTestEnable( cmd, VK_FALSE );
	}

	const bool useIndirectCount = VK_GpuDriven_UseIndirectCount();
	VkBuffer boundVB = VK_NULL_HANDLE;
	VkBuffer boundIB = VK_NULL_HANDLE;
	VkRect2D boundScissor = viewScissor;
	uint32_t runningOffset = 0u;
	for ( uint32_t b = 0u; b < ad.bucketCount; ++b ) {
		const vkGpuDrivenDepthBucket_t &bk = ad.buckets[ b ];
		if ( bk.candidateCount == 0u ) {
			continue;
		}
		if ( bk.vertBuffer != boundVB ) {
			const VkDeviceSize zero = 0u;
			vkCmdBindVertexBuffers( cmd, 0, 1, &bk.vertBuffer, &zero );
			boundVB = bk.vertBuffer;
		}
		if ( bk.idxBuffer != boundIB ) {
			vkCmdBindIndexBuffer( cmd, bk.idxBuffer, 0u, VK_INDEX_TYPE_UINT32 );
			boundIB = bk.idxBuffer;
		}
		if ( bk.scissor.offset.x != boundScissor.offset.x
				|| bk.scissor.offset.y != boundScissor.offset.y
				|| bk.scissor.extent.width != boundScissor.extent.width
				|| bk.scissor.extent.height != boundScissor.extent.height ) {
			vkCmdSetScissorClamped( cmd, 0, 1, &bk.scissor );
			boundScissor = bk.scissor;
		}
		vkCmdSetCullMode( cmd, bk.cullMode );
		vkCmdSetFrontFace( cmd, bk.frontFace );

		const VkDeviceSize indirectOff = static_cast<VkDeviceSize>( cmdBase + runningOffset )
				* sizeof( vkGpuDrivenIndirectCmd_t );
		const VkDeviceSize countOff = static_cast<VkDeviceSize>( countBase + b ) * sizeof( uint32_t );
		if ( useIndirectCount ) {
			vkCmdDrawIndexedIndirectCount( cmd,
					vkGpuDriven.indirectCmdBuffers[ slot ].buffer, indirectOff,
					vkGpuDriven.drawCountBuffers[ slot ].buffer, countOff,
					bk.candidateCount, sizeof( vkGpuDrivenIndirectCmd_t ) );
		} else {
			vkCmdDrawIndexedIndirect( cmd,
					vkGpuDriven.indirectCmdBuffers[ slot ].buffer, indirectOff,
					bk.candidateCount, sizeof( vkGpuDrivenIndirectCmd_t ) );
		}
		VK_Exec_PassTraceNoteDraw();
		runningOffset += bk.candidateCount;
	}
	if ( boundScissor.offset.x != viewScissor.offset.x
			|| boundScissor.offset.y != viewScissor.offset.y
			|| boundScissor.extent.width != viewScissor.extent.width
			|| boundScissor.extent.height != viewScissor.extent.height ) {
		vkCmdSetScissorClamped( cmd, 0, 1, &viewScissor );
	}
	VK_Exec_InvalidateStateCache();
}

void VK_GpuDriven_DrawDepthPhase1( VkCommandBuffer cmd, const VkViewport &baseViewport,
		const VkRect2D &viewScissor, bool snapshotOnlyPhase ) {
	if ( !vkGpuDriven.activeDepth.active || cmd == VK_NULL_HANDLE ) {
		return;
	}
	const vkGpuDrivenActiveDepthState_t &ad = vkGpuDriven.activeDepth;
	VK_GpuDriven_DrawDepthBuckets( cmd, ad.slot, baseViewport, viewScissor,
			snapshotOnlyPhase, ad.phase1CmdBase, ad.phase1CountBase );
}

void VK_GpuDriven_FinishDepthAndBuildHiZ(
		const viewDef_t *viewDef,
		const VkViewport &baseViewport,
		const VkRect2D &viewScissor,
		bool snapshotOnlyPhase,
		bool &outPhase2Ran ) {
	outPhase2Ran = false;
	if ( !vkGpuDriven.activeDepth.active || viewDef == NULL ) {
		return;
	}
	vkGpuDrivenActiveDepthState_t &ad = vkGpuDriven.activeDepth;
	const int slot = ad.slot;
	const int eye = ad.eye;

	// Build current-frame Hi-Z pyramid from Phase 1 depth (suspends rendering internally).
	const bool hizBuilt = VK_GpuDriven_CaptureAndBuildHiZForView( viewDef, eye, slot );

	uint32_t depthIndirectCalls = ad.bucketCount;

	// Phase 2 Disocclusion Rescue: re-test any candidates occluded by prevHiZ against
	// the newly built current-frame Hi-Z pyramid using currVP -> ZERO popping!
	const uint32_t p2BatchStep = static_cast<uint32_t>( VK_GpuDriven_AlignUp( ad.bucketCount, vkGpuDriven.batchElemAlign ) );
	const uint32_t p2CmdStep = static_cast<uint32_t>( VK_GpuDriven_AlignUp( ad.candidateCount, vkGpuDriven.cmdElemAlign ) );
	if ( ad.twoPhase && hizBuilt
			&& vkGpuDriven.passesUsed[ slot ] < VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT
			&& vkGpuDriven.batchesUsed[ slot ] + p2BatchStep <= vkGpuDriven.batchCap
			&& vkGpuDriven.indirectCmdsUsed[ slot ] + p2CmdStep <= vkGpuDriven.cmdCap ) {
		VkCommandBuffer cmd = VK_Exec_ActiveCmd();
		const vkGpuDrivenHiZPyramid_t &currPyr = vkGpuDriven.hizPyramids[ eye ][ slot ];
		const uint32_t p2PassIdx = vkGpuDriven.passesUsed[ slot ]++;
		const uint32_t p2CountBase = vkGpuDriven.batchesUsed[ slot ];
		const uint32_t p2CmdBase = vkGpuDriven.indirectCmdsUsed[ slot ];
		vkGpuDriven.batchesUsed[ slot ] += p2BatchStep;
		vkGpuDriven.indirectCmdsUsed[ slot ] += p2CmdStep;

		const bool useIndirectCount = VK_GpuDriven_UseIndirectCount();
		vkGpuDrivenCullViewUniforms_t ubo;
		memset( &ubo, 0, sizeof( ubo ) );
		memcpy( ubo.currVP, ad.currVP, sizeof( ubo.currVP ) );
		memcpy( ubo.prevVP, ad.prevVP, sizeof( ubo.prevVP ) );
		VK_GpuDriven_ExtractFrustumPlanes( ad.currVP, ad.clipZeroToOne, ubo.frustumPlanes );
		ubo.viewportDims[ 0 ] = static_cast<float>( ad.vpWidth );
		ubo.viewportDims[ 1 ] = static_cast<float>( ad.vpHeight );
		ubo.viewportDims[ 2 ] = static_cast<float>( currPyr.width0 );
		ubo.viewportDims[ 3 ] = static_cast<float>( currPyr.height0 );
		ubo.hizParams[ 0 ] = static_cast<float>( currPyr.mipCount );
		ubo.hizParams[ 1 ] = 1.0f;
		ubo.hizParams[ 2 ] = static_cast<float>( VK_GPU_DRIVEN_MODE_PHASE2 );
		ubo.hizParams[ 3 ] = idMath::ClampFloat( 0.0f, 0.02f, r_occlusionDepthBias.GetFloat() );
		ubo.cullCounts[ 0 ] = ad.candidateCount;
		ubo.cullCounts[ 1 ] = ad.bucketCount;
		ubo.cullCounts[ 2 ] = ( ad.clipZeroToOne ? VK_GPU_DRIVEN_VIEW_FLAG_CLIP_ZERO_TO_ONE : 0u )
				| ( useIndirectCount ? VK_GPU_DRIVEN_VIEW_FLAG_INDIRECT_COUNT : 0u )
				| VK_GPU_DRIVEN_VIEW_FLAG_TWO_PHASE;

		// Reuse Phase 1's candidates[] and batchRanges[] (same layout!), write into Phase 2 cmd/count ranges.
		VK_GpuDriven_RecordCullDispatch( cmd, slot, p2PassIdx, ubo,
				ad.phase1CandBase, ad.candidateCount, ad.phase1CountBase, ad.bucketCount,
				p2CmdBase, ad.candidateCount, p2CountBase, currPyr.fullView,
				true, false, !useIndirectCount );

		if ( VK_Exec_BeginMainRendering( false ) ) {
			VK_GpuDriven_DrawDepthBuckets( VK_Exec_ActiveCmd(), slot, baseViewport, viewScissor,
					snapshotOnlyPhase, p2CmdBase, p2CountBase );
			depthIndirectCalls += ad.bucketCount;
			outPhase2Ran = true;
		}
	} else {
		// Resume main rendering scope cleanly after Hi-Z capture/build.
		(void)VK_Exec_BeginMainRendering( false );
	}

	// Commit this eye's current Hi-Z pyramid as next frame's prevHiZ history.
	if ( hizBuilt ) {
		vkGpuDrivenEyeHistory_t &hist = vkGpuDriven.eyeHistory[ eye ];
		hist.prevValid = true;
		hist.prevSlot = slot;
		hist.prevFrameCount = backEnd.frameCount;
		hist.prevVpWidth = ad.vpWidth;
		hist.prevVpHeight = ad.vpHeight;
		memcpy( hist.prevVP, ad.currVP, sizeof( hist.prevVP ) );
		hist.prevViewOrg[ 0 ] = viewDef->renderView.vieworg.x;
		hist.prevViewOrg[ 1 ] = viewDef->renderView.vieworg.y;
		hist.prevViewOrg[ 2 ] = viewDef->renderView.vieworg.z;
	}

	R_Occlusion_ReportGpuPass(
			"Vulkan",
			VK_GpuDriven_UseIndirectCount(),
			ad.twoPhase,
			hizBuilt ? 1u : 0u,
			depthIndirectCalls,
			ad.candidateCount,
			0u, 0u, 0u, 0u );

	ad.active = false;
}

bool VK_GpuDriven_EnsureCurrentHiZ( const viewDef_t *viewDef, bool resumeRendering ) {
	if ( !VK_GpuDriven_Active() || viewDef == NULL ) {
		return false;
	}
	if ( VK_GpuDriven_ViewHasCurrentHiZ( viewDef ) ) {
		return true;
	}
	if ( viewDef->isSubview || viewDef->isMirror || viewDef->obliqueNearPlane
			|| ( viewDef->renderFlags & ( RF_PORTAL_SKY | RF_INDEPENDENT_VIEW ) ) != 0 ) {
		return false;
	}
	if ( !VK_GpuDriven_EnsureInit() ) {
		return false;
	}
	const int slot = VK_Exec_ActiveFrameSlot();
	const int eye = idMath::ClampInt( 0, static_cast<int>( VK_GPU_DRIVEN_MAX_EYES ) - 1, VK_Exec_ActiveVREye() );
	const bool ok = VK_GpuDriven_CaptureAndBuildHiZForView( viewDef, eye, slot );
	if ( resumeRendering ) {
		(void)VK_Exec_BeginMainRendering( false );
	}
	if ( ok ) {
		vkGpuDrivenEyeHistory_t &hist = vkGpuDriven.eyeHistory[ eye ];
		hist.prevValid = true;
		hist.prevSlot = slot;
		hist.prevFrameCount = backEnd.frameCount;
		hist.prevVpWidth = hist.currVpWidth;
		hist.prevVpHeight = hist.currVpHeight;
		memcpy( hist.prevVP, hist.currVP, sizeof( hist.prevVP ) );
		hist.prevViewOrg[ 0 ] = viewDef->renderView.vieworg.x;
		hist.prevViewOrg[ 1 ] = viewDef->renderView.vieworg.y;
		hist.prevViewOrg[ 2 ] = viewDef->renderView.vieworg.z;
		R_Occlusion_ReportGpuPass( "Vulkan", VK_GpuDriven_UseIndirectCount(),
				r_occlusionTwoPhase.GetBool(), 1u, 0u, 0u, 0u, 0u, 0u, 0u );
	}
	return ok;
}

bool VK_GpuDriven_CullSinglePhase(
		int slot,
		const viewDef_t *viewDef,
		const float viewProj[ 16 ],
		bool clipZeroToOne,
		bool useCurrentHiZ,
		bool isClusteredStats,
		const vkGpuDrivenCandidate_t *candidates,
		uint32_t candidateCount,
		const vkGpuDrivenIndirectBatchIn_t *batches,
		uint32_t batchCount,
		vkGpuDrivenIndirectBatchOut_t *outBatches ) {
	if ( !VK_GpuDriven_Active() || !VK_GpuDriven_EnsureInit()
			|| slot < 0 || slot >= VK_FRAMES_IN_FLIGHT
			|| candidates == NULL || candidateCount == 0u
			|| batches == NULL || batchCount == 0u || outBatches == NULL ) {
		return false;
	}
	const uint32_t alignedCandStep = static_cast<uint32_t>( VK_GpuDriven_AlignUp( candidateCount, vkGpuDriven.candElemAlign ) );
	const uint32_t alignedBatchStep = static_cast<uint32_t>( VK_GpuDriven_AlignUp( batchCount, vkGpuDriven.batchElemAlign ) );
	const uint32_t alignedCmdStep = static_cast<uint32_t>( VK_GpuDriven_AlignUp( candidateCount, vkGpuDriven.cmdElemAlign ) );
	if ( vkGpuDriven.passesUsed[ slot ] >= VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT
			|| vkGpuDriven.candidatesUsed[ slot ] + alignedCandStep > vkGpuDriven.candCap
			|| vkGpuDriven.batchesUsed[ slot ] + alignedBatchStep > vkGpuDriven.batchCap
			|| vkGpuDriven.indirectCmdsUsed[ slot ] + alignedCmdStep > vkGpuDriven.cmdCap ) {
		return false;
	}

	const uint32_t passIdx = vkGpuDriven.passesUsed[ slot ];
	const uint32_t candBase = vkGpuDriven.candidatesUsed[ slot ];
	const uint32_t batchBase = vkGpuDriven.batchesUsed[ slot ];
	const uint32_t cmdBase = vkGpuDriven.indirectCmdsUsed[ slot ];

	vkGpuDrivenCandidate_t *candDst = static_cast<vkGpuDrivenCandidate_t *>( vkGpuDriven.candidateBuffers[ slot ].mapped ) + candBase;
	memcpy( candDst, candidates, static_cast<size_t>( candidateCount ) * sizeof( vkGpuDrivenCandidate_t ) );
	(void)vmaFlushAllocation( vkCtx.allocator, vkGpuDriven.candidateBuffers[ slot ].allocation,
			static_cast<VkDeviceSize>( candBase ) * sizeof( vkGpuDrivenCandidate_t ),
			static_cast<VkDeviceSize>( candidateCount ) * sizeof( vkGpuDrivenCandidate_t ) );

	vkGpuDrivenBatchRange_t *batchDst = static_cast<vkGpuDrivenBatchRange_t *>( vkGpuDriven.batchRangeBuffers[ slot ].mapped ) + batchBase;
	uint32_t runningOffset = 0u;
	const bool useIndirectCount = VK_GpuDriven_UseIndirectCount();
	for ( uint32_t b = 0u; b < batchCount; ++b ) {
		batchDst[ b ].outCmdOffset = runningOffset;
		batchDst[ b ].maxCmds = batches[ b ].candidateCount;
		batchDst[ b ].firstCandidate = batches[ b ].firstCandidate;
		batchDst[ b ].reserved = 0u;

		outBatches[ b ].indirectBuffer = vkGpuDriven.indirectCmdBuffers[ slot ].buffer;
		outBatches[ b ].indirectOffset = static_cast<VkDeviceSize>( cmdBase + runningOffset ) * sizeof( vkGpuDrivenIndirectCmd_t );
		outBatches[ b ].countBuffer = vkGpuDriven.drawCountBuffers[ slot ].buffer;
		outBatches[ b ].countOffset = static_cast<VkDeviceSize>( batchBase + b ) * sizeof( uint32_t );
		outBatches[ b ].maxDrawCount = batches[ b ].candidateCount;
		outBatches[ b ].useIndirectCount = useIndirectCount;
		runningOffset += batches[ b ].candidateCount;
	}
	(void)vmaFlushAllocation( vkCtx.allocator, vkGpuDriven.batchRangeBuffers[ slot ].allocation,
			static_cast<VkDeviceSize>( batchBase ) * sizeof( vkGpuDrivenBatchRange_t ),
			static_cast<VkDeviceSize>( batchCount ) * sizeof( vkGpuDrivenBatchRange_t ) );

	VkImageView hizView = VK_NULL_HANDLE;
	uint32_t vpW = 0u, vpH = 0u, hizW0 = 0u, hizH0 = 0u, hizMips = 0u;
	bool hizActive = false;
	if ( useCurrentHiZ && viewDef != NULL && VK_GpuDriven_ViewHasCurrentHiZ( viewDef ) ) {
		const int eye = idMath::ClampInt( 0, static_cast<int>( VK_GPU_DRIVEN_MAX_EYES ) - 1, VK_Exec_ActiveVREye() );
		const vkGpuDrivenEyeHistory_t &hist = vkGpuDriven.eyeHistory[ eye ];
		const vkGpuDrivenHiZPyramid_t &pyr = vkGpuDriven.hizPyramids[ eye ][ hist.currSlot ];
		if ( pyr.image != VK_NULL_HANDLE && pyr.fullView != VK_NULL_HANDLE ) {
			hizView = pyr.fullView;
			vpW = hist.currVpWidth;
			vpH = hist.currVpHeight;
			hizW0 = pyr.width0;
			hizH0 = pyr.height0;
			hizMips = pyr.mipCount;
			hizActive = true;
		}
	}

	vkGpuDrivenCullViewUniforms_t ubo;
	memset( &ubo, 0, sizeof( ubo ) );
	memcpy( ubo.currVP, viewProj, sizeof( ubo.currVP ) );
	memcpy( ubo.prevVP, viewProj, sizeof( ubo.prevVP ) );
	VK_GpuDriven_ExtractFrustumPlanes( viewProj, clipZeroToOne, ubo.frustumPlanes );
	ubo.viewportDims[ 0 ] = static_cast<float>( vpW );
	ubo.viewportDims[ 1 ] = static_cast<float>( vpH );
	ubo.viewportDims[ 2 ] = static_cast<float>( hizW0 );
	ubo.viewportDims[ 3 ] = static_cast<float>( hizH0 );
	ubo.hizParams[ 0 ] = static_cast<float>( hizMips );
	ubo.hizParams[ 1 ] = hizActive ? 1.0f : 0.0f;
	ubo.hizParams[ 2 ] = static_cast<float>( VK_GPU_DRIVEN_MODE_SINGLE );
	ubo.hizParams[ 3 ] = idMath::ClampFloat( 0.0f, 0.02f, r_occlusionDepthBias.GetFloat() );
	ubo.cullCounts[ 0 ] = candidateCount;
	ubo.cullCounts[ 1 ] = batchCount;
	ubo.cullCounts[ 2 ] = ( clipZeroToOne ? VK_GPU_DRIVEN_VIEW_FLAG_CLIP_ZERO_TO_ONE : 0u )
			| ( useIndirectCount ? VK_GPU_DRIVEN_VIEW_FLAG_INDIRECT_COUNT : 0u )
			| ( isClusteredStats ? VK_GPU_DRIVEN_VIEW_FLAG_STATS_CLUSTERED : 0u );

	const bool wasOpen = VK_Exec_MainRenderingScopeOpen();
	VkCommandBuffer cmd = wasOpen ? VK_Exec_SuspendRendering() : VK_Exec_ActiveCmd();
	if ( cmd == VK_NULL_HANDLE ) {
		return false;
	}
	VK_GpuDriven_RecordCullDispatch( cmd, slot, passIdx, ubo,
			candBase, candidateCount, batchBase, batchCount,
			cmdBase, candidateCount, batchBase, hizView,
			true, false, !useIndirectCount );
	if ( wasOpen ) {
		(void)VK_Exec_BeginMainRendering( false );
	}

	vkGpuDriven.passesUsed[ slot ] += 1u;
	vkGpuDriven.candidatesUsed[ slot ] += alignedCandStep;
	vkGpuDriven.batchesUsed[ slot ] += alignedBatchStep;
	vkGpuDriven.indirectCmdsUsed[ slot ] += alignedCmdStep;

	if ( isClusteredStats ) {
		R_Occlusion_ReportGpuPass( "Vulkan", useIndirectCount, r_occlusionTwoPhase.GetBool(),
				0u, 0u, 0u, batchCount, candidateCount, 0u, 0u );
	}
	return true;
}

bool VK_GpuDriven_UploadAndCullShadowPass(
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
		uint32_t &outBaseDrawDataIndex ) {
	outBaseDrawDataIndex = 0u;
	if ( !VK_GpuDriven_Active() || !VK_GpuDriven_EnsureInit() || !VK_GpuDriven_EnsureShadowPipeline( withStencilAttachment )
			|| slot < 0 || slot >= VK_FRAMES_IN_FLIGHT
			|| drawData == NULL || candidates == NULL || candidateCount == 0u
			|| batches == NULL || batchCount == 0u || outBatches == NULL ) {
		return false;
	}
	if ( vkGpuDriven.shadowDrawsUsed[ slot ] + candidateCount > VK_GPU_DRIVEN_MAX_CANDIDATES ) {
		return false;
	}
	const uint32_t baseDraw = vkGpuDriven.shadowDrawsUsed[ slot ];
	vkGpuDrivenShadowDrawData_t *dstDraws =
			static_cast<vkGpuDrivenShadowDrawData_t *>( vkGpuDriven.shadowDrawDataBuffers[ slot ].mapped ) + baseDraw;
	memcpy( dstDraws, drawData, static_cast<size_t>( candidateCount ) * sizeof( vkGpuDrivenShadowDrawData_t ) );
	(void)vmaFlushAllocation( vkCtx.allocator, vkGpuDriven.shadowDrawDataBuffers[ slot ].allocation,
			static_cast<VkDeviceSize>( baseDraw ) * sizeof( vkGpuDrivenShadowDrawData_t ),
			static_cast<VkDeviceSize>( candidateCount ) * sizeof( vkGpuDrivenShadowDrawData_t ) );

	// Patch candidate drawDataIndex with baseDraw offset.
	static idList<vkGpuDrivenCandidate_t> patched;
	patched.SetNum( static_cast<int>( candidateCount ), false );
	for ( uint32_t i = 0u; i < candidateCount; ++i ) {
		patched[ i ] = candidates[ i ];
		uint32_t relIdx = 0u;
		memcpy( &relIdx, &patched[ i ].boundsMin[ 3 ], sizeof( uint32_t ) );
		const uint32_t absIdx = baseDraw + relIdx;
		memcpy( &patched[ i ].boundsMin[ 3 ], &absIdx, sizeof( uint32_t ) );
	}

	if ( !VK_GpuDriven_CullSinglePhase( slot, NULL, lightViewProj, clipZeroToOne,
			false, false, patched.Ptr(), candidateCount, batches, batchCount, outBatches ) ) {
		return false;
	}

	vkGpuDriven.shadowDrawsUsed[ slot ] += candidateCount;
	outBaseDrawDataIndex = baseDraw;
	R_Occlusion_ReportGpuPass( "Vulkan", VK_GpuDriven_UseIndirectCount(), r_occlusionTwoPhase.GetBool(),
			0u, 0u, 0u, 0u, 0u, batchCount, candidateCount );
	return true;
}

void VK_GpuDriven_BindShadowIndirectPipeline( VkCommandBuffer cmd, int slot, bool withStencilAttachment ) {
	const int idx = withStencilAttachment ? 1 : 0;
	if ( cmd == VK_NULL_HANDLE || !vkGpuDriven.initialized || vkGpuDriven.shadowPipeline[ idx ] == VK_NULL_HANDLE
			|| slot < 0 || slot >= VK_FRAMES_IN_FLIGHT ) {
		return;
	}
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vkGpuDriven.shadowPipeline[ idx ] );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vkGpuDriven.shadowPipelineLayout,
			0u, 1u, &vkGpuDriven.shadowDrawSets[ slot ], 0u, NULL );
}

void VK_GpuDriven_IssueIndirectBatch( VkCommandBuffer cmd, const vkGpuDrivenIndirectBatchOut_t &batch ) {
	if ( cmd == VK_NULL_HANDLE || batch.indirectBuffer == VK_NULL_HANDLE || batch.maxDrawCount == 0u ) {
		return;
	}
	if ( batch.useIndirectCount && batch.countBuffer != VK_NULL_HANDLE ) {
		vkCmdDrawIndexedIndirectCount( cmd,
				batch.indirectBuffer, batch.indirectOffset,
				batch.countBuffer, batch.countOffset,
				batch.maxDrawCount, sizeof( vkGpuDrivenIndirectCmd_t ) );
	} else {
		vkCmdDrawIndexedIndirect( cmd,
				batch.indirectBuffer, batch.indirectOffset,
				batch.maxDrawCount, sizeof( vkGpuDrivenIndirectCmd_t ) );
	}
}

VkShaderModule VK_GpuDriven_GetClusteredIndirectVert( void ) {
	return VK_GpuDriven_EnsureInit() ? vkGpuDriven.clusteredIndirectVertModule : VK_NULL_HANDLE;
}

VkShaderModule VK_GpuDriven_GetClusteredClassicIndirectFrag( bool hdrMrt ) {
	if ( !VK_GpuDriven_EnsureInit() ) {
		return VK_NULL_HANDLE;
	}
	return hdrMrt ? vkGpuDriven.clusteredClassicHdrIndirectFragModule : vkGpuDriven.clusteredClassicIndirectFragModule;
}

VkShaderModule VK_GpuDriven_GetClusteredPBRIndirectFrag( bool hdrMrt ) {
	if ( !VK_GpuDriven_EnsureInit() ) {
		return VK_NULL_HANDLE;
	}
	return hdrMrt ? vkGpuDriven.clusteredPbrHdrIndirectFragModule : vkGpuDriven.clusteredPbrIndirectFragModule;
}

#endif /* OPENQ4_RENDERER_VK_MODULE */
