// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#pragma once

// The pointer the retained menus and the console draw: vector art in the
// stock guicursor_arrow's style (black outline, lit grey facets, soft shadow),
// and in the same style an I-beam over text a click would edit and a double
// arrow over a border, along the way it drags.
enum pointerCursor_t {
	POINTER_ARROW,
	POINTER_TEXT,
	POINTER_RESIZE,				// up and down
	POINTER_RESIZE_WIDE,		// across
	POINTER_RESIZE_LEFT_FOOT,	// both, by a left lower corner
	POINTER_RESIZE_RIGHT_FOOT,
	NUM_POINTER_CURSORS
};

// Draws the pointer's hotspot (the arrow's tip, the others' centre) at
// (x, y) pixels of the frame the 2D pass's 640x480 screen spans, frameWidth by
// frameHeight pixels. `unit` is the pixels in a texel of the stock 32-texel
// cursor. The caller owns the 2D viewport mode and flushes the GUI model.
void UI_DrawPointerCursor( pointerCursor_t shape, float x, float y, float frameWidth, float frameHeight, float unit );
