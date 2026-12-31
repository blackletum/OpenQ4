// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#ifndef __VULKANFRAMEPACING_H__
#define __VULKANFRAMEPACING_H__

/*
===============================================================================

	Frame pacing rules shared by the Vulkan device and its native test
	(tools/tests/native/VulkanFramePacingTest.cpp)

	Nothing here calls Vulkan or reads a clock.

===============================================================================
*/

#include <stdint.h>

// Whether to wait for the GPU before input is read, instead of after.
//
// Each frame waits until the GPU is done with the frame before the last. While
// the GPU limits the frame rate that wait is long, and made after input was
// read it only ages the input. Made before, it costs nothing: the GPU still has
// the last frame to draw while the CPU prepares this one. Where the CPU is the
// limit the wait is short, and moving it could cost the overlap of the two, so
// it moves only while every recent frame waited a while. The whole wait counts,
// wherever it was made, so the rule does not switch itself off.
class vkInputWaitGate_t {
public:
	static const int		FRAMES = 4;
	static const uint32_t	WORTHWHILE_USEC = 500;

	void Frame( uint64_t waitedMicroseconds ) {
		run = waitedMicroseconds < WORTHWHILE_USEC ? 0 : run < FRAMES ? run + 1 : FRAMES;
	}
	bool Open( void ) const { return run >= FRAMES; }

private:
	int						run = 0;
};

// The shortest frame a cap in frames per second allows, 0 for no cap. Rounded
// up: a cap just under the display's refresh rate must not end up above it.
inline uint32_t VK_FrameCapIntervalMicroseconds( int cap ) {
	return cap > 0 ? ( 1000000u + static_cast<uint32_t>( cap ) - 1u ) / static_cast<uint32_t>( cap ) : 0u;
}

#endif /* !__VULKANFRAMEPACING_H__ */
