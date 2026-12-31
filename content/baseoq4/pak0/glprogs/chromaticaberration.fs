// openQ4 chromatic aberration (r_chromaticAberration): colour fringing toward the
// edges of the 3D view, as through a real lens. Drawn over the finished world and
// before the HUD, so text stays sharp. post_chromatic_aberration.frag is the
// Vulkan twin; tools/tests/screen_filters.py keeps the shared body identical.
uniform sampler2D Scene;
uniform vec2 invTexSize;
uniform vec2 texScale;				// view size / scene texture size
uniform vec2 aberrationParams;		// x: strength, y: view aspect

#define aberrationStrength	aberrationParams.x
#define viewAspect			aberrationParams.y

vec4 SceneTexel( vec2 uv ) {
	return texture2D( Scene, uv );
}

// ---- shared body: chromaticaberration.fs and post_chromatic_aberration.frag ----

// A lens bends each colour by a slightly different amount, so the red image is a
// touch larger than the blue one. Splitting the picture into three shifted copies
// shows as hard red and blue ghosts; sampling along the spectrum between the two
// ends gives the smooth fringe a real lens has. A wide fringe takes more samples,
// or its steps would show.
const float SPECTRUM_TAPS_LEAST = 8.0;
const float SPECTRUM_TAPS_MOST = 32.0;

vec4 AberratedScene( vec2 uv ) {
	vec4 centre = SceneTexel( uv );
	vec2 centred = uv / texScale - 0.5;

	// 0 on the optical axis, 1 in the corners of the view, whatever its shape
	vec2 lens = vec2( centred.x * viewAspect, centred.y );
	float falloff = dot( lens, lens ) * 4.0 / ( viewAspect * viewAspect + 1.0 );
	vec2 spread = centred * falloff * aberrationStrength * 0.012 * texScale;

	// less than an eighth of a pixel from end to end: nothing to see, so leave
	// the middle of the view exactly as it was drawn
	vec2 pixels = abs( spread ) / invTexSize;
	float reach = max( pixels.x, pixels.y );
	if ( reach < 0.0625 ) {
		return centre;
	}

	vec2 uvMin = invTexSize * 0.5;
	vec2 uvMax = texScale - invTexSize * 0.5;
	float taps = floor( clamp( reach, SPECTRUM_TAPS_LEAST, SPECTRUM_TAPS_MOST ) );
	vec3 color = vec3( 0.0 );
	vec3 total = vec3( 0.0 );
	for ( float tap = 0.5; tap < SPECTRUM_TAPS_MOST; tap += 1.0 ) {
		if ( tap > taps ) {
			break;
		}
		// -1 is the blue end of the spectrum, 1 the red end
		float wave = tap / taps * 2.0 - 1.0;
		vec3 band = vec3( max( wave, 0.0 ), 1.0 - abs( wave ), max( -wave, 0.0 ) );
		color += SceneTexel( clamp( uv - spread * wave, uvMin, uvMax ) ).rgb * band;
		total += band;
	}
	return vec4( color / total, centre.a );
}

// ---- end of shared body ----

void main() {
	gl_FragColor = AberratedScene( gl_TexCoord[0].st );
}
