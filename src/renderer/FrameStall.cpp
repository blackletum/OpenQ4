// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.

#include "tr_local.h"
#include "FrameStall.h"
#include "RendererMetrics.h"

#include <atomic>
#include <mutex>

static std::atomic<unsigned int> frameStallMicroseconds[ RENDER_STALL_COUNT ];
static std::atomic<unsigned int> frameStallCounts[ RENDER_STALL_COUNT ];

// Only stalls that name a cause take the lock, and those are rare in play. The
// text is copied: the module that owns it can be unloaded before it is printed.
static std::mutex frameStallDetailMutex;
static unsigned long long frameStallDetailMicroseconds[ RENDER_STALL_COUNT ];
static char frameStallDetails[ RENDER_STALL_COUNT ][ RENDER_STALL_DETAIL_CHARS ];

void R_FrameStall_Add( renderStall_t stall, unsigned long long microseconds, const char *detail ) {
	if ( stall < 0 || stall >= RENDER_STALL_COUNT ) {
		return;
	}
	const unsigned int added = microseconds > 0x7fffffffull ? 0x7fffffffu : static_cast<unsigned int>( microseconds );
	frameStallMicroseconds[ stall ].fetch_add( added, std::memory_order_relaxed );
	frameStallCounts[ stall ].fetch_add( 1u, std::memory_order_relaxed );
	if ( detail == NULL || detail[ 0 ] == '\0' ) {
		return;
	}
	std::lock_guard<std::mutex> lock( frameStallDetailMutex );
	if ( frameStallDetails[ stall ][ 0 ] == '\0' || microseconds > frameStallDetailMicroseconds[ stall ] ) {
		frameStallDetailMicroseconds[ stall ] = microseconds;
		idStr::Copynz( frameStallDetails[ stall ], detail, sizeof( frameStallDetails[ stall ] ) );
	}
}

void R_FrameStall_Take( renderFrameStalls_t &out ) {
	bool any = false;
	for ( int i = 0; i < RENDER_STALL_COUNT; ++i ) {
		out.microseconds[ i ] = frameStallMicroseconds[ i ].exchange( 0u, std::memory_order_relaxed );
		out.counts[ i ] = frameStallCounts[ i ].exchange( 0u, std::memory_order_relaxed );
		out.details[ i ][ 0 ] = '\0';
		any = any || out.counts[ i ] != 0u;
	}
	if ( !any ) {
		return;
	}
	std::lock_guard<std::mutex> lock( frameStallDetailMutex );
	for ( int i = 0; i < RENDER_STALL_COUNT; ++i ) {
		if ( out.counts[ i ] == 0u || frameStallDetails[ i ][ 0 ] == '\0' ) {
			continue;
		}
		idStr::Copynz( out.details[ i ], frameStallDetails[ i ], sizeof( out.details[ i ] ) );
		frameStallDetails[ i ][ 0 ] = '\0';
		frameStallDetailMicroseconds[ i ] = 0ull;
	}
}

frameStallScope_t::frameStallScope_t( renderStall_t kind, const char *cause )
	: stall( kind ), detail( cause ), begin( R_RendererMetrics_CpuClock() ) {
}

frameStallScope_t::~frameStallScope_t() {
	const unsigned long long end = R_RendererMetrics_CpuClock();
	R_FrameStall_Add( stall, end > begin ? end - begin : 0ull, detail );
}
