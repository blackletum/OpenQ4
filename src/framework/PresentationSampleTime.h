// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace openq4 {

// The time a frame samples motion at (#315). A frame that is shown as soon as it
// is ready is late by whatever its tic took, so its motion belongs at the moment
// the scene is prepared: the clock, read there. Under V-Sync the display spaces
// the frames instead. A tic then delays nothing that is seen, and a driver may
// wait before the sample in one frame and after it in the next. Read there, the
// clock puts all of that into the motion, so the sample follows the frame starts
// at their usual distance, which leaves drawn poses as old as they were.
class PresentationSampleTime {
public:
	void Reset() { valid = false; }

	// Once a frame, when the limiter releases it. Monotonic milliseconds; the
	// refreshes V-Sync waits for, 0 without V-Sync or with a variable rate; and the
	// display's rate, 0 when unknown.
	void BeginFrame(double start, int swapInterval, double refreshHz) {
		if (!valid || !std::isfinite(start) || start <= lastStart) {
			valid = std::isfinite(start);
			planned = lastStart = lastAsked = start;
			interval = distance = share = 0.0;
			lastSample = -(std::numeric_limits<double>::max)();
			strayed = 0;
			measured = 0;
			return;
		}
		// The game asks inside a tic as well. The last time it did was for the
		// picture, and the mean of those distances is over about 32 frames.
		if (lastAsked > lastStart) {
			const double behind = interval > 0.0 ? (std::min)(interval, lastAsked - lastStart) : lastAsked - lastStart;
			measured = (std::min)(measured + 1, 32);
			distance += (behind - distance) / measured;
		}
		const double elapsed = start - lastStart;
		const double error = start - (planned + interval);
		lastStart = lastAsked = start;
		if (std::fabs(error) > interval * 0.5) {
			// A missed frame, a stall, a load: go to where the frame is. A long frame
			// empties the driver's queue, so the next start right behind it, until the
			// display spaces them again, and the rate is what it was. Four running, it
			// has changed and has to prove itself.
			planned = start;
			if (strayed >= 3 || interval <= 0.0) {
				interval = elapsed;
				share = 0.0;
				measured = 0;
			}
			++strayed;
		} else {
			strayed = 0;
			planned += interval + error * FOLLOW;
			interval += error * FOLLOW_RATE;
			// Smooth, but never far from the frame itself.
			const double reach = (std::min)(REACH, interval * 0.25);
			planned = (std::max)(start - reach, (std::min)(start + reach, planned));
		}
		// Changing over by degrees leaves no step in the motion.
		share += DisplaySpacesFrames(swapInterval, refreshHz) ? SHARE_STEP : -SHARE_STEP;
		share = (std::max)(0.0, (std::min)(1.0, share));
	}

	// The time to sample at when asked now: now itself, or the same time for the
	// whole frame once the display spaces the frames. Never runs backwards.
	double Sample(double now) {
		if (!valid || !std::isfinite(now)) {
			return now;
		}
		lastAsked = now;
		lastSample = (std::max)(lastSample, now + share * (planned + distance - now));
		return lastSample;
	}

private:
	// V-Sync being on is not enough: below the refresh rate a cap or the work may
	// space the frames, and a display with an unannounced variable rate then shows
	// them when they are ready. Only frames at the very rate V-Sync allows are
	// spaced by the display. Variable-rate caps stay further below it than this.
	bool DisplaySpacesFrames(int swapInterval, double refreshHz) const {
		if (!(refreshHz > 0.0)) {
			return false;
		}
		const double refreshes = interval * refreshHz / 1000.0;
		const double whole = std::round(refreshes);
		return whole >= 1.0 && whole <= std::abs(swapInterval) && std::fabs(refreshes - whole) < whole * 0.005;
	}

	// A fifth of an error a frame evens out a millisecond of jitter and still
	// closes on a new rate within about ten frames.
	static constexpr double FOLLOW = 0.2;
	static constexpr double FOLLOW_RATE = 0.02;
	static constexpr double REACH = 2.0;
	static constexpr double SHARE_STEP = 1.0 / 32.0;

	bool valid = false;
	int measured = 0, strayed = 0;
	double planned = 0.0, lastStart = 0.0, interval = 0.0, share = 0.0;
	double distance = 0.0, lastAsked = 0.0, lastSample = 0.0;
};

} // namespace openq4
