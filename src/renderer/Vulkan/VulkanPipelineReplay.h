// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#ifndef __VULKANPIPELINEREPLAY_H__
#define __VULKANPIPELINEREPLAY_H__

/*
===============================================================================

	Keeps the list of pipelines frames built (VulkanPipelineRecipes.h) beside
	the pipeline cache, and finds the shaders and layouts of a recipe again

===============================================================================
*/

#include "volk.h"
#include "VulkanPipelineRecipes.h"

#include <vector>

struct vkPipelineReplayItem_t {
	vkPipelineRecipe_t	recipe;
	VkShaderModule		vertModule;
	VkShaderModule		fragModule;
	VkPipelineLayout	layout;
};

// Right after volkLoadDevice: from then on every shader module and layout is
// named by a hash of its contents as it is created.
void VK_PipelineReplay_Attach( uint64_t device );

void VK_PipelineReplay_Load( const char *relativePath );
void VK_PipelineReplay_Save( const char *relativePath );	// only if the list changed

// Notes a pipeline a frame built. The caller filled everything but the names
// of the shaders and the layout; one that cannot be named is not kept.
void VK_PipelineReplay_Note( VkShaderModule vertModule, VkShaderModule fragModule,
			VkPipelineLayout layout, vkPipelineRecipe_t &recipe );

// The recipes whose shaders and layout exist now. Their handles are the
// caller's to use only until something destroys them.
void VK_PipelineReplay_Resolve( std::vector<vkPipelineReplayItem_t> &items, int &unresolved );

#endif /* !__VULKANPIPELINEREPLAY_H__ */
