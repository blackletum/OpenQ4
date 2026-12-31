// Copyright (C) 2026 DarkMatter Productions. SPDX-License-Identifier: GPL-3.0-or-later
//
// VHS mode's sound (r_vhs, s_vhs): what a worn tape's linear audio track does to
// everything recorded on it. The drive never runs at quite one speed (wow and
// flutter), the treble is gone, and there is hiss with a little mains hum under
// it. The picture's own settings shape the sound too, because it is one tape:
// r_vhsWobble is the unsteady drive and r_vhsNoise the hiss.
//
// The curves live here, free of the engine and of OpenAL, for
// tools/tests/native/SoundTapeTest.cpp. SoundTape.cpp applies them.
#ifndef OPENQ4_SOUND_TAPE_H
#define OPENQ4_SOUND_TAPE_H

#include <cmath>
#include <cstdint>
#include <vector>

struct soundTape_t {
	float speed = 1.0f;		// playback speed of every voice; exactly 1 when off
	float highGain = 1.0f;	// gain at OpenAL's 5 kHz filter reference; exactly 1 when off
	float hissGain = 0.0f;	// gain of the hiss loop before master volume; exactly 0 when off
};

inline constexpr float SOUND_TAPE_HIGH_DB = -9.0f;
inline constexpr float SOUND_TAPE_HISS_GAIN = 0.063f;		// -24 dB on a loop at -20 dBFS
inline constexpr int SOUND_TAPE_HISS_RATE = 32000;
inline constexpr int SOUND_TAPE_HISS_SECONDS = 4;			// whole cycles of the hum
inline constexpr int SOUND_TAPE_HISS_CHANNELS = 2;
inline constexpr double SOUND_TAPE_TWO_PI = 6.28318530717958647692;

// NaN reads as zero.
inline float SoundTape_Clamp( const float value, const float high ) {
	return value > 0.0f ? ( value < high ? value : high ) : 0.0f;
}

// Deviation from the right speed, at most 0.85 percent (15 cents) either way.
// Sines only: the error averages out, so nothing drifts from its picture.
inline double SoundTape_SpeedError( const double seconds ) {
	return 0.0050 * std::sin( SOUND_TAPE_TWO_PI * 0.55 * seconds )
		+ 0.0020 * std::sin( SOUND_TAPE_TWO_PI * 1.13 * seconds + 1.3 )
		+ 0.0015 * std::sin( SOUND_TAPE_TWO_PI * 6.30 * seconds + 0.4 );
}

// strength is s_vhs times r_vhsAmount; noise and wobble are r_vhsNoise and r_vhsWobble.
inline soundTape_t SoundTape_Evaluate( const bool enabled, const float strength, const float noise, const float wobble,
		const int timeMsec ) {
	soundTape_t tape;
	const float amount = SoundTape_Clamp( strength, 1.0f );
	if ( !enabled || amount <= 0.001f ) {
		return tape;
	}
	tape.speed = static_cast<float>( 1.0 + SoundTape_SpeedError( timeMsec * 0.001 ) * amount * SoundTape_Clamp( wobble, 2.0f ) );
	tape.highGain = std::pow( 10.0f, SOUND_TAPE_HIGH_DB * amount / 20.0f );
	tape.hissGain = SOUND_TAPE_HISS_GAIN * amount * SoundTape_Clamp( noise, 2.0f );
	return tape;
}

// Interleaved stereo, each side with its own hiss, about -20 dBFS. The noise is
// filtered round the loop twice and only the second lap kept, so the filters have
// settled into the loop and its end runs into its start without a click.
inline std::vector<std::int16_t> SoundTape_BuildHiss() {
	constexpr int frames = SOUND_TAPE_HISS_RATE * SOUND_TAPE_HISS_SECONDS;
	std::vector<std::int16_t> pcm( static_cast<std::size_t>( frames ) * SOUND_TAPE_HISS_CHANNELS );
	std::vector<float> white( frames );
	const float lowPass = static_cast<float>( 1.0 - std::exp( -SOUND_TAPE_TWO_PI * 9000.0 / SOUND_TAPE_HISS_RATE ) );
	const float highPass = static_cast<float>( 1.0 - std::exp( -SOUND_TAPE_TWO_PI * 700.0 / SOUND_TAPE_HISS_RATE ) );
	std::uint32_t random = 0x5648u;		// "VH"; any nonzero seed
	for ( int channel = 0; channel < SOUND_TAPE_HISS_CHANNELS; channel++ ) {
		for ( float &sample : white ) {
			random ^= random << 13;
			random ^= random >> 17;
			random ^= random << 5;
			sample = static_cast<float>( random ) / 2147483648.0f - 1.0f;
		}
		float smooth = 0.0f;
		float rumble = 0.0f;
		for ( int lap = 0; lap < 2; lap++ ) {
			for ( int i = 0; i < frames; i++ ) {
				smooth += ( white[ i ] - smooth ) * lowPass;
				rumble += ( smooth - rumble ) * highPass;
				if ( lap == 0 ) {
					continue;
				}
				const double phase = SOUND_TAPE_TWO_PI * 60.0 * i / SOUND_TAPE_HISS_RATE;
				const float hum = static_cast<float>( 0.6 * std::sin( phase ) + 0.4 * std::sin( 2.0 * phase + 0.7 ) );
				const float mixed = 0.26f * ( smooth - rumble ) + 0.030f * hum;
				pcm[ static_cast<std::size_t>( i ) * SOUND_TAPE_HISS_CHANNELS + channel ] =
					static_cast<std::int16_t>( std::lround( 32767.0f * ( mixed < -1.0f ? -1.0f : ( mixed > 1.0f ? 1.0f : mixed ) ) ) );
			}
		}
	}
	return pcm;
}

// SoundTape.cpp. Render runs at the top of every sound frame and settles the two
// values the voices read; Shutdown must run before the OpenAL context goes, and
// OutputInterrupted stops the hiss as a lost output would.
void SoundTape_Render();
void SoundTape_Shutdown();
void SoundTape_OutputInterrupted();
float SoundTape_Speed();
float SoundTape_HighGain();

#endif
