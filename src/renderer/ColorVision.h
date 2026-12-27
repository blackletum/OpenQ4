// Copyright (C) 2026 DarkMatter Productions
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

extern idCVar r_colorVisionFilter;
extern idCVar r_colorVisionStrength;

// Two vec4s shared by OpenGL, Vulkan presentation and the HDR scene reference.
// Project a colour difference onto another channel rather than displaying a
// simulation of lost colour. The zero-sum axes leave achromatic pixels alone.
struct colorVisionFilter_t {
	float axis[4]; // RGB contrast axis, then the blend fraction
	float shift[4];

	bool Active() const { return axis[3] > 0.0f; }
};

inline colorVisionFilter_t R_ColorVisionFilter() {
	const float strength = r_colorVisionStrength.GetInteger() * 0.01f;
	if ( strength <= 0.0f ) return {};
	switch ( r_colorVisionFilter.GetInteger() ) {
		case 1: // Protan: give reds a blue cue and some extra green light.
			return { { 1, -1, 0, strength }, { 0, 0.18f, 0.70f, 0 } };
		case 2: // Deutan: move green towards cyan and red towards yellow.
			return { { -1, 1, 0, strength }, { 0.10f, -0.08f, 0.70f, 0 } };
		case 3: // Tritan: carry the blue/yellow difference into red/green.
			return { { -0.5f, -0.5f, 1, strength }, { 0.65f, -0.12f, 0, 0 } };
		default:
			return {};
	}
}
