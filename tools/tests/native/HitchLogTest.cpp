// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#include "src/framework/HitchLog.h"
#include <cstdio>
#include <cstdlib>
#include <limits>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::exit(1); } } while (0)
using namespace openq4;

static void TestThreshold() {
	HitchDetector detector;
	// Without history a long frame is judged by its length alone, and a
	// shorter one not at all.
	CHECK(detector.Add(33.0) == HITCH_NONE);
	detector.Reset();
	CHECK(detector.Add(33.1) == HITCH_LONG && detector.TypicalMsec() == 0.0);
	// One frame is history: the next as long is the pace, not a hitch.
	CHECK(detector.Add(33.2) == HITCH_NONE && detector.TypicalMsec() == 33.1);
	detector.Reset();
	CHECK(detector.Add(200.0) == HITCH_LONG && detector.TypicalMsec() == 0.0);
	detector.Reset();
	// 120 fps: anything over 33 ms is more than three times as long, and a
	// shorter hitch is over twice as long.
	for (int i=0; i<100; ++i) CHECK(detector.Add(8.3) == HITCH_NONE);
	CHECK(detector.Add(16.5) == HITCH_NONE && detector.Add(16.7) == HITCH_SHORT && detector.Add(32.9) == HITCH_SHORT);
	CHECK(detector.Add(33.5) == HITCH_LONG && detector.TypicalMsec() == 8.3);
	// One hitch does not move what the next is compared with.
	CHECK(detector.Add(90.0) == HITCH_LONG && detector.TypicalMsec() == 8.3);
	// 300 fps: a frame of 15 ms still passes for one of a 60 Hz display.
	detector.Reset();
	for (int i=0; i<100; ++i) CHECK(detector.Add(3.3) == HITCH_NONE);
	CHECK(detector.Add(15.0) == HITCH_NONE && detector.Add(16.1) == HITCH_SHORT);
	// A game that runs at 20 fps throughout is slow, not hitching.
	detector.Reset();
	detector.Add(50.0);
	for (int i=0; i<200; ++i) CHECK(detector.Add(50.0) == HITCH_NONE);
	CHECK(detector.Add(99.0) == HITCH_NONE && detector.Add(149.0) == HITCH_SHORT
		&& detector.Add(151.0) == HITCH_LONG && detector.TypicalMsec() == 50.0);
	// A new, slower scene stops counting once it is the usual pace.
	detector.Reset();
	for (int i=0; i<HITCH_HISTORY_FRAMES; ++i) detector.Add(8.0);
	int hitches=0;
	for (int i=0; i<200; ++i) hitches += detector.Add(40.0) != HITCH_NONE;
	CHECK(hitches == HITCH_HISTORY_FRAMES/2 + 1);
	// Broken clocks add nothing.
	detector.Reset();
	CHECK(detector.Add(-1.0) == HITCH_NONE && detector.Add(std::numeric_limits<double>::quiet_NaN()) == HITCH_NONE
		&& detector.Add(std::numeric_limits<double>::infinity()) == HITCH_NONE);
	CHECK(detector.Add(20.0) == HITCH_NONE);
	detector.Reset();
	CHECK(detector.Add(40.0) == HITCH_LONG && detector.TypicalMsec() == 0.0);
}

static void TestPrintLimit() {
	HitchPrintLimiter limiter;
	int unprinted=-1;
	CHECK(limiter.Take(5000.0,unprinted) && unprinted == 0);
	unprinted=-1;
	CHECK(!limiter.Take(5001.0,unprinted) && !limiter.Take(5999.9,unprinted) && unprinted == -1);
	CHECK(limiter.Take(6000.0,unprinted) && unprinted == 2);
	CHECK(!limiter.Take(6500.0,unprinted) && limiter.Take(7000.0,unprinted) && unprinted == 1);
	// A clock that went back must not silence the log.
	CHECK(limiter.Take(10.0,unprinted) && unprinted == 0);
}

static void TestRing() {
	HitchRing<int> ring;
	CHECK(ring.Num() == 0);
	ring.Add(1); ring.Add(2);
	CHECK(ring.Num() == 2 && ring[0] == 1 && ring[1] == 2);
	for (int i=3; i<=HITCH_RING_FRAMES+5; ++i) ring.Add(i);
	CHECK(ring.Num() == HITCH_RING_FRAMES && ring[0] == 6 && ring[HITCH_RING_FRAMES-1] == HITCH_RING_FRAMES+5);
}

static void TestTimer() {
	HitchFrameTimer timer;
	CHECK(!timer.End(1,10.0));		// never begun
	timer.Begin(100.0);
	timer.Mark(FrameWorkPhase::Wait,102.0);
	timer.Mark(FrameWorkPhase::Events,103.0);
	timer.Mark(FrameWorkPhase::Draw,111.0);
	CHECK(timer.End(7,112.0));
	CHECK(timer.Sample().frame == 7 && timer.Sample().Total() == 12.0 && timer.Sample().startMs == 100.0);
	CHECK(timer.Sample().milliseconds[int(FrameWorkPhase::Wait)] == 2.0);
	CHECK(timer.Sample().milliseconds[int(FrameWorkPhase::Draw)] == 8.0);
	CHECK(timer.Sample().milliseconds[int(FrameWorkPhase::Tail)] == 1.0);
	// Time between two frames belongs to the second; marks after the end are ignored.
	timer.Mark(FrameWorkPhase::Tail,113.0);
	timer.Begin(115.0);
	CHECK(timer.End(8,116.0) && timer.Sample().milliseconds[0] == 3.0 && timer.Sample().Total() == 4.0);
	// An abandoned frame leaves nothing behind, not even a gap for the next one.
	timer.Begin(120.0); timer.Abort();
	CHECK(!timer.End(9,130.0));
	timer.Begin(500.0);
	CHECK(timer.End(10,501.0) && timer.Sample().Total() == 1.0);
}

int main() {
	TestThreshold();
	TestPrintLimit();
	TestRing();
	TestTimer();
	std::puts("hitch log: threshold against the median, print limit, ring order and frame phases passed");
}
