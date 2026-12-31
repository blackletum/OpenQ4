// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#include "src/renderer/Vulkan/VulkanFramePacing.h"
#include <cstdio>
#include <cstdlib>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::exit(1); } } while (0)

static void TestInputWaitGate() {
	const uint64_t enough = vkInputWaitGate_t::WORTHWHILE_USEC;
	vkInputWaitGate_t gate;
	CHECK(!gate.Open());
	// Only a run of frames that all waited moves the wait.
	for (int i=1; i<vkInputWaitGate_t::FRAMES; ++i) { gate.Frame(enough); CHECK(!gate.Open()); }
	gate.Frame(enough);
	CHECK(gate.Open());
	for (int i=0; i<1000; ++i) gate.Frame(8000);
	CHECK(gate.Open());
	// One frame the CPU was late for puts it back, however long the run was.
	gate.Frame(enough-1);
	CHECK(!gate.Open());
	for (int i=1; i<vkInputWaitGate_t::FRAMES; ++i) { gate.Frame(4000); CHECK(!gate.Open()); }
	gate.Frame(0);
	CHECK(!gate.Open());
	// A frame rate the CPU limits, with a long wait now and then, never opens it.
	for (int i=0; i<300; ++i) { gate.Frame(i%vkInputWaitGate_t::FRAMES ? 9000 : 100); CHECK(!gate.Open()); }
}

static void TestCapInterval() {
	CHECK(VK_FrameCapIntervalMicroseconds(0) == 0 && VK_FrameCapIntervalMicroseconds(-5) == 0);
	CHECK(VK_FrameCapIntervalMicroseconds(1) == 1000000 && VK_FrameCapIntervalMicroseconds(100) == 10000);
	CHECK(VK_FrameCapIntervalMicroseconds(1000) == 1000 && VK_FrameCapIntervalMicroseconds(2000000) == 1);
	// Never shorter than the cap asks for, never a whole microsecond longer.
	for (int cap=1; cap<=1000; ++cap) {
		const uint64_t interval = VK_FrameCapIntervalMicroseconds(cap);
		CHECK(interval*cap >= 1000000 && (interval-1)*cap < 1000000);
	}
}

int main() {
	TestInputWaitGate();
	TestCapInterval();
	std::puts("vulkan frame pacing: the input wait gate and the cap interval passed");
}
