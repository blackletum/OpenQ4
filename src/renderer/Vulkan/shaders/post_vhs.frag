#version 450

// openQ4 VHS mode (r_vhs). The Vulkan twin of
// content/baseoq4/pak0/glprogs/vhs.fs, which RB_ApplyVHSToBackBuffer draws on
// the OpenGL backend; see that file. tools/tests/screen_filters.py keeps the
// shared body identical.
//
// The back-buffer copy is stored bottom-up like an OpenGL texture, so uv uses
// OpenGL's orientation (0,0 = bottom-left), as in post_crt.frag.

layout(set = 0, binding = 0) uniform sampler2D Scene;

layout(std140, set = 6, binding = 0) uniform VHSBlock {
    vec4 texInfo;	// xy: invTexSize, zw: texScale ( window size / scene texture size )
    vec4 tape;		// x: amount, y: colour bleed, z: noise, w: wobble
    vec4 clock;		// x: seconds, y: field number, 30 a second
} block;

#define invTexSize		block.texInfo.xy
#define texScale		block.texInfo.zw
#define tapeAmount		block.tape.x
#define tapeBleed		block.tape.y
#define tapeNoiseLevel	block.tape.z
#define tapeWobble		block.tape.w
#define tapeSeconds		block.clock.x
#define tapeField		block.clock.y

layout(location = 0) in vec2 fragUV;
layout(location = 0) out vec4 outColor;

vec4 SceneTexel( vec2 uv ) {
	return texture( Scene, uv );
}

// ---- shared body: vhs.fs and post_vhs.frag ----

// Everything is measured in tape lines and screen widths, never in pixels, so the
// picture looks like the same tape at any resolution.
const float TAPE_LINES = 480.0;

float TapeHash( vec2 p ) {
	vec3 p3 = fract( vec3( p.xyx ) * 0.1031 );
	p3 += dot( p3, p3.yzx + 33.33 );
	return fract( ( p3.x + p3.y ) * p3.z );
}

float TapeNoise( float x, float seed ) {
	float cell = floor( x );
	float blend = fract( x );
	blend = blend * blend * ( 3.0 - 2.0 * blend );
	return mix( TapeHash( vec2( cell, seed ) ), TapeHash( vec2( cell + 1.0, seed ) ), blend );
}

// VHS keeps brightness and colour apart: brightness with most of the detail,
// colour with very little of it.
vec3 ToTape( vec3 rgb ) {
	return vec3(
		dot( rgb, vec3( 0.299, 0.587, 0.114 ) ),
		dot( rgb, vec3( 0.596, -0.274, -0.322 ) ),
		dot( rgb, vec3( 0.211, -0.523, 0.312 ) ) );
}

vec3 FromTape( vec3 yiq ) {
	return vec3(
		dot( yiq, vec3( 1.0, 0.956, 0.621 ) ),
		dot( yiq, vec3( 1.0, -0.272, -0.647 ) ),
		dot( yiq, vec3( 1.0, -1.106, 1.703 ) ) );
}

vec3 TapeTexel( vec2 position ) {
	vec2 inset = invTexSize * 0.5;
	return ToTape( SceneTexel( clamp( position * texScale, inset, texScale - inset ) ).rgb );
}

// The band of bad tracking that drifts up the picture for a few seconds at a time.
float TrackingBand( float y ) {
	float strength = smoothstep( 0.55, 0.75, TapeNoise( tapeSeconds * 0.23, 7.0 ) );
	float centre = fract( tapeSeconds * 0.045 ) * 1.3 - 0.15;
	return strength * ( 1.0 - smoothstep( 0.0, 0.035, abs( y - centre ) ) );
}

// The lines where the deck changes heads, at the very bottom of the picture.
float HeadSwitch( float y ) {
	return clamp( 1.0 - y / 0.016, 0.0, 1.0 );
}

// How far the tape pulls a line sideways, in screen widths.
float LineShift( float y, float line, float band, float head ) {
	float shift = sin( y * 5.0 + tapeSeconds * 1.3 ) * 0.0006 + sin( y * 23.0 - tapeSeconds * 2.1 ) * 0.00025;
	shift += ( TapeHash( vec2( line, tapeField ) ) - 0.5 ) * 0.0008;
	shift += band * ( TapeNoise( line * 0.35, tapeField ) - 0.35 ) * 0.018;
	shift += head * head * 0.04 + head * ( TapeHash( vec2( line, tapeField + 17.0 ) ) - 0.5 ) * 0.015;
	return shift;
}

vec4 TapeScene( vec2 uv ) {
	float alpha = SceneTexel( uv ).a;
	vec2 screen = uv / texScale;
	float line = floor( screen.y * TAPE_LINES );
	float band = TrackingBand( screen.y );
	float head = HeadSwitch( screen.y );

	vec2 position = screen;
	position.x += LineShift( screen.y, line, band, head ) * tapeWobble * tapeAmount;
	vec3 clean = TapeTexel( position );

	// brightness: a soft horizontal response with the ringing a deck's sharpness
	// control puts beside hard edges
	vec2 fine = vec2( 0.0009, 0.0 ) * tapeAmount;
	vec2 wide = vec2( 0.0045, 0.0 ) * tapeAmount;
	float soft = clean.x * 0.36
		+ ( TapeTexel( position - fine ).x + TapeTexel( position + fine ).x ) * 0.23
		+ ( TapeTexel( position - fine * 2.0 ).x + TapeTexel( position + fine * 2.0 ).x ) * 0.09;
	float ring = ( TapeTexel( position - wide ).x + TapeTexel( position + wide ).x ) * 0.5;
	float luma = soft + ( soft - ring ) * 0.3;

	// colour: smeared along the line, late, and a line low
	vec2 smear = vec2( 0.0022, 0.0 ) * tapeBleed * tapeAmount;
	vec2 origin = position + vec2( 0.0, tapeBleed * tapeAmount / TAPE_LINES );
	vec2 chroma = vec2( 0.0 );
	float total = 0.0;
	for ( float tap = -2.0; tap < 4.5; tap += 1.0 ) {
		float weight = 1.0 - abs( tap - 1.0 ) * 0.25;
		chroma += TapeTexel( origin - smear * tap ).yz * weight;
		total += weight;
	}
	chroma *= 0.9 / total;

	// noise: fine grain in the brightness, slow streaks in the colour. It never
	// changes the brightness of the whole picture at once, so nothing flashes.
	vec2 cell = vec2( floor( screen.x * 640.0 ), line );
	float grain = TapeHash( cell + vec2( tapeField * 3.7, tapeField * 1.9 ) ) - 0.5;
	luma += grain * tapeNoiseLevel * ( 0.06 + 0.25 * band + 0.25 * head );
	float streakRow = floor( line * 0.5 ) + tapeField * 5.3;
	chroma += ( vec2( TapeNoise( screen.x * 14.0, streakRow ), TapeNoise( screen.x * 14.0, streakRow + 71.0 ) ) - 0.5 )
		* tapeNoiseLevel * ( 0.045 + 0.12 * band );

	// snow inside the tracking band, and the odd dropout: a short white scratch
	float snowCell = floor( screen.x * 110.0 + TapeHash( vec2( line, tapeField ) ) * 50.0 );
	float snow = step( 0.9, TapeHash( vec2( snowCell, line * 1.7 + tapeField ) ) ) * band;
	float scratchStart = TapeHash( vec2( line + 3.0, tapeField ) );
	float scratch = step( 0.9992, TapeHash( vec2( line, tapeField + 91.0 ) ) ) * step( scratchStart, screen.x )
		* clamp( 1.0 - ( screen.x - scratchStart ) / 0.07, 0.0, 1.0 );
	luma += ( snow * 0.4 + scratch * 0.45 ) * tapeNoiseLevel;

	// tape never reaches full black or full white
	luma = luma * 0.93 + 0.03;

	vec3 color = mix( FromTape( clean ), FromTape( vec3( luma, chroma ) ), tapeAmount );
	return vec4( clamp( color, 0.0, 1.0 ), alpha );
}

// ---- end of shared body ----

void main() {
	outColor = TapeScene( vec2( fragUV.x, 1.0 - fragUV.y ) );
}
