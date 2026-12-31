// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.

#include "../idlib/precompiled.h"

#include "HitchLog.h"
#include "HitchLogLocal.h"
#include "../renderer/RenderSystem.h"

#include <atomic>
#include <ctime>
#include <thread>
#if defined( _MSC_VER ) && defined( _M_X64 )
#include <intrin.h>
#endif

/*
===============================================================================

	Hitch log (com_hitchLog, listHitches)

	A player's report of "70 to 90 ms spikes" came with a log that could not say
	what any of those frames waited on (#258): the renderer's timers only run
	under r_rendererMetrics and cover two of its waits. This times every frame's
	phases, asks the renderer what it waited for, and prints one line for a frame
	that stands out, at most one a second. The cost of an ordinary frame is eight
	clock reads, one read of the thread's processor time and the renderer's own
	counters.

===============================================================================
*/

static idCVar com_hitchLog( "com_hitchLog", "1", CVAR_SYSTEM | CVAR_INTEGER,
	"1 = log one line, at most once a second, for a frame that took over 33 ms and three times as long as the frames before it, with what it spent the time on, 2 = also for one over 16 ms and twice as long, 0 = off; listHitches shows the last 32 of either", 0, 2, idCmdSystem::ArgCompletion_Integer<0,2> );

struct hitchRecord_t {
	openq4::FrameWorkSample	work;
	double					typicalMsec = 0.0;
	int						gameMsec = 0;
	int						frontEndMsec = 0;
	int						backEndMsec = 0;
	int						framesSinceLoad = 0;
	double					threadMsec = -1.0;	// processor time of the main thread; < 0: not known
	double					jobMsec = 0.0;		// spent on parallel work, its own share and the wait for the rest
	int						fileBytes = 0;		// read by any thread
	renderFrameStalls_t		stalls;
};

static openq4::HitchFrameTimer hitchTimer;
static openq4::HitchDetector hitchDetector;
static openq4::HitchPrintLimiter hitchPrintLimiter;
static int hitchFramesSinceLoad = 0;

// Short ones have a list of their own, so that many of them do not push out
// the one freeze a player reports.
struct hitchList_t {
	openq4::HitchRing<hitchRecord_t>	ring;
	int									total = 0;
};
static hitchList_t hitchLong;
static hitchList_t hitchShort;

// What every frame since the last load waited for, hitch or not: a wait too
// short to stand out still shows here when many frames make it.
struct hitchStallTotal_t {
	unsigned int	frames = 0;
	unsigned int	count = 0;
	unsigned int	longestMicroseconds = 0;	// in one frame
	double			milliseconds = 0.0;
	char			longestDetail[ RENDER_STALL_DETAIL_CHARS ] = {};
};
static hitchStallTotal_t hitchStallTotals[ RENDER_STALL_COUNT ];

// in the order of renderStall_t
static const char * const hitchStallNames[] = {
	"render thread", "latency sleep", "GPU fence", "upload wait", "device idle", "swapchain",
	"image acquire", "submit", "present", "pipelines", "cache write", "textures", "allocation", "readback"
};
static_assert( sizeof( hitchStallNames ) / sizeof( hitchStallNames[ 0 ] ) == RENDER_STALL_COUNT,
	"every renderStall_t needs its name in the hitch log" );

// The thread that runs the frames; until the first one, no thread. Others ask
// whether they are it.
static std::atomic<std::thread::id> hitchThread{ std::thread::id() };
static int hitchJobDepth = 0;
static double hitchJobTicks = 0.0;

hitchJobScope_t::hitchJobScope_t()
	: counted( std::this_thread::get_id() == hitchThread.load( std::memory_order_relaxed ) && hitchJobDepth++ == 0 ),
	  begin( counted ? Sys_GetClockTicks() : 0.0 ) {
}

hitchJobScope_t::~hitchJobScope_t() {
	if ( std::this_thread::get_id() == hitchThread.load( std::memory_order_relaxed ) ) {
		hitchJobDepth--;
	}
	if ( counted ) {
		hitchJobTicks += Sys_GetClockTicks() - begin;
	}
}

/*
====================
HitchLog_ThreadMsec

Processor time the calling thread has used, in ms from an arbitrary start, or
less than 0 where it cannot be told. A long frame in which the main thread
hardly ran was held up: by a wait inside the driver, by the disk or by another
program that had the processor. One in which it ran throughout did work.
====================
*/
static double HitchLog_ThreadMsec( double nowMsec ) {
#if defined( _MSC_VER ) && defined( _M_X64 )
	// Windows counts a thread's time in ticks of the time stamp counter, and
	// its clocks in ms are too coarse for one frame. The rate of the counter
	// comes from the clock, over the time since the first call.
	static unsigned long long firstTicks = 0;
	static double firstMsec = 0.0;
	const unsigned long long ticks = __rdtsc();
	if ( firstTicks == 0 ) {
		firstTicks = ticks;
		firstMsec = nowMsec;
	}
	ULONG64 threadTicks = 0;
	if ( nowMsec - firstMsec < 1000.0 || ticks <= firstTicks || !QueryThreadCycleTime( GetCurrentThread(), &threadTicks ) ) {
		return -1.0;
	}
	return static_cast<double>( threadTicks ) * ( nowMsec - firstMsec ) / static_cast<double>( ticks - firstTicks );
#elif !defined( _WIN32 ) && defined( CLOCK_THREAD_CPUTIME_ID )
	(void)nowMsec;
	timespec now;
	return clock_gettime( CLOCK_THREAD_CPUTIME_ID, &now ) == 0
			? static_cast<double>( now.tv_sec ) * 1000.0 + static_cast<double>( now.tv_nsec ) / 1000000.0 : -1.0;
#else
	(void)nowMsec;
	return -1.0;
#endif
}

static double HitchLog_PhaseMsec( const hitchRecord_t &record, openq4::FrameWorkPhase phase ) {
	return record.work.milliseconds[ static_cast<int>( phase ) ];
}

/*
====================
HitchLog_Describe

"frame 5120 at 93.4 s: 84.2 ms (usually 8.3), main thread ran 12.7: session 3.0,
draw 80.9 (front end 2, back end 78); waited: device idle 71.3 (shadow idle
release)"

Phases and waits under half a millisecond say nothing about a hitch and are
left out. The waits are part of the phases above them, not in addition to them.
====================
*/
static idStr HitchLog_Describe( const hitchRecord_t &record ) {
	static const struct {
		openq4::FrameWorkPhase	phase;
		const char *			name;
	} phases[] = {
		{ openq4::FrameWorkPhase::Gap, "between frames" },
		{ openq4::FrameWorkPhase::Wait, "limiter" },
		{ openq4::FrameWorkPhase::Events, "events" },
		{ openq4::FrameWorkPhase::Configuration, "configuration" },
		{ openq4::FrameWorkPhase::Commands, "commands" },
		{ openq4::FrameWorkPhase::Session, "session" },
		{ openq4::FrameWorkPhase::Draw, "draw" },
		{ openq4::FrameWorkPhase::Tail, "tail" }
	};
	idStr text = va( "frame %d at %.1f s: %.1f ms", record.work.frame, record.work.startMs / 1000.0, record.work.Total() );
	if ( record.typicalMsec > 0.0 ) {
		text += va( " (usually %.1f)", record.typicalMsec );
	} else {
		text += va( " (%d frames after a load)", record.framesSinceLoad );
	}
	if ( record.threadMsec >= 0.0 ) {
		text += va( ", main thread ran %.1f", record.threadMsec );
	}
	const char *separator = ": ";
	for ( const auto &entry : phases ) {
		const double msec = HitchLog_PhaseMsec( record, entry.phase );
		if ( msec < 0.5 ) {
			continue;
		}
		text += va( "%s%s %.1f", separator, entry.name, msec );
		separator = ", ";
		if ( entry.phase == openq4::FrameWorkPhase::Session && record.gameMsec > 0 ) {
			text += va( " (game %d)", record.gameMsec );
		} else if ( entry.phase == openq4::FrameWorkPhase::Draw ) {
			text += va( " (front end %d, back end %d)", record.frontEndMsec, record.backEndMsec );
		}
	}
	separator = "; waited: ";
	for ( int i = 0; i < RENDER_STALL_COUNT; ++i ) {
		if ( record.stalls.microseconds[ i ] < 500u ) {
			continue;
		}
		text += va( "%s%s %.1f", separator, hitchStallNames[ i ], record.stalls.microseconds[ i ] / 1000.0 );
		separator = ", ";
		if ( record.stalls.counts[ i ] > 1u ) {
			text += va( " in %u", record.stalls.counts[ i ] );
		}
		if ( record.stalls.details[ i ][ 0 ] != '\0' ) {
			text += va( " (%s)", record.stalls.details[ i ] );
		}
	}
	if ( record.jobMsec >= 0.5 ) {
		text += va( "; parallel work %.1f", record.jobMsec );
	}
	if ( record.fileBytes >= 1024 ) {
		text += va( "; read %.1f KiB of files", record.fileBytes / 1024.0 );
	}
	return text;
}

void HitchLog_BeginFrame( double nowMsec ) {
	hitchThread.store( std::this_thread::get_id(), std::memory_order_relaxed );
	hitchTimer.Begin( nowMsec );
}

void HitchLog_Mark( openq4::FrameWorkPhase phase, double nowMsec ) {
	hitchTimer.Mark( phase, nowMsec );
}

void HitchLog_AbortFrame( void ) {
	hitchTimer.Abort();
}

/*
====================
HitchLog_EndFrame

loading says that a level load or its loading screen ran inside this frame; its
length means nothing, and neither does the pace of the frames before it.
====================
*/
void HitchLog_EndFrame( int frame, double nowMsec, bool loading, int gameMsec, int frontEndMsec, int backEndMsec ) {
	// Taken every frame, whether it is used or not, so that a hitch only ever
	// reports its own waits.
	hitchRecord_t record;
	if ( renderSystem != NULL ) {
		renderSystem->TakeFrameStalls( record.stalls );
	}
	record.jobMsec = hitchJobTicks * 1000.0 / Sys_ClockTicksPerSecond();
	hitchJobTicks = 0.0;
	// a load sets the count back
	static int lastFileBytes = 0;
	const int fileBytes = fileSystem->GetReadCount();
	record.fileBytes = Max( 0, fileBytes - lastFileBytes );
	lastFileBytes = fileBytes;
	static double lastThreadMsec = -1.0;
	const double threadMsec = com_hitchLog.GetInteger() != 0 ? HitchLog_ThreadMsec( nowMsec ) : -1.0;
	const double previousThreadMsec = lastThreadMsec;
	lastThreadMsec = threadMsec;
	if ( !hitchTimer.End( frame, nowMsec ) ) {
		return;
	}
	if ( loading ) {
		hitchDetector.Reset();
		hitchFramesSinceLoad = 0;
		for ( hitchStallTotal_t &total : hitchStallTotals ) {
			total = hitchStallTotal_t();
		}
		return;
	}
	hitchFramesSinceLoad++;
	for ( int i = 0; i < RENDER_STALL_COUNT; ++i ) {
		if ( record.stalls.counts[ i ] == 0u ) {
			continue;
		}
		hitchStallTotal_t &total = hitchStallTotals[ i ];
		total.frames++;
		total.count += record.stalls.counts[ i ];
		if ( record.stalls.microseconds[ i ] > total.longestMicroseconds ) {
			total.longestMicroseconds = record.stalls.microseconds[ i ];
			idStr::Copynz( total.longestDetail, record.stalls.details[ i ], sizeof( total.longestDetail ) );
		}
		total.milliseconds += record.stalls.microseconds[ i ] / 1000.0;
	}
	const openq4::HitchKind kind = hitchDetector.Add( hitchTimer.Sample().Total() );
	if ( kind == openq4::HITCH_NONE || com_hitchLog.GetInteger() == 0 ) {
		return;
	}
	record.work = hitchTimer.Sample();
	record.typicalMsec = hitchDetector.TypicalMsec();
	record.gameMsec = gameMsec;
	record.frontEndMsec = frontEndMsec;
	record.backEndMsec = backEndMsec;
	record.framesSinceLoad = hitchFramesSinceLoad;
	if ( threadMsec >= 0.0 && previousThreadMsec >= 0.0 ) {
		// the rate of the counter is still being refined between two reads
		record.threadMsec = idMath::ClampFloat( 0.0f, static_cast<float>( record.work.Total() ),
				static_cast<float>( threadMsec - previousThreadMsec ) );
	}
	hitchList_t &list = kind == openq4::HITCH_LONG ? hitchLong : hitchShort;
	list.ring.Add( record );
	list.total++;
	if ( kind == openq4::HITCH_SHORT && com_hitchLog.GetInteger() < 2 ) {
		return;
	}
	int unprinted = 0;
	if ( hitchPrintLimiter.Take( nowMsec, unprinted ) ) {
		const idStr text = HitchLog_Describe( record );
		if ( unprinted > 0 ) {
			common->Printf( "Hitch: %s (%d more since the last line, see listHitches)\n", text.c_str(), unprinted );
		} else {
			common->Printf( "Hitch: %s\n", text.c_str() );
		}
	}
}

static void HitchLog_PrintList( const hitchList_t &list, const char *what ) {
	if ( list.total == 0 ) {
		return;
	}
	common->Printf( "The last %d of %d %s, times in ms (waits are part of the phases before them):\n", list.ring.Num(), list.total, what );
	for ( int i = 0; i < list.ring.Num(); ++i ) {
		common->Printf( "  %s\n", HitchLog_Describe( list.ring[ i ] ).c_str() );
	}
}

void HitchLog_List_f( const idCmdArgs &args ) {
	(void)args;
	HitchLog_PrintList( hitchShort, "short hitches (over 16 ms and twice the usual frame)" );
	HitchLog_PrintList( hitchLong, "hitches (over 33 ms and three times the usual frame)" );
	if ( hitchShort.total == 0 && hitchLong.total == 0 ) {
		common->Printf( "No hitches recorded%s\n", com_hitchLog.GetInteger() != 0 ? "" : " (com_hitchLog is 0)" );
	}
	common->Printf( "The renderer's waits in the %d frames since the last load:\n", hitchFramesSinceLoad );
	for ( int i = 0; i < RENDER_STALL_COUNT; ++i ) {
		const hitchStallTotal_t &total = hitchStallTotals[ i ];
		if ( total.count > 0u ) {
			const bool named = total.longestDetail[ 0 ] != '\0';
			common->Printf( "  %-13s %.1f ms, %u times in %u frames, at most %.2f ms in one%s%s%s\n", hitchStallNames[ i ],
					total.milliseconds, total.count, total.frames, total.longestMicroseconds / 1000.0,
					named ? " (" : "", total.longestDetail, named ? ")" : "" );
		}
	}
}
