// Copyright (C) 2026 DarkMatter Productions
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef __CONSOLE_PRESENTATION_H__
#define __CONSOLE_PRESENTATION_H__

#include <cmath>

/*
===============================================================================

	The pull-down console's retained presentation: guis/console.rui.

	The console keeps its model and input; the document only presents them.
	These are the rules between the two: the document's slot counts and
	measures (tools/ui/retained_console.py holds the same figures, and
	tools/tests/console_presentation_contract.py keeps them equal), how a row's
	cells become the document's coloured runs, how a click finds a column
	among the carets the document's font gives, and the scrollbar's thumb.
	They take plain numbers and use no idlib types, so
	tools/tests/native/ConsolePresentationTest.cpp drives this same code.

===============================================================================
*/

namespace oq4console {

// The document's slots.
constexpr int RETAINED_ROWS = 44;			// log rows: a full-height console at 720 dp
constexpr int RETAINED_SEGMENTS = 4;		// coloured runs a row draws
constexpr int RETAINED_NOTIFY_ROWS = 4;		// the console's NUM_CON_TIMES
constexpr int RETAINED_COMPLETION_ROWS = 8;	// the console's CON_COMPLETION_MAX_VISIBLE
// Its measures, in dp on the 720 dp canvas.
constexpr float RETAINED_CANVAS_HEIGHT = 720.0f;
constexpr float RETAINED_ROW_HEIGHT = 16.0f;
constexpr float RETAINED_COMPLETION_ROW_HEIGHT = 20.0f;
constexpr float RETAINED_COMPLETION_PAD = 4.0f;
constexpr float RETAINED_COMPLETION_FOOTER_HEIGHT = 22.0f;
constexpr float RETAINED_COMPLETION_DEFAULT_X = 42.0f;
constexpr float RETAINED_RULER = 100.0f;	// the con-ruler node's side
// A panel shorter than this is compact: its title band goes, and the log takes
// the room, so the lowest console still shows a row over the edit line.
constexpr float RETAINED_COMPACT_HEIGHT = 128.0f;
// What stands over and under the log, and over and under the completion card.
constexpr float RETAINED_LOG_CHROME = 92.0f;
constexpr float RETAINED_LOG_CHROME_COMPACT = 54.0f;
constexpr float RETAINED_COMPLETION_CHROME = 86.0f;
constexpr float RETAINED_COMPLETION_CHROME_COMPACT = 44.0f;

// The heights the panel's border drags to, in percent of the view: con_height's
// range, in steps.
constexpr int HEIGHT_MIN_PERCENT = 10;
constexpr int HEIGHT_MAX_PERCENT = 100;
constexpr int HEIGHT_STEP_PERCENT = 5;
// How far over and under the border the pointer takes hold of it, in dp. Over
// it, the handle's strip, clear of the edit line's field: with the console at
// the view's foot that strip is all there is to take, and it has to reach past
// the few pixels a window's own resize edge may claim.
constexpr float RETAINED_GRIP_OVER = 15.0f;
constexpr float RETAINED_GRIP_OVER_COMPACT = 11.0f;
constexpr float RETAINED_GRIP_UNDER = 8.0f;
// From a side, as far in as the scrollbar's own reach allows.
constexpr float RETAINED_SIDE_GRIP_OVER = 14.0f;

// The widths the panel's sides drag to, con_aspect's names: the view's own, or
// a screen of that shape as tall as the view, centred in it.
struct widthStop_t {
	const char *	name;
	float			aspect;		// 0 the view's own
};
constexpr widthStop_t WIDTH_STOPS[] = {
	{ "full", 0.0f }, { "32:9", 32.0f / 9.0f }, { "21:9", 21.0f / 9.0f }, { "16:9", 16.0f / 9.0f }, { "16:10", 1.6f }, { "4:3", 4.0f / 3.0f }
};
constexpr int NUM_WIDTH_STOPS = sizeof( WIDTH_STOPS ) / sizeof( WIDTH_STOPS[0] );
// A shape this near the view's own is the view's own: a 21:9 screen is sold as
// anything from 2.33 to 2.4.
constexpr float WIDTH_STOP_SHARE = 0.95f;

// The least the panel drops: the lowest height.
constexpr float RETAINED_MIN_PANEL = RETAINED_CANVAS_HEIGHT * HEIGHT_MIN_PERCENT / 100.0f;

/*
====================
SplitSegments

Splits a row's `count` cell colours into at most `maxRuns` runs of one colour.
`starts[i]` receives run i's first cell and `colours[i]` its colour; returns
the number of runs. A row with more colour changes than runs keeps its first
maxRuns - 1 runs, and the last run takes the rest of the row in its own
colour: the text is never lost, only some of its colours. An empty row has no
runs.
====================
*/
inline int SplitSegments( const int *cellColours, int count, int maxRuns, int *starts, int *colours ) {
	if ( cellColours == nullptr || count <= 0 || maxRuns <= 0 ) {
		return 0;
	}
	int runs = 0;
	for ( int i = 0; i < count; ++i ) {
		if ( runs > 0 && cellColours[i] == colours[runs - 1] ) {
			continue;
		}
		if ( runs == maxRuns ) {
			break;
		}
		starts[runs] = i;
		colours[runs] = cellColours[i];
		++runs;
	}
	return runs;
}

/*
====================
NearestCaret

The caret nearest `x` among `count` ascending caret positions (a run's, from
its start): the column a click there places the cursor at. Past the last caret
the columns go on at `advance` apiece, up to `limit` (a selection may reach
past a row's text to the row's end). A midpoint goes to the later caret.
====================
*/
inline int NearestCaret( const float *carets, int count, float x, float advance, int limit ) {
	if ( carets == nullptr || count <= 0 ) {
		return 0;
	}
	if ( limit < count - 1 ) {
		limit = count - 1;
	}
	if ( x <= carets[0] ) {
		return 0;
	}
	const float last = carets[count - 1];
	if ( x >= last ) {
		if ( !( advance > 0.0f ) ) {
			return count - 1;
		}
		const int past = static_cast<int>( ( x - last ) / advance + 0.5f );
		const int column = count - 1 + past;
		return column < limit ? column : limit;
	}
	for ( int i = 1; i < count; ++i ) {
		if ( x < carets[i] ) {
			const float mid = ( carets[i - 1] + carets[i] ) * 0.5f;
			return x < mid ? i - 1 : i;
		}
	}
	return count - 1;
}

/*
====================
CaretAt

Where column `column` starts: its caret, or past the run's end the last caret
and `advance` per column further.
====================
*/
inline float CaretAt( const float *carets, int count, int column, float advance ) {
	if ( carets == nullptr || count <= 0 || column <= 0 ) {
		return 0.0f;
	}
	if ( column < count ) {
		return carets[column];
	}
	return carets[count - 1] + ( column - ( count - 1 ) ) * advance;
}

/*
====================
LogRowLine

The newest log line whose bottom rides at or below the log's foot while the
view sits at smoothed row `displayLine`: ceil(displayLine).
====================
*/
inline int LogRowLine( float displayLine ) {
	return static_cast<int>( std::ceil( displayLine ) );
}

/*
====================
VisibleLogSlots

How many log rows fit wholly inside a log box of height `logHeight` when each
row is `rowHeight` tall and the rows ride `scrollOffsetRows` (0..1) rows below
the log's foot, capped at `maxSlots`.
====================
*/
inline int VisibleLogSlots( float logHeight, float rowHeight, float scrollOffsetRows, int maxSlots ) {
	if ( !( rowHeight > 0.0f ) || maxSlots <= 0 ) {
		return 0;
	}
	const int count = static_cast<int>( std::floor( ( logHeight + scrollOffsetRows * rowHeight ) / rowHeight ) );
	if ( count < 0 ) {
		return 0;
	}
	return count < maxSlots ? count : maxSlots;
}

/*
====================
LogSlotFromY

The log row slot (0 at the foot, increasing upwards) under pointer coordinate
`y`, for a log whose bottom edge is `logBottom`, row height `rowHeight`, and
smooth-scroll downward shift `scrollOffsetRows` (0..1) rows, clamped to
[minSlot, maxSlot].
====================
*/
inline int LogSlotFromY( float logBottom, float rowHeight, float scrollOffsetRows, float y, int minSlot, int maxSlot ) {
	if ( maxSlot < minSlot ) {
		maxSlot = minSlot;
	}
	if ( !( rowHeight > 0.0f ) ) {
		return minSlot;
	}
	const float foot = logBottom + scrollOffsetRows * rowHeight;
	const int slot = static_cast<int>( std::floor( ( foot - y ) / rowHeight ) );
	if ( slot < minSlot ) {
		return minSlot;
	}
	if ( slot > maxSlot ) {
		return maxSlot;
	}
	return slot;
}

/*
====================
ThumbPercent

The scrollbar thumb of a list showing `visible` of `total` entries, scrolled
`position` of the way (0 the head, 1 the foot), as percentages of the track:
its top and its size, never under `minimumPercent` of it.
====================
*/
inline void ThumbPercent( int visible, int total, float position, float minimumPercent, float &topPercent, float &sizePercent ) {
	if ( total <= 0 || visible >= total ) {
		topPercent = 0.0f;
		sizePercent = 100.0f;
		return;
	}
	float size = visible > 0 ? 100.0f * static_cast<float>( visible ) / static_cast<float>( total ) : minimumPercent;
	if ( size < minimumPercent ) {
		size = minimumPercent;
	}
	if ( size > 100.0f ) {
		size = 100.0f;
	}
	if ( !( position > 0.0f ) ) {
		position = 0.0f;
	} else if ( position > 1.0f ) {
		position = 1.0f;
	}
	topPercent = ( 100.0f - size ) * position;
	sizePercent = size;
}

/*
====================
PackColour

An sRGB colour, 0..1 a channel, as the document's 0xRRGGBB number.
====================
*/
inline int PackColour( float r, float g, float b ) {
	const auto channel = []( float value ) {
		if ( !( value > 0.0f ) ) {
			return 0;
		}
		if ( value >= 1.0f ) {
			return 255;
		}
		return static_cast<int>( value * 255.0f + 0.5f );
	};
	return ( channel( r ) << 16 ) | ( channel( g ) << 8 ) | channel( b );
}

/*
====================
PanelHeight

How far the panel drops, in dp: the console's open fraction of the canvas,
but no lower than `limit` (the top of the on-screen keyboard while it docks
under the console), and never less than RETAINED_MIN_PANEL.
====================
*/
inline float PanelHeight( float openFraction, float limit ) {
	float height = openFraction * RETAINED_CANVAS_HEIGHT;
	if ( limit > 0.0f && height > limit ) {
		height = limit;
	}
	if ( height < RETAINED_MIN_PANEL ) {
		height = RETAINED_MIN_PANEL;
	}
	if ( height > RETAINED_CANVAS_HEIGHT ) {
		height = RETAINED_CANVAS_HEIGHT;
	}
	return height;
}

/*
====================
SnapHeightPercent

The height a border dragged to `fraction` of the view takes, in percent: the
nearest step, within the console's limits.
====================
*/
inline int SnapHeightPercent( float fraction ) {
	const float percent = fraction * 100.0f;
	if ( !( percent > static_cast<float>( HEIGHT_MIN_PERCENT ) ) ) {
		return HEIGHT_MIN_PERCENT;
	}
	if ( percent >= static_cast<float>( HEIGHT_MAX_PERCENT ) ) {
		return HEIGHT_MAX_PERCENT;
	}
	return static_cast<int>( std::floor( percent / HEIGHT_STEP_PERCENT + 0.5f ) ) * HEIGHT_STEP_PERCENT;
}

/*
====================
WidthFraction

The share of a view shaped `viewAspect` the panel takes at a stop: all of it
where the stop's shape is as wide as the view, or nearly.
====================
*/
inline float WidthFraction( int stop, float viewAspect ) {
	if ( stop <= 0 || stop >= NUM_WIDTH_STOPS || !( viewAspect > 0.0f ) || !( WIDTH_STOPS[stop].aspect <= viewAspect * WIDTH_STOP_SHARE ) ) {
		return 1.0f;
	}
	return WIDTH_STOPS[stop].aspect / viewAspect;
}

/*
====================
SnapWidthStop

The stop a side dragged to leave `fraction` of the view's width takes: the
nearest of those narrower than the view, or the full width.
====================
*/
inline int SnapWidthStop( float fraction, float viewAspect ) {
	int best = 0;
	for ( int stop = 1; stop < NUM_WIDTH_STOPS; ++stop ) {
		const float share = WidthFraction( stop, viewAspect );
		if ( share < 1.0f && std::fabs( share - fraction ) < std::fabs( WidthFraction( best, viewAspect ) - fraction ) ) {
			best = stop;
		}
	}
	return best;
}

/*
====================
LogHeight / CompletionSpace

The room a panel `panelHeight` dp tall leaves its log, and the completion card
over its edit line. A laid-out height comes back from pixels, so the card's
room counts from the nearest dp.
====================
*/
inline float LogHeight( float panelHeight ) {
	return panelHeight - ( panelHeight < RETAINED_COMPACT_HEIGHT ? RETAINED_LOG_CHROME_COMPACT : RETAINED_LOG_CHROME );
}

inline float CompletionSpace( float panelHeight ) {
	const float height = std::floor( panelHeight + 0.5f );
	return height - ( height < RETAINED_COMPACT_HEIGHT ? RETAINED_COMPLETION_CHROME_COMPACT : RETAINED_COMPLETION_CHROME );
}

/*
====================
GripOver

How far over the border of a panel `panelHeight` dp tall the pointer takes it.
====================
*/
inline float GripOver( float panelHeight ) {
	return panelHeight < RETAINED_COMPACT_HEIGHT ? RETAINED_GRIP_OVER_COMPACT : RETAINED_GRIP_OVER;
}

/*
====================
CompletionCardHeight / MaxVisibleCompletionRows

The completion card's height for `visibleRows` entries (with or without its
metadata footer), and the most rows that fit inside `availableHeight` dp above
the edit line so a reduced-height console never clips the card off screen.
====================
*/
inline float CompletionCardHeight( int visibleRows, bool hasFooter ) {
	if ( visibleRows <= 0 ) {
		return 0.0f;
	}
	return visibleRows * RETAINED_COMPLETION_ROW_HEIGHT + 2.0f * RETAINED_COMPLETION_PAD +
		( hasFooter ? RETAINED_COMPLETION_FOOTER_HEIGHT : 0.0f );
}

inline int MaxVisibleCompletionRows( float availableHeight, bool hasFooter, int maxRows ) {
	if ( maxRows <= 0 ) {
		return 0;
	}
	const float overhead = 2.0f * RETAINED_COMPLETION_PAD + ( hasFooter ? RETAINED_COMPLETION_FOOTER_HEIGHT : 0.0f );
	const float rowsSpace = availableHeight - overhead;
	if ( rowsSpace < RETAINED_COMPLETION_ROW_HEIGHT ) {
		return availableHeight >= ( RETAINED_COMPLETION_ROW_HEIGHT + 2.0f * RETAINED_COMPLETION_PAD ) ? 1 : 0;
	}
	int fit = static_cast<int>( rowsSpace / RETAINED_COMPLETION_ROW_HEIGHT );
	if ( fit < 1 ) {
		fit = 1;
	}
	if ( fit > maxRows ) {
		fit = maxRows;
	}
	return fit;
}

}	// namespace oq4console

#endif /* !__CONSOLE_PRESENTATION_H__ */
