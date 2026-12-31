// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#ifndef __FRAME_STALL_H__
#define __FRAME_STALL_H__

/*
===============================================================================

	Always-on account of what the renderer made a frame wait for

	r_rendererMetrics measures the same waits only when it is on, so a player's
	ordinary log could not say what a 70 to 90 ms frame waited on. These counters
	are always on: an ordinary Vulkan frame passes about five of them, one clock
	pair and two relaxed atomic adds each. The engine takes them once per frame
	(idRenderSystem::TakeFrameStalls) and prints them for a hitch (com_hitchLog).

	Any thread may add. With r_vkRenderThread a frame's own waits happen on the
	render thread and are taken with the frame that joins it. Kinds overlap where
	one wait causes another: a swapchain rebuild contains its device wait.

===============================================================================
*/

// detail names the cause (a texture, the reason for a device wait); the longest
// one of each kind is kept until the counters are taken.
void R_FrameStall_Add( renderStall_t stall, unsigned long long microseconds, const char *detail = NULL );
void R_FrameStall_Take( renderFrameStalls_t &out );

class frameStallScope_t {
public:
	explicit frameStallScope_t( renderStall_t kind, const char *cause = NULL );
	~frameStallScope_t();
	frameStallScope_t( const frameStallScope_t & ) = delete;
	frameStallScope_t &operator=( const frameStallScope_t & ) = delete;
private:
	const renderStall_t			stall;
	const char * const			detail;
	const unsigned long long	begin;
};

#endif /* !__FRAME_STALL_H__ */
