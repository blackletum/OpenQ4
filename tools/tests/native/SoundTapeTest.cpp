// Copyright (C) 2026 DarkMatter Productions. SPDX-License-Identifier: GPL-3.0-or-later
//
// VHS mode's sound curves (src/sound/SoundTape.h): exactly neutral when off, bounded
// when on, no drift from the picture, and a hiss loop without a seam.
#include "src/sound/SoundTape.h"

#include <cstdio>
#include <cstdlib>
#include <limits>

static int failures = 0;
#define CHECK( condition ) do { if ( !( condition ) ) { std::printf( "%d: %s\n", __LINE__, #condition ); ++failures; } } while ( 0 )

static bool Neutral( const soundTape_t &tape ) {
	return tape.speed == 1.0f && tape.highGain == 1.0f && tape.hissGain == 0.0f;
}

static void TestNeutral() {
	const float nan = std::numeric_limits<float>::quiet_NaN();
	for ( int msec = 0; msec < 20000; msec += 37 ) {
		CHECK( Neutral( SoundTape_Evaluate( false, 1.0f, 1.0f, 1.0f, msec ) ) );
		CHECK( Neutral( SoundTape_Evaluate( true, 0.0f, 1.0f, 1.0f, msec ) ) );
		CHECK( Neutral( SoundTape_Evaluate( true, -3.0f, 1.0f, 1.0f, msec ) ) );
		CHECK( Neutral( SoundTape_Evaluate( true, nan, 1.0f, 1.0f, msec ) ) );
		// each of the picture's knobs silences its own fault and no other
		const soundTape_t steady = SoundTape_Evaluate( true, 1.0f, 1.0f, 0.0f, msec );
		CHECK( steady.speed == 1.0f && steady.highGain < 1.0f && steady.hissGain > 0.0f );
		const soundTape_t clean = SoundTape_Evaluate( true, 1.0f, 0.0f, 1.0f, msec );
		CHECK( clean.hissGain == 0.0f && clean.highGain < 1.0f );
		CHECK( SoundTape_Evaluate( true, 1.0f, nan, nan, msec ).speed == 1.0f );
	}
}

static void TestBounds() {
	float lowest = 2.0f, highest = 0.0f;
	double travel = 0.0, worstDrift = 0.0;
	float previous = SoundTape_Evaluate( true, 1.0f, 1.0f, 1.0f, 0 ).speed;
	for ( int msec = 0; msec < 120000; msec++ ) {
		const soundTape_t tape = SoundTape_Evaluate( true, 1.0f, 1.0f, 1.0f, msec );
		lowest = tape.speed < lowest ? tape.speed : lowest;
		highest = tape.speed > highest ? tape.speed : highest;
		CHECK( std::fabs( tape.speed - previous ) < 0.0002f );
		previous = tape.speed;
		travel += tape.speed - 1.0;
		worstDrift = std::fabs( travel ) > worstDrift ? std::fabs( travel ) : worstDrift;
	}
	CHECK( lowest > 0.9914f && lowest < 0.994f );
	CHECK( highest < 1.0086f && highest > 1.006f );
	// milliseconds of tape out of step with the picture, over two minutes
	CHECK( worstDrift < 4.0 );
	// out-of-range settings clamp to the strongest valid ones
	const soundTape_t strongest = SoundTape_Evaluate( true, 1.0f, 2.0f, 2.0f, 777 );
	const soundTape_t beyond = SoundTape_Evaluate( true, 50.0f, 50.0f, 50.0f, 777 );
	CHECK( strongest.speed == beyond.speed && strongest.highGain == beyond.highGain && strongest.hissGain == beyond.hissGain );
	CHECK( std::fabs( strongest.highGain - 0.3548f ) < 0.001f );
	CHECK( strongest.hissGain < 0.13f );
	// strength scales every fault
	const soundTape_t half = SoundTape_Evaluate( true, 0.5f, 1.0f, 1.0f, 777 );
	const soundTape_t full = SoundTape_Evaluate( true, 1.0f, 1.0f, 1.0f, 777 );
	CHECK( std::fabs( ( half.speed - 1.0f ) * 2.0f - ( full.speed - 1.0f ) ) < 1e-6f );
	CHECK( half.highGain > full.highGain && half.hissGain < full.hissGain );
	// the last millisecond the sound clock can count
	const float late = SoundTape_Evaluate( true, 1.0f, 1.0f, 1.0f, std::numeric_limits<int>::max() ).speed;
	CHECK( late > 0.9914f && late < 1.0086f );
}

static void TestHiss() {
	const std::vector<std::int16_t> pcm = SoundTape_BuildHiss();
	const int frames = SOUND_TAPE_HISS_RATE * SOUND_TAPE_HISS_SECONDS;
	CHECK( static_cast<int>( pcm.size() ) == frames * SOUND_TAPE_HISS_CHANNELS );
	CHECK( pcm == SoundTape_BuildHiss() );
	double power[2] = {}, cross = 0.0, mean[2] = {};
	int largestStep[2] = {};
	for ( int i = 0; i < frames; i++ ) {
		const double left = pcm[i * 2] / 32768.0, right = pcm[i * 2 + 1] / 32768.0;
		power[0] += left * left;
		power[1] += right * right;
		cross += left * right;
		mean[0] += left;
		mean[1] += right;
		for ( int side = 0; side < 2 && i > 0; side++ ) {
			const int step = std::abs( pcm[i * 2 + side] - pcm[( i - 1 ) * 2 + side] );
			largestStep[side] = step > largestStep[side] ? step : largestStep[side];
		}
		CHECK( std::abs( static_cast<int>( pcm[i * 2] ) ) < 32000 && std::abs( static_cast<int>( pcm[i * 2 + 1] ) ) < 32000 );
	}
	for ( int side = 0; side < 2; side++ ) {
		const double rms = 10.0 * std::log10( power[side] / frames );
		std::printf( "hiss side %d: %.2f dBFS RMS\n", side, rms );
		CHECK( rms > -22.0 && rms < -18.0 );
		CHECK( std::fabs( mean[side] / frames ) < 0.001 );
		CHECK( std::abs( pcm[side] - pcm[( frames - 1 ) * 2 + side] ) <= largestStep[side] );
	}
	// the hum is common to both sides, the hiss is not
	CHECK( std::fabs( cross ) / std::sqrt( power[0] * power[1] ) < 0.1 );
}

int main() {
	TestNeutral();
	TestBounds();
	TestHiss();
	if ( failures == 0 ) {
		std::printf( "sound_tape: ok\n" );
	}
	return failures == 0 ? 0 : 1;
}
