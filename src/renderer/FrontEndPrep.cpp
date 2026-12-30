/*
===========================================================================

openQ4 parallel front-end geometry preparation (REN-31)

Copyright (C) 2026 openQ4 contributors

This program is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version.

===========================================================================
*/

#include "tr_local.h"
#include "Model_local.h"
#include "FrontEndPrep.h"
#include "FrameMemoryArena.h"
#include "ClassicDeformDomain.h"
#include "TemporalPresentation.h"
#include "../framework/ParallelBatchPlan.h"

#include <atomic>
#include <chrono>

idCVar r_parallelFrontEndStages( "r_parallelFrontEndStages", "3", CVAR_RENDERER | CVAR_INTEGER,
	"front-end geometry prepared on foreground jobs while r_parallelFrontEnd is on: 1 = light interactions, 2 = material deforms and decals (bits add up)", 0, 3, idCmdSystem::ArgCompletion_Integer<0,3> );
idCVar r_parallelFrontEndMinCost( "r_parallelFrontEndMinCost", "150", CVAR_RENDERER | CVAR_INTEGER,
	"microseconds that sharing a view's geometry work must be expected to take off the main thread, below which that does it alone; 0 = always share", 0, 100000 );
idCVar r_parallelFrontEndVerify( "r_parallelFrontEndVerify", "0", CVAR_RENDERER | CVAR_BOOL,
	"work out every shared light-interaction result again on the main thread, and vertex streams where they can be read, and count differences (rendererFrontEndPrepStatus)" );

idCVar r_stableViewOrder( "r_stableViewOrder", "0", CVAR_RENDERER | CVAR_BOOL,
	"group a view's entities by model name instead of model address, so that two runs of a game draw in the same order" );
idCVar r_showFrontEndDigest( "r_showFrontEndDigest", "0", CVAR_RENDERER | CVAR_INTEGER,
	"print hashes of every view's draw lists and of the front end's counters, for comparing two runs: 1 = one line per view, 2 = also one per ambient surface", 0, 2, idCmdSystem::ArgCompletion_Integer<0,2> );

// A batch worth less than this costs more to hand over than to run.
static const int FRONTEND_PREP_BATCH_NANOSECONDS = 20000;
static const int FRONTEND_PREP_MAX_BATCHES = 96;

static const char * const frontEndPrepStageNames[FRONTEND_PREP_STAGE_COUNT] = { "interactions", "surfaces" };
static const char * const frontEndPrepJobNames[FRONTEND_PREP_STAGE_COUNT] = { "EntityPrep", "SurfPrep" };

typedef struct {
	int64		waves;
	int64		batches;
	int64		items;
	int64		keptSerial;			// waves too small to share
	int64		used;
	int64		verified;
	int64		mismatched;
	int64		estimated;			// nanoseconds from here on
	int64		wall;
	int64		serial;				// what verifying the results took
} frontEndPrepStats_t;

static frontEndPrepStats_t frontEndPrepStats[FRONTEND_PREP_STAGE_COUNT];
static struct {
	int64		waves, items, undrawn, used, bytes, refused, verified, mismatched;
} frontEndSkinningStats;
static std::atomic<int64> frontEndPrepBusy[FRONTEND_PREP_STAGE_COUNT];
static std::atomic<int64> frontEndPrepOnRenderThread[FRONTEND_PREP_STAGE_COUNT];	// batches

uint64 R_FrontEndPrep_Nanoseconds( void ) {
	return static_cast<uint64>( std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch() ).count() );
}

/*
===============
R_FrontEndPrep_StageEnabled
===============
*/
bool R_FrontEndPrep_StageEnabled( frontEndPrepStage_t stage ) {
	return ( r_parallelFrontEndStages.GetInteger() & ( 1 << stage ) ) != 0 && R_ParallelFrontEndEnabled();
}

typedef struct {
	frontEndPrepStage_t				stage;
	frontEndPrepFunc_t				func;
	void *							data;
	const openq4::parallelBatch_t *	batches;
} frontEndPrepWave_t;

static void R_FrontEndPrep_BatchJob( const idFrameJobContext &ctx ) {
	idScopedFrameAllocWorker workerAlloc( ctx.workerIndex );
	const frontEndPrepWave_t *wave = static_cast<const frontEndPrepWave_t *>( ctx.data );
	const uint64 start = R_FrontEndPrep_Nanoseconds();
	for ( int b = ctx.rangeStart; b < ctx.rangeEnd; ++b ) {
		const openq4::parallelBatch_t &batch = wave->batches[b];
		for ( int i = 0; i < batch.count; ++i ) {
			wave->func( wave->data, batch.first + i, static_cast<int>( ctx.workerIndex ) );
		}
	}
	frontEndPrepBusy[wave->stage].fetch_add( static_cast<int64>( R_FrontEndPrep_Nanoseconds() - start ), std::memory_order_relaxed );
	if ( R_RenderThread_OnRenderThread() ) {
		frontEndPrepOnRenderThread[wave->stage].fetch_add( ctx.rangeEnd - ctx.rangeStart, std::memory_order_relaxed );
	}
}

/*
===============
R_FrontEndPrep_WorthSharing
===============
*/
bool R_FrontEndPrep_WorthSharing( frontEndPrepStage_t stage, int64 work ) {
	if ( work > 0 && work >= static_cast<int64>( r_parallelFrontEndMinCost.GetInteger() ) * 1000 ) {
		return true;
	}
	if ( work > 0 ) {
		frontEndPrepStats[stage].keptSerial++;
	}
	return false;
}

/*
===============
R_FrontEndPrep_Run
===============
*/
bool R_FrontEndPrep_Run( frontEndPrepStage_t stage, const int *costs, int numItems, frontEndPrepFunc_t func, void *data ) {
	if ( numItems <= 0 || !R_FrontEndPrep_StageEnabled( stage ) ) {
		return false;
	}

	frontEndPrepStats_t &stats = frontEndPrepStats[stage];
	int64 total = 0;
	for ( int i = 0; i < numItems; ++i ) {
		total += costs[i];
	}
	if ( !R_FrontEndPrep_WorthSharing( stage, total ) ) {
		return false;
	}

	const int minCost = r_parallelFrontEndMinCost.GetInteger();
	openq4::parallelBatch_t batches[FRONTEND_PREP_MAX_BATCHES];
	const int maxBatches = openq4::ParallelBatch_MaxForWorkers(
		common->GetParallelWorkerCountForLane( JOB_LANE_FOREGROUND ), FRONTEND_PREP_MAX_BATCHES );
	const int numBatches = openq4::ParallelBatch_Plan( numItems, [costs]( int i ) { return costs[i]; },
		minCost > 0 ? FRONTEND_PREP_BATCH_NANOSECONDS : 1, maxBatches, batches );
	if ( numBatches < 2 && minCost > 0 ) {
		stats.keptSerial++;
		return false;
	}

	frontEndPrepWave_t wave;
	wave.stage = stage;
	wave.func = func;
	wave.data = data;
	wave.batches = batches;

	R_RenderThread_SyncFrontEnd( "frame memory" );
	const uint64 start = R_FrontEndPrep_Nanoseconds();
	common->RunFrameParallelForNamed( numBatches, R_FrontEndPrep_BatchJob, &wave, 1, JOB_LANE_FOREGROUND,
		frontEndPrepJobNames[stage], JOB_TRACE_CAT_RENDER );
	stats.wall += static_cast<int64>( R_FrontEndPrep_Nanoseconds() - start );
	stats.waves++;
	stats.batches += numBatches;
	stats.items += numItems;
	stats.estimated += total;
	return true;
}

/*
===============
R_FrontEndWave_WorthSharing
===============
*/
bool R_FrontEndWave_WorthSharing( int64 nanoseconds ) {
	return R_ParallelFrontEndEnabled()
		&& nanoseconds >= static_cast<int64>( r_parallelFrontEndMinCost.GetInteger() ) * 1000;
}

/*
===============
R_FrontEndWave_Run
===============
*/
bool R_FrontEndWave_Run( const char *name, int numItems, int64 nanoseconds, jobFrameFunction_t func, void *data ) {
	if ( numItems < 2 || !R_FrontEndWave_WorthSharing( nanoseconds ) ) {
		return false;
	}
	int grain = 1;
	if ( r_parallelFrontEndMinCost.GetInteger() > 0 ) {
		const int maxBatches = openq4::ParallelBatch_MaxForWorkers(
			common->GetParallelWorkerCountForLane( JOB_LANE_FOREGROUND ), FRONTEND_PREP_MAX_BATCHES );
		const int64 wanted = Min( nanoseconds / FRONTEND_PREP_BATCH_NANOSECONDS, static_cast<int64>( maxBatches ) );
		grain = Max( 1, numItems / static_cast<int>( Max( wanted, static_cast<int64>( 1 ) ) ) );
	}
	if ( grain >= numItems ) {
		return false;
	}
	R_RenderThread_SyncFrontEnd( "frame memory" );
	common->RunFrameParallelForNamed( numItems, func, data, grain, JOB_LANE_FOREGROUND, name, JOB_TRACE_CAT_RENDER );
	return true;
}

typedef struct {
	jobFrameFunction_t				func;
	void *							data;
	const openq4::parallelBatch_t *	batches;
} frontEndCostWave_t;

static void R_FrontEndWave_BatchJob( const idFrameJobContext &ctx ) {
	const frontEndCostWave_t &wave = *static_cast<const frontEndCostWave_t *>( ctx.data );
	for ( int i = ctx.rangeStart; i < ctx.rangeEnd; ++i ) {
		idFrameJobContext batch = ctx;
		batch.data = wave.data;
		batch.rangeStart = wave.batches[i].first;
		batch.rangeEnd = wave.batches[i].first + wave.batches[i].count;
		wave.func( batch );
	}
}

/*
===============
R_FrontEndWave_RunCosts
===============
*/
bool R_FrontEndWave_RunCosts( const char *name, const int *costs, int numItems, jobFrameFunction_t func, void *data ) {
	int64 total = 0;
	for ( int i = 0; i < numItems; ++i ) {
		total += costs[i];
	}
	if ( numItems < 2 || !R_FrontEndWave_WorthSharing( total ) ) {
		return false;
	}
	openq4::parallelBatch_t batches[FRONTEND_PREP_MAX_BATCHES];
	const int maxBatches = openq4::ParallelBatch_MaxForWorkers(
		common->GetParallelWorkerCountForLane( JOB_LANE_FOREGROUND ), FRONTEND_PREP_MAX_BATCHES );
	const int numBatches = openq4::ParallelBatch_Plan( numItems, [costs]( int i ) { return costs[i]; },
		r_parallelFrontEndMinCost.GetInteger() > 0 ? FRONTEND_PREP_BATCH_NANOSECONDS : 1, maxBatches, batches );
	if ( numBatches < 2 ) {
		return false;
	}
	frontEndCostWave_t wave;
	wave.func = func;
	wave.data = data;
	wave.batches = batches;
	R_RenderThread_SyncFrontEnd( "frame memory" );
	common->RunFrameParallelForNamed( numBatches, R_FrontEndWave_BatchJob, &wave, 1, JOB_LANE_FOREGROUND, name, JOB_TRACE_CAT_RENDER );
	return true;
}

void R_FrontEndPrep_CountUsed( frontEndPrepStage_t stage, int used ) {
	frontEndPrepStats[stage].used += used;
}

void R_FrontEndPrep_CountVerified( frontEndPrepStage_t stage, bool same, uint64 start ) {
	frontEndPrepStats[stage].serial += static_cast<int64>( R_FrontEndPrep_Nanoseconds() - start );
	frontEndPrepStats[stage].verified++;
	if ( !same ) {
		frontEndPrepStats[stage].mismatched++;
	}
}

void R_FrontEndPrep_CountSkinning( const frontEndSkinning_t &counts ) {
	frontEndSkinningStats.waves += counts.waves;
	frontEndSkinningStats.items += counts.items;
	frontEndSkinningStats.undrawn += counts.undrawn;
	frontEndSkinningStats.used += counts.used;
	frontEndSkinningStats.bytes += counts.bytes;
	frontEndSkinningStats.refused += counts.refused;
	frontEndSkinningStats.verified += counts.verified;
	frontEndSkinningStats.mismatched += counts.mismatched;
}

/*
===============
R_FrontEndPrepStatus_f
===============
*/
void R_FrontEndPrepStatus_f( const idCmdArgs &args ) {
	for ( int i = 0; i < FRONTEND_PREP_STAGE_COUNT; ++i ) {
		const frontEndPrepStats_t &stats = frontEndPrepStats[i];
		common->Printf( "frontEndPrep %s: waves=%lld batches=%lld items=%lld used=%lld keptSerial=%lld verified=%lld mismatched=%lld "
			"estimatedUs=%lld busyUs=%lld wallUs=%lld serialUs=%lld onRenderThread=%lld\n",
			frontEndPrepStageNames[i],
			static_cast<long long>( stats.waves ), static_cast<long long>( stats.batches ),
			static_cast<long long>( stats.items ), static_cast<long long>( stats.used ),
			static_cast<long long>( stats.keptSerial ), static_cast<long long>( stats.verified ),
			static_cast<long long>( stats.mismatched ), static_cast<long long>( stats.estimated / 1000 ),
			static_cast<long long>( frontEndPrepBusy[i].load( std::memory_order_relaxed ) / 1000 ),
			static_cast<long long>( stats.wall / 1000 ), static_cast<long long>( stats.serial / 1000 ),
			static_cast<long long>( frontEndPrepOnRenderThread[i].load( std::memory_order_relaxed ) ) );
	}
	common->Printf( "frontEndPrep skinning: waves=%lld items=%lld undrawn=%lld used=%lld bytes=%lld refused=%lld verified=%lld mismatched=%lld\n",
		static_cast<long long>( frontEndSkinningStats.waves ), static_cast<long long>( frontEndSkinningStats.items ),
		static_cast<long long>( frontEndSkinningStats.undrawn ), static_cast<long long>( frontEndSkinningStats.used ),
		static_cast<long long>( frontEndSkinningStats.bytes ), static_cast<long long>( frontEndSkinningStats.refused ),
		static_cast<long long>( frontEndSkinningStats.verified ), static_cast<long long>( frontEndSkinningStats.mismatched ) );
	if ( args.Argc() > 1 && idStr::Icmp( args.Argv( 1 ), "reset" ) == 0 ) {
		memset( frontEndPrepStats, 0, sizeof( frontEndPrepStats ) );
		memset( &frontEndSkinningStats, 0, sizeof( frontEndSkinningStats ) );
		for ( int i = 0; i < FRONTEND_PREP_STAGE_COUNT; ++i ) {
			frontEndPrepBusy[i].store( 0, std::memory_order_relaxed );
			frontEndPrepOnRenderThread[i].store( 0, std::memory_order_relaxed );
		}
	}
}

/*
===============================================================================

	Deforms and decals

===============================================================================
*/

typedef struct {
	drawSurf_t *			drawSurf;
	const srfTriangles_t *	source;			// the surface's geometry when it was added
	idRenderModelDecal *	decal;			// NULL = a material deform
	decalDrawPayload_t *	payload;
	deformGeo_t				deform;
} pendingSurface_t;

static idList<pendingSurface_t>	pendingSurfaces( 64 );
static idList<int>				pendingCosts( 64 );
static bool						pendingSurfacesActive = false;

idPendingSurfaceScope::idPendingSurfaceScope( void )
	: first( pendingSurfaces.Num() ), outerActive( pendingSurfacesActive ) {
	pendingSurfacesActive = true;
}

idPendingSurfaceScope::~idPendingSurfaceScope( void ) {
	pendingSurfaces.SetNum( first, false );
	pendingCosts.SetNum( first, false );
	pendingSurfacesActive = outerActive;
}

bool R_PendingSurfaces_Active( void ) {
	return pendingSurfacesActive;
}

static pendingSurface_t &R_PendingSurfaces_Alloc( drawSurf_t *drawSurf, int cost ) {
	pendingSurface_t &pending = pendingSurfaces.Alloc();
	memset( &pending, 0, sizeof( pending ) );
	pending.drawSurf = drawSurf;
	pending.source = drawSurf->geo;
	pendingCosts.Append( cost );
	return pending;
}

void R_PendingSurfaces_AddDeform( drawSurf_t *drawSurf ) {
	R_PendingSurfaces_Alloc( drawSurf, 300 + drawSurf->geo->numVerts * 3 );
}

void R_PendingSurfaces_AddDecal( drawSurf_t *drawSurf, idRenderModelDecal *decal, decalDrawPayload_t *payload ) {
	pendingSurface_t &pending = R_PendingSurfaces_Alloc( drawSurf,
		300 + payload->tri->numVerts * ( 2 + 5 * payload->numStages ) );
	pending.decal = decal;
	pending.payload = payload;
}

static void R_PendingSurfaces_Build( void *data, int item, int /*workerSlot*/ ) {
	pendingSurface_t &pending = static_cast<pendingSurface_t *>( data )[item];
	if ( pending.decal != NULL ) {
		pending.decal->BuildDrawPayload( *pending.payload );
	} else {
		R_BuildDeformGeo( pending.drawSurf, pending.deform );
	}
}

/*
===============
R_RemoveDrawSurf

Takes a surface back out of the view, leaving the others in their order.
===============
*/
static void R_RemoveDrawSurf( const drawSurf_t *drawSurf ) {
	viewDef_t *view = tr.viewDef;
	int kept = 0;
	for ( int i = 0; i < view->numDrawSurfs; ++i ) {
		if ( view->drawSurfs[i] != drawSurf ) {
			view->drawSurfs[kept++] = view->drawSurfs[i];
		}
	}
	view->numDrawSurfs = kept;
}

/*
===============
idPendingSurfaceScope::Finish
===============
*/
void idPendingSurfaceScope::Finish( void ) {
	pendingSurfacesActive = false;
	const int numPending = pendingSurfaces.Num() - first;
	if ( numPending <= 0 ) {
		return;
	}

	const bool built = R_FrontEndPrep_Run( FRONTEND_PREP_SURFACES, pendingCosts.Ptr() + first, numPending,
		R_PendingSurfaces_Build, pendingSurfaces.Ptr() + first );
	if ( built ) {
		R_FlushParallelTangentIndexCount();
		R_FrontEndPrep_CountUsed( FRONTEND_PREP_SURFACES, numPending );
	}

	// In the order the surfaces were added, which is the order the vertex
	// cache would have seen them in.
	for ( int i = 0; i < numPending; ++i ) {
		pendingSurface_t &pending = pendingSurfaces[first + i];
		drawSurf_t *drawSurf = pending.drawSurf;

		if ( pending.decal != NULL ) {
			if ( !built ) {
				pending.decal->BuildDrawPayload( *pending.payload );
			}
			if ( !idRenderModelDecal::PublishDrawPayload( *pending.payload ) ) {
				R_RemoveDrawSurf( drawSurf );
				continue;
			}
			idRenderModelDecal::SetDrawPayloadColors( drawSurf, *pending.payload );
		} else {
			if ( !built || pending.deform.result == DEFORM_SERIAL ) {
				R_BuildDeformGeo( drawSurf, pending.deform );
			}
			R_ClassicDeformDomain_BeginDrawSurf( drawSurf );
			R_PublishDeformGeo( drawSurf, pending.deform );
			R_ClassicDeformDomain_EndDrawSurf( drawSurf );
		}

		if ( drawSurf->geo == pending.source ) {
			drawSurf->previousPositionCache = R_TemporalPresentation_PreviousPositionCache( drawSurf );
		}
	}
}

/*
===============================================================================

	View digest

===============================================================================
*/

typedef struct {
	uint64		geometry;		// vertices and indexes
	uint64		placement;		// entity, transform, scissors
	uint64		shading;		// material and its registers
	int			surfs;
	int64		indexes;
} frontEndDigest_t;

static const uint64 FRONTEND_DIGEST_SEED = 14695981039346656037ULL;

static void R_Digest_Bytes( uint64 &hash, const void *data, size_t size ) {
	const byte *bytes = static_cast<const byte *>( data );
	for ( size_t i = 0; i < size; ++i ) {
		hash = ( hash ^ bytes[i] ) * 1099511628211ULL;
	}
}

static void R_Digest_Int( uint64 &hash, int value ) {
	R_Digest_Bytes( hash, &value, sizeof( value ) );
}

static void R_Digest_Tris( uint64 &hash, const srfTriangles_t *tri ) {
	if ( tri == NULL ) {
		R_Digest_Int( hash, -1 );
		return;
	}
	R_Digest_Int( hash, tri->numVerts );
	R_Digest_Int( hash, tri->numIndexes );
	R_Digest_Int( hash, tri->numShadowIndexesNoCaps );
	R_Digest_Int( hash, tri->numShadowIndexesNoFrontCaps );
	R_Digest_Int( hash, tri->shadowCapPlaneBits );
	R_Digest_Bytes( hash, &tri->bounds, sizeof( tri->bounds ) );
	if ( tri->indexes != NULL ) {
		R_Digest_Bytes( hash, tri->indexes, tri->numIndexes * sizeof( tri->indexes[0] ) );
	}
	if ( tri->shadowVertexes != NULL ) {
		R_Digest_Bytes( hash, tri->shadowVertexes, tri->numVerts * sizeof( tri->shadowVertexes[0] ) );
	}
	if ( tri->verts != NULL ) {
		for ( int i = 0; i < tri->numVerts; ++i ) {
			const idDrawVert &vert = tri->verts[i];
			R_Digest_Bytes( hash, &vert.xyz, sizeof( vert.xyz ) );
			R_Digest_Bytes( hash, vert.color, sizeof( vert.color ) );
			R_Digest_Bytes( hash, &vert.st, sizeof( vert.st ) );
			if ( tri->tangentsCalculated ) {
				R_Digest_Bytes( hash, &vert.normal, sizeof( vert.normal ) );
				R_Digest_Bytes( hash, vert.tangents, sizeof( vert.tangents ) );
			}
		}
	}
}

static void R_Digest_Surf( frontEndDigest_t &digest, const drawSurf_t *surf ) {
	digest.surfs++;
	R_Digest_Tris( digest.geometry, surf->geo );
	if ( surf->geo != NULL ) {
		digest.indexes += surf->geo->numIndexes;
	}
	if ( surf->pbrLightGeo != NULL ) {
		R_Digest_Tris( digest.geometry, surf->pbrLightGeo );
	}
	R_Digest_Int( digest.placement, surf->dsFlags );
	R_Digest_Bytes( digest.placement, &surf->scissorRect, sizeof( surf->scissorRect ) );
	if ( surf->space != NULL ) {
		R_Digest_Int( digest.placement, surf->space->entityDef != NULL ? surf->space->entityDef->index : -1 );
		R_Digest_Bytes( digest.placement, surf->space->modelMatrix, sizeof( surf->space->modelMatrix ) );
		R_Digest_Bytes( digest.placement, &surf->space->scissorRect, sizeof( surf->space->scissorRect ) );
	}
	if ( surf->material != NULL ) {
		R_Digest_Bytes( digest.shading, surf->material->GetName(), strlen( surf->material->GetName() ) );
		if ( surf->shaderRegisters != NULL ) {
			R_Digest_Bytes( digest.shading, surf->shaderRegisters, surf->material->GetNumRegisters() * sizeof( surf->shaderRegisters[0] ) );
		}
	}
}


static const char *R_Digest_Text( const frontEndDigest_t &digest ) {
	return va( "%d/%lld:%016llx:%016llx:%016llx", digest.surfs, static_cast<long long>( digest.indexes ),
		static_cast<unsigned long long>( digest.geometry ), static_cast<unsigned long long>( digest.placement ),
		static_cast<unsigned long long>( digest.shading ) );
}

// One surface's own line, for finding what two differing views differ in.
static void R_Digest_PrintSurf( const char *list, int number, const drawSurf_t *surf ) {
	if ( r_showFrontEndDigest.GetInteger() <= 1 ) {
		return;
	}
	frontEndDigest_t one = { FRONTEND_DIGEST_SEED, FRONTEND_DIGEST_SEED, FRONTEND_DIGEST_SEED, 0, 0 };
	R_Digest_Surf( one, surf );
	common->Printf( "FRONTEND_SURF %s %d entity=%d material=%s flags=%d scissor=%d,%d,%d,%d %s\n", list, number,
		surf->space != NULL && surf->space->entityDef != NULL ? surf->space->entityDef->index : -1,
		surf->material != NULL ? surf->material->GetName() : "none", surf->dsFlags,
		surf->scissorRect.x1, surf->scissorRect.y1, surf->scissorRect.x2, surf->scissorRect.y2, R_Digest_Text( one ) );
}

static void R_Digest_Chain( frontEndDigest_t &digest, const char *list, const drawSurf_t *surf ) {
	for ( ; surf != NULL; surf = surf->nextOnLight ) {
		R_Digest_PrintSurf( list, digest.surfs, surf );
		R_Digest_Surf( digest, surf );
	}
	R_Digest_Int( digest.placement, digest.surfs );
}

/*
===============
R_FrontEndPrep_PrintViewDigest
===============
*/
void R_FrontEndPrep_PrintViewDigest( const viewDef_t *viewDef ) {
	if ( r_showFrontEndDigest.GetInteger() <= 0 || viewDef == NULL ) {
		return;
	}

	const uint64 seed = FRONTEND_DIGEST_SEED;
	uint64 viewHash = seed;
	R_Digest_Bytes( viewHash, &viewDef->renderView.vieworg, sizeof( viewDef->renderView.vieworg ) );
	R_Digest_Bytes( viewHash, &viewDef->renderView.viewaxis, sizeof( viewDef->renderView.viewaxis ) );
	R_Digest_Bytes( viewHash, viewDef->projectionMatrix, sizeof( viewDef->projectionMatrix ) );

	frontEndDigest_t ambient = { seed, seed, seed, 0, 0 };
	for ( int i = 0; i < viewDef->numDrawSurfs; ++i ) {
		const drawSurf_t *surf = viewDef->drawSurfs[i];
		R_Digest_PrintSurf( "ambient", i, surf );
		R_Digest_Surf( ambient, surf );
		// light surfaces have none
		R_Digest_Bytes( ambient.shading, &surf->sort, sizeof( surf->sort ) );
	}

	frontEndDigest_t lit = { seed, seed, seed, 0, 0 };
	frontEndDigest_t shadows = { seed, seed, seed, 0, 0 };
	int numLights = 0;
	for ( const viewLight_t *light = viewDef->viewLights; light != NULL; light = light->next ) {
		numLights++;
		R_Digest_Int( lit.placement, light->lightDef != NULL ? light->lightDef->index : -1 );
		R_Digest_Bytes( lit.placement, &light->scissorRect, sizeof( light->scissorRect ) );
		R_Digest_Chain( lit, "globalInteractions", light->globalInteractions );
		R_Digest_Chain( lit, "localInteractions", light->localInteractions );
		R_Digest_Chain( lit, "translucentInteractions", light->translucentInteractions );
		R_Digest_Chain( shadows, "globalShadows", light->globalShadows );
		R_Digest_Chain( shadows, "localShadows", light->localShadows );
		R_Digest_Chain( shadows, "globalShadowMapStencilSupplements", light->globalShadowMapStencilSupplements );
		R_Digest_Chain( shadows, "localShadowMapStencilSupplements", light->localShadowMapStencilSupplements );
		R_Digest_Chain( shadows, "globalShadowMapCasters", light->globalShadowMapCasters );
		R_Digest_Chain( shadows, "localShadowMapCasters", light->localShadowMapCasters );
		R_Digest_Chain( shadows, "globalShadowMapDynamicCasters", light->globalShadowMapDynamicCasters );
		R_Digest_Chain( shadows, "localShadowMapDynamicCasters", light->localShadowMapDynamicCasters );
		R_Digest_Chain( shadows, "globalTranslucentShadowMapCasters", light->globalTranslucentShadowMapCasters );
		R_Digest_Chain( shadows, "localTranslucentShadowMapCasters", light->localTranslucentShadowMapCasters );
	}

	// The heap counts are printed apart: a front end that allocates more often
	// may still draw the same.
	performanceCounters_t counters = tr.pc;
	counters.frontEndMsec = 0;
	counters.c_alloc = 0;
	counters.c_free = 0;
	uint64 counterHash = seed;
	R_Digest_Bytes( counterHash, &counters, sizeof( counters ) );

	common->Printf( "FRONTEND_DIGEST time=%d subview=%d view=%016llx ambient=%s lights=%d lit=%s shadows=%s "
		"counters=%016llx created=%d lightTris=%d volumes=%d md5=%d tangents=%d decals=%d entities=%d alloc=%d free=%d\n",
		viewDef->renderView.time, viewDef->isSubview ? 1 : 0, static_cast<unsigned long long>( viewHash ),
		idStr( R_Digest_Text( ambient ) ).c_str(), numLights,
		idStr( R_Digest_Text( lit ) ).c_str(), idStr( R_Digest_Text( shadows ) ).c_str(),
		static_cast<unsigned long long>( counterHash ),
		tr.pc.c_createInteractions, tr.pc.c_createLightTris, tr.pc.c_createShadowVolumes, tr.pc.c_generateMd5,
		tr.pc.c_tangentIndexes / 3, tr.pc.c_numDecalIndexes / 3, tr.pc.c_visibleViewEntities, tr.pc.c_alloc, tr.pc.c_free );
}

/*
===============
R_FrontEndPrep_Shutdown
===============
*/
void R_FrontEndPrep_Shutdown( void ) {
	pendingSurfaces.Clear();
	pendingCosts.Clear();
	R_FreeInteractionPrepMemory();
}
