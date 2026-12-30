// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#include "src/framework/PresentationClock.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #value); std::exit(1); } } while (0)

static bool Near(double a, double b, double epsilon = 0.00001) { return std::abs(a - b) < epsilon; }

static void Boundaries() {
	openq4::PresentationClock clock;
	CHECK(clock.Phase(0, 16, 60, 0.0, false) == 0.0f);
	CHECK(Near(clock.Phase(0, 16, 60, 0.125, false), 0.0075));
	CHECK(Near(clock.Phase(0, 16, 60, 0.250, false), 0.015));
	CHECK(Near(clock.Phase(0, 16, 60, 16.0, false), 0.96));
	CHECK(clock.Phase(0, 16, 60, 16.6666666667, false) == 1.0f);
	CHECK(clock.Phase(16, 16, 60, 16.6666666667, false) < 0.00001f);
	CHECK(Near(clock.Phase(16, 16, 60, 25.0, false), 0.5));
	// Missed draws/catch-up advance the predicted boundary by game steps.
	CHECK(clock.Phase(64, 16, 60, 1000.0 / 15, false) < 0.00001f);
	CHECK(Near(clock.Phase(64, 16, 60, 75.0, false), 0.5));
	CHECK(clock.Phase(64, 16, 60, 100000.0, false) == 1.0f);
	CHECK(clock.Phase(64, 16, 60, 100001.0, false) == 1.0f);
	CHECK(clock.Phase(80, 16, 60, 100002.0, false) == 0.0f);
	// A slow-time step/rate change and backwards host clock reseed safely.
	CHECK(clock.Phase(88, 8, 60, 100010.0, false) == 0.0f);
	CHECK(Near(clock.Phase(88, 8, 60, 100018.3333333, false), 0.5));
	CHECK(clock.Phase(96, 8, 120, 100020.0, false) == 0.0f);
	CHECK(clock.Phase(96, 8, 120, 10.0, false) == 0.0f);
	CHECK(clock.Phase(96, 8, 120, 12.0, true) == 1.0f);
	CHECK(clock.Phase(96, 8, 120, 200.0, true) == 1.0f);
	CHECK(clock.Phase(104, 8, 120, 208.3333333, false) < 0.00001f);
	CHECK(clock.Phase(0, 16, 60, 220.0, false) == 0.0f); // restore/map
	clock.Reset();
	CHECK(clock.Phase(0, 16, 60, 230.0, false) == 0.0f);
	CHECK(clock.Phase(0, 16, 0, 230.0, false) == 1.0f);
	CHECK(clock.Phase(0, 0, 60, 230.0, false) == 1.0f);
	CHECK(clock.Phase(0, 16, 60, std::numeric_limits<double>::quiet_NaN(), false) == 1.0f);
}

static void WrapAndMapping() {
	openq4::PresentationClock clock;
	const int maximum = (std::numeric_limits<int>::max)();
	const int minimum = (std::numeric_limits<int>::min)();
	const double now = 4294967296.0; // beyond a wrapping 32-bit ms clock
	CHECK(clock.Phase(maximum - 7, 16, 60, now, false) == 0.0f);
	CHECK(Near(clock.Phase(maximum - 7, 16, 60, now + 8.3333333, false), 0.5));
	CHECK(clock.MaterialTime(maximum - 7, 16, 1.0f) == maximum);
	CHECK(clock.Phase(minimum + 8, 16, 60, now + 16.6666667, false) == 0.0f);
	CHECK(clock.MaterialTime(minimum + 8, 16, 0.5f) == minimum + 16);
	CHECK(Near(clock.Phase(minimum + 8, 16, 60, now + 25.0, false), 0.5));
	clock.Reset();
	clock.Phase(100, 16, 60, 0, false);
	CHECK(clock.MaterialTime(100, 16, 0.5f) == 108);
	CHECK(clock.MaterialTime(100, 16, 0.1f) == 108); // no backwards effects
	CHECK(clock.MaterialTime(100, 16, 1.0f) == 116);
	clock.Phase(0, 16, 60, 10, false);
	CHECK(clock.MaterialTime(0, 16, 0) == 0);
}

static void LongRunAndCaps() {
	openq4::PresentationClock clock;
	// The campaign: a tic every 16 ms, 62.5 a second.
	for (int tick = 0; tick < 1000000; ++tick) {
		CHECK(clock.Phase(tick * 16, 16, 62.5, tick * 16.0, false) == 0.0f);
		CHECK(clock.Phase(tick * 16, 16, 62.5, tick * 16.0 + 4.0, false) == 0.25f);
	}
	clock.Reset();
	for (int tick = 0; tick < 1000000; ++tick) {
		const double boundary = tick * (1000.0 / 60);
		CHECK(clock.Phase(tick * 16, 16, 60, boundary, false) < 0.00001f);
		CHECK(Near(clock.Phase(tick * 16, 16, 60, boundary + 4.1666666667, false), 0.25));
		// Exact network frame deadlines alternate 16/17; the game step stays 16.
		const std::int64_t scheduled = std::int64_t(tick) * 1000 / 60;
		const std::int64_t next = std::int64_t(tick + 1) * 1000 / 60;
		CHECK(next - scheduled == 16 || next - scheduled == 17);
	}
	for (int cap : {30, 60, 120, 144, 165, 240, 360, 997}) {
		clock.Reset();
		int previousTick = -1;
		float previousPhase = 0;
		// A deterministic authoritative command/event ledger is produced only
		// by ticks. Arbitrarily many presentation samples may read that state.
		std::vector<int> events;
		for (int frame = 0; frame <= cap * 30; ++frame) {
			const double jitter = frame % 7 == 0 ? 0.17 : 0.0;
			const double now = frame * 1000.0 / cap + jitter;
			const int tick = int(std::floor(now * 60.0 / 1000.0 + 1e-9));
			for (int next = previousTick + 1; next <= tick; ++next) events.push_back(next * 16);
			const int authoritative = tick * 16;
			const float phase = clock.Phase(authoritative, 16, 60, now, false);
			CHECK(phase >= 0 && phase <= 1);
			if (tick == previousTick) CHECK(phase >= previousPhase);
			CHECK(clock.MaterialTime(authoritative, 16, phase) <= authoritative + 16);
			CHECK(authoritative == tick * 16);
			previousTick = tick;
			previousPhase = phase;
		}
		CHECK(events.size() == 1801);
		for (int i = 0; i < int(events.size()); ++i) CHECK(events[i] == i * 16);
	}
}

// A body moving steadily must be drawn moving steadily, whatever the display's
// rate. Each draw sees the tics that ran before it, so it sees a tic late by a
// lag that sweeps from nothing to a frame.
static void SteadyMotion() {
	for (double rate : {60.0, 62.5}) {
		for (double display : {50.0, 60.0, 72.0, 75.0, 90.0, 120.0, 144.0, 165.0, 240.0, 360.0}) {
			openq4::PresentationClock clock;
			const double frame = 1000.0 / display;
			double previous = 0;
			for (int i = 0; i < int(display * 20); ++i) {
				const double now = i * frame + 0.3;
				const int game = int(std::floor(now * rate / 1000.0)) * 16;
				const double shown = game - 16 + 16.0 * clock.Phase(game, 16, rate, now, false);
				if (i > int(display * 2)) CHECK(std::abs(shown - previous - 16.0 * rate * frame / 1000.0) < 1.0);
				previous = shown;
			}
		}
	}
	// A schedule that really moved later is followed, 1 ms a tick at most.
	openq4::PresentationClock clock;
	const double period = 1000.0 / 60;
	for (int tick = 0; tick < 100; ++tick) clock.Phase(tick * 16, 16, 60, tick * period, false);
	float previous = 0;
	for (int tick = 100; tick < 164; ++tick) {
		const float phase = clock.Phase(tick * 16, 16, 60, tick * period + 10.0, false);
		CHECK(tick == 100 || (phase <= previous + 0.00001f && phase >= previous - 0.0601f));
		previous = phase;
	}
	CHECK(previous < 0.00001f);
}

// No lag seen before a break may bend what is drawn after it: from the first
// sample on, the clock answers as one that never ran before. Each case leaves
// a window begun and a correction half made up.
static void Discontinuities() {
	enum { Load, Restore, LongStall, CatchUp, Pause, MatchRate, SlowMotion, Cases };
	for (int kind = 0; kind < Cases; ++kind) {
		openq4::PresentationClock used, fresh;
		const double period = 1000.0 / 60;
		double now = 0;
		int game = 0;
		for (int tick = 0; tick < 40; ++tick) {
			now = tick * period + (tick < 4 ? 0.0 : 9.0);
			game = tick * 16;
			used.Phase(game, 16, 60, now, false);
		}
		const double lagging = used.Phase(game, 16, 60, now, false);
		CHECK(lagging > 0.01 && lagging < 0.5); // the correction is under way
		int step = 16;
		double rate = 60;
		switch (kind) {
			case Load: used.Reset(); game = 0; now += 4000; break;			// map change
			case Restore: game = 160; now += 900; break;				// a save from earlier
			case LongStall: game += 16; now += 3000; break;				// vid_restart: no tics, then one
			case CatchUp: game += 10 * 16; now += 10 * period; break;		// more than the four it follows
			case Pause:								// the menu, held on one tic
				for (int i = 0; i < 90; ++i) { now += 7; CHECK(used.Phase(game, 16, 60, now, true) == 1.0f); }
				break;
			case MatchRate: rate = 62.5; game += 16; now += period; break;		// a match, then the campaign
			case SlowMotion: step = 8; game += 8; now += period; break;
		}
		for (int i = 0; i < 400; ++i) {
			const double tic = 1000.0 / rate;
			const double at = now + i * 6.9444;
			const int shown = game + int(std::floor(i * 6.9444 / tic)) * step;
			CHECK(used.Phase(shown, step, rate, at, false) == fresh.Phase(shown, step, rate, at, false));
		}
	}
	// A stall that loses no tic keeps the boundary: the next tic is on time.
	openq4::PresentationClock clock;
	for (int tick = 0; tick < 40; ++tick) clock.Phase(tick * 16, 16, 60, tick * 1000.0 / 60, false);
	CHECK(clock.Phase(43 * 16, 16, 60, 43 * 1000.0 / 60, false) < 0.00001f);
	CHECK(Near(clock.Phase(43 * 16, 16, 60, 43 * 1000.0 / 60 + 8.3333333, false), 0.5));
}

// What frame pacing looks like from inside, as traced (#315). A tic runs before
// the scene is sampled. Without V-Sync a frame is shown once it is ready. V-Sync
// may be waited for inside the swap, or by the first draw call after it: usually
// before the sample, sometimes after.
enum Pacing { Cap, VSyncInSwap, VSyncInDraw };

struct Frames {
	std::uint32_t state = 7;
	Pacing pacing;
	double interval, grid = 0, ready = 0, start = 0, now = 0, shown = 0;
	int seen = 0;		// the newest tic this frame's scene has

	Frames(Pacing p, double hz) : pacing(p), interval(1000.0 / hz) {}
	double Unit() {
		state = state * 1664525u + 1013904223u;
		return double(state >> 8) / double(1u << 24);
	}
	void Next() {
		grid += interval;
		start = pacing == Cap ? (std::max)(ready, grid) + 0.02 * Unit() : ready;
		const int tic = int(start / 16.0);
		now = start + (tic > seen ? 0.6 + 1.2 * Unit() * Unit() : 0.06);
		seen = tic;
		const double draw = 2.0 + 0.8 * Unit();
		if (pacing == VSyncInDraw && Unit() < 0.92) now = (std::max)(now, grid + 0.1 * Unit());
		ready = now + draw;
		shown = pacing == Cap ? ready : grid + interval;
		if (pacing != Cap) ready = (std::max)(ready, grid + (pacing == VSyncInDraw ? draw : 0.1 * Unit()));
	}
};

// Network games draw as they did before #315: any lag of a tic is followed by up
// to 1 ms. This is that rule, kept as it was.
struct NetworkClockBefore {
	bool valid = false;
	int anchorGame = 0;
	double anchorReal = 0, lastObserved = 0;
	float Phase(int gameTime, int gameStep, int hz, double now) {
		const double period = 1000.0 / hz;
		const std::int64_t delta = std::int64_t(gameTime) - anchorGame;
		if (!valid || delta < 0 || delta > std::int64_t(gameStep) * 4 || now < lastObserved ||
			(delta > 0 && now - anchorReal > period * 4)) {
			anchorReal = now;
			valid = true;
		} else if (delta > 0) {
			anchorReal += (double(delta) / gameStep) * period;
			anchorReal += (std::min)(now - anchorReal, 1.0);
		}
		anchorGame = gameTime;
		lastObserved = now;
		return float((std::max)(0.0, (std::min)(1.0, (now - anchorReal) / period)));
	}
};

static void NetworkGamesDrawAsBefore() {
	for (double hz : {30.0, 60.0, 75.0, 120.0, 144.0, 240.0, 333.0}) {
		openq4::PresentationClock clock;
		NetworkClockBefore before;
		Frames frames(Cap, hz);
		bool differs = false;
		for (int i = 0; i < 20000; ++i) {
			frames.Next();
			if (i % 5000 == 4999) frames.grid += 40 + i / 50;	// stalls, short and long
			const int game = int(frames.now * 60 / 1000) * 16;
			const float expected = before.Phase(game, 16, 60, frames.now);
			CHECK(std::abs(clock.Phase(game, 16, 60, frames.now, false, 0) - expected) < 1e-5f);
			static openq4::PresentationClock campaign;
			differs |= std::abs(campaign.Phase(game, 16, 60, frames.now, false) - expected) > 0.01f;
		}
		CHECK(differs || hz <= 60);
	}
}

static void XRDelta() {
	openq4::PresentationFrameDelta delta;
	CHECK(delta.Sample(1000000, 1000000) == 0);
	CHECK(Near(delta.Sample(1000125, 1000000), 0.000125));
	CHECK(Near(delta.Sample(3000000, 1000000), 0.1));
	CHECK(delta.Sample(1, 1000000) == 0); // reset/wrap
	CHECK(delta.Sample(2, 0) == 0);
	CHECK(delta.Sample(2, 1000000) == 0);
	delta.Reset();
	CHECK(delta.Sample(10000, 1000000) == 0);
	CHECK(delta.Sample(10001, 1000) == 0); // frequency discontinuity
}

int main() {
	Boundaries(); WrapAndMapping(); LongRunAndCaps(); SteadyMotion(); Discontinuities(); NetworkGamesDrawAsBefore(); XRDelta();
	std::puts("presentation clock: fractional phase, clocks, caps, steady motion, network games, breaks, jitter, catch-up, pause, reset, wrap and XR deltas passed");
}
