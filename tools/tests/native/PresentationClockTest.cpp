// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#include "src/framework/PresentationClock.h"
#include "src/framework/PresentationSampleTime.h"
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
	enum { Load, Restore, LongStall, SkippedCutscene, SoundLoad, SlowLoad, Held, Pause, MatchRate, SlowMotion, Cases };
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
			case SkippedCutscene: game += 900 * 16; now += 30; break;		// tics that took no time
			case SoundLoad: game += 6 * 16; now += 400; break;			// the session skipped the others
			case SlowLoad: game += 10 * 16; now += 1500; break;			// too long for a frame in play
			case Held:								// drawn on and on without a tic
				for (int i = 0; i < 90; ++i) { now += 7; used.Phase(game, 16, 60, now, false); }
				game += 10 * 16;
				break;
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

// One long frame in play. The scheduler's beat goes on through it and the session runs
// the tics that fell due, ten at most, so the clock goes on too: from the first picture on
// a body is where it would have been without the long frame, less the tics that were lost.
static void LongFrames() {
	for (int length = 40; length <= 996; length += 4) {	// 250 images a second, each tic seen on time
		for (int from = 0; from < 16; from += 4) {
			openq4::PresentationClock clock;
			int now = 0, game = 0;
			for (; now < 800 + from; now += 4) clock.Phase(game = now / 16 * 16, 16, 62.5, now, false);
			now += length - 4;
			const int due = now / 16 - game / 16, lost = (std::max)(0, due - 10);
			for (int i = 0; i < 40; ++i, now += 4) {
				const int shown = (now / 16 - lost) * 16;
				const double phase = (now % 16) / 16.0;
				CHECK(clock.Read(shown, 16, 62.5, now, false) == float(phase));
				CHECK(clock.Phase(shown, 16, 62.5, now, false) == float(phase));
			}
		}
	}
	// A tic that is a fraction of a millisecond early for its beat is one all the same.
	openq4::PresentationClock clock;
	for (int tick = 0; tick < 40; ++tick) clock.Phase(tick * 16, 16, 62.5, tick * 16, false);
	CHECK(clock.Phase((39 + 10) * 16, 16, 62.5, (39 + 25) * 16 - 0.7, false) == 0.0f);
	CHECK(Near(clock.Phase((39 + 10) * 16, 16, 62.5, (39 + 25) * 16 + 7.3, false), 0.5));
	// Two long frames running: each is judged from the picture before it.
	for (int tick = 0; tick < 40; ++tick) clock.Phase(tick * 16, 16, 62.5, tick * 16, false);
	clock.Phase((39 + 10) * 16, 16, 62.5, (39 + 25) * 16 + 4, false);
	CHECK(Near(clock.Phase((39 + 20) * 16, 16, 62.5, (39 + 45) * 16 + 12, false), 0.75));
}

// What frame pacing looks like from inside, as traced (#315). A tic runs before
// the scene is sampled, and asks for the time itself. Without V-Sync a frame is
// shown once it is ready. V-Sync may be waited for inside the swap, or by the
// first draw call after it: usually before the sample, sometimes after.
enum Pacing { Cap, VSyncInSwap, VSyncInDraw };

struct Frames {
	std::uint32_t state = 7;
	Pacing pacing;
	double interval, grid = 0, ready = 0, start = 0, now = 0, shown = 0;
	int before = 0, seen = 0;	// the newest tic before this frame's own, and with them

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
		before = seen;
		seen = tic;
		const double draw = 2.0 + 0.8 * Unit();
		if (pacing == VSyncInDraw && Unit() < 0.92) now = (std::max)(now, grid + 0.1 * Unit());
		ready = now + draw;
		shown = pacing == Cap ? ready : grid + interval;
		if (pacing != Cap) ready = (std::max)(ready, grid + (pacing == VSyncInDraw ? draw : 0.1 * Unit()));
	}
};

// A body in steady motion: the spread of its drawn steps and the longest one, both
// against the mean step, and how far (ms, rms) it is from where it belongs when
// its frame is shown.
struct Motion { double spread, longest, age, error; };

static Motion Drawn(Pacing pacing, double hz, int swapInterval, double refreshHz) {
	Frames frames(pacing, hz);
	openq4::PresentationSampleTime sample;
	openq4::PresentationClock clock;
	std::vector<double> steps, off;
	double previous = 0, last = 0, age = 0;
	const int count = int(hz * 30);
	for (int i = 0; i < count; ++i) {
		frames.Next();
		sample.BeginFrame(frames.start, swapInterval, refreshHz);
		const double game = frames.seen * 16.0;
		for (int tic = frames.before + 1; tic <= frames.seen; ++tic) {
			const double asked = sample.Sample(frames.start + 0.2 * (tic - frames.before));
			CHECK(asked >= last);
			clock.Read(tic * 16, 16, 62.5, asked, false);
			last = asked;
		}
		const double at = sample.Sample(frames.now);
		CHECK(at >= last);
		last = at;
		const double drawn = game - 16.0 + 16.0 * clock.Phase(int(game), 16, 62.5, at, false);
		CHECK(drawn <= game);
		if (i > int(hz) * 2) {
			steps.push_back(drawn - previous);
			off.push_back(drawn - frames.shown);
			age += at - frames.now;
		}
		previous = drawn;
	}
	const auto spread = [](const std::vector<double>& v) {
		double mean = 0, squares = 0;
		for (double x : v) mean += x / double(v.size());
		for (double x : v) squares += (x - mean) * (x - mean);
		return std::sqrt(squares / double(v.size()));
	};
	const double mean = 1000.0 / hz;
	return { spread(steps) / mean, *std::max_element(steps.begin(), steps.end()) / mean, age / double(steps.size()), spread(off) };
}

static void SampleTimeFitsTheScreen() {
	// Below 62.5 frames a second some or all of them have more than one tic.
	for (double hz : {30.0, 40.0, 50.0}) {
		for (Pacing pacing : {VSyncInSwap, VSyncInDraw}) {
			const Motion read = Drawn(pacing, hz, 0, 0), even = Drawn(pacing, hz, 1, hz);
			CHECK(even.error < read.error * 0.5 && even.spread < read.spread * 0.5 && std::abs(even.age) < 0.03);
		}
	}
	for (double hz : {60.0, 75.0, 120.0, 144.0, 165.0, 240.0}) {
		for (Pacing pacing : {VSyncInSwap, VSyncInDraw}) {
			const Motion read = Drawn(pacing, hz, 0, 0), even = Drawn(pacing, hz, 1, hz);
			// The model bends steady motion as much as the traces did.
			CHECK(read.spread > (hz < 70 ? 0.02 : 0.04) && read.longest > 1.05);
			CHECK(even.error < read.error * 0.5);
			CHECK(even.spread < (pacing == VSyncInDraw ? 0.025 : 0.005));
			CHECK(even.longest < (pacing == VSyncInDraw ? 1.25 : 1.05));
			CHECK(std::abs(even.age) < 0.03);	// the picture is as old as it was
			// Every second refresh, and a rate the driver reports a little off.
			CHECK(Drawn(pacing, hz, 2, hz * 2).error < read.error * 0.5);
			CHECK(Drawn(pacing, hz, 1, hz * 1.001).error < read.error * 0.5);
		}
		// Frames shown when they are ready belong at the clock's own time: without
		// V-Sync, under a cap below the refresh rate, which may be a variable one,
		// and when the display's rate is not known.
		const Motion ready = Drawn(Cap, hz, 0, hz);
		CHECK(ready.age == 0);
		for (const Motion& same : {Drawn(Cap, hz, 1, 0), Drawn(Cap, hz, 1, hz * 2),
				Drawn(Cap, hz, 1, hz + 3), Drawn(Cap, hz, 1, hz * 1.0084)}) {
			CHECK(same.age == 0 && same.error == ready.error && same.spread == ready.spread);
		}
	}
}

// With V-Sync the sample follows the frames, and after any break it is where the
// frame is, at once.
static void SampleTimeFollows() {
	openq4::PresentationSampleTime sample;
	CHECK(sample.Sample(5.0) == 5.0);	// no frame yet
	double start = 1000, last = 0;
	const auto runAt = [&](double interval, double behind, int count, double reach, int settle = 0, int swap = 1) {
		for (int i = 0; i < count; ++i) {
			start += interval;
			sample.BeginFrame(start, swap, 1000.0 / interval);
			const double inTic = sample.Sample(start + behind * 0.4);
			const double at = sample.Sample(start + behind);
			CHECK(inTic >= last && at >= inTic);
			CHECK(at == inTic || i < 200);	// one time for the frame under V-Sync
			CHECK(std::abs(at - start - behind) <= reach || i < settle);
			last = at;
		}
	};
	const auto run = [&](double interval, int count, double reach) { runAt(interval, 0.5, count, reach); };
	run(1000.0 / 120, 400, 0.51);
	run(230, 1, 0.1);			// a hitch
	run(1000.0 / 120, 50, 0.1);		// is over with its frame
	run(9000, 1, 0.1);			// a load
	run(1000.0 / 120, 50, 0.1);
	for (double hz : {60.0, 144.0, 30.0, 240.0, 1000.0, 120.0}) {	// another rate, a hidden window
		run(1000.0 / hz, 1, 0.1);
		run(1000.0 / hz, 60, 0.1);
	}
	for (double hz : {110.0, 90.0, 100.0, 75.0, 60.0, 72.0}) {	// a rate that drifts
		run(1000.0 / hz, 72, 2.1);
	}
	run(1000.0 / 72, 200, 2.1);
	// A missed refresh moves the sample by the whole refresh, not by a part of it.
	const double before = last;
	run(2000.0 / 72, 1, 0.1);
	CHECK(Near(last - before, 2000.0 / 72, 0.1));
	// One long tic is not the frame's usual distance.
	runAt(1000.0 / 72, 0.5, 60, 0.1);
	runAt(1000.0 / 72, 200.0, 1, 200.0);
	runAt(1000.0 / 72, 0.5, 13, 0.6);
	// Nor is the distance at one rate that at the next, and the change to a
	// shorter one waits for the clock instead of running backwards.
	runAt(1000.0 / 60, 12.0, 240, 0.1, 228);
	runAt(1000.0 / 500, 0.5, 20, 0.1, 8);
	// V-Sync switched off or on is no step in the motion: the frames change over
	// to the other time by degrees.
	runAt(1000.0 / 120, 0.5, 300, 0.1, 100);
	double wobble = 1.5;
	for (int i = 0; i < 400; ++i) {
		const double step = 1000.0 / 120;
		start += step;
		wobble = -wobble;	// a tic in every second frame
		sample.BeginFrame(start, i / 100 % 2, 120);
		const double at = sample.Sample(start + 2.0 + wobble);
		if (i % 100 == 0 && i > 0) CHECK(std::abs(at - last - step) < (i / 100 % 2 ? 3.1 : 0.2));
		if (i / 100 % 2 && i % 100 > 60) CHECK(Near(at - last, step, 0.12));	// even under V-Sync
		if (i > 0 && i / 100 % 2 == 0 && i % 100 > 60) CHECK(at == start + 2.0 + wobble);	// the clock without it
		last = at;
	}
	// A long frame leaves the driver's queue empty: the next frame starts right behind it,
	// the one after with the display again. That is no other rate, and the frames stay as
	// even as they were, wherever in them the driver waits.
	runAt(1000.0 / 60, 7.0, 300, 0.1, 100);
	for (double early : {0.0, 9.0, 11.0, 13.0}) {
		const double step = 1000.0 / 60;
		for (double wait : {230.0, 3.5, step - early}) sample.BeginFrame(start += wait, 1, 60), last = sample.Sample(start + 2.0);
		for (int i = 0; i < 60; ++i) {
			sample.BeginFrame(start += step, 1, 60);
			const double at = sample.Sample(start + (i % 2 ? 1.0 : 13.0));
			if (i > 2) CHECK(Near(at - last, step, 0.35));
			last = at;
		}
	}
	// Another rate has to prove itself: from the fourth frame on, and until then, the
	// time is the clock's.
	runAt(1000.0 / 120, 0.5, 300, 0.1, 100);
	for (int i = 0; i < 20; ++i) {
		start += 1000.0 / 60;
		sample.BeginFrame(start, 0, 120);
		const double at = sample.Sample(start + 2.0);
		CHECK(i < 3 ? std::abs(at - start - 2.0) < 1.6 : at == start + 2.0);
	}
	// A clock that stops, runs backwards or fails starts over.
	sample.BeginFrame(start, 1, 120);
	CHECK(sample.Sample(start + 0.5) == start + 0.5);
	sample.BeginFrame(10, 1, 120);
	CHECK(sample.Sample(10.5) == 10.5);
	sample.BeginFrame(std::numeric_limits<double>::quiet_NaN(), 1, 120);
	CHECK(sample.Sample(11) == 11);
	sample.BeginFrame(20, 1, 120);
	CHECK(sample.Sample(20.5) == 20.5);
	sample.Reset();
	CHECK(sample.Sample(21) == 21);
}

// The game asks before, inside and after the tics of a frame, and a frame may have
// none, one or more. Without V-Sync every answer is the clock itself, to the bit.
// Under V-Sync a whole frame has one time, so its last tic is never early for it.
static void RequestsAroundTics() {
	enum { WithoutVSync, WithVSync, ChangingOver, Modes };
	int ticsInAFrame[3] = {};
	for (double hz : {33.0, 45.0, 60.0, 75.0, 120.0, 240.0}) {
		for (int mode = 0; mode < Modes; ++mode) {
			openq4::PresentationSampleTime sample;
			openq4::PresentationClock clock, plain;
			Frames frames(mode == WithoutVSync ? Cap : VSyncInDraw, hz);
			const int second = int(hz) * 2;
			double last = 0, previous = -16;
			int calm = 0;
			for (int i = 0; i < int(hz) * 60; ++i, ++calm) {
				if (i % 997 == 996) { frames.grid += 45; calm = 0; }	// a stall
				if (mode == ChangingOver && i % second == 0) calm = 0;
				frames.Next();
				const int swap = mode == ChangingOver ? i / second % 2 : mode;
				sample.BeginFrame(frames.start, swap, hz);
				double first = 0;
				const auto ask = [&](double now, int tic, bool drawing = false) {
					const double at = sample.Sample(now);
					CHECK(at >= last);
					if (mode == WithoutVSync || (swap == 0 && calm > 40)) CHECK(at == now);
					if (swap == 1 && calm > 150 && hz < 200 && first > 0) CHECK(at == first);
					if (first == 0) first = at;
					last = at;
					if (!drawing) return clock.Read(tic * 16, 16, 62.5, at, false);
					// The clock is the one that nobody but the drawing ever asked.
					const float phase = clock.Phase(tic * 16, 16, 62.5, at, false);
					CHECK(phase == plain.Phase(tic * 16, 16, 62.5, at, false));
					return phase;
				};
				const int tics = frames.seen - frames.before;
				++ticsInAFrame[(std::min)(tics, 2)];
				const double work = frames.now - frames.start;
				ask(frames.start + work * 0.01, frames.before);
				for (int tic = 1; tic <= tics; ++tic) ask(frames.start + work * tic / (tics + 1.5), frames.before + tic);
				const double game = frames.seen * 16.0;
				const double drawn = game - 16 + 16.0 * ask(frames.now, frames.seen, true);
				CHECK(drawn <= game && drawn >= previous);
				previous = drawn;
			}
		}
	}
	CHECK(ticsInAFrame[0] > 1000 && ticsInAFrame[1] > 1000 && ticsInAFrame[2] > 1000);
}

// Only the drawing teaches the clock. Sixty images a second under V-Sync, and a
// driver that waits 13 ms before the scene is sampled: the player's think asks right
// after the tic, long before the drawing sees it. A clock that believes that request
// takes every tic for 13 ms too early, stands at the newest one and then jumps.
static void OnlyTheDrawingTeaches() {
	const double frame = 1000.0 / 60;
	const auto worst = [&](bool taught) {
		openq4::PresentationClock clock;
		double previous = 0, furthest = 0;
		int seen = 0;
		for (int i = 0; i < 60 * 20; ++i) {
			const double start = i * frame;
			const int newest = int(start / 16.0);
			for (int tic = seen + 1; tic <= newest; ++tic) {
				if (taught) clock.Phase(tic * 16, 16, 62.5, start + 0.5, false);
				else clock.Read(tic * 16, 16, 62.5, start + 0.5, false);
			}
			seen = newest;
			const double drawn = newest * 16 - 16 + 16.0 * clock.Phase(newest * 16, 16, 62.5, start + 13.5, false);
			CHECK(drawn <= newest * 16);
			if (i > 120) furthest = (std::max)(furthest, std::abs(drawn - previous - frame));
			previous = drawn;
		}
		return furthest;
	};
	CHECK(worst(false) < 0.05);
	CHECK(worst(true) > 8.0);	// the test sees the fault

	openq4::PresentationClock clock, fresh;
	// Before the first drawing a request gets the tic itself and starts nothing.
	CHECK(clock.Read(160, 16, 62.5, 1000, false) == 0.0f && clock.ReadMaterialTime(160, 16, 0.0f) == 160);
	CHECK(clock.Read(160, 16, 62.5, 1010, false) == 0.0f);
	CHECK(clock.Phase(160, 16, 62.5, 1012, false) == 0.0f && clock.SampleTimeMilliseconds() == 1012);
	// Then it gets what the drawing would, for its own tic and for those since.
	CHECK(Near(clock.Read(160, 16, 62.5, 1020, false), 0.5) && Near(clock.Read(176, 16, 62.5, 1032, false), 0.25));
	CHECK(Near(clock.Read(208, 16, 62.5, 1068, false), 0.5) && clock.Read(208, 16, 62.5, 1200, false) == 0.0f);
	CHECK(clock.Read(160, 16, 62.5, 1500, false) == 1.0f);	// an unchanged tic saturates
	CHECK(clock.SampleTimeMilliseconds() == 1012 && Near(clock.Phase(160, 16, 62.5, 1016, false), 0.25));
	// A skipped cutscene runs many tics without a drawing.
	for (int tic = 1; tic <= 50; ++tic) {
		const float phase = clock.Read(160 + tic * 16, 16, 62.5, 1016 + tic * 0.2, false);
		CHECK(tic <= 4 || phase == 0.0f);
		const int material = clock.ReadMaterialTime(160 + tic * 16, 16, phase);
		CHECK(material >= 160 + tic * 16 && material <= 176 + tic * 16 && (tic <= 5 || material == 160 + tic * 16));
	}
	CHECK(clock.Phase(960, 16, 62.5, 1027, false) == 0.0f && Near(clock.Phase(960, 16, 62.5, 1031, false), 0.25));
	// The menu holds the tic, and asking there does not hold the clock.
	CHECK(clock.Read(960, 16, 62.5, 1033, true) == 1.0f && Near(clock.Read(960, 16, 62.5, 1035, false), 0.5));
	// Another rate or step, or a clock that runs backwards, starts over at the drawing.
	CHECK(clock.Read(960, 16, 60, 1035, false) == 0.0f && clock.Read(960, 8, 62.5, 1035, false) == 0.0f);
	CHECK(clock.Read(960, 16, 62.5, 1000, false) == 0.0f && clock.Read(960, 16, 0, 1035, false) == 1.0f);
	CHECK(clock.Read(960, 0, 62.5, 1035, false) == 1.0f);
	CHECK(clock.Read(960, 16, 62.5, std::numeric_limits<double>::quiet_NaN(), false) == 1.0f);
	CHECK(Near(clock.Phase(960, 16, 62.5, 1035, false), 0.5));
	CHECK(clock.Read(960, 16, 62.5, 1034, false) == 0.0f);
	// Whichever asks second, it does not get an earlier time than the first.
	CHECK(clock.MaterialTime(960, 16, 0.5f) == 968 && clock.ReadMaterialTime(960, 16, 0.25f) == 968);
	CHECK(clock.ReadMaterialTime(960, 16, 0.75f) == 972 && clock.MaterialTime(960, 16, 0.5f) == 972);
	// A load, with and without a reset: the time from before it is gone.
	CHECK(clock.MaterialTime(960, 16, 1.0f) == 976);
	CHECK(clock.Read(96, 16, 62.5, 1036, false) == 0.0f && clock.ReadMaterialTime(96, 16, 0.0f) == 96);
	CHECK(clock.Phase(96, 16, 62.5, 1037, false) == 0.0f && clock.MaterialTime(96, 16, 0.0f) == 96);
	CHECK(clock.ReadMaterialTime(96, 16, 1.0f) == 112);
	CHECK(clock.Phase(32, 16, 62.5, 1038, false) == 0.0f && clock.MaterialTime(32, 16, 0.0f) == 32);
	CHECK(clock.Phase(96, 16, 62.5, 1039, false) == 0.0f && clock.ReadMaterialTime(96, 16, 1.0f) == 112);
	clock.Reset();
	CHECK(clock.Read(96, 16, 62.5, 1040, false) == 0.0f);
	CHECK(clock.Phase(96, 16, 62.5, 1041, false) == 0.0f && clock.MaterialTime(96, 16, 0.0f) == 96);

	// Reads and drawings in any order: effects and lights never run backwards, never
	// ahead of the newest tic's interval, and the clock is as if nobody had read it.
	Frames chance(Cap, 60);
	clock.Reset();
	double now = 5000;
	int game = 0, last = 0;
	for (int i = 0; i < 200000; ++i) {
		const double kind = chance.Unit();
		now += kind < 0.001 ? 200 * chance.Unit() : 9 * chance.Unit();
		if (kind < 0.0005) { game = 0; clock.Reset(); fresh.Reset(); last = 0; }
		else if (chance.Unit() < 0.5) game += 16 * (1 + int(6 * chance.Unit() * chance.Unit() * chance.Unit()));
		int material;
		if (chance.Unit() < 0.4) {
			const float phase = clock.Phase(game, 16, 62.5, now, false);
			CHECK(phase == fresh.Phase(game, 16, 62.5, now, false));
			material = clock.MaterialTime(game, 16, phase);
		} else {
			material = clock.ReadMaterialTime(game, 16, clock.Read(game, 16, 62.5, now, false));
		}
		CHECK(material >= last && material >= game && material <= game + 16);
		last = material;
	}
}

// What the network code tells the clock: a tic runs when 16 ms of the game's own time have
// passed, counted in whole milliseconds of a clock of its own, and a frame gets 100 ms at
// most (idAsyncServer and idAsyncClient, RunFrame and PresentationGameTime).
struct Schedule {
	int frame = 0, residual = 0, realTime = 0;
	double epoch;	// the millisecond clock's start on the exact clock

	explicit Schedule(double start = -777.3) : epoch(start) {}
	int Milliseconds(double now) const { return int(std::uint32_t(std::int64_t(std::floor(now - epoch)))); }
	void Run(double now) {
		const int time = Milliseconds(now);
		residual += (std::max)(0, (std::min)(100, int(std::uint32_t(time) - std::uint32_t(realTime))));
		realTime = time;
		for (; residual >= 16; residual -= 16) ++frame;
	}
	int Game() const { return frame * 16; }
	double Own(double now) const { return double(frame) * 16 + residual + (now - realTime); }
};

static void NetworkGames() {
	// Steady motion at every rate, from the second second on. The whole milliseconds never
	// reach the picture: they come off the residual as they go onto the real time.
	for (Pacing pacing : {Cap, VSyncInSwap}) {
		for (double hz : {30.0, 50.0, 60.0, 72.0, 75.0, 120.0, 144.0, 165.0, 240.0, 333.0}) {
			openq4::PresentationClock clock;
			Frames frames(pacing, hz);
			Schedule game;
			game.Run(0);
			const double lead = game.Own(0);
			double previous = 0, before = 0, worst = 0;
			for (int i = 0; i < int(hz * 30); ++i) {
				frames.Next();
				game.Run(frames.start);
				CHECK(Near(game.Own(frames.now) - frames.now, lead, 1e-6));
				const float phase = clock.NetworkPhase(game.Game(), 16, game.Own(frames.now));
				const double drawn = game.Game() - 16 + 16.0 * phase;
				CHECK(phase >= 0 && phase <= 1 && drawn >= previous);
				if (i > hz * 2) worst = (std::max)(worst, std::abs(drawn - previous - (frames.now - before)));
				previous = drawn;
				before = frames.now;
			}
			CHECK(worst < 1.6);	// a millisecond and the time a tic takes to run
		}
	}

	// A long frame changes nothing for the next: at once the body is where it would be.
	openq4::PresentationClock clock;
	Schedule game;
	double now = 0;
	const auto draw = [&](double msec) {
		now += msec;
		game.Run(now);
		return game.Game() - 16 + 16.0 * clock.NetworkPhase(game.Game(), 16, game.Own(now));
	};
	const auto lag = [&](double msec) { const double drawn = draw(msec); return now - drawn; };
	const auto settle = [&]() { for (int i = 0; i < 500; ++i) draw(8.3333); };
	settle();
	for (double stall : {30.0, 64.0, 81.0, 99.0}) {
		const double behind = lag(0);
		CHECK(std::abs(lag(stall) - behind) < 1.0 + 1e-6);
		for (int i = 0; i < 50; ++i) CHECK(std::abs(lag(8.3333) - behind) < 1.0 + 1e-6);
	}
	// Longer ones lose what the network code cuts, and not a millisecond more.
	for (double stall : {150.0, 350.0, 2500.0}) {
		const double behind = lag(0) + stall - 100;
		CHECK(std::abs(lag(stall) - behind) < 2.0);
		settle();
		CHECK(std::abs(lag(8.3333) - behind) < 2.0);
	}

	// The server takes back a client's time, or gives it more: inside a tic the picture
	// waits for it and never runs backwards.
	for (int i = 0; i < 4000; ++i) {
		const double previous = draw(0);
		if (i % 7 == 0) game.residual += i % 3 ? -5 : 4;
		CHECK(draw(1.7) >= previous);
	}
	settle();

	// A request inside a tic, in a replay even for the tics before it, teaches nothing.
	openq4::PresentationClock unread = clock;
	for (int i = 0; i < 500; ++i) {
		now += 4;
		game.Run(now);
		for (int tic = game.Game() - 64; tic <= game.Game(); tic += 16) {
			const float phase = clock.ReadNetwork(tic, 16, game.Own(now - 3));
			CHECK(phase >= 0 && phase <= 1 && (tic >= game.Game() - 16 || phase == 1.0f));
		}
		CHECK(clock.NetworkPhase(game.Game(), 16, game.Own(now)) == unread.NetworkPhase(game.Game(), 16, game.Own(now)));
	}

	// Every way the game's time can jump: the picture and the effects go with it at once,
	// and motion is even from the first frame on.
	enum { MapRestart, NewMap, CountsAnew, SecondServer, Demo, ServerFirst, GameFirst, Wrap, Forward, Cases };
	for (int kind = 0; kind < Cases; ++kind) {
		for (int before : {0, 3, 900}) {	// drawn frames since the last jump
			for (int i = 0; i < before; ++i) draw(6.9444);
			clock.MaterialTime(game.Game(), 16, 1.0f);
			switch (kind) {
				case MapRestart: game.frame = 0; game.residual = 0; break;
				case NewMap: now += 6000; game.frame = 2; game.residual = 0; game.realTime = game.Milliseconds(now); break;
				case CountsAnew: game.frame = 40; break;
				case SecondServer: now += 900; game.frame = game.frame / 3; game.realTime = game.Milliseconds(now); game.residual = 11; break;
				case Demo:	// the clock rests while a recording plays
					now += 30000; game.frame = 77; game.realTime = game.Milliseconds(now); break;
				case ServerFirst: {	// a frame drawn between the network code's reset and the game's
					const int old = game.Game();
					game.frame = 0;
					CHECK(clock.NetworkPhase(old, 16, game.Own(now)) >= 0.0f);
					break;
				}
				case GameFirst: CHECK(clock.NetworkPhase(16, 16, game.Own(now)) >= 0.0f); game.frame = 1; break;
				case Wrap: {	// the 32-bit millisecond clock runs over
					const int ahead = int(unsigned(game.realTime) - unsigned((std::numeric_limits<int>::max)()));	// wraps, too
					game.epoch += ahead + 40;
					game.realTime = game.Milliseconds(now);
					break;
				}
				case Forward: game.frame += 5000; break;
			}
			double previous = draw(0), least = 1000, most = 0;
			CHECK(kind == Wrap || clock.MaterialTime(game.Game(), 16, 0.0f) == game.Game());
			CHECK(previous >= game.Game() - 16 && previous <= game.Game());
			for (int i = 0; i < 300; ++i) {
				const double drawn = draw(6.9444);
				least = (std::min)(least, drawn - previous);
				most = (std::max)(most, drawn - previous);
				previous = drawn;
			}
			// The first tics after a jump may find the boundary up to a frame earlier. Where the
			// clock was asked half way through one, or its time wrapped, one tic goes by first.
			CHECK(least >= 0 && most < (kind == GameFirst || kind == Wrap ? 16.1 : 6.9444 * 2 + 1));
			previous = draw(0);
			for (int i = 0; i < 300; ++i) {
				const double drawn = draw(6.9444);
				CHECK(std::abs(drawn - previous - 6.9444) < 1.2);
				previous = drawn;
			}
		}
	}

	// The campaign and a match share the clock, and neither goes on from the other.
	for (int first = 800; first < 1100; first += 16) {
		openq4::PresentationClock used, fresh;
		used.Phase(960, 16, 62.5, 100, false);
		used.MaterialTime(960, 16, 1.0f);
		for (int i = 0; i < 12; ++i) {
			const double own = first + 3 + i * 7.0;
			const int tic = first + int(own - first) / 16 * 16;
			CHECK(used.NetworkPhase(tic, 16, own) == fresh.NetworkPhase(tic, 16, own));
		}
		openq4::PresentationClock campaign;
		for (int i = 0; i < 12; ++i) {
			const double at = 200 + i * 7.0;
			const int tic = first + i * 7 / 16 * 16;
			CHECK(used.Phase(tic, 16, 62.5, at, false) == campaign.Phase(tic, 16, 62.5, at, false));
		}
	}
	// No schedule and no step to speak of: the newest tic, and nothing kept.
	CHECK(clock.NetworkPhase(16, 0, 1.0) == 1.0f && clock.ReadNetwork(16, 16, 1.0) == 0.0f);
	CHECK(clock.NetworkPhase(16, 16, std::numeric_limits<double>::quiet_NaN()) == 1.0f && clock.ReadNetwork(16, 0, 1.0) == 1.0f);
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
	Boundaries(); WrapAndMapping(); LongRunAndCaps(); SteadyMotion(); Discontinuities(); LongFrames(); SampleTimeFitsTheScreen(); SampleTimeFollows(); RequestsAroundTics(); OnlyTheDrawingTeaches(); NetworkGames(); XRDelta();
	std::puts("presentation clock: fractional phase, clocks, caps, steady motion, sample time, reads, network games, breaks, jitter, catch-up, pause, reset, wrap and XR deltas passed");
}
