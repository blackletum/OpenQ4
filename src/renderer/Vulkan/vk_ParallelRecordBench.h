// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VK_PARALLEL_RECORD_BENCH_H__
#define __VK_PARALLEL_RECORD_BENCH_H__

#include "VulkanParallelRecord.h"

/*
===============================================================================

	Secondary-recording benchmark (VK-09): vkParallelRecordBench.

	Each parallel pass hands over the item list it is about to record together
	with the function its workers record it with. The benchmark repeats that list
	to the requested draw counts and records it with the requested worker counts
	into command buffers of its own, which are never submitted: the picture, the
	fences and the frame's own pools stay as they were.

===============================================================================
*/

// Seeds cmd's dynamic state and records items[ first, end ) into it. Called
// from any thread, several at once with the same state and items.
typedef void ( *vkRecordBenchFn_t )( VkCommandBuffer cmd, const void *state, const void *items, int first, int end );

// While a request waits for its passes, they build their lists from the first
// draw on (VK_Device_ParallelRecordMinDraws).
bool VK_RecordBench_Armed( void );

// Backend. The items must be plain memory. Returns at once unless a request
// waits for this pass.
void VK_RecordBench_Offer( vkParallelPassKind_t kind, const VkCommandBufferInheritanceRenderingInfo &inheritRender,
		vkRecordBenchFn_t record, const void *state, const void *items, int itemCount, int itemBytes );

#endif /* !__VK_PARALLEL_RECORD_BENCH_H__ */
