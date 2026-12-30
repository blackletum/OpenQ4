// Copyright (C) 2026 DarkMatter Productions
//
// The surface buffer (REN-23) and the occlusion drawn from it, Vulkan backend.
//
// VK_GuiExecutor_Draw3DView hands the view here around its depth fill. Where
// the fill draws each surface itself, into a single-sample target, it writes
// the buffer as a second color; otherwise the opaque surfaces draw again,
// over the scene's own depth or, for a multisampled scene, over a depth of
// their own. A compute pass builds the depth pyramid, and GTAO with its bent
// normals comes out as the occlusion field VK_PostProcess_PrepareSSAOField
// would have drawn, so everything after it stays as it is. Once the opaque
// scene is lit, its reflections are traced through the same buffer and laid over
// it. A view this owner declines is drawn exactly as without it.

#ifdef OPENQ4_RENDERER_VK_MODULE

#include "../../idlib/precompiled.h"
#pragma hdrstop

#include "../tr_local.h"

#include "volk.h"
#include "vk_mem_alloc.h"
#include "VulkanDevice.h"
#include "VulkanGpuFrameTiming.h"
#include "vk_Image.h"
#include "vk_ExecutorHooks.h"
#include "vk_RayTracing.h"
#include "vk_GpuDriven.h"
#include "vk_SurfaceBuffer.h"
#include "shaders/surface_buffer_spv.h"

#include <chrono>
#include <cstring>

using namespace openq4::surface_buffer;

// vk_Interactions.cpp: an opaque or perforated surface native PBR lights.
bool VK_PBR_LitOpaqueSurface( const drawSurf_t *surf );

enum vkSurfaceModule_t {
	VK_SURFACE_MODULE_VERTEX,
	VK_SURFACE_MODULE_FILL,
	VK_SURFACE_MODULE_MERGED,
	VK_SURFACE_MODULE_DEPTH,
	VK_SURFACE_MODULE_OCCLUSION,
	VK_SURFACE_MODULE_TEMPORAL,
	VK_SURFACE_MODULE_FILTER,
	VK_SURFACE_MODULE_FIELD,
	VK_SURFACE_MODULE_DEBUG,
	VK_SURFACE_MODULE_TRACE,
	VK_SURFACE_MODULE_REFLECTION_TEMPORAL,
	VK_SURFACE_MODULE_REFLECTION_FILTER,
	VK_SURFACE_MODULE_REFLECTION_COMPOSITE,
	VK_SURFACE_MODULE_COUNT
};

static const struct {
	const unsigned char *	code;
	const unsigned int *	size;
	const char *			name;
} vkSurfaceShaders[ VK_SURFACE_MODULE_COUNT ] = {
	{ vk_surface_buffer_vert_spv, &vk_surface_buffer_vert_spv_size, "surface buffer vertex" },
	{ vk_surface_buffer_frag_spv, &vk_surface_buffer_frag_spv_size, "surface buffer" },
	{ vk_surface_buffer_merged_frag_spv, &vk_surface_buffer_merged_frag_spv_size, "surface buffer in the depth prepass" },
	{ vk_surface_depth_comp_spv, &vk_surface_depth_comp_spv_size, "surface depth levels" },
	{ vk_surface_ao_occlusion_frag_spv, &vk_surface_ao_occlusion_frag_spv_size, "surface occlusion" },
	{ vk_surface_ao_temporal_frag_spv, &vk_surface_ao_temporal_frag_spv_size, "surface occlusion history" },
	{ vk_surface_ao_filter_frag_spv, &vk_surface_ao_filter_frag_spv_size, "surface occlusion filter" },
	{ vk_surface_ao_field_frag_spv, &vk_surface_ao_field_frag_spv_size, "surface occlusion field" },
	{ vk_surface_ao_debug_frag_spv, &vk_surface_ao_debug_frag_spv_size, "surface buffer debug" },
	{ vk_surface_ssr_trace_frag_spv, &vk_surface_ssr_trace_frag_spv_size, "surface reflection rays" },
	{ vk_surface_ssr_temporal_frag_spv, &vk_surface_ssr_temporal_frag_spv_size, "surface reflection history" },
	{ vk_surface_ssr_filter_frag_spv, &vk_surface_ssr_filter_frag_spv_size, "surface reflection filter" },
	{ vk_surface_ssr_composite_frag_spv, &vk_surface_ssr_composite_frag_spv_size, "surface reflection composite" }
};

// VK_Exec_ExtraPipeline kinds: this file's modules, one each.
static const int VK_SURFACE_PIPELINE_KIND = VK_EXTRA_KIND_SURFACE_BASE;

// Uniform slices one view's surfaces may take of the frame's ring; the
// surfaces past them are depth alone.
static const int VK_SURFACE_MAX_DRAWS = 4096;
// Main views of one frame: splitscreen seats, headset eyes.
static const uint32_t VK_SURFACE_MAX_VIEWS = 8;
static const int VK_SURFACE_IMAGE_SETS = 6;

typedef struct vkSurfacePush_s {
	float	mvp[ 16 ];
	float	modelView[ 3 ][ 4 ];
} vkSurfacePush_t;

typedef struct vkSurfaceDepthPush_s {
	int		view[ 4 ];
	float	depthInfo[ 4 ];
} vkSurfaceDepthPush_t;

typedef struct vkSurfaceState_s {
	VkShaderModule			modules[ VK_SURFACE_MODULE_COUNT ];
	bool					moduleFailed[ VK_SURFACE_MODULE_COUNT ];
	surfaceBufferImages_t	images;

	// The view-depth pyramid. One image serves every view and frame: all of
	// them build and read it on the graphics queue, in order.
	VkImage					depthImage;
	VmaAllocation			depthAllocation;
	VkImageView				depthView;
	VkImageView				depthLevelViews[ SURFACE_DEPTH_MIPS + 1 ];
	int						depthWidth;
	int						depthHeight;
	VkSampler				depthSampler;
	VkDescriptorSetLayout	depthSetLayout;
	VkPipelineLayout		depthPipelineLayout;
	VkPipeline				depthPipeline;
	bool					depthFailed;
	VkDescriptorPool		pools[ VK_FRAMES_IN_FLIGHT ];	// reset with the slot's fence

	// The view whose depth fill writes the buffer.
	const viewDef_t *		prepassView;
	int						prepassFrame;
	bool					prepassOpen;
	VkPipeline				prepassPipeline;
	int						hiddenBlock;		// uniforms of a draw that is depth alone
	int						draws;

	// The view the buffer was last drawn for.
	const viewDef_t *		view;
	int						frame;
	bool					linearDepth;
	vkSurfaceBufferView_t	current;
	occlusionBlock_t		block;
	reflectionBlock_t		reflection;
	const viewDef_t *		reflectionView;		// whose reflections were drawn, in reflectionFrame
	int						reflectionFrame;
	surfaceBufferStatus_t	status;
} vkSurfaceState_t;

static vkSurfaceState_t vkSurface;

/*
===============================================================================

Resources

===============================================================================
*/

static VkShaderModule VK_SurfaceBuffer_Module( int index ) {
	if ( vkSurface.modules[ index ] == VK_NULL_HANDLE && !vkSurface.moduleFailed[ index ] ) {
		VkShaderModuleCreateInfo smci;
		memset( &smci, 0, sizeof( smci ) );
		smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		smci.codeSize = *vkSurfaceShaders[ index ].size;
		smci.pCode = reinterpret_cast<const uint32_t *>( vkSurfaceShaders[ index ].code );
		if ( vkCreateShaderModule( vkCtx.device, &smci, NULL, &vkSurface.modules[ index ] ) != VK_SUCCESS ) {
			vkSurface.modules[ index ] = VK_NULL_HANDLE;
			vkSurface.moduleFailed[ index ] = true;
			common->Warning( "Vulkan: %s shader module creation failed", vkSurfaceShaders[ index ].name );
		}
	}
	return vkSurface.modules[ index ];
}

// The pyramid may still be read by a frame in flight.
static void VK_SurfaceBuffer_FreeDepthPyramid( void ) {
	for ( int level = 0; level <= SURFACE_DEPTH_MIPS; level++ ) {
		if ( vkSurface.depthLevelViews[ level ] != VK_NULL_HANDLE ) {
			VK_Device_DeferDestroy( VK_NULL_HANDLE, vkSurface.depthLevelViews[ level ], VK_NULL_HANDLE, NULL );
		}
	}
	if ( vkSurface.depthImage != VK_NULL_HANDLE ) {
		VK_Device_DeferDestroy( vkSurface.depthImage, vkSurface.depthView, VK_NULL_HANDLE, vkSurface.depthAllocation );
	}
	memset( vkSurface.depthLevelViews, 0, sizeof( vkSurface.depthLevelViews ) );
	vkSurface.depthImage = VK_NULL_HANDLE;
	vkSurface.depthView = VK_NULL_HANDLE;
	vkSurface.depthAllocation = NULL;
	vkSurface.depthWidth = vkSurface.depthHeight = 0;
	vkSurface.linearDepth = false;
}

// Every image, so the buffer costs nothing while no effect uses it.
void VK_SurfaceBuffer_FreeImages( void ) {
	if ( vkSurface.images.allocated || vkSurface.depthImage != VK_NULL_HANDLE ) {
		R_SurfaceBuffer_FreeImages( vkSurface.images );
		VK_SurfaceBuffer_FreeDepthPyramid();
		VK_PostProcess_ReleaseSurfaceField();
		R_SurfaceBuffer_ResetHistory();
	}
	vkSurface.view = NULL;
}

void VK_SurfaceBuffer_Shutdown( void ) {
	R_SurfaceBuffer_ForgetImages( vkSurface.images );
	R_SurfaceBuffer_ForgetRoomCubes();
	VK_SurfaceBuffer_FreeDepthPyramid();
	R_SurfaceBuffer_ResetHistory();
	if ( vkCtx.device != VK_NULL_HANDLE ) {
		for ( int i = 0; i < VK_SURFACE_MODULE_COUNT; i++ ) {
			if ( vkSurface.modules[ i ] != VK_NULL_HANDLE ) {
				vkDestroyShaderModule( vkCtx.device, vkSurface.modules[ i ], NULL );
			}
		}
		for ( int slot = 0; slot < VK_FRAMES_IN_FLIGHT; slot++ ) {
			if ( vkSurface.pools[ slot ] != VK_NULL_HANDLE ) {
				vkDestroyDescriptorPool( vkCtx.device, vkSurface.pools[ slot ], NULL );
			}
		}
		if ( vkSurface.depthPipeline != VK_NULL_HANDLE ) {
			vkDestroyPipeline( vkCtx.device, vkSurface.depthPipeline, NULL );
		}
		if ( vkSurface.depthPipelineLayout != VK_NULL_HANDLE ) {
			vkDestroyPipelineLayout( vkCtx.device, vkSurface.depthPipelineLayout, NULL );
		}
		if ( vkSurface.depthSetLayout != VK_NULL_HANDLE ) {
			vkDestroyDescriptorSetLayout( vkCtx.device, vkSurface.depthSetLayout, NULL );
		}
		if ( vkSurface.depthSampler != VK_NULL_HANDLE ) {
			vkDestroySampler( vkCtx.device, vkSurface.depthSampler, NULL );
		}
	}
	memset( &vkSurface, 0, sizeof( vkSurface ) );
}

void VK_SurfaceBuffer_BeginFrame( int slot ) {
	if ( slot >= 0 && slot < VK_FRAMES_IN_FLIGHT && vkSurface.pools[ slot ] != VK_NULL_HANDLE ) {
		(void)vkResetDescriptorPool( vkCtx.device, vkSurface.pools[ slot ], 0 );
	}
}

static bool VK_SurfaceBuffer_EnsureDepthPipeline( void ) {
	if ( vkSurface.depthPipeline != VK_NULL_HANDLE ) {
		return true;
	}
	if ( vkSurface.depthFailed ) {
		return false;
	}
	vkSurface.depthFailed = true;
	const VkShaderModule module = VK_SurfaceBuffer_Module( VK_SURFACE_MODULE_DEPTH );
	if ( module == VK_NULL_HANDLE ) {
		return false;
	}
	VkSamplerCreateInfo sci;
	memset( &sci, 0, sizeof( sci ) );
	sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	sci.magFilter = VK_FILTER_NEAREST;
	sci.minFilter = VK_FILTER_NEAREST;
	sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	sci.maxLod = static_cast<float>( SURFACE_DEPTH_MIPS );
	VkDescriptorSetLayoutBinding bindings[ SURFACE_DEPTH_MIPS + 2 ];
	memset( bindings, 0, sizeof( bindings ) );
	for ( uint32_t i = 0; i < SURFACE_DEPTH_MIPS + 2; i++ ) {
		bindings[ i ].binding = i;
		bindings[ i ].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		bindings[ i ].descriptorCount = 1;
		bindings[ i ].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	}
	VkDescriptorSetLayoutCreateInfo dslci;
	memset( &dslci, 0, sizeof( dslci ) );
	dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	dslci.bindingCount = SURFACE_DEPTH_MIPS + 2;
	dslci.pBindings = bindings;
	if ( vkCreateSampler( vkCtx.device, &sci, NULL, &vkSurface.depthSampler ) != VK_SUCCESS
			|| vkCreateDescriptorSetLayout( vkCtx.device, &dslci, NULL, &vkSurface.depthSetLayout ) != VK_SUCCESS ) {
		return false;
	}
	VkPushConstantRange range;
	range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	range.offset = 0;
	range.size = sizeof( vkSurfaceDepthPush_t );
	VkPipelineLayoutCreateInfo plci;
	memset( &plci, 0, sizeof( plci ) );
	plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	plci.setLayoutCount = 1;
	plci.pSetLayouts = &vkSurface.depthSetLayout;
	plci.pushConstantRangeCount = 1;
	plci.pPushConstantRanges = &range;
	if ( vkCreatePipelineLayout( vkCtx.device, &plci, NULL, &vkSurface.depthPipelineLayout ) != VK_SUCCESS ) {
		return false;
	}
	VkComputePipelineCreateInfo cpci;
	memset( &cpci, 0, sizeof( cpci ) );
	cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	cpci.flags = VK_PipelineExec_CreateFlags();
	cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	cpci.stage.module = module;
	cpci.stage.pName = "main";
	cpci.layout = vkSurface.depthPipelineLayout;
	const auto start = std::chrono::steady_clock::now();
	if ( vkCreateComputePipelines( vkCtx.device, vkCtx.pipelineCache, 1, &cpci, NULL, &vkSurface.depthPipeline ) != VK_SUCCESS ) {
		vkSurface.depthPipeline = VK_NULL_HANDLE;
		return false;
	}
	const uint64 elapsed = static_cast<uint64>( std::chrono::duration_cast<std::chrono::microseconds>(
		std::chrono::steady_clock::now() - start ).count() );
	VK_Device_RecordPipelineCreation( elapsed );
	VK_PipelineExec_Capture( vkSurface.depthPipeline, "surface_depth.comp", true, elapsed, cpci.flags );
	vkSurface.depthFailed = false;
	return true;
}

static bool VK_SurfaceBuffer_CreateDepthView( int level, uint32_t levels, VkImageView &view ) {
	VkImageViewCreateInfo ivci;
	memset( &ivci, 0, sizeof( ivci ) );
	ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	ivci.image = vkSurface.depthImage;
	ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ivci.format = VK_FORMAT_R32_SFLOAT;
	ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	ivci.subresourceRange.baseMipLevel = static_cast<uint32_t>( level );
	ivci.subresourceRange.levelCount = levels;
	ivci.subresourceRange.layerCount = 1;
	if ( vkCreateImageView( vkCtx.device, &ivci, NULL, &view ) != VK_SUCCESS ) {
		view = VK_NULL_HANDLE;
		return false;
	}
	return true;
}

static bool VK_SurfaceBuffer_EnsureDepthPyramid( int targetWidth, int targetHeight ) {
	const int width = PyramidExtent( targetWidth );
	const int height = PyramidExtent( targetHeight );
	if ( vkSurface.depthImage != VK_NULL_HANDLE && vkSurface.depthWidth == width && vkSurface.depthHeight == height ) {
		return true;
	}
	VK_SurfaceBuffer_FreeDepthPyramid();
	VkImageCreateInfo ici;
	memset( &ici, 0, sizeof( ici ) );
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R32_SFLOAT;
	ici.extent.width = static_cast<uint32_t>( width );
	ici.extent.height = static_cast<uint32_t>( height );
	ici.extent.depth = 1;
	ici.mipLevels = SURFACE_DEPTH_MIPS + 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo aci;
	memset( &aci, 0, sizeof( aci ) );
	aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
	if ( vmaCreateImage( vkCtx.allocator, &ici, &aci, &vkSurface.depthImage, &vkSurface.depthAllocation, NULL ) != VK_SUCCESS ) {
		vkSurface.depthImage = VK_NULL_HANDLE;
		vkSurface.depthAllocation = NULL;
		return false;
	}
	bool created = VK_SurfaceBuffer_CreateDepthView( 0, SURFACE_DEPTH_MIPS + 1, vkSurface.depthView );
	for ( int level = 0; level <= SURFACE_DEPTH_MIPS && created; level++ ) {
		created = VK_SurfaceBuffer_CreateDepthView( level, 1, vkSurface.depthLevelViews[ level ] );
	}
	if ( !created ) {
		VK_SurfaceBuffer_FreeDepthPyramid();
		return false;
	}
	vkSurface.depthWidth = width;
	vkSurface.depthHeight = height;
	return true;
}

static VkDescriptorSet VK_SurfaceBuffer_AllocSet( VkDescriptorSetLayout layout ) {
	const int slot = VK_Exec_ActiveFrameSlot();
	if ( slot < 0 || slot >= VK_FRAMES_IN_FLIGHT || layout == VK_NULL_HANDLE ) {
		return VK_NULL_HANDLE;
	}
	if ( vkSurface.pools[ slot ] == VK_NULL_HANDLE ) {
		VkDescriptorPoolSize sizes[ 2 ];
		sizes[ 0 ].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		sizes[ 0 ].descriptorCount = VK_SURFACE_MAX_VIEWS * 2;
		sizes[ 1 ].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		sizes[ 1 ].descriptorCount = VK_SURFACE_MAX_VIEWS * ( SURFACE_DEPTH_MIPS + 1 );
		VkDescriptorPoolCreateInfo dpci;
		memset( &dpci, 0, sizeof( dpci ) );
		dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		dpci.maxSets = VK_SURFACE_MAX_VIEWS * 2;
		dpci.poolSizeCount = 2;
		dpci.pPoolSizes = sizes;
		if ( vkCreateDescriptorPool( vkCtx.device, &dpci, NULL, &vkSurface.pools[ slot ] ) != VK_SUCCESS ) {
			vkSurface.pools[ slot ] = VK_NULL_HANDLE;
			return VK_NULL_HANDLE;
		}
	}
	VkDescriptorSetAllocateInfo dsai;
	memset( &dsai, 0, sizeof( dsai ) );
	dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	dsai.descriptorPool = vkSurface.pools[ slot ];
	dsai.descriptorSetCount = 1;
	dsai.pSetLayouts = &layout;
	VkDescriptorSet set = VK_NULL_HANDLE;
	return vkAllocateDescriptorSets( vkCtx.device, &dsai, &set ) == VK_SUCCESS ? set : VK_NULL_HANDLE;
}

static VkDescriptorSet VK_SurfaceBuffer_Descriptor( idImage *image ) {
	image = VK_Exec_ResidentImage( image, NULL );
	VkDescriptorSet set = image != NULL ? VK_Exec_ImageDescriptor( image->GetDeviceHandle(), true ) : VK_NULL_HANDLE;
	return set != VK_NULL_HANDLE ? set : VK_Exec_ImageDescriptor( globalImages->whiteImage->GetDeviceHandle(), true );
}

/*
===============================================================================

The surfaces

===============================================================================
*/

static VkPipeline VK_SurfaceBuffer_FillPipeline( int module ) {
	return VK_Exec_ExtraPipeline( VK_SURFACE_PIPELINE_KIND + module, VK_SurfaceBuffer_Module( VK_SURFACE_MODULE_VERTEX ),
		VK_SurfaceBuffer_Module( module ), GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO, VK_EXTRA_VERTEX_DRAWVERT, 0 );
}

// Uniforms of a draw the buffer does not hold.
static int VK_SurfaceBuffer_AllocHiddenBlock( void ) {
	surfaceBlock_t block;
	memset( &block, 0, sizeof( block ) );
	return VK_Exec_InteractionUniformAlloc( &block, sizeof( block ) );
}

static void VK_SurfaceBuffer_BindDraw( VkCommandBuffer cmd, VkPipeline pipeline, const drawSurf_t *surf,
		const surfaceBufferDraw_t &draw, const float mvp[ 16 ] ) {
	const VkPipelineLayout layout = VK_Exec_InteractionPipelineLayout();
	idImage *const images[ VK_SURFACE_IMAGE_SETS ] = {
		draw.bump, draw.specular, draw.alpha, draw.blendBump, draw.blendSpecular, draw.metallic
	};
	VkDescriptorSet sets[ VK_SURFACE_IMAGE_SETS ];
	for ( int i = 0; i < VK_SURFACE_IMAGE_SETS; i++ ) {
		sets[ i ] = VK_SurfaceBuffer_Descriptor( images[ i ] );
	}
	int offset = vkSurface.draws < VK_SURFACE_MAX_DRAWS ? VK_Exec_InteractionUniformAlloc( &draw.block, sizeof( draw.block ) ) : -1;
	if ( offset < 0 ) {
		offset = vkSurface.hiddenBlock;
	}
	vkSurface.draws++;
	vkSurfacePush_t push;
	memcpy( push.mvp, mvp, sizeof( push.mvp ) );
	const float *modelView = surf->space->modelViewMatrix;
	for ( int row = 0; row < 3; row++ ) {
		for ( int column = 0; column < 4; column++ ) {
			push.modelView[ row ][ column ] = modelView[ column * 4 + row ];
		}
	}
	const VkDescriptorSet uniformSet = VK_Exec_InteractionUniformSet();
	const uint32_t dynamicOffset = static_cast<uint32_t>( offset );
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, VK_SURFACE_IMAGE_SETS, sets, 0, NULL );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, VK_SURFACE_IMAGE_SETS, 1, &uniformSet, 1, &dynamicOffset );
	vkCmdPushConstants( cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof( push ), &push );
}

// The material of a surface; true when native PBR lights it.
static bool VK_SurfaceBuffer_Material( const drawSurf_t *surf, surfaceBufferDraw_t &draw, idImage *&albedo ) {
	const bool native = VK_PBR_LitOpaqueSurface( surf );
	R_SurfaceBuffer_Material( surf, native, draw );
	albedo = VK_PBR_DepthCoverage( surf ) ? surf->material->GetPBRInfo().albedo.image : NULL;
	return native;
}

static void VK_SurfaceBuffer_Count( const drawSurf_t *surf, const surfaceBufferDraw_t &draw, bool native ) {
	const int kind = static_cast<int>( draw.block.layerInfo[ 2 ] );
	surfaceBufferStatus_t &status = vkSurface.status;
	status.surfaces += kind != SURFACE_KIND_NONE ? 1 : 0;
	status.nativePBR += native ? 1 : 0;
	status.authoredPBR += native && surf->material->HasAuthoredPBR() ? 1 : 0;
	status.moving += kind == SURFACE_KIND_MOVING ? 1 : 0;
}

/*
====================
VK_SurfaceBuffer_FillSurfaces

The pass of its own: over the scene's finished depth the surfaces the buffer
holds, each writing where it is the visible one; over a depth of its own
everything that can stand in front.
====================
*/
static bool VK_SurfaceBuffer_FillSurfaces( const viewDef_t *viewDef, drawSurf_t **drawSurfs, int numDrawSurfs, bool ownDepth ) {
	const VkCommandBuffer cmd = VK_Exec_ActiveCmd();
	const int slot = VK_Exec_ActiveFrameSlot();
	const int fbHeight = VK_Exec_ActiveFramebufferHeight();
	const VkPipeline pipeline = VK_SurfaceBuffer_FillPipeline( VK_SURFACE_MODULE_FILL );
	vkSurface.hiddenBlock = VK_SurfaceBuffer_AllocHiddenBlock();
	vkSurface.draws = 0;
	if ( pipeline == VK_NULL_HANDLE || vkSurface.hiddenBlock < 0 || !VK_Exec_SetViewViewport( cmd, viewDef, 1.0f ) ) {
		return false;
	}
	VK_Exec_InvalidateStateCache();
	VK_Exec_CmdSetDepthTestEnable( cmd, VK_TRUE );
	VK_Exec_CmdSetDepthWriteEnable( cmd, ownDepth ? VK_TRUE : VK_FALSE );
	VK_Exec_CmdSetDepthCompareOp( cmd, ownDepth ? VK_COMPARE_OP_LESS_OR_EQUAL : VK_COMPARE_OP_EQUAL );
	VK_Exec_CmdSetStencilTestEnable( cmd, VK_FALSE );
	VK_Exec_CmdSetFrontFace( cmd, VK_Exec_CanonicalFrontFace() );
	VK_Exec_CmdSetCullMode( cmd, VK_CULL_MODE_FRONT_BIT );

	const viewEntity_t *currentSpace = NULL;
	bool weaponRange = false;
	float mvp[ 16 ];
	for ( int i = 0; i < numDrawSurfs; i++ ) {
		const drawSurf_t *surf = drawSurfs[ i ];
		if ( !( ownDepth ? R_SurfaceBuffer_InPrepass( surf ) : R_SurfaceBuffer_Draws( surf ) )
				|| surf->geo->indexes == NULL || surf->geo->ambientCache == NULL ) {
			continue;
		}
		surfaceBufferDraw_t draw;
		idImage *albedo;
		const bool native = VK_SurfaceBuffer_Material( surf, draw, albedo );
		int stage = R_SurfaceBuffer_AlphaStage( surf, 0, albedo, true, draw );
		if ( stage == SURFACE_ALPHA_EMPTY || !VK_Exec_BindTriGeometry( cmd, slot, surf->geo ) ) {
			continue;
		}
		if ( !ownDepth ) {
			// The scene's depth already holds covered texels alone.
			draw.block.alphaInfo[ 0 ] = 0.0f;
		}
		VK_SurfaceBuffer_Count( surf, draw, native );
		vkSurfaceWinding_t winding( cmd, surf );
		VK_Exec_SetSurfScissor( cmd, viewDef, surf, fbHeight );
		if ( surf->space != currentSpace ) {
			currentSpace = surf->space;
			VK_BuildSurfMVP( viewDef, surf, mvp );
			if ( VK_UsesWeaponDepthRange( surf->space ) != weaponRange ) {
				weaponRange = !weaponRange;
				VK_Exec_SetViewViewport( cmd, viewDef, weaponRange ? 0.5f : 1.0f );
			}
		}
		do {
			float units;
			const bool offset = R_SurfaceBuffer_PolygonOffset( surf, stage, units );
			VK_Exec_CmdSetDepthBiasEnable( cmd, offset ? VK_TRUE : VK_FALSE );
			if ( offset ) {
				VK_Exec_CmdSetDepthBias( cmd, r_offsetUnits.GetFloat() * units, r_offsetFactor.GetFloat() );
			}
			VK_SurfaceBuffer_BindDraw( cmd, pipeline, surf, draw, mvp );
			VK_Device_CountDrawIndexed( surf->geo->numIndexes, surf->geo->numVerts );
			VK_Exec_PassTraceNoteDraw();
			vkCmdDrawIndexed( cmd, VK_Device_DrawIndexCount( surf->geo->numIndexes ), 1, 0, 0, 0 );
			// A depth of its own takes one draw per tested stage, as the prepass did.
			stage = ownDepth && stage >= 0 ? R_SurfaceBuffer_AlphaStage( surf, stage + 1, albedo, true, draw ) : SURFACE_ALPHA_SOLID;
		} while ( stage >= 0 );
	}
	VK_Exec_CmdSetDepthBiasEnable( cmd, VK_FALSE );
	VK_Exec_InvalidateStateCache();
	return true;
}

/*
===============================================================================

The view

===============================================================================
*/

// The consumers this backend serves in the view, or 0 with the reason.
static int VK_SurfaceBuffer_ViewConsumers( const viewDef_t *viewDef, int &decline ) {
	decline = R_SurfaceBuffer_Decline( viewDef );
	if ( decline != SURFACE_DECLINE_NONE ) {
		return 0;
	}
	int consumers = R_SurfaceBuffer_Consumers( viewDef );
	const int rtMode = VK_RayTracing_ActiveMode();
	if ( rtMode == 2 || ( rtMode == 1 && VK_RT_FrameSnapshot().ao ) ) {
		consumers &= ~SURFACE_CONSUMER_OCCLUSION;
	}
	if ( rtMode == 2 || ( rtMode == 1 && VK_RT_FrameSnapshot().reflections ) ) {
		consumers &= ~SURFACE_CONSUMER_REFLECTION;
	}
	if ( consumers == 0 ) {
		decline = SURFACE_DECLINE_RAY_TRACED;
	} else if ( !VK_GuiExecutor_FrameIsOpen() || !VK_Exec_MainRenderingScopeOpen() || !VK_Exec_ActiveTargetHasDepth()
			|| VK_Exec_ActiveCubeFace() != 0 || VK_Exec_ActiveFramebufferWidth() <= 0 || VK_Exec_ActiveFramebufferHeight() <= 0 ) {
		decline = SURFACE_DECLINE_TARGET_FORMAT;
	}
	return decline == SURFACE_DECLINE_NONE ? consumers : 0;
}

static void VK_SurfaceBuffer_BeginStatus( const viewDef_t *viewDef, int consumers ) {
	surfaceBufferStatus_t &status = vkSurface.status;
	memset( &status, 0, sizeof( status ) );
	status.backend = "Vulkan";
	status.consumers = consumers;
	surfaceBufferView_t &base = vkSurface.current.base;
	memset( &vkSurface.current, 0, sizeof( vkSurface.current ) );
	base.originX = viewDef->viewport.x1;
	base.originY = viewDef->viewport.y1;
	status.viewWidth = base.viewWidth = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	status.viewHeight = base.viewHeight = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	status.targetWidth = base.targetWidth = VK_Exec_ActiveFramebufferWidth();
	status.targetHeight = base.targetHeight = VK_Exec_ActiveFramebufferHeight();
	vkSurface.view = NULL;
	vkSurface.linearDepth = false;
}

static bool VK_SurfaceBuffer_ReadyToFill( void ) {
	return VK_SurfaceBuffer_Module( VK_SURFACE_MODULE_VERTEX ) != VK_NULL_HANDLE
		&& VK_SurfaceBuffer_Module( VK_SURFACE_MODULE_FILL ) != VK_NULL_HANDLE
		&& VK_SurfaceBuffer_EnsureDepthPipeline();
}

bool VK_SurfaceBuffer_BeginPrepass( const viewDef_t *viewDef, drawSurf_t **drawSurfs, int numDrawSurfs ) {
	vkSurface.prepassView = NULL;
	int decline;
	const int consumers = VK_SurfaceBuffer_ViewConsumers( viewDef, decline );
	// The fill binds its own pipelines where the GPU picks the draws, the
	// overdraw view counts them, or samples differ.
	if ( consumers == 0 || !r_surfaceBufferMerge.GetBool() || VK_GpuDriven_Active() || r_showOverDraw.GetBool()
			|| VK_Exec_ActiveTargetMultisampled() || !VK_SurfaceBuffer_ReadyToFill() ) {
		return false;
	}
	for ( int i = 0; i < numDrawSurfs; i++ ) {
		// A mirror's surface multiplies the reflection already in the target.
		if ( drawSurfs[ i ] != NULL && drawSurfs[ i ]->material != NULL && drawSurfs[ i ]->material->GetSort() == SS_SUBVIEW ) {
			return false;
		}
	}
	VK_SurfaceBuffer_BeginStatus( viewDef, consumers );
	surfaceBufferView_t &base = vkSurface.current.base;
	if ( !R_SurfaceBuffer_EnsureSurfaceImage( vkSurface.images, base.targetWidth, base.targetHeight )
			|| !VK_Exec_PushSurfaceAttachment( vkSurface.images.surface.image, true ) ) {
		return false;
	}
	vkSurface.prepassOpen = true;
	vkSurface.prepassPipeline = VK_SurfaceBuffer_FillPipeline( VK_SURFACE_MODULE_MERGED );
	vkSurface.hiddenBlock = VK_SurfaceBuffer_AllocHiddenBlock();
	vkSurface.draws = 0;
	const bool lowerOrigin = VK_Exec_ActiveLowerOrigin();
	const int x0 = Max( 0, base.originX );
	const int x1 = Min( base.targetWidth, base.originX + base.viewWidth );
	const int y0 = Max( 0, lowerOrigin ? base.originY : base.targetHeight - base.originY - base.viewHeight );
	const int y1 = Min( base.targetHeight, lowerOrigin ? base.originY + base.viewHeight : base.targetHeight - base.originY );
	if ( vkSurface.prepassPipeline == VK_NULL_HANDLE || vkSurface.hiddenBlock < 0 || x1 <= x0 || y1 <= y0 ) {
		VK_SurfaceBuffer_EndPrepass();
		return false;
	}
	VkClearAttachment clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	clear.colorAttachment = 1;
	VkClearRect rect;
	memset( &rect, 0, sizeof( rect ) );
	rect.rect.offset.x = x0;
	rect.rect.offset.y = y0;
	rect.rect.extent.width = static_cast<uint32_t>( x1 - x0 );
	rect.rect.extent.height = static_cast<uint32_t>( y1 - y0 );
	rect.layerCount = 1;
	vkCmdClearAttachments( VK_Exec_ActiveCmd(), 1, &clear, 1, &rect );
	R_SurfaceBuffer_BeginView( viewDef, backEnd.frameCount );
	vkSurface.prepassView = viewDef;
	vkSurface.prepassFrame = backEnd.frameCount;
	base.topDown = !lowerOrigin;
	return true;
}

void VK_SurfaceBuffer_BindPrepassDraw( VkCommandBuffer cmd, const drawSurf_t *surf, int stage, const float mvp[ 16 ] ) {
	surfaceBufferDraw_t draw;
	idImage *albedo;
	const bool native = VK_SurfaceBuffer_Material( surf, draw, albedo );
	if ( stage >= 0 ) {
		(void)R_SurfaceBuffer_AlphaStage( surf, stage, albedo, true, draw );
		// Past its uniforms a draw keeps its shape, not its coverage: rather a
		// solid leaf than a missing wall.
	}
	VK_SurfaceBuffer_Count( surf, draw, native );
	VK_SurfaceBuffer_BindDraw( cmd, vkSurface.prepassPipeline, surf, draw, mvp );
}

void VK_SurfaceBuffer_EndPrepass( void ) {
	if ( vkSurface.prepassOpen ) {
		vkSurface.prepassOpen = false;
		(void)VK_Exec_PopSurfaceAttachment();
		VK_Exec_InvalidateStateCache();
	}
}

/*
====================
VK_SurfaceBuffer_FillView

The surface image of a view its depth fill did not write.
====================
*/
static bool VK_SurfaceBuffer_FillView( const viewDef_t *viewDef, drawSurf_t **drawSurfs, int numDrawSurfs ) {
	surfaceBufferView_t &base = vkSurface.current.base;
	R_SurfaceBuffer_BeginView( viewDef, backEnd.frameCount );
	static const float nothing[ 4 ] = { 0.0f, 0.0f, 0.0f, 0.0f };
	if ( VK_Exec_ActiveTargetMultisampled() ) {
		vkSurface.status.ownDepth = true;
		idRenderTexture *sceneTarget = VK_Exec_ActiveRenderTexture();
		if ( !R_SurfaceBuffer_EnsureSurface( vkSurface.images, NULL, base.targetWidth, base.targetHeight ) ) {
			return false;
		}
		const bool drawn = VK_Exec_SetRenderTarget( vkSurface.images.surface.target, 0, false, false, true, true, 1.0f, nothing )
			&& VK_SurfaceBuffer_FillSurfaces( viewDef, drawSurfs, numDrawSurfs, true );
		VK_Exec_MarkColorOrigin( false );
		return VK_Exec_SetRenderTarget( sceneTarget, 0 ) && drawn;
	}
	if ( !R_SurfaceBuffer_EnsureSurfaceImage( vkSurface.images, base.targetWidth, base.targetHeight )
			|| !VK_Exec_PushSurfaceAttachment( vkSurface.images.surface.image, false ) ) {
		return false;
	}
	base.topDown = !VK_Exec_ActiveLowerOrigin();
	VkClearAttachment clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	VkClearRect rect;
	memset( &rect, 0, sizeof( rect ) );
	rect.rect.extent.width = static_cast<uint32_t>( base.targetWidth );
	rect.rect.extent.height = static_cast<uint32_t>( base.targetHeight );
	rect.layerCount = 1;
	vkCmdClearAttachments( VK_Exec_ActiveCmd(), 1, &clear, 1, &rect );
	const bool drawn = VK_SurfaceBuffer_FillSurfaces( viewDef, drawSurfs, numDrawSurfs, false );
	return VK_Exec_PopSurfaceAttachment() && drawn;
}

/*
===============================================================================

Occlusion

===============================================================================
*/

static float VK_SurfaceBuffer_FlippedHeight( idImage *image ) {
	const vkImageEntry_t *entry = VK_Image_GetEntry( image->GetDeviceHandle() );
	return entry != NULL && entry->materialSampleFlipY ? static_cast<float>( entry->height ) : 0.0f;
}

static void VK_SurfaceBuffer_DepthBarrier( VkCommandBuffer cmd, bool built ) {
	const VkPipelineStageFlags2 readers = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	VkImageMemoryBarrier2 barrier;
	memset( &barrier, 0, sizeof( barrier ) );
	barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
	barrier.srcStageMask = built ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : readers;
	barrier.srcAccessMask = built ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT : 0;
	barrier.dstStageMask = built ? readers : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	barrier.dstAccessMask = built ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
	barrier.oldLayout = built ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
	barrier.newLayout = built ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
	barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = vkSurface.depthImage;
	barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	barrier.subresourceRange.levelCount = SURFACE_DEPTH_MIPS + 1;
	barrier.subresourceRange.layerCount = 1;
	VkDependencyInfo dependency;
	memset( &dependency, 0, sizeof( dependency ) );
	dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers = &barrier;
	vkCmdPipelineBarrier2( cmd, &dependency );
}

static bool VK_SurfaceBuffer_BuildPyramid( idImage *worldDepth ) {
	const surfaceBufferView_t &base = vkSurface.current.base;
	VK_Exec_TransitionImageForSampling( worldDepth );
	const vkImageEntry_t *world = VK_Image_GetEntry( worldDepth->GetDeviceHandle() );
	const VkDescriptorSet levels = VK_SurfaceBuffer_AllocSet( vkSurface.depthSetLayout );
	const VkDescriptorSet sampled = VK_SurfaceBuffer_AllocSet( VK_Exec_SingleImageSetLayout() );
	if ( world == NULL || world->view == VK_NULL_HANDLE || world->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
			|| levels == VK_NULL_HANDLE || sampled == VK_NULL_HANDLE ) {
		return false;
	}
	VkDescriptorImageInfo images[ SURFACE_DEPTH_MIPS + 3 ];
	VkWriteDescriptorSet writes[ SURFACE_DEPTH_MIPS + 3 ];
	memset( images, 0, sizeof( images ) );
	memset( writes, 0, sizeof( writes ) );
	for ( uint32_t i = 0; i < SURFACE_DEPTH_MIPS + 3; i++ ) {
		const bool storage = i >= 1 && i <= SURFACE_DEPTH_MIPS + 1;
		images[ i ].sampler = storage ? VK_NULL_HANDLE : vkSurface.depthSampler;
		images[ i ].imageView = i == 0 ? world->view : storage ? vkSurface.depthLevelViews[ i - 1 ] : vkSurface.depthView;
		images[ i ].imageLayout = storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		writes[ i ].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[ i ].dstSet = i == SURFACE_DEPTH_MIPS + 2 ? sampled : levels;
		writes[ i ].dstBinding = i == SURFACE_DEPTH_MIPS + 2 ? 0 : i;
		writes[ i ].descriptorCount = 1;
		writes[ i ].descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		writes[ i ].pImageInfo = &images[ i ];
	}
	vkUpdateDescriptorSets( vkCtx.device, SURFACE_DEPTH_MIPS + 3, writes, 0, NULL );

	const VkCommandBuffer cmd = VK_Exec_SuspendRendering();
	if ( cmd == VK_NULL_HANDLE ) {
		return false;
	}
	vkGpuPhaseScope timing( cmd, VK_GPU_PHASE_SURFACE_DEPTH );
	vkSurfaceDepthPush_t push;
	push.view[ 0 ] = base.viewWidth;
	push.view[ 1 ] = base.viewHeight;
	push.view[ 2 ] = static_cast<int>( VK_SurfaceBuffer_FlippedHeight( worldDepth ) );
	push.view[ 3 ] = vkSurface.status.depthLevels;
	push.depthInfo[ 0 ] = vkSurface.block.depthInfo[ 0 ];
	push.depthInfo[ 1 ] = vkSurface.block.depthInfo[ 1 ];
	push.depthInfo[ 2 ] = vkSurface.block.params[ 0 ];
	push.depthInfo[ 3 ] = 0.0f;
	VK_SurfaceBuffer_DepthBarrier( cmd, false );
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkSurface.depthPipeline );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkSurface.depthPipelineLayout, 0, 1, &levels, 0, NULL );
	vkCmdPushConstants( cmd, vkSurface.depthPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof( push ), &push );
	// One group per 16x16 block of view pixels.
	vkCmdDispatch( cmd, static_cast<uint32_t>( ( base.viewWidth + 15 ) / 16 ), static_cast<uint32_t>( ( base.viewHeight + 15 ) / 16 ), 1 );
	VK_SurfaceBuffer_DepthBarrier( cmd, true );
	vkSurface.current.linearDepth = sampled;
	vkSurface.current.linearDepthView = vkSurface.depthView;
	vkSurface.current.linearDepthSampler = vkSurface.depthSampler;
	vkSurface.current.depthLevels = push.view[ 3 ];
	return true;
}

// One full-screen pass over the active target's rectangle.
static bool VK_SurfaceBuffer_DrawRect( int module, int x, int y, int width, int height, const VkDescriptorSet sets[ VK_SURFACE_IMAGE_SETS ],
		int blend = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO ) {
	const VkCommandBuffer cmd = VK_Exec_ActiveCmd();
	const VkPipeline pipeline = VK_Exec_PostPipeline( VK_SURFACE_PIPELINE_KIND + module, VK_PostProcess_FullscreenVertex(),
		VK_SurfaceBuffer_Module( module ), blend );
	const int offset = module >= VK_SURFACE_MODULE_TRACE
		? VK_Exec_InteractionUniformAlloc( &vkSurface.reflection, sizeof( vkSurface.reflection ) )
		: VK_Exec_InteractionUniformAlloc( &vkSurface.block, sizeof( vkSurface.block ) );
	if ( cmd == VK_NULL_HANDLE || pipeline == VK_NULL_HANDLE || offset < 0 || !VK_Exec_MainRenderingScopeOpen() ) {
		return false;
	}
	VkViewport viewport;
	viewport.x = static_cast<float>( x );
	viewport.y = static_cast<float>( y );
	viewport.width = static_cast<float>( width );
	viewport.height = static_cast<float>( height );
	viewport.minDepth = 0.0f;
	viewport.maxDepth = 1.0f;
	VkRect2D scissor;
	scissor.offset.x = Max( 0, x );
	scissor.offset.y = Max( 0, y );
	scissor.extent.width = static_cast<uint32_t>( Max( 0, Min( x + width, VK_Exec_ActiveFramebufferWidth() ) - scissor.offset.x ) );
	scissor.extent.height = static_cast<uint32_t>( Max( 0, Min( y + height, VK_Exec_ActiveFramebufferHeight() ) - scissor.offset.y ) );
	vkCmdSetViewport( cmd, 0, 1, &viewport );
	vkCmdSetScissor( cmd, 0, 1, &scissor );
	VK_Exec_InvalidateScissorCache();
	vkCmdSetDepthTestEnable( cmd, VK_FALSE );
	vkCmdSetDepthWriteEnable( cmd, VK_FALSE );
	vkCmdSetDepthCompareOp( cmd, VK_COMPARE_OP_ALWAYS );
	vkCmdSetCullMode( cmd, VK_CULL_MODE_NONE );
	vkCmdSetDepthBiasEnable( cmd, VK_FALSE );
	vkCmdSetStencilTestEnable( cmd, VK_FALSE );
	if ( vkCtx.depthBoundsSupported ) {
		vkCmdSetDepthBoundsTestEnable( cmd, VK_FALSE );
	}
	const VkPipelineLayout layout = VK_Exec_InteractionPipelineLayout();
	const VkDescriptorSet uniformSet = VK_Exec_InteractionUniformSet();
	const uint32_t dynamicOffset = static_cast<uint32_t>( offset );
	vkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, VK_SURFACE_IMAGE_SETS, sets, 0, NULL );
	vkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, VK_SURFACE_IMAGE_SETS, 1, &uniformSet, 1, &dynamicOffset );
	VK_Exec_PassTraceNoteDraw();
	vkCmdDraw( cmd, 3, 1, 0, 0 );
	VK_Exec_InvalidateStateCache();
	return true;
}

// The same into a target of the owner's, whose old contents nobody reads;
// clear for a pass that leaves texels out.
static bool VK_SurfaceBuffer_DrawPass( int module, idRenderTexture *target, int width, int height, const VkDescriptorSet sets[ VK_SURFACE_IMAGE_SETS ],
		bool clear = false ) {
	static const float nothing[ 4 ] = { 0.0f, 0.0f, 0.0f, 0.0f };
	if ( !VK_Exec_SetRenderTarget( target, 0, false, false, clear, false, 1.0f, clear ? nothing : NULL, NULL, !clear )
			|| !VK_SurfaceBuffer_DrawRect( module, 0, 0, width, height, sets ) ) {
		return false;
	}
	VK_Exec_MarkColorOrigin( false );
	return true;
}

/*
====================
VK_SurfaceBuffer_DrawOcclusion

GTAO, its history, the tent filter and the field. Leaves another target bound.
====================
*/
static bool VK_SurfaceBuffer_DrawOcclusion( const viewDef_t *viewDef, idImage *finishedDepth, idImage *classicDepth, bool sceneLowerOrigin ) {
	const surfaceBufferView_t &base = vkSurface.current.base;
	surfaceBufferImages_t &images = vkSurface.images;
	int width, height, targetWidth, targetHeight;
	R_SurfaceBuffer_OcclusionExtent( base.viewWidth, base.viewHeight, width, height );
	R_SurfaceBuffer_OcclusionExtent( base.targetWidth, base.targetHeight, targetWidth, targetHeight );
	idRenderTexture *fieldTarget = VK_PostProcess_SurfaceFieldTarget( base.targetWidth, base.targetHeight );
	const bool filtered = R_SSAOFiltered();
	if ( fieldTarget == NULL
			|| !R_SurfaceBuffer_EnsureTarget( images, images.occlusion, "_surfaceOcclusion", targetWidth, targetHeight )
			|| ( filtered && !R_SurfaceBuffer_EnsureTarget( images, images.filter, "_surfaceOcclusionFilter", targetWidth, targetHeight ) ) ) {
		return false;
	}
	occlusionBlock_t &block = vkSurface.block;
	surfaceBufferStatus_t &status = vkSurface.status;
	status.occlusionWidth = width;
	status.occlusionHeight = height;
	block.sourceInfo[ 2 ] = VK_SurfaceBuffer_FlippedHeight( finishedDepth );

	// History before the raw pass: it chooses this frame's sample patterns.
	const int slot = idMath::ClampInt( 0, SURFACE_HISTORY_SLOTS - 1, viewDef->temporalHistorySlot );
	const int frame = backEnd.frameCount;
	const char *historyDecline = R_SurfaceBuffer_HistoryDecline( viewDef, SURFACE_HISTORY_OCCLUSION );
	surfaceHistoryImages_t &histories = images.history[ SURFACE_HISTORY_OCCLUSION ];
	bool history = historyDecline == NULL;
	if ( !history ) {
		R_SurfaceBuffer_FreeHistory( images, SURFACE_HISTORY_OCCLUSION );
	} else if ( !R_SurfaceBuffer_EnsureHistory( images, SURFACE_HISTORY_OCCLUSION, slot, targetWidth, targetHeight ) ) {
		history = false;
		historyDecline = "allocation";
	}
	status.history = historyDecline;
	if ( history ) {
		status.history = R_SurfaceBuffer_BeginHistory( viewDef, frame, histories.generation, block ) ? "on" : "started";
	}

	const VkDescriptorSet white = VK_SurfaceBuffer_Descriptor( globalImages->whiteImage );
	VkDescriptorSet sets[ VK_SURFACE_IMAGE_SETS ] = {
		vkSurface.current.linearDepth, VK_SurfaceBuffer_Descriptor( images.surface.image ),
		VK_SurfaceBuffer_Descriptor( finishedDepth ), white, white, white
	};
	if ( !VK_SurfaceBuffer_DrawPass( VK_SURFACE_MODULE_OCCLUSION, images.occlusion.target, width, height, sets ) ) {
		return false;
	}
	idImage *source = images.occlusion.image;
	if ( history ) {
		const int write = histories.write[ slot ];
		const surfaceBufferPair_t &last = histories.frames[ slot ][ write ^ 1 ];
		// History that BeginHistory refused is not read; its image can be new.
		const bool usable = block.frameInfo[ 1 ] > 0.5f;
		sets[ 3 ] = VK_SurfaceBuffer_Descriptor( source );
		sets[ 4 ] = usable ? VK_SurfaceBuffer_Descriptor( last.images[ 0 ] ) : white;
		sets[ 5 ] = usable ? VK_SurfaceBuffer_Descriptor( last.images[ 1 ] ) : white;
		if ( !VK_SurfaceBuffer_DrawPass( VK_SURFACE_MODULE_TEMPORAL, histories.frames[ slot ][ write ].target, width, height, sets ) ) {
			return false;
		}
		source = histories.frames[ slot ][ write ].images[ 0 ];
		histories.write[ slot ] = write ^ 1;
		R_SurfaceBuffer_EndHistory( viewDef, frame, histories.generation, block );
		sets[ 4 ] = sets[ 5 ] = white;
	}
	if ( filtered ) {
		for ( int axis = 0; axis < 2; axis++ ) {
			block.filterInfo[ 0 ] = axis == 0 ? 1.0f : 0.0f;
			block.filterInfo[ 1 ] = axis == 0 ? 0.0f : 1.0f;
			const surfaceBufferTarget_t &target = axis == 0 ? images.filter : images.occlusion;
			sets[ 3 ] = VK_SurfaceBuffer_Descriptor( source );
			if ( !VK_SurfaceBuffer_DrawPass( VK_SURFACE_MODULE_FILTER, target.target, width, height, sets ) ) {
				return false;
			}
			source = target.image;
		}
	}

	sets[ 3 ] = VK_SurfaceBuffer_Descriptor( source );
	if ( classicDepth != NULL ) {
		sets[ 4 ] = VK_SurfaceBuffer_Descriptor( classicDepth );
		block.bentInfo[ 2 ] = 1.0f;
	} else if ( status.authoredPBR > 0 ) {
		// The whole finished frame takes one factor (cel shading's world ink).
		block.bentInfo[ 2 ] = -1.0f;
	}
	if ( !VK_SurfaceBuffer_DrawPass( VK_SURFACE_MODULE_FIELD, fieldTarget, base.targetWidth, base.targetHeight, sets ) ) {
		return false;
	}
	status.occlusion = true;
	status.bent = block.bentInfo[ 0 ] > 0.0f;
	VK_PostProcess_PublishSurfaceField( viewDef, !sceneLowerOrigin, status.bent );
	return true;
}

/*
===============================================================================

Reflections

===============================================================================
*/

static VkDescriptorSet VK_SurfaceBuffer_CubeDescriptor( idImage *image ) {
	const vkImageEntry_t *entry = image != NULL ? VK_Image_GetEntry( image->GetDeviceHandle() ) : NULL;
	return entry != NULL && entry->isCube ? VK_Exec_ImageDescriptor( image->GetDeviceHandle(), false ) : VK_NULL_HANDLE;
}

// One ray per texel, its history and its blur: the finished reflections, or
// NULL when a pass could not draw. Leaves another target bound.
static idImage *VK_SurfaceBuffer_TraceReflections( const viewDef_t *viewDef, idImage *scene, VkDescriptorSet decals, int width, int height ) {
	surfaceBufferImages_t &images = vkSurface.images;
	reflectionBlock_t &block = vkSurface.reflection;
	surfaceBufferStatus_t &status = vkSurface.status;

	// History before the rays: it chooses this frame's step offsets.
	const int slot = idMath::ClampInt( 0, SURFACE_HISTORY_SLOTS - 1, viewDef->temporalHistorySlot );
	const int frame = backEnd.frameCount;
	const char *historyDecline = R_SurfaceBuffer_HistoryDecline( viewDef, SURFACE_HISTORY_REFLECTION );
	surfaceHistoryImages_t &histories = images.history[ SURFACE_HISTORY_REFLECTION ];
	bool history = historyDecline == NULL;
	if ( !history ) {
		R_SurfaceBuffer_FreeHistory( images, SURFACE_HISTORY_REFLECTION );
	} else if ( !R_SurfaceBuffer_EnsureHistory( images, SURFACE_HISTORY_REFLECTION, slot,
			images.reflection.images[ 0 ]->GetUploadWidth(), images.reflection.images[ 0 ]->GetUploadHeight() ) ) {
		history = false;
		historyDecline = "allocation";
	}
	status.reflectionHistory = historyDecline;
	if ( history ) {
		status.reflectionHistory = R_SurfaceBuffer_BeginHistory( viewDef, frame, histories.generation, block ) ? "on" : "started";
	}

	const VkDescriptorSet white = VK_SurfaceBuffer_Descriptor( globalImages->whiteImage );
	VkDescriptorSet cube = VK_SurfaceBuffer_CubeDescriptor( viewDef->roomCube );
	if ( cube == VK_NULL_HANDLE ) {
		block.material[ 2 ] = -1.0f;
		cube = VK_SurfaceBuffer_CubeDescriptor( globalImages->normalCubeMapImage );
	}
	VkDescriptorSet sets[ VK_SURFACE_IMAGE_SETS ] = {
		vkSurface.current.linearDepth, VK_SurfaceBuffer_Descriptor( images.surface.image ),
		VK_SurfaceBuffer_Descriptor( scene ), cube, white, decals
	};
	// A texel that reflects nothing ends early and keeps the cleared value.
	if ( cube == VK_NULL_HANDLE || !VK_SurfaceBuffer_DrawPass( VK_SURFACE_MODULE_TRACE, images.reflection.target, width, height, sets, true ) ) {
		return NULL;
	}
	idImage *source = images.reflection.images[ 0 ];
	sets[ 2 ] = white;
	sets[ 4 ] = VK_SurfaceBuffer_Descriptor( images.reflection.images[ 1 ] );
	sets[ 5 ] = white;
	if ( history ) {
		const int write = histories.write[ slot ];
		const surfaceBufferPair_t &last = histories.frames[ slot ][ write ^ 1 ];
		// History that BeginHistory refused is not read; its image can be new.
		const bool usable = block.frameInfo[ 1 ] > 0.5f;
		sets[ 2 ] = usable ? VK_SurfaceBuffer_Descriptor( last.images[ 0 ] ) : white;
		sets[ 3 ] = VK_SurfaceBuffer_Descriptor( source );
		sets[ 5 ] = usable ? VK_SurfaceBuffer_Descriptor( last.images[ 1 ] ) : white;
		if ( !VK_SurfaceBuffer_DrawPass( VK_SURFACE_MODULE_REFLECTION_TEMPORAL, histories.frames[ slot ][ write ].target, width, height, sets ) ) {
			return NULL;
		}
		source = histories.frames[ slot ][ write ].images[ 0 ];
		histories.write[ slot ] = write ^ 1;
		R_SurfaceBuffer_EndHistory( viewDef, frame, histories.generation, block );
		sets[ 2 ] = sets[ 5 ] = white;
	}
	for ( int axis = 0; axis < 2; axis++ ) {
		block.passInfo[ 0 ] = axis == 0 ? 1.0f : 0.0f;
		block.passInfo[ 1 ] = axis == 0 ? 0.0f : 1.0f;
		sets[ 3 ] = VK_SurfaceBuffer_Descriptor( source );
		if ( !VK_SurfaceBuffer_DrawPass( VK_SURFACE_MODULE_REFLECTION_FILTER, images.reflectionFilter[ axis ].target, width, height, sets ) ) {
			return NULL;
		}
		source = images.reflectionFilter[ axis ].image;
	}
	return source;
}

/*
====================
VK_SurfaceBuffer_DrawReflections

Over the lit opaque scene, before fog, scattered light and translucent
surfaces.
====================
*/
bool VK_SurfaceBuffer_DrawReflections( const viewDef_t *viewDef, bool &stateChanged ) {
	surfaceBufferStatus_t &status = vkSurface.status;
	stateChanged = false;
	if ( viewDef == NULL || vkSurface.view != viewDef || vkSurface.frame != backEnd.frameCount || !vkSurface.linearDepth
			|| ( status.consumers & SURFACE_CONSUMER_REFLECTION ) == 0 || !VK_Exec_MainRenderingScopeOpen() ) {
		return false;
	}
	const surfaceBufferView_t &base = vkSurface.current.base;
	int width, height, targetWidth, targetHeight;
	R_SurfaceBuffer_ReflectionExtent( base.viewWidth, base.viewHeight, width, height );
	R_SurfaceBuffer_ReflectionExtent( base.targetWidth, base.targetHeight, targetWidth, targetHeight );
	stateChanged = true;
	idRenderTexture *sceneTarget = VK_Exec_ActiveRenderTexture();
	const int sceneFace = VK_Exec_ActiveCubeFace();
	idImage *scene = globalImages->currentRenderImage;
	vkGpuPhaseScope timing( VK_Exec_ActiveCmd(), VK_GPU_PHASE_SURFACE_REFLECTION );
	bool drawn = false;
	if ( VK_Exec_CaptureViewColor( viewDef ) && R_SurfaceBuffer_EnsureReflection( vkSurface.images, targetWidth, targetHeight ) ) {
		idImage *mask = VK_Exec_ActiveDecalSurfaceMask( viewDef );
		if ( mask != NULL ) {
			VK_Exec_TransitionImageForSampling( mask );
		}
		VK_Exec_TransitionImageForSampling( scene );
		const VkDescriptorSet decals = VK_SurfaceBuffer_Descriptor( mask != NULL ? mask : globalImages->whiteImage );
		reflectionBlock_t &block = vkSurface.reflection;
		R_SurfaceBuffer_ReflectionBlock( viewDef, base.viewWidth, base.viewHeight, block );
		block.sourceInfo[ 0 ] = static_cast<float>( base.originX );
		block.sourceInfo[ 1 ] = static_cast<float>( base.originY );
		block.sourceInfo[ 2 ] = base.topDown ? static_cast<float>( base.targetHeight ) : 0.0f;
		block.sceneInfo[ 0 ] = 1.0f / static_cast<float>( Max( 1, scene->GetUploadWidth() ) );
		block.sceneInfo[ 1 ] = 1.0f / static_cast<float>( Max( 1, scene->GetUploadHeight() ) );
		if ( mask != NULL ) {
			const float flipped = VK_SurfaceBuffer_FlippedHeight( mask );
			block.sceneInfo[ 2 ] = flipped > 0.0f ? -flipped : 1.0f;
			block.sceneInfo[ 3 ] = 1.0f;
		}
		block.march[ 2 ] = static_cast<float>( vkSurface.current.depthLevels );
		block.frameInfo[ 3 ] = status.ownDepth ? 1.0f : 0.0f;
		idImage *reflections = VK_SurfaceBuffer_TraceReflections( viewDef, scene, decals, width, height );
		if ( VK_Exec_SetRenderTarget( sceneTarget, sceneFace ) && reflections != NULL ) {
			const bool lowerOrigin = VK_Exec_ActiveLowerOrigin();
			const int y = lowerOrigin ? base.originY : VK_Exec_ActiveFramebufferHeight() - base.originY - base.viewHeight;
			block.passInfo[ 0 ] = static_cast<float>( base.originX );
			block.passInfo[ 1 ] = static_cast<float>( y );
			block.passInfo[ 2 ] = lowerOrigin ? 0.0f : 1.0f;
			block.passInfo[ 3 ] = r_surfaceBufferDebug.GetInteger() == SURFACE_DEBUG_REFLECTION ? 1.0f : 0.0f;
			const VkDescriptorSet sets[ VK_SURFACE_IMAGE_SETS ] = {
				vkSurface.current.linearDepth, VK_SurfaceBuffer_Descriptor( vkSurface.images.surface.image ),
				VK_SurfaceBuffer_Descriptor( scene ), VK_SurfaceBuffer_Descriptor( reflections ),
				VK_SurfaceBuffer_Descriptor( vkSurface.images.reflection.images[ 1 ] ), decals
			};
			drawn = VK_SurfaceBuffer_DrawRect( VK_SURFACE_MODULE_REFLECTION_COMPOSITE, base.originX, y, base.viewWidth, base.viewHeight, sets,
				GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_ALPHAMASK );
		}
	}
	timing.End();
	// A pass that failed can have left another target or no scope behind.
	(void)VK_Exec_SetRenderTarget( sceneTarget, sceneFace );
	VK_Exec_InvalidateStateCache();
	if ( drawn ) {
		VK_Exec_MarkCanonicalWrites();
		vkSurface.reflectionView = viewDef;
		vkSurface.reflectionFrame = backEnd.frameCount;
		status.reflection = true;
		status.reflectionWidth = width;
		status.reflectionHeight = height;
		status.roomCube = vkSurface.reflection.material[ 2 ] >= 0.0f;
	}
	R_SurfaceBuffer_CountBytes( vkSurface.images, status );
	R_SurfaceBuffer_Report( status );
	return drawn;
}

bool VK_SurfaceBuffer_DrewReflections( const viewDef_t *viewDef ) {
	return viewDef != NULL && vkSurface.reflectionView == viewDef && vkSurface.reflectionFrame == backEnd.frameCount;
}

bool VK_SurfaceBuffer_DrawView( const viewDef_t *viewDef, drawSurf_t **drawSurfs, int numDrawSurfs, bool &stateChanged ) {
	const bool merged = vkSurface.prepassView == viewDef && vkSurface.prepassFrame == backEnd.frameCount;
	stateChanged = merged;
	vkSurface.prepassView = NULL;
	int decline;
	const int consumers = VK_SurfaceBuffer_ViewConsumers( viewDef, decline );
	if ( consumers == 0 ) {
		surfaceBufferStatus_t &status = vkSurface.status;
		if ( decline == SURFACE_DECLINE_OFF || decline == SURFACE_DECLINE_METHOD || decline == SURFACE_DECLINE_NO_CONSUMER
				|| decline == SURFACE_DECLINE_RAY_TRACED ) {
			if ( !vkSurface.images.allocated && vkSurface.depthImage == VK_NULL_HANDLE ) {
				return false;
			}
			VK_SurfaceBuffer_FreeImages();
		} else if ( decline == SURFACE_DECLINE_NO_VIEW || decline == SURFACE_DECLINE_SUBVIEW
				|| decline == SURFACE_DECLINE_PORTAL_SKY || decline == SURFACE_DECLINE_XRAY ) {
			// These do not speak for the frame.
			return false;
		}
		vkSurface.view = NULL;
		memset( &status, 0, sizeof( status ) );
		status.backend = "Vulkan";
		status.decline = decline;
		R_SurfaceBuffer_Report( status );
		return false;
	}

	stateChanged = true;
	surfaceBufferStatus_t &status = vkSurface.status;
	if ( !merged ) {
		VK_SurfaceBuffer_BeginStatus( viewDef, consumers );
	}
	status.merged = merged;
	R_SurfaceBuffer_FreeUnused( vkSurface.images, consumers );
	const surfaceBufferView_t &base = vkSurface.current.base;
	idRenderTexture *sceneTarget = VK_Exec_ActiveRenderTexture();
	const int sceneFace = VK_Exec_ActiveCubeFace();
	const bool sceneLowerOrigin = VK_Exec_ActiveLowerOrigin();
	bool filled = merged;
	bool field = false;
	if ( !merged ) {
		vkGpuPhaseScope timing( VK_Exec_ActiveCmd(), VK_GPU_PHASE_SURFACE_FILL );
		filled = VK_SurfaceBuffer_ReadyToFill();
		if ( !filled ) {
			status.decline = SURFACE_DECLINE_PROGRAM;
		} else if ( !VK_SurfaceBuffer_FillView( viewDef, drawSurfs, numDrawSurfs ) ) {
			filled = false;
			status.decline = SURFACE_DECLINE_ALLOCATION;
		}
	}
	idImage *worldDepth = NULL;
	idImage *finishedDepth = NULL;
	idImage *classicDepth = NULL;
	if ( filled && ( !VK_PostProcess_SurfaceDepths( viewDef, worldDepth, finishedDepth, classicDepth )
			|| !VK_SurfaceBuffer_EnsureDepthPyramid( base.targetWidth, base.targetHeight ) ) ) {
		filled = false;
		status.decline = SURFACE_DECLINE_ALLOCATION;
	}
	if ( filled ) {
		vkSurface.current.base.surface = vkSurface.images.surface.image;
		vkSurface.view = viewDef;
		vkSurface.frame = backEnd.frameCount;
		occlusionBlock_t &block = vkSurface.block;
		R_SurfaceBuffer_OcclusionBlock( viewDef, base.viewWidth, base.viewHeight, block );
		block.sourceInfo[ 0 ] = static_cast<float>( base.originX );
		block.sourceInfo[ 1 ] = static_cast<float>( base.originY );
		block.frameInfo[ 3 ] = status.ownDepth ? 1.0f : 0.0f;
		block.filterInfo[ 3 ] = base.topDown ? static_cast<float>( base.targetHeight ) : 0.0f;
		status.depthLevels = R_SurfaceBuffer_DepthLevels( consumers, block, SURFACE_DEPTH_MIPS );
		status.levelsDispatched = true;
		vkSurface.linearDepth = VK_SurfaceBuffer_BuildPyramid( worldDepth );
		if ( vkSurface.linearDepth && ( consumers & SURFACE_CONSUMER_OCCLUSION ) != 0 ) {
			vkGpuPhaseScope timing( VK_Exec_ActiveCmd(), VK_GPU_PHASE_SURFACE_OCCLUSION );
			field = VK_SurfaceBuffer_DrawOcclusion( viewDef, finishedDepth, classicDepth, sceneLowerOrigin );
		}
	}
	const bool restored = VK_Exec_SetRenderTarget( sceneTarget, sceneFace );
	VK_Exec_InvalidateStateCache();
	R_SurfaceBuffer_CountBytes( vkSurface.images, status );
	R_SurfaceBuffer_Report( status );
	return field && restored;
}

bool VK_SurfaceBuffer_DrawDebug( const viewDef_t *viewDef ) {
	const int show = r_surfaceBufferDebug.GetInteger();
	if ( show == 0 || show == SURFACE_DEBUG_REFLECTION || vkSurface.view != viewDef || vkSurface.frame != backEnd.frameCount || !vkSurface.linearDepth ) {
		return false;
	}
	const surfaceBufferView_t &base = vkSurface.current.base;
	const bool lowerOrigin = VK_Exec_ActiveLowerOrigin();
	const int x = base.originX;
	const int y = lowerOrigin ? base.originY : VK_Exec_ActiveFramebufferHeight() - base.originY - base.viewHeight;
	vkSurface.block.filterInfo[ 0 ] = static_cast<float>( x );
	vkSurface.block.filterInfo[ 1 ] = static_cast<float>( y );
	vkSurface.block.filterInfo[ 2 ] = static_cast<float>( lowerOrigin ? show : -show );
	idImage *field = VK_PostProcess_SurfaceFieldImage( viewDef );
	const VkDescriptorSet white = VK_SurfaceBuffer_Descriptor( globalImages->whiteImage );
	const VkDescriptorSet sets[ VK_SURFACE_IMAGE_SETS ] = {
		vkSurface.current.linearDepth, VK_SurfaceBuffer_Descriptor( base.surface ), white,
		field != NULL ? VK_SurfaceBuffer_Descriptor( field ) : white, white, white
	};
	const bool drawn = VK_SurfaceBuffer_DrawRect( VK_SURFACE_MODULE_DEBUG, x, y, base.viewWidth, base.viewHeight, sets );
	if ( drawn ) {
		VK_Exec_MarkCanonicalWrites();
	}
	return drawn;
}

bool VK_SurfaceBuffer_Get( const viewDef_t *viewDef, vkSurfaceBufferView_t &out ) {
	if ( viewDef == NULL || vkSurface.view != viewDef || vkSurface.frame != backEnd.frameCount || !vkSurface.linearDepth ) {
		return false;
	}
	out = vkSurface.current;
	return true;
}

#endif // OPENQ4_RENDERER_VK_MODULE
