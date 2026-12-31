// Copyright (C) 2026 DarkMatter Productions. SPDX-License-Identifier: GPL-3.0-or-later
//
// VHS mode's sound in the engine: see SoundTape.h.
#include "snd_local.h"
#include "SoundTape.h"

extern idCVar s_volume;
extern idCVar s_noSound;

idCVar s_vhs( "s_vhs", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_FLOAT,
	"how much of VHS mode (r_vhs) the sound gets: unsteady tape speed, lost treble and hiss; 0 leaves the sound alone", 0.0f, 1.0f );

namespace {
soundTape_t tape;

#if defined( USE_OPENAL ) && !defined( ID_DEDICATED )
struct tapeHiss_t {
	ALuint	source = 0;
	ALuint	buffer = 0;
	float	appliedGain = -1.0f;
	bool	failed = false;		// one attempt per OpenAL context
} hiss;

// The hiss is a source of its own, outside the voice pool: no sound world owns
// it, so it plays through menus, loading screens and pauses like the picture does.
bool CreateHiss() {
	if ( hiss.source != 0 ) {
		return true;
	}
	if ( hiss.failed ) {
		return false;
	}
	alGetError();
	alGenSources( 1, &hiss.source );
	alGenBuffers( 1, &hiss.buffer );
	if ( alGetError() == AL_NO_ERROR && hiss.source != 0 && hiss.buffer != 0 ) {
		const std::vector<std::int16_t> pcm = SoundTape_BuildHiss();
		alBufferData( hiss.buffer, AL_FORMAT_STEREO16, pcm.data(), static_cast<ALsizei>( pcm.size() * sizeof( pcm[ 0 ] ) ), SOUND_TAPE_HISS_RATE );
		alSourcei( hiss.source, AL_SOURCE_RELATIVE, AL_TRUE );
		alSource3f( hiss.source, AL_POSITION, 0.0f, 0.0f, 0.0f );
		alSourcef( hiss.source, AL_ROLLOFF_FACTOR, 0.0f );
		alSourcei( hiss.source, AL_LOOPING, AL_TRUE );
		alSourcei( hiss.source, AL_BUFFER, static_cast<ALint>( hiss.buffer ) );
		if ( alGetError() == AL_NO_ERROR ) {
			return true;
		}
	}
	if ( hiss.source != 0 ) {
		alDeleteSources( 1, &hiss.source );
	}
	if ( hiss.buffer != 0 ) {
		alDeleteBuffers( 1, &hiss.buffer );
	}
	alGetError();
	hiss = {};
	hiss.failed = true;
	common->Warning( "VHS mode: no OpenAL source left for tape hiss" );
	return false;
}

void StopHiss() {
	if ( hiss.source != 0 && hiss.appliedGain >= 0.0f ) {
		alSourceStop( hiss.source );
		hiss.appliedGain = -1.0f;
	}
}

void UpdateHiss( const float gain ) {
	if ( soundSystemLocal.hardware.GetOpenALContext() == NULL || alcGetCurrentContext() == NULL ) {
		return;
	}
	if ( !( gain > 0.0f ) ) {
		StopHiss();
		return;
	}
	if ( !soundSystemLocal.hardware.IsOutputConnected() || !CreateHiss() ) {
		return;
	}
	if ( hiss.appliedGain != gain ) {
		alSourcef( hiss.source, AL_GAIN, gain );
		hiss.appliedGain = gain;
	}
	// a lost output stops every source; the first frame after it returns starts this one again
	ALint state = 0;
	alGetSourcei( hiss.source, AL_SOURCE_STATE, &state );
	if ( state != AL_PLAYING ) {
		alSourcePlay( hiss.source );
	}
}
#endif
}

float SoundTape_Speed() {
	return tape.speed;
}

float SoundTape_HighGain() {
	return tape.highGain;
}

void SoundTape_Render() {
#if defined( USE_OPENAL ) && !defined( ID_DEDICATED )
	// The r_ settings belong to the renderer module, so they are read by name.
	const bool enabled = !s_noSound.GetBool() && cvarSystem->GetCVarBool( "r_vhs" );
	if ( enabled ) {
		tape = SoundTape_Evaluate( true, s_vhs.GetFloat() * cvarSystem->GetCVarFloat( "r_vhsAmount" ),
			cvarSystem->GetCVarFloat( "r_vhsNoise" ), cvarSystem->GetCVarFloat( "r_vhsWobble" ), soundSystemLocal.SoundTime() );
	} else {
		tape = {};
	}
	const float volume = SoundTape_Clamp( s_volume.GetFloat(), 2.0f );
	UpdateHiss( tape.hissGain * volume );
#endif
}

void SoundTape_OutputInterrupted() {
#if defined( USE_OPENAL ) && !defined( ID_DEDICATED )
	if ( hiss.source != 0 && alcGetCurrentContext() != NULL ) {
		alSourceStop( hiss.source );
	}
#endif
}

void SoundTape_Shutdown() {
#if defined( USE_OPENAL ) && !defined( ID_DEDICATED )
	if ( alcGetCurrentContext() != NULL ) {
		if ( hiss.source != 0 ) {
			alSourceStop( hiss.source );
			alSourcei( hiss.source, AL_BUFFER, 0 );
			alDeleteSources( 1, &hiss.source );
		}
		if ( hiss.buffer != 0 ) {
			alDeleteBuffers( 1, &hiss.buffer );
		}
	}
	hiss = {};
#endif
}
