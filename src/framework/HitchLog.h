// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#ifndef OPENQ4_HITCH_LOG_H
#define OPENQ4_HITCH_LOG_H

#include <algorithm>
#include <array>
#include <cmath>

#include "FrameWorkProfile.h"

namespace openq4 {

// com_hitchLog: which frames count as a hitch, how often one is printed, and
// the last few for listHitches. Nothing here allocates, prints or reads a
// clock, so tools/tests/native/HitchLogTest.cpp exercises it directly.

// A hitch is a frame longer than two refreshes of a 60 Hz display that also
// stands out from the frames before it: a game that runs at 20 fps throughout
// is slow, not hitching.
constexpr double HITCH_MIN_MSEC = 33.0;
constexpr double HITCH_MEDIAN_FACTOR = 3.0;
// Shorter ones, felt as a rough fight rather than seen as a freeze.
constexpr double HITCH_SHORT_MIN_MSEC = 16.0;
constexpr double HITCH_SHORT_MEDIAN_FACTOR = 2.0;
constexpr double HITCH_PRINT_INTERVAL_MSEC = 1000.0;
constexpr int HITCH_HISTORY_FRAMES = 63;
constexpr int HITCH_RING_FRAMES = 32;

enum HitchKind {
	HITCH_NONE = 0,
	HITCH_SHORT,
	HITCH_LONG
};

class HitchDetector {
public:
	// A level load says nothing about the frames that follow it.
	void Reset() { count = next = 0; }

	// Adds one complete frame and says whether it was a hitch, judged against
	// the frames before it. The median is only computed for a long frame.
	HitchKind Add( double totalMsec ) {
		if ( !std::isfinite( totalMsec ) || totalMsec < 0.0 ) {
			return HITCH_NONE;
		}
		HitchKind hitch = HITCH_NONE;
		typicalMsec = 0.0;
		if ( totalMsec > HITCH_SHORT_MIN_MSEC ) {
			typicalMsec = Median();
			if ( totalMsec > HITCH_MIN_MSEC && totalMsec > typicalMsec * HITCH_MEDIAN_FACTOR ) {
				hitch = HITCH_LONG;
			} else if ( count > 0 && totalMsec > typicalMsec * HITCH_SHORT_MEDIAN_FACTOR ) {
				hitch = HITCH_SHORT;
			}
		}
		history[ next ] = totalMsec;
		next = ( next + 1 ) % HITCH_HISTORY_FRAMES;
		count = count < HITCH_HISTORY_FRAMES ? count + 1 : count;
		return hitch;
	}

	// The median the last long frame was judged against; 0 without history.
	double TypicalMsec() const { return typicalMsec; }

private:
	double Median() const {
		if ( count <= 0 ) {
			return 0.0;
		}
		std::array<double, HITCH_HISTORY_FRAMES> sorted = history;
		const auto middle = sorted.begin() + count / 2;
		std::nth_element( sorted.begin(), middle, sorted.begin() + count );
		return *middle;
	}

	std::array<double, HITCH_HISTORY_FRAMES> history{};
	int count = 0;
	int next = 0;
	double typicalMsec = 0.0;
};

// At most one printed line in HITCH_PRINT_INTERVAL_MSEC. Taking a turn tells
// how many hitches went unprinted since the last one that was.
class HitchPrintLimiter {
public:
	bool Take( double nowMsec, int &unprinted ) {
		if ( printed && nowMsec >= lastMsec && nowMsec - lastMsec < HITCH_PRINT_INTERVAL_MSEC ) {
			++skipped;
			return false;
		}
		printed = true;
		lastMsec = nowMsec;
		unprinted = skipped;
		skipped = 0;
		return true;
	}

private:
	bool printed = false;
	double lastMsec = 0.0;
	int skipped = 0;
};

template<class Record>
class HitchRing {
public:
	void Add( const Record &record ) {
		records[ next ] = record;
		next = ( next + 1 ) % HITCH_RING_FRAMES;
		count = count < HITCH_RING_FRAMES ? count + 1 : count;
	}
	int Num() const { return count; }
	// 0 is the oldest record kept
	const Record &operator[]( int index ) const {
		return records[ ( next - count + index + HITCH_RING_FRAMES ) % HITCH_RING_FRAMES ];
	}

private:
	std::array<Record, HITCH_RING_FRAMES> records{};
	int count = 0;
	int next = 0;
};

// One frame's phases, always on: Common marks them on the same clock readings
// FrameWorkProfile takes, without its capture.
class HitchFrameTimer {
public:
	void Begin( double nowMsec ) {
		sample = FrameWorkSample();
		sample.startMs = nowMsec;
		sample.milliseconds[ 0 ] = previousEnd >= 0.0 && nowMsec > previousEnd ? nowMsec - previousEnd : 0.0;
		last = nowMsec;
		open = true;
	}
	void Mark( FrameWorkPhase phase, double nowMsec ) {
		if ( !open ) {
			return;
		}
		if ( nowMsec > last ) {
			sample.milliseconds[ static_cast<int>( phase ) ] += nowMsec - last;
			last = nowMsec;
		}
	}
	// False for a frame that was abandoned part way.
	bool End( int frame, double nowMsec ) {
		if ( !open ) {
			return false;
		}
		Mark( FrameWorkPhase::Tail, nowMsec );
		sample.frame = frame;
		previousEnd = last;
		open = false;
		return true;
	}
	void Abort() {
		open = false;
		previousEnd = -1.0;
	}
	const FrameWorkSample &Sample() const { return sample; }

private:
	FrameWorkSample sample;
	double last = 0.0;
	double previousEnd = -1.0;
	bool open = false;
};

}	// namespace openq4

#endif
