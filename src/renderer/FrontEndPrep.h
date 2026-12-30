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

#ifndef __FRONTENDPREP_H__
#define __FRONTENDPREP_H__

#include "InteractionPrepCore.h"

extern idCVar r_parallelFrontEndStages;
extern idCVar r_parallelFrontEndMinCost;
extern idCVar r_parallelFrontEndVerify;
extern idCVar r_stableViewOrder;
extern idCVar r_showFrontEndDigest;

/*
===============================================================================

	Two kinds of geometry leave the serial walk over a view's entities:

	- Light interactions are worked out ahead of the walk. A worker writes what
	  the walk would compute into its own frame memory, and the walk takes a
	  result whose inputs still hold and computes the rest itself. The walk
	  stays the only code that decides, links, counts and allocates, so a wrong
	  guess costs a worker's time and nothing else.

	- Material deforms and decals are finished after the walk. Their draw
	  surfaces are added in the walk's order with the geometry pending; workers
	  fill it in and the main thread hands it to the vertex cache in that same
	  order. The serial front end runs the same two steps on one thread.

	Costs are estimated in nanoseconds. A wave runs only when the whole of it
	costs more than waking workers does, in batches that are each worth a wake.

===============================================================================
*/

typedef enum {
	FRONTEND_PREP_INTERACTIONS,
	FRONTEND_PREP_SURFACES,
	FRONTEND_PREP_STAGE_COUNT
} frontEndPrepStage_t;

// Runs one item. workerSlot is unique among the threads of the wave; frame
// memory allocated by the item comes from that thread's own slab.
typedef void ( *frontEndPrepFunc_t )( void *data, int item, int workerSlot );

// Whether the stage may run at all in this view, before anything is gathered.
bool R_FrontEndPrep_StageEnabled( frontEndPrepStage_t stage );

// Whether this much work, in nanoseconds, is worth waking workers for.
// Work that is not counts as kept serial.
bool R_FrontEndPrep_WorthSharing( frontEndPrepStage_t stage, int64 work );

// Runs the items on foreground workers and returns true, or returns false
// having run none of them when the work is too small to share.
bool R_FrontEndPrep_Run( frontEndPrepStage_t stage, const int *costs, int numItems, frontEndPrepFunc_t func, void *data );

// How many results of a finished wave the main thread used.
void R_FrontEndPrep_CountUsed( frontEndPrepStage_t stage, int used );
// A result the main thread worked out again under r_parallelFrontEndVerify,
// starting at the time given. What that takes is what the estimates are of.
uint64 R_FrontEndPrep_Nanoseconds( void );
void R_FrontEndPrep_CountVerified( frontEndPrepStage_t stage, bool same, uint64 start );

void R_FrontEndPrepStatus_f( const idCmdArgs &args );

// r_showFrontEndDigest: prints a hash of the view's finished draw lists, with
// the geometry the front end holds for them, and of the front end's counters.
void R_FrontEndPrep_PrintViewDigest( const viewDef_t *viewDef );

// Releases the working memory of every stage, with the frame memory.
void R_FrontEndPrep_Shutdown( void );

// The same limit for the front end's waves over items of like cost, which keep
// their work in their own code: whether that many nanoseconds are worth it,
// and the wave itself. Run returns false, having run nothing, when they are not.
bool R_FrontEndWave_WorthSharing( int64 nanoseconds );
bool R_FrontEndWave_Run( const char *name, int numItems, int64 nanoseconds, jobFrameFunction_t func, void *data );
// The wave for items of unlike cost, in batches of similar cost.
bool R_FrontEndWave_RunCosts( const char *name, const int *costs, int numItems, jobFrameFunction_t func, void *data );

// Animated models are skinned in such a wave, by R_AddModelSurfaces.
// rendererFrontEndPrepStatus prints what became of them.
typedef struct {
	int		waves;				// 0 = the main thread skinned these
	int		items;				// surfaces
	int		undrawn;			// of them, of entities that only cast shadows into the view
	int		used;				// vertex streams written along with the skinning
	int		bytes;
	int		refused;			// reservations the frame's memory had no room for
	int		verified;
	int		mismatched;
} frontEndSkinning_t;
void R_FrontEndPrep_CountSkinning( const frontEndSkinning_t &counts );

/*
===============================================================================

	Light interactions (Interaction.cpp)

===============================================================================
*/

// The walk of R_AddModelSurfaces keeps, for every entity, an estimate of what
// preparing its interactions spares it; the next view prepares the entities it is
// worth it for. Expected returns nanoseconds, 0 = leave the entity to the walk.
void R_BeginViewInteractions( void );
int R_ExpectedInteractionWork( const idRenderEntityLocal *def );
void R_EndEntityInteractions( idRenderEntityLocal *def );
void R_FinishViewInteractions( void );
// Runs on the worker that has the entity, in its frame memory. posedNow says that
// this worker has just skinned its model, whose overlays the main thread adds later.
void R_PrepareEntityInteractions( const viewEntity_t *vEntity, bool posedNow, int workerSlot );
void R_FreeInteractionPrepMemory( void );

// What the lights of the view will want of an entity's animated model: anything
// at all, and stencil volumes. The second is what the last frames show, as the
// walk settles late which lights draw shadow maps.
void R_EntityInteractionNeeds( const idRenderEntityLocal *def, bool &lit, bool &volumes );
// Whether they will want the face planes of a surface drawn with shader.
bool R_SurfaceWantsInteractionFacePlanes( const idRenderEntityLocal *def, const idMaterial *shader, bool drawn, bool volumes );
// An entity in the view that is not drawn itself: whether an interaction is
// certain to ask for its model, and whether that is for a shadow alone.
bool R_EntityWantsUndrawnModel( const idRenderEntityLocal *def );
bool R_ViewEntityOnlyCastsShadows( const viewEntity_t *vEntity );

// An infinite shadow volume cast from the vertices of its own surface.
typedef struct {
	int					numShadowingFaces;	// 0 = the surface casts nothing
	int					numSideIndexes;
	int					numIndexes;
	const glIndex_t *	indexes;			// the sides, then both caps
} turboShadowGeo_t;

// tr_turboshadow.cpp. sideScratch holds 6 indexes for every silhouette edge.
bool R_TurboShadowUsesAmbientVerts( const srfTriangles_t *tri );
void R_BuildTurboShadowGeo( const idRenderEntityLocal *ent, const srfTriangles_t *tri, const idRenderLightLocal *light,
	srfCullInfo_t &cullInfo, glIndex_t *sideScratch, turboShadowGeo_t &geo );
// The volume the next R_CreateVertexProgramTurboShadowVolume publishes instead
// of building its own; NULL again afterwards.
void R_SetPreparedTurboShadow( const turboShadowGeo_t *geo );

/*
===============================================================================

	Deforms and decals (FrontEndPrep.cpp, tr_deform.cpp, ModelDecal.cpp)

===============================================================================
*/

typedef enum {
	DEFORM_UNCHANGED,		// the surface is drawn as it is
	DEFORM_BUILT,			// newTri and verts replace it once the vertices are cached
	DEFORM_EMPTY,			// newTri replaces it as it is, with nothing to draw
	DEFORM_SERIAL			// needs the main thread: a warning to print, or a deform that prints one
} deformResult_t;

typedef struct {
	deformResult_t		result;
	srfTriangles_t *	newTri;
	idDrawVert *		verts;
} deformGeo_t;

// tr_deform.cpp. The build half reads the draw surface and writes only frame
// memory; the publish half allocates the vertex cache and replaces the geometry.
bool R_DeformCanBuildParallel( const drawSurf_t *drawSurf );
void R_BuildDeformGeo( const drawSurf_t *drawSurf, deformGeo_t &geo );
void R_PublishDeformGeo( drawSurf_t *drawSurf, const deformGeo_t &geo );

// While one of these exists, R_AddDrawSurf and the decals leave the geometry of
// the surfaces they add pending. Finish completes it and ends that; the
// destructor drops what an error has left. The walk of a view that is drawn from
// inside another one's, by a GUI on a surface, only sees its own surfaces.
class idPendingSurfaceScope {
public:
							idPendingSurfaceScope( void );
							~idPendingSurfaceScope( void );
							idPendingSurfaceScope( const idPendingSurfaceScope & ) = delete;
	idPendingSurfaceScope &	operator=( const idPendingSurfaceScope & ) = delete;
	void					Finish( void );
private:
	int						first;
	bool					outerActive;
};
bool R_PendingSurfaces_Active( void );
void R_PendingSurfaces_AddDeform( drawSurf_t *drawSurf );
void R_PendingSurfaces_AddDecal( drawSurf_t *drawSurf, class idRenderModelDecal *decal, struct decalDrawPayload_s *payload );

#endif /* !__FRONTENDPREP_H__ */
