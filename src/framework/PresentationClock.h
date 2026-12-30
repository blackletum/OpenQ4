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
	void Reset() {
		valid = false;
		lastRead = (std::numeric_limits<int>::min)();
	}
	double SampleTimeMilliseconds() const { return lastObserved; }

	// For the drawing. hz: how often a new tic arrives, 62.5 at the normal pace.
	float Phase(int gameTime, int gameStep, double hz, double now, bool frozen) {
		if (!(hz > 0.0) || gameStep <= 0 || !std::isfinite(now)) {
			Reset();
			return 1.0f;
		}
		const double period = 1000.0 / hz;
		// Widen before subtracting: a map reset or signed game-clock wrap must
		// reseed transient presentation without overflowing authoritative time.
		const std::int64_t delta = std::int64_t(gameTime) - anchorGame;
		const double lost = LostTics(delta, gameStep, period, now);
		if (frozen || StartsOver(delta, gameStep, hz, now)) {
			if (delta < 0 || hz != rate) {	// a load
				lastRead = (std::numeric_limits<int>::min)();
			}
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
			// the phase at zero for 62.5 tics at 60 Hz. Only the
			// least lag of a whole window can be a boundary that really moved,
			// so only that much is made up, at most 1 ms a tick.
			anchorReal += lost * period;
			Follow(double(delta) / gameStep, period, now);
		}
		anchorGame = gameTime;
		lastObserved = now;
		rate = hz;
		step = gameStep;
		// An unchanged tick saturates, even after a long stall. Re-anchoring it
		// periodically would make paused movers cycle between their two poses.
		return frozen ? 1.0f : float(PhaseAt(now, anchorReal, period));
	}

	// For the drawing of a network game. The server steers when a client's tics fall
	// due, and a long frame cuts it, so nothing here can predict them from a clock.
	// ownTime is the game time that schedule has reached, whatever moved it
	// (idNetworkSystem::PresentationGameTime): a tic runs when it passes a multiple of
	// gameStep. All that is left to learn is how long after that the drawing first sees
	// the tic, so no long frame, replay or correction starts this clock over.
	float NetworkPhase(int gameTime, int gameStep, double ownTime) {
		if (gameStep <= 0 || !std::isfinite(ownTime)) {
			Reset();
			return 1.0f;
		}
		const std::int64_t delta = std::int64_t(gameTime) - anchorGame;
		if (!valid || rate != 0.0 || (delta != 0 && ownTime - (anchorReal + double(delta)) > LOST_MSEC)) {
			anchorReal = ownTime;
			lastMaterial = gameTime;
			lastPhase = 0.0;
			valid = true;
			RestartLagWindow();
		} else if (delta != 0) {
			if (delta < 0) {	// a client that ran too far ahead of its server, or a new map
				lastMaterial = gameTime;
				lastRead = (std::numeric_limits<int>::min)();
			}
			if (delta < 0 || delta > std::int64_t(gameStep) * int(LAG_WINDOW_TICKS)) {
				RestartLagWindow();	// a jump, not a window's worth of tics that were seen
			}
			Follow(double(delta) / gameStep, gameStep, ownTime);
		}
		// A correction takes back time already drawn: hold the picture then, rather
		// than run it backwards.
		const double phase = (std::max)(delta != 0 ? 0.0 : lastPhase, PhaseAt(ownTime, anchorReal, gameStep));
		anchorGame = gameTime;
		lastObserved = ownTime;
		lastPhase = phase;
		rate = 0.0;	// no clock's: Phase and this never go on from each other
		return float(phase);
	}

	float ReadNetwork(int gameTime, int gameStep, double ownTime) const {
		if (gameStep <= 0 || !std::isfinite(ownTime)) {
			return 1.0f;
		}
		const std::int64_t delta = std::int64_t(gameTime) - anchorGame;
		if (!valid) {
			return 0.0f;
		}
		return float((std::max)(delta != 0 ? 0.0 : lastPhase, PhaseAt(ownTime, anchorReal + double(delta), gameStep)));
	}

	// The phase at a moment that is not the drawing's, which must not teach the clock
	// anything: the first observation of a tic is what it believes. The game asks
	// inside a tic too, and where a driver waits for V-Sync before the scene is
	// sampled, that is 13 ms before the drawing sees the tic. Every tic then seemed to
	// be that much earlier than it was drawn, and the picture stood at the newest one.
	float Read(int gameTime, int gameStep, double hz, double now, bool frozen) const {
		if (frozen || !(hz > 0.0) || gameStep <= 0 || !std::isfinite(now)) {
			return 1.0f;
		}
		const std::int64_t delta = std::int64_t(gameTime) - anchorGame;
		if (StartsOver(delta, gameStep, hz, now)) {
			return 0.0f;	// as the next drawing will
		}
		const double period = 1000.0 / hz;
		const double boundary = anchorReal + (double(delta) / gameStep + LostTics(delta, gameStep, period, now)) * period;
		return float(PhaseAt(now, boundary, period));
	}

	int MaterialTime(int gameTime, int gameStep, float phase) {
		lastMaterial = (std::max)((std::max)(lastMaterial, lastRead), MaterialAt(gameTime, gameStep, phase));
		return lastMaterial;
	}

	// The same for a phase that was only read. Neither runs behind a time the other
	// has given. One more than a tic ahead is from before a load, which only the next
	// drawing notices.
	int ReadMaterialTime(int gameTime, int gameStep, float phase) {
		const std::int64_t newest = std::int64_t(gameTime) + gameStep;
		int material = MaterialAt(gameTime, gameStep, phase);
		if (lastMaterial <= newest) {
			material = (std::max)(material, lastMaterial);
		}
		if (lastRead <= newest) {
			material = (std::max)(material, lastRead);
		}
		return lastRead = material;
	}

private:
	// The tics whose least lag counts as a boundary that moved. Half a second: longer
	// than the 0.4 s beat between 60 Hz and 62.5 tics.
	static constexpr double LAG_WINDOW_TICKS = 32.0;

	// No frame in play takes this long. In a network game the time itself has moved
	// then: the millisecond clock behind it wraps after 24 days.
	static constexpr double LOST_MSEC = 1000.0;

	// The most tics the campaign runs in one frame, and drops the rest
	// (idSessionLocal::Frame).
	static constexpr int MOST_TICS = 10;

	bool StartsOver(std::int64_t delta, int gameStep, double hz, double now) const {
		if (!valid || hz != rate || gameStep != step || delta < 0 || now < lastObserved) {
			return true;
		}
		const double period = 1000.0 / hz;
		return (delta > std::int64_t(gameStep) * 4 || (delta > 0 && now - anchorReal > period * 4)) &&
			!OneLongFrame(delta, gameStep, period, now);
	}

	// A long frame in play brings its tics late, but their beat goes on: real time and
	// the game have still moved together. Starting over there put the beat at that frame
	// for the half second a window takes, up to a tic off.
	bool OneLongFrame(std::int64_t delta, int gameStep, double period, double now) const {
		const double late = now - anchorReal - (double(delta) / gameStep + LostTics(delta, gameStep, period, now)) * period;
		return lastObserved - anchorReal <= period * 4 && late < period * 2;
	}

	// The tics a frame was too long for. The campaign's scheduler keeps its beat, so
	// they are whole ones; within a millisecond of one, it is one.
	double LostTics(std::int64_t delta, int gameStep, double period, double now) const {
		if (delta != std::int64_t(gameStep) * MOST_TICS || now - lastObserved > LOST_MSEC) {
			return 0.0;
		}
		return (std::max)(0.0, std::floor((now - anchorReal + 1.0) / period) - MOST_TICS);
	}

	static int MaterialAt(int gameTime, int gameStep, float phase) {
		const int offset = int((std::max)(0.0, (std::min)(double(gameStep), double(phase) * gameStep)));
		const std::int64_t candidate = std::int64_t(gameTime) + offset;
		return int((std::min)(candidate, std::int64_t((std::numeric_limits<int>::max)())));
	}

	// A tic, or several, that a drawing sees for the first time.
	void Follow(double ticks, double period, double now) {
		anchorReal += ticks * period;
		const double late = now - anchorReal;
		if (late <= 0.0) {
			anchorReal = now;
			RestartLagWindow();
			return;
		}
		leastLate = (std::min)(leastLate, late);
		lagTicks += std::fabs(ticks);
		if (lagTicks >= LAG_WINDOW_TICKS) {
			owedLag = leastLate;
			leastLate = (std::numeric_limits<double>::max)();
			lagTicks = 0.0;
		}
		const double creep = (std::min)(owedLag, 1.0);
		anchorReal += creep;
		owedLag -= creep;
	}

	static double PhaseAt(double now, double boundary, double period) {
		return (std::max)(0.0, (std::min)(1.0, (now - boundary) / period));
	}

	void RestartLagWindow() {
		leastLate = (std::numeric_limits<double>::max)();
		lagTicks = owedLag = 0.0;
	}

	bool valid = false;
	int anchorGame = 0, lastMaterial = 0, step = 0;
	int lastRead = (std::numeric_limits<int>::min)();
	double anchorReal = 0.0, lastObserved = 0.0, rate = 0.0;
	double leastLate = 0.0, lagTicks = 0.0, owedLag = 0.0;
	double lastPhase = 0.0;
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
