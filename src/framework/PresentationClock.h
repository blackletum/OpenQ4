// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace openq4 {

// Draw-only clock policy shared by SP and MP. None of this state is serialized,
// transmitted, or used to schedule simulation. The input clock is monotonic ms
// with fractional precision, NOT Sys_Milliseconds or an OpenXR XrTime.
class PresentationClock {
public:
	// Half a second: longer than the 0.4 s beat between 60 Hz and 62.5 tics.
	static constexpr double LAG_WINDOW_TICKS = 32.0;

	void Reset() { valid = false; }
	double SampleTimeMilliseconds() const { return lastObserved; }

	// hz: how often a new tic arrives, which is 62.5 in the campaign. lagWindow: the
	// tics whose least lag counts as a boundary that moved. 0 makes up to 1 ms of
	// any lag on every tic, which network games still do until their own change.
	float Phase(int gameTime, int gameStep, double hz, double now, bool frozen, double lagWindow = LAG_WINDOW_TICKS) {
		if (!(hz > 0.0) || gameStep <= 0 || !std::isfinite(now)) {
			Reset();
			return 1.0f;
		}
		const double period = 1000.0 / hz;
		// Widen before subtracting: a map reset or signed game-clock wrap must
		// reseed transient presentation without overflowing authoritative time.
		const std::int64_t delta = std::int64_t(gameTime) - anchorGame;
		if (!valid || frozen || hz != rate || gameStep != step || delta < 0 ||
			delta > std::int64_t(gameStep) * 4 || now < lastObserved ||
			(delta > 0 && now - anchorReal > period * 4)) {
			anchorReal = now;
			lastMaterial = gameTime;
			valid = true;
			RestartLagWindow();
		} else if (delta > 0) {
			// Predict the boundary, rather than stamping the late draw time onto
			// every tick. An early observation corrects immediately. A late one
			// is normal: a draw sees a tic up to a frame after it ran, and that
			// lag sweeps through its range whenever the display's rate is not a
			// multiple of the tics'. Following it bent every motion, and held
			// the phase at zero for the campaign's 62.5 tics at 60 Hz. Only the
			// least lag of a whole window can be a boundary that really moved,
			// so only that much is made up, at most 1 ms a tick.
			const double ticks = double(delta) / gameStep;
			anchorReal += ticks * period;
			const double late = now - anchorReal;
			if (late <= 0.0) {
				anchorReal = now;
				RestartLagWindow();
			} else {
				leastLate = (std::min)(leastLate, late);
				lagTicks += ticks;
				if (lagTicks >= lagWindow) {
					owedLag = leastLate;
					leastLate = (std::numeric_limits<double>::max)();
					lagTicks = 0.0;
				}
				const double creep = (std::min)(owedLag, 1.0);
				anchorReal += creep;
				owedLag -= creep;
			}
		}
		anchorGame = gameTime;
		lastObserved = now;
		rate = hz;
		step = gameStep;
		// An unchanged tick saturates, even after a long stall. Re-anchoring it
		// periodically would make paused movers cycle between their two poses.
		return frozen ? 1.0f : float((std::max)(0.0, (std::min)(1.0, (now - anchorReal) / period)));
	}

	int MaterialTime(int gameTime, int gameStep, float phase) {
		const int offset = int((std::max)(0.0, (std::min)(double(gameStep), double(phase) * gameStep)));
		const std::int64_t candidate = std::int64_t(gameTime) + offset;
		const int bounded = int((std::min)(candidate, std::int64_t((std::numeric_limits<int>::max)())));
		lastMaterial = (std::max)(lastMaterial, bounded);
		return lastMaterial;
	}

private:
	void RestartLagWindow() {
		leastLate = (std::numeric_limits<double>::max)();
		lagTicks = owedLag = 0.0;
	}

	bool valid = false;
	int anchorGame = 0, lastMaterial = 0, step = 0;
	double anchorReal = 0.0, lastObserved = 0.0, rate = 0.0;
	double leastLate = 0.0, lagTicks = 0.0, owedLag = 0.0;
};

// Host-clock frame delta for smooth turning. Predicted XR display time stays
// in the runtime's domain and is used only for locating/submitting poses.
class PresentationFrameDelta {
public:
	void Reset() { valid = false; }
	float Sample(double ticks, double frequency) {
		if (!(frequency > 0.0) || !std::isfinite(frequency) || !std::isfinite(ticks)) {
			Reset();
			return 0.0f;
		}
		const double seconds = valid && frequency == rate ? (ticks - previous) / frequency : 0.0;
		previous = ticks;
		rate = frequency;
		valid = true;
		return float((std::max)(0.0, (std::min)(0.1, seconds)));
	}
private:
	bool valid = false;
	double previous = 0.0, rate = 0.0;
};

} // namespace openq4
