// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.

#include "tr_local.h"
#include "DisplayPresentation.h"
#include "ImageDemandLoad.h"
#include "RendererResourceSettings.h"

#ifdef OPENQ4_RENDERER_VK_MODULE
#include "Vulkan/vk_Image.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

idCVar image_demandLoad( "image_demandLoad", "1", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan: a texture that a 3D draw finds missing is loaded between frames, decoded by the image workers, and the "
	"draw uses a plain stand-in until it arrives. 0 loads it inside the draw, which stalls that frame" );
idCVar image_demandLoadFrameMsec( "image_demandLoadFrameMsec", "4", CVAR_RENDERER | CVAR_INTEGER,
	"milliseconds one frame may spend on textures that draws found missing (at least one texture a frame)", 1, 100 );
idCVar image_demandLoadFrameKB( "image_demandLoadFrameKB", "32768", CVAR_RENDERER | CVAR_INTEGER,
	"kilobytes of textures that draws found missing one frame may upload (at least one texture a frame)", 256, 1048576 );

// ImageManager.cpp: the image workers, shared with the reload a texture setting change does
int		R_ImageDecodeWorkers_Count( void );
bool	R_ImageDecodeWorkers_Submit( const std::shared_ptr<imageDecodeJob_t> &job );
void	R_ImageDecodeWorkers_StopIfIdle( void );

// A failed attempt is not repeated before this much time has passed.
static const int IMAGE_DEMAND_RETRY_MSEC = 5000;
// Requests one frame can hand over. The Vulkan image table has as many slots,
// so no more images than this can be resident either. Requests come from inside
// draws, hence the fixed storage.
static const int IMAGE_DEMAND_CAPACITY = 4096;
// An off-screen request that waited this many services is treated as a drawn one.
static const int IMAGE_DEMAND_AGE_SERVICES = 60;
// Decodes in flight per worker and the source bytes they may hold, as for the
// reload after a texture setting change.
static const int IMAGE_DEMAND_JOBS_PER_WORKER = 3;
static const size_t IMAGE_DEMAND_JOB_BYTES = size_t( 256 ) << 20;
// Services without any work before the image workers are let go.
static const int IMAGE_DEMAND_IDLE_SERVICES = 240;
// A load the player can notice is reported, but not more often than this.
static const double IMAGE_DEMAND_SLOW_MSEC = 4.0;
static const int IMAGE_DEMAND_REPORT_MSEC = 5000;

struct imageDemandEntry_t {
	idImage *	image;
	int			requestedMsec;
	int			requestedService;
};

struct imageDemandDecode_t {
	idImage *							image;
	std::shared_ptr<imageDecodeJob_t>	job;
	int									requestedMsec;
};

// Written by any thread under the mutex; the count is also read without it to
// see that nothing was requested.
static std::mutex				imageDemandMutex;
static imageDemandEntry_t		imageDemandInbox[ IMAGE_DEMAND_CAPACITY ];
static std::atomic<int>			imageDemandInboxCount( 0 );
static std::atomic<int>			imageDemandService( 0 );

// main thread only
static std::vector<imageDemandEntry_t>	imageDemandPending;
static std::deque<imageDemandDecode_t>	imageDemandDecodes;
static int								imageDemandIdleServices = 0;
static bool								imageDemandWorkersUsed = false;

// Draws can load on the render thread (r_vkRenderThread 1), so the counters
// both sides write are atomic.
static struct imageDemandStats_t {
	std::atomic<int>		requests{ 0 };
	std::atomic<int>		refused{ 0 };			// the inbox was full
	std::atomic<int>		loadsNow{ 0 };			// loaded where they were asked for
	std::atomic<int64>		loadsNowUsec{ 0 };
	std::atomic<int>		loadsNowLongestUsec{ 0 };
	std::atomic<int>		failed{ 0 };
	int						frontEndLoads = 0;		// asked for by name during play
	double					frontEndMsec = 0.0;
	double					frontEndLongestMsec = 0.0;
	int						served = 0;
	int						decoded = 0;			// of those, decoded by an image worker
	int						dropped = 0;			// resident before their turn came
	int						frames = 0;
	double					workMsec = 0.0;
	double					longestFrameMsec = 0.0;
	int						longestWaitMsec = 0;
} imageDemandStats;

static double R_ImageDemand_ClockMsec( void ) {
	return std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now().time_since_epoch() ).count();
}

static bool R_ImageDemand_FilesBelongToMainThread( void ) {
	return R_RenderThread_OnRenderThread() && R_RenderThread_FrontEndMayOverlap();
}

/*
====================
R_ImageDemand_NeedsImmediate

A missing glyph, menu picture or captured texture is worse than a stall. Cube
maps are decoded on the main thread whatever asks for them, so queueing one
would only add frames without a sky.
====================
*/
static bool R_ImageDemand_NeedsImmediate( const idImage *image, const viewDef_t *view ) {
	if ( !image_demandLoad.GetBool() || !image->IsFileBacked() ) {
		return true;
	}
	if ( image->GetUsage() == TD_FONT || image->GetDeclaredPolicy().cube != CF_2D ) {
		return true;
	}
	// a 2D view has no entities
	if ( view == NULL || view->viewEntitys == NULL ) {
		return true;
	}
	if ( R_LoadingScreenActive() || R_SubmittedTakingScreenshot() || view->temporalCaptureFrame ) {
		return true;
	}
	if ( session != NULL && session->readDemo != NULL ) {
		return true;
	}
	static const char *const interfaceImages[] = { "guis/", "gfx/guis/", "fonts/", "ui/" };
	for ( const char *prefix : interfaceImages ) {
		if ( idStr::Icmpn( image->GetName(), prefix, static_cast<int>( strlen( prefix ) ) ) == 0 ) {
			return true;
		}
	}
	return false;
}

bool R_ImageDemand_MayLoad( const idImage *image ) {
	if ( image == NULL || !image->DemandLoadDue( Sys_Milliseconds() ) || R_DisplayPresentationAwaitsRestart() ) {
		return false;
	}
	// A render target has no contents to load; the pass that owns it makes it.
	if ( image->IsScratchImage() ) {
		return false;
	}
#ifdef OPENQ4_RENDERER_VK_MODULE
	if ( VK_Image_TableExhausted() ) {
		return false;
	}
#endif
	return true;
}

static void R_ImageDemand_Failed( idImage *image ) {
	const int now = Sys_Milliseconds();
	image->DeferDemandLoad( now + IMAGE_DEMAND_RETRY_MSEC );
	imageDemandStats.failed++;
	static std::atomic<int> nextWarningMsec( 0 );
	if ( now >= nextWarningMsec.load( std::memory_order_relaxed ) ) {
		nextWarningMsec.store( now + IMAGE_DEMAND_REPORT_MSEC, std::memory_order_relaxed );
		common->Warning( "could not load '%s' for a draw; it uses a plain texture instead", image->GetName() );
	}
}

bool R_ImageDemand_LoadNow( idImage *image ) {
	if ( image == NULL ) {
		return false;
	}
	if ( image->IsLoaded() ) {
		return true;
	}
	if ( R_ImageDemand_FilesBelongToMainThread() || !R_ImageDemand_MayLoad( image ) ) {
		return false;
	}
	const double start = R_ImageDemand_ClockMsec();
	image->ActuallyLoadImage( true );
	if ( !image->IsLoaded() ) {
		R_ImageDemand_Failed( image );
		return false;
	}
	if ( R_LoadingScreenActive() ) {
		return true;
	}
	const double msec = R_ImageDemand_ClockMsec() - start;
	const int usec = static_cast<int>( msec * 1000.0 );
	imageDemandStats.loadsNow++;
	imageDemandStats.loadsNowUsec += usec;
	int longest = imageDemandStats.loadsNowLongestUsec.load();
	while ( usec > longest && !imageDemandStats.loadsNowLongestUsec.compare_exchange_weak( longest, usec ) ) {
	}
	if ( msec > IMAGE_DEMAND_SLOW_MSEC ) {
		static std::atomic<int> nextReportMsec( 0 );
		const int now = Sys_Milliseconds();
		if ( now >= nextReportMsec.load( std::memory_order_relaxed ) ) {
			nextReportMsec.store( now + IMAGE_DEMAND_REPORT_MSEC, std::memory_order_relaxed );
			common->DPrintf( "A draw waited %.1f ms for texture '%s' (%d such loads so far, %.0f ms)\n", msec, image->GetName(),
				imageDemandStats.loadsNow.load(), imageDemandStats.loadsNowUsec.load() / 1000.0 );
		}
	}
	return true;
}

void R_ImageDemand_FrontEndLoad( idImage *image ) {
	const double start = R_ImageDemand_ClockMsec();
	image->ActuallyLoadImage( false );	// load is from front end
	if ( tr.primaryWorld == NULL || R_LoadingScreenActive() ) {
		return;
	}
	const double msec = R_ImageDemand_ClockMsec() - start;
	imageDemandStats.frontEndLoads++;
	imageDemandStats.frontEndMsec += msec;
	imageDemandStats.frontEndLongestMsec = Max( imageDemandStats.frontEndLongestMsec, msec );
	if ( msec > IMAGE_DEMAND_SLOW_MSEC ) {
		common->DPrintf( "Loading texture '%s' during play took %.1f ms\n", image->GetName(), msec );
	}
}

void R_ImageDemand_Request( idImage *image, imageDemandClass_t demandClass ) {
	if ( image == NULL || image->IsLoaded() ) {
		return;
	}
	std::atomic<unsigned char> &queued = image->DemandClass();
	unsigned char current = queued.load( std::memory_order_acquire );
	if ( current == IMAGE_DEMAND_NONE && !R_ImageDemand_MayLoad( image ) ) {
		return;
	}
	while ( current < demandClass ) {
		if ( !queued.compare_exchange_weak( current, demandClass, std::memory_order_acq_rel ) ) {
			continue;
		}
		if ( current != IMAGE_DEMAND_NONE ) {
			return;		// already queued, now with the higher class
		}
		std::lock_guard<std::mutex> lock( imageDemandMutex );
		const int count = imageDemandInboxCount.load( std::memory_order_relaxed );
		if ( count >= IMAGE_DEMAND_CAPACITY ) {
			queued.store( IMAGE_DEMAND_NONE, std::memory_order_release );
			imageDemandStats.refused++;
			return;
		}
		imageDemandInbox[ count ] = { image, Sys_Milliseconds(), imageDemandService.load( std::memory_order_relaxed ) };
		imageDemandInboxCount.store( count + 1, std::memory_order_release );
		imageDemandStats.requests++;
		return;
	}
}

bool R_ImageDemand_Resolve( idImage *image, const viewDef_t *view ) {
	if ( image == NULL ) {
		return false;
	}
	if ( image->IsLoaded() ) {
		return true;
	}
	if ( R_ImageDemand_FilesBelongToMainThread() || !R_ImageDemand_NeedsImmediate( image, view ) ) {
		R_ImageDemand_Request( image, IMAGE_DEMAND_DRAWN );
		return false;
	}
	return R_ImageDemand_LoadNow( image );
}

bool R_ImageDemand_IsPending( const idImage *image ) {
	return image != NULL && image->DemandClass().load( std::memory_order_acquire ) != IMAGE_DEMAND_NONE;
}

int R_ImageDemand_Pending( void ) {
	return imageDemandInboxCount.load( std::memory_order_acquire ) + static_cast<int>( imageDemandPending.size() )
		+ static_cast<int>( imageDemandDecodes.size() );
}

int R_ImageDemand_DecodesInFlight( void ) {
	return static_cast<int>( imageDemandDecodes.size() );
}

// An image left the queue: resident, or not to be tried again for a while.
static void R_ImageDemand_Finish( idImage *image, int requestedMsec, bool decoded ) {
	if ( image->IsLoaded() ) {
		imageDemandStats.served++;
		imageDemandStats.decoded += decoded ? 1 : 0;
		imageDemandStats.longestWaitMsec = Max( imageDemandStats.longestWaitMsec, Sys_Milliseconds() - requestedMsec );
	} else {
		R_ImageDemand_Failed( image );
	}
	image->DemandClass().store( IMAGE_DEMAND_NONE, std::memory_order_release );
}

/*
====================
R_ImageDemand_Service

Called once a frame with the render thread joined and before the back end gets
the frame, so what is loaded here is already drawn by that frame. At least one
image is taken however large it is; after that the frame's budget decides.
====================
*/
void R_ImageDemand_Service( void ) {
	const int service = imageDemandService.fetch_add( 1, std::memory_order_relaxed ) + 1;
	if ( R_ImageDemand_Pending() == 0 ) {
		if ( imageDemandWorkersUsed && ++imageDemandIdleServices >= IMAGE_DEMAND_IDLE_SERVICES ) {
			imageDemandWorkersUsed = false;
			R_ImageDecodeWorkers_StopIfIdle();
		}
		return;
	}
	imageDemandIdleServices = 0;
	// A device that waits for a restart takes no images; the restart clears the
	// queue and loads everything.
	if ( !tr.IsOpenGLRunning() || R_DisplayPresentationAwaitsRestart() || !R_ImagePolicyOperationAllowed() ) {
		return;
	}
	R_RenderThread_Sync( "image demand" );

	{
		std::lock_guard<std::mutex> lock( imageDemandMutex );
		const int count = imageDemandInboxCount.load( std::memory_order_relaxed );
		imageDemandPending.insert( imageDemandPending.end(), imageDemandInbox, imageDemandInbox + count );
		imageDemandInboxCount.store( 0, std::memory_order_release );
	}

	const double start = R_ImageDemand_ClockMsec();
	const double budgetMsec = image_demandLoadFrameMsec.GetInteger();
	const int64 budgetBytes = static_cast<int64>( image_demandLoadFrameKB.GetInteger() ) * 1024;
	const bool unlimited = R_LoadingScreenActive();
	int steps = 0;
	int64 uploaded = 0;
	const auto overBudget = [&]() {
		return !unlimited && steps > 0
			&& ( uploaded >= budgetBytes || R_ImageDemand_ClockMsec() - start >= budgetMsec );
	};

	// What the workers finished goes first: it only has to be uploaded, and its
	// draws have waited longest.
	size_t running = 0;
	size_t runningBytes = 0;
	for ( size_t i = 0; i < imageDemandDecodes.size(); ) {
		imageDemandDecode_t &entry = imageDemandDecodes[ i ];
		const bool done = entry.job->state.load() == imageDecodeJob_t::DONE;
		if ( !entry.image->IsLoaded() && ( !done || overBudget() ) ) {
			running++;
			runningBytes += done ? 0 : entry.job->tape.bytes;
			i++;
			continue;
		}
		const imageDemandDecode_t finished = entry;
		imageDemandDecodes.erase( imageDemandDecodes.begin() + i );
		if ( finished.image->IsLoaded() ) {
			// a capture or a script loaded it in the meantime
			imageDemandStats.dropped++;
			finished.image->DemandClass().store( IMAGE_DEMAND_NONE, std::memory_order_release );
			continue;
		}
		const bool published = finished.image->PublishDecodeJob( finished.job );
		uploaded += Max( static_cast<int64>( 0 ), static_cast<int64>( finished.image->StorageSize() ) );
		steps++;
		R_ImageDemand_Finish( finished.image, finished.requestedMsec, published );
	}

	// Drawn images first, then the rest, each in the order they were asked for.
	std::stable_partition( imageDemandPending.begin(), imageDemandPending.end(), [service]( const imageDemandEntry_t &entry ) {
		return entry.image->DemandClass().load( std::memory_order_relaxed ) >= IMAGE_DEMAND_DRAWN
			|| service - entry.requestedService >= IMAGE_DEMAND_AGE_SERVICES;
	} );
	const int workers = R_ImageDecodeWorkers_Count();
	size_t next = 0;
	for ( ; next < imageDemandPending.size() && !overBudget(); next++ ) {
		const imageDemandEntry_t entry = imageDemandPending[ next ];
		if ( entry.image->IsLoaded() ) {
			imageDemandStats.dropped++;
			entry.image->DemandClass().store( IMAGE_DEMAND_NONE, std::memory_order_release );
			continue;
		}
		if ( workers > 0 && ( running >= static_cast<size_t>( workers * IMAGE_DEMAND_JOBS_PER_WORKER )
				|| runningBytes >= IMAGE_DEMAND_JOB_BYTES ) ) {
			break;
		}
		steps++;
		std::shared_ptr<imageDecodeJob_t> job;
		if ( workers > 0 && entry.image->ReloadOrDefer( job ) ) {
			running++;
			runningBytes += job->tape.bytes;
			imageDemandWorkersUsed = true;
			R_ImageDecodeWorkers_Submit( job );
			imageDemandDecodes.push_back( { entry.image, job, entry.requestedMsec } );
			continue;
		}
		if ( workers <= 0 ) {
			entry.image->ActuallyLoadImage( false );
		}
		uploaded += Max( static_cast<int64>( 0 ), static_cast<int64>( entry.image->StorageSize() ) );
		R_ImageDemand_Finish( entry.image, entry.requestedMsec, false );
	}
	imageDemandPending.erase( imageDemandPending.begin(), imageDemandPending.begin() + next );

	const double frameMsec = R_ImageDemand_ClockMsec() - start;
	if ( steps > 0 ) {
		imageDemandStats.frames++;
		imageDemandStats.workMsec += frameMsec;
		imageDemandStats.longestFrameMsec = Max( imageDemandStats.longestFrameMsec, frameMsec );
	}
	if ( R_ImageDemand_Pending() == 0 ) {
		common->DPrintf( "Missing textures: all loaded; %d so far between frames (%d decoded by a worker), "
			"at most %.1f ms in one frame and %d ms after the draw asked\n", imageDemandStats.served,
			imageDemandStats.decoded, imageDemandStats.longestFrameMsec, imageDemandStats.longestWaitMsec );
	}
}

void R_ImageDemand_Clear( void ) {
	R_RenderThread_Sync( "image demand" );
	// The workers finish what they are decoding into jobs nobody holds.
	imageDemandDecodes.clear();
	imageDemandPending.clear();
	{
		std::lock_guard<std::mutex> lock( imageDemandMutex );
		imageDemandInboxCount.store( 0, std::memory_order_release );
	}
	for ( int i = 0; i < globalImages->images.Num(); i++ ) {
		idImage *image = globalImages->images[ i ];
		if ( image != NULL ) {
			image->DemandClass().store( IMAGE_DEMAND_NONE, std::memory_order_release );
			image->ClearDemandLoadRetry();
		}
	}
}

static void R_ImageDemand_ResetStats( void ) {
	imageDemandStats.requests = 0;
	imageDemandStats.refused = 0;
	imageDemandStats.loadsNow = 0;
	imageDemandStats.loadsNowUsec = 0;
	imageDemandStats.loadsNowLongestUsec = 0;
	imageDemandStats.failed = 0;
	imageDemandStats.frontEndLoads = 0;
	imageDemandStats.frontEndMsec = imageDemandStats.frontEndLongestMsec = 0.0;
	imageDemandStats.served = imageDemandStats.decoded = imageDemandStats.dropped = imageDemandStats.frames = 0;
	imageDemandStats.workMsec = imageDemandStats.longestFrameMsec = 0.0;
	imageDemandStats.longestWaitMsec = 0;
}

void R_ImageDemand_ReportPlay( void ) {
	R_RenderThread_Sync( "image demand" );
	const int inDraws = imageDemandStats.loadsNow.load();
	// the main menu loads its pictures as it draws them
	if ( tr.primaryWorld != NULL && inDraws + imageDemandStats.frontEndLoads + imageDemandStats.served + imageDemandStats.failed.load() > 0 ) {
		common->Printf( "Textures loaded since the last level load: %d inside draws (%.0f ms, longest %.1f), "
			"%d by name during play (%.0f ms, longest %.1f), %d between frames (at most %.1f ms in one), %d failed\n",
			inDraws, imageDemandStats.loadsNowUsec.load() / 1000.0, imageDemandStats.loadsNowLongestUsec.load() / 1000.0,
			imageDemandStats.frontEndLoads, imageDemandStats.frontEndMsec, imageDemandStats.frontEndLongestMsec,
			imageDemandStats.served, imageDemandStats.longestFrameMsec, imageDemandStats.failed.load() );
	}
	R_ImageDemand_ResetStats();
}

/*
====================
R_ImageDemandStats_f
====================
*/
static void R_ImageDemandStats_f( const idCmdArgs &args ) {
	R_RenderThread_Sync( "image demand" );
	if ( args.Argc() > 1 && !idStr::Icmp( args.Argv( 1 ), "reset" ) ) {
		R_ImageDemand_ResetStats();
		return;
	}
	const int now = Sys_Milliseconds();
	int oldestMsec = 0;
	for ( const imageDemandEntry_t &entry : imageDemandPending ) {
		oldestMsec = Max( oldestMsec, now - entry.requestedMsec );
	}
	for ( const imageDemandDecode_t &entry : imageDemandDecodes ) {
		oldestMsec = Max( oldestMsec, now - entry.requestedMsec );
	}
	common->Printf( "Image demand queue: requests=%d served=%d decodedByWorker=%d dropped=%d failed=%d refused=%d pending=%d decoding=%d oldestMsec=%d\n",
		imageDemandStats.requests.load(), imageDemandStats.served, imageDemandStats.decoded, imageDemandStats.dropped,
		imageDemandStats.failed.load(), imageDemandStats.refused.load(), R_ImageDemand_Pending(),
		R_ImageDemand_DecodesInFlight(), oldestMsec );
	common->Printf( "Image demand frames: frames=%d workMsec=%.2f longestFrameMsec=%.2f longestWaitMsec=%d\n",
		imageDemandStats.frames, imageDemandStats.workMsec, imageDemandStats.longestFrameMsec, imageDemandStats.longestWaitMsec );
	common->Printf( "Image loads inside a draw: loads=%d msec=%.2f longestMsec=%.2f\n", imageDemandStats.loadsNow.load(),
		imageDemandStats.loadsNowUsec.load() / 1000.0, imageDemandStats.loadsNowLongestUsec.load() / 1000.0 );
	common->Printf( "Image loads by name during play: loads=%d msec=%.2f longestMsec=%.2f\n",
		imageDemandStats.frontEndLoads, imageDemandStats.frontEndMsec, imageDemandStats.frontEndLongestMsec );
}

/*
====================
R_ImageResidencyReport_f

For tests: a level must not start with a texture missing (#259), and one that
went missing must come back when a draw wants it.
====================
*/
static void R_ImageResidencyReport_f( const idCmdArgs &args ) {
	R_RenderThread_Sync( "image demand" );
	const int maxNames = 20;
	const int now = Sys_Milliseconds();
	idList<const idImage *> absent;
	int referenced = 0, missing = 0, wanted = 0, failedUploads = 0, reduced = 0;
	for ( int i = 0; i < globalImages->images.Num(); i++ ) {
		const idImage *image = globalImages->images[ i ];
		if ( image == NULL || !image->IsFileBacked() || image->IsScratchImage() ) {
			continue;
		}
		referenced += image->IsLevelReferenced() ? 1 : 0;
		failedUploads += image->UploadFailed() ? 1 : 0;
		reduced += image->IsLevelReferenced() && image->StoredReduced() ? 1 : 0;
		const bool levelMisses = image->IsLevelReferenced() && !image->IsLoaded();
		// queued, or tried and to be tried again
		const bool drawMisses = !image->IsLoaded() && ( R_ImageDemand_IsPending( image ) || !image->DemandLoadDue( now ) );
		missing += levelMisses ? 1 : 0;
		wanted += drawMisses ? 1 : 0;
		if ( levelMisses || drawMisses ) {
			absent.Append( image );
		}
	}
	common->Printf( "Image residency: referenced=%d missing=%d wantedByDraws=%d failedUploads=%d reducedToFit=%d\n",
		referenced, missing, wanted, failedUploads, reduced );
	for ( int i = 0; i < Min( absent.Num(), maxNames ); i++ ) {
		common->Printf( "  missing%s %s\n", R_ImageDemand_IsPending( absent[ i ] ) ? " (queued)" : "", absent[ i ]->GetName() );
	}
	if ( absent.Num() > maxNames ) {
		common->Printf( "  and %d more\n", absent.Num() - maxNames );
	}
}

/*
====================
R_ImagePurgeTest_f
====================
*/
static void R_ImagePurgeTest_f( const idCmdArgs &args ) {
	const int wanted = args.Argc() == 2 ? atoi( args.Argv( 1 ) ) : 0;
	if ( args.Argc() != 2 || ( wanted <= 0 && idStr::Icmp( args.Argv( 1 ), "all" ) != 0 ) ) {
		common->Printf( "usage: imagePurgeTest <count | all>\n" );
		return;
	}
	R_RenderThread_Sync( "image demand" );
	idList<idImage *> candidates;
	for ( int i = 0; i < globalImages->images.Num(); i++ ) {
		idImage *image = globalImages->images[ i ];
		if ( image != NULL && image->IsFileBacked() && !image->IsScratchImage() && image->IsLevelReferenced() && image->IsLoaded() ) {
			candidates.Append( image );
		}
	}
	// spread over the registry, whose order is the order materials were parsed in
	const int count = wanted > 0 ? Min( wanted, candidates.Num() ) : candidates.Num();
	for ( int i = 0; i < count; i++ ) {
		candidates[ static_cast<int>( static_cast<int64>( i ) * candidates.Num() / count ) ]->PurgeImage();
	}
	common->Printf( "imagePurgeTest: purged %d of %d loaded level textures\n", count, candidates.Num() );
}

void R_ImageDemand_Init( void ) {
	cmdSystem->AddCommand( "imageDemandStats", R_ImageDemandStats_f, CMD_FL_RENDERER,
		"prints the textures that draws found missing and how they were loaded; 'reset' clears the counts" );
	cmdSystem->AddCommand( "imageResidencyReport", R_ImageResidencyReport_f, CMD_FL_RENDERER,
		"prints how many textures the level uses, and which of them are missing" );
	cmdSystem->AddCommand( "imagePurgeTest", R_ImagePurgeTest_f, CMD_FL_RENDERER | CMD_FL_CHEAT,
		"development: throws away <count> (or all) loaded level textures, as losing them to memory pressure would; requires cheats" );
}
