// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#ifndef __VULKANPIPELINECACHESTORE_H__
#define __VULKANPIPELINECACHESTORE_H__

/*
===============================================================================

	Background writer for the pipeline cache

	A checkpoint in play used to read the cache out of the driver, write several
	megabytes and rename the file on the main thread, inside a frame. One
	background thread does all three. The driver synchronizes a pipeline cache for
	vkGetPipelineCacheData and for pipeline creation, so frames go on creating
	pipelines meanwhile; only merging into it, or destroying it, must wait
	(VK_PipelineCacheStore_Busy, VK_PipelineCacheStore_Finish).

===============================================================================
*/

#include <stddef.h>

#include "volk.h"

enum vkPipelineCacheWriteOutcome_t {
	VK_PIPELINE_CACHE_WRITE_NONE = 0,	// nothing was started
	VK_PIPELINE_CACHE_WRITE_DONE,
	VK_PIPELINE_CACHE_WRITE_UNCHANGED,	// the file already holds this cache
	VK_PIPELINE_CACHE_WRITE_FAILED
};

typedef struct vkPipelineCacheWrite_s {
	vkPipelineCacheWriteOutcome_t	outcome;
	size_t							bytes;
	double							milliseconds;	// reading, writing and renaming, all in the background
} vkPipelineCacheWrite_t;

// The cache this blob holds is what the file on disk holds.
void	VK_PipelineCacheStore_SetPersisted( const void *blob, size_t bytes );
bool	VK_PipelineCacheStore_IsPersisted( const void *blob, size_t bytes );
// Paths are complete operating-system paths in the narrow encoding fopen takes;
// the staged file is written whole and then renamed over the final one. False
// while an earlier write has not been finished, or without a thread.
bool	VK_PipelineCacheStore_Begin( VkDevice device, VkPipelineCache cache,
			const char *stagedPath, const char *finalPath, size_t minBytes, size_t maxBytes );
// A write was started and its result has not been taken yet.
bool	VK_PipelineCacheStore_Busy( void );
// Takes the result of a write that is over; with wait, waits for it first.
bool	VK_PipelineCacheStore_Finish( bool wait, vkPipelineCacheWrite_t &result );

#endif /* !__VULKANPIPELINECACHESTORE_H__ */
