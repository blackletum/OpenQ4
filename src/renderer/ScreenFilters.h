// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
//
// openQ4 screen filters: chromatic aberration (r_chromaticAberration), a scene
// pass, and VHS mode (r_vhs), a back-buffer pass. This header turns the settings
// into shader values once, for both back ends, so OpenGL and Vulkan cannot
// disagree about a clamp or about the tape's clock.
#ifndef OPENQ4_SCREEN_FILTERS_H
#define OPENQ4_SCREEN_FILTERS_H

static const int SCREEN_VHS_FIELDS_PER_SECOND = 30;
// The tape's clock starts over about every 17 minutes, before shader floats
// lose the precision its noise depends on.
static const int SCREEN_VHS_CLOCK_WRAP_MSEC = 1024 * 1000;

typedef struct screenVHSParms_s {
	float	tape[4];	// amount, colour bleed, noise, wobble
	float	clock[2];	// seconds, field number
} screenVHSParms_t;

// Zero when the pass has nothing to draw.
static ID_INLINE float R_ScreenChromaticAberration( bool enabled, float strength ) {
	if ( !enabled || !( strength > 0.001f ) ) {
		return 0.0f;
	}
	return strength < 4.0f ? strength : 4.0f;
}

static ID_INLINE float R_ScreenFilterClamp( float value, float high ) {
	return value > 0.0f ? ( value < high ? value : high ) : 0.0f;
}

// False when the pass has nothing to draw. timeMsec is the frame's own time, not
// a count of frames: a tape plays at the same speed at 60 and at 240 FPS.
static ID_INLINE bool R_ScreenVHSParms( bool enabled, float amount, float bleed, float noise, float wobble,
		int timeMsec, screenVHSParms_t &parms ) {
	parms.tape[0] = R_ScreenFilterClamp( amount, 1.0f );
	parms.tape[1] = R_ScreenFilterClamp( bleed, 2.0f );
	parms.tape[2] = R_ScreenFilterClamp( noise, 2.0f );
	parms.tape[3] = R_ScreenFilterClamp( wobble, 2.0f );
	const int clockMsec = ( timeMsec > 0 ? timeMsec : 0 ) % SCREEN_VHS_CLOCK_WRAP_MSEC;
	parms.clock[0] = static_cast<float>( clockMsec ) * 0.001f;
	parms.clock[1] = static_cast<float>( clockMsec * SCREEN_VHS_FIELDS_PER_SECOND / 1000 );
	return enabled && parms.tape[0] > 0.001f;
}

#endif
