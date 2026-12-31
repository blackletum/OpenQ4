// Copyright (C) 2026 DarkMatter Productions
//

#include "tr_local.h"
#include "OcclusionCulling.h"
#include "OcclusionCullingCore.h"
#include "CelShading.h"
#include "RendererBootstrap.h"
#include "VolumetricLighting.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

/*
===============================================================================

	Software occlusion culling

	Runs between the portal flood and the light and model passes of a view. It
	takes entities, lights and static world surfaces out of the view when the
	world's own walls hide them, so that nothing is built for them. What decides
	is in OcclusionCullingCore.h; this file gathers the world's occluders once per
	map, asks about the objects of each view and applies the answers.

===============================================================================
*/

using namespace openq4::occlusion;

#ifdef OPENQ4_RENDERER_VK_MODULE
extern idCVar r_vkClusteredForwardPlus;
#endif

namespace {

static constexpr int OCC_VIEW_SLOTS = 4;			// views of one frame that remember their own objects
static constexpr int OCC_LANES = 8;					// jobs that share the questions of a view
static constexpr int OCC_LANE_BATCH = 16;			// questions that a job takes at a time
static constexpr int OCC_INLINE_ASKS = 64;			// fewer than these are not worth waking a worker
static constexpr int OCC_AUTO_SEARCHES = 32;		// searches for a new occluder in one view in auto mode
static constexpr int OCC_FORCE_SEARCHES = 256;
static constexpr uint64_t OCC_RECT_UNKNOWN = ~0ull;

// What an unseen object costs the frame, in microseconds. Fitted to frame times
// of stock maps at 1280x720; a driver call of OpenGL costs several times one of
// Vulkan.
static constexpr float OCC_SAVED_STATIC_ENTITY_US = 1.5f;
static constexpr float OCC_SAVED_DYNAMIC_ENTITY_US = 10.0f;
#ifdef OPENQ4_RENDERER_VK_MODULE
static constexpr float OCC_SAVED_LIGHT_US = 10.0f;
static constexpr float OCC_SAVED_SHADOWED_LIGHT_US = 40.0f;
static constexpr float OCC_SAVED_SURFACE_US = 1.0f;
#else
static constexpr float OCC_SAVED_LIGHT_US = 20.0f;
static constexpr float OCC_SAVED_SHADOWED_LIGHT_US = 55.0f;
static constexpr float OCC_SAVED_SURFACE_US = 3.8f;
#endif

// What the stage itself costs, fitted on the same machine to the work that it
// does. The governor compares these two and not a time from the clock: a slow or
// busy processor takes longer over what the stage saves, too, and would seem to
// lose where it gains most. These are the costs on one thread; jobs that share
// the questions of a large view do it in less.
static constexpr float OCC_COST_VIEW_US = 20.0f;
static constexpr float OCC_COST_QUESTION_US = 0.35f;
static constexpr float OCC_COST_TRI_US = 0.045f;

enum occluderSide_t {
	OCCLUDER_NONE,
	OCCLUDER_FRONT,
	OCCLUDER_BACK
};

// One surface of an area model.
struct occSurface_t {
	const idMaterial *	shader;
	int					area;			// index into occWorld_t::areas
	int					surfIndex;
	int					numTris;
	bool				cullable;
	occluderSide_t		side;
	float				offset;			// see occMaterials_t
	float				center[ 3 ];
	float				extents[ 3 ];
};

struct occArea_t {
	const idRenderEntityLocal *	def;
	const idRenderModel *		model;
	int							defIndex;
	int							firstSurface;
	int							numSurfaces;
};

// What the materials of an object mean for the question whether it is hidden.
struct occMaterials_t {
	bool	cullable = true;		// drawn inside the bounds, and without a trace when out of sight
	float	offset = 0.0f;			// largest polygon offset, which can draw it nearer than it is

	void	Add( const idMaterial *shader );
};

// The materials of an entity, and what they depend on.
struct occEntityInfo_t {
	const idRenderModel *	model = NULL;
	const idDeclSkin *		skin = NULL;
	const idMaterial *		shader = NULL;
	const idMaterial *		overlay = NULL;
	int						suppressed = 0;		// surfaces that the model is built without
	occMaterials_t			materials;
};

struct occViewSlot_t {
	std::vector<OcclusionItem_t>	entities;
	std::vector<OcclusionItem_t>	lights;
	std::vector<OcclusionItem_t>	surfaces;
};

// One question of a view, and its answer.
struct occAsk_t {
	OcclusionBox_t		box;
	idScreenRect		rect;			// where the object may be drawn
	OcclusionItem_t *	item;
	viewLight_t *		vLight;			// the light, or
	viewEntity_t *		vEnt;			// the entity, or
	int					surface;		// the world surface of the entity, else -1
	int					salt;
	bool				search;			// may look for a new occluder
	bool				settled;		// asked in full, or no cone could be made
	bool				hidden;
};

struct occWorld_t {
	const idRenderWorldLocal *	world = NULL;
	OccluderMesh_t				mesh;
	std::vector<occArea_t>		areas;
	std::vector<occSurface_t>	surfaces;
	std::vector<occEntityInfo_t> entities;
	occViewSlot_t				slots[ OCC_VIEW_SLOTS ];
	std::vector<idBounds>		hazeLights;		// see occHaze_t
	std::vector<idBounds>		depthHacked;	// models of the view that walls do not hide
	std::vector<occAsk_t>		asks;
	std::vector<int>			unsettled;		// indexes into asks
	OcclusionScratch_t			scratch[ OCC_LANES ];
	// Twice the stamp of the view in which the material of a surface was last
	// looked at, plus one if it occludes there.
	std::unique_ptr<std::atomic<uint32_t>[]> occludes;
	// The rectangle in which each area is drawn in this view, OCC_RECT_UNKNOWN
	// until a question comes to it.
	std::unique_ptr<std::atomic<uint64_t>[]> areaRects;
	OcclusionGovernor_t			governor;
	uint32_t					viewStamp = 0;
	int							slotFrame = -1;
	int							nextSlot = 0;
	float						buildMsec = 0.0f;
};

static occWorld_t g_occWorld;
static std::mutex g_occStatsMutex;
static occlusionStats_t g_occStats = {};

static float R_Occ_MicrosSince( const std::chrono::steady_clock::time_point &start ) {
	return std::chrono::duration<float, std::micro>( std::chrono::steady_clock::now() - start ).count();
}

/*
====================
R_Occ_OccluderSide

The side from which a world surface with this material is certain to be drawn
opaque and to write depth where its triangles are, whatever the material's
registers do.
====================
*/
static occluderSide_t R_Occ_OccluderSide( const idMaterial *shader ) {
	if ( shader == NULL || !shader->IsDrawn() || shader->Coverage() != MC_OPAQUE || shader->GetSort() != SS_OPAQUE ) {
		return OCCLUDER_NONE;
	}
	if ( shader->HasGui() || shader->Deform() != DFRM_NONE || shader->SuppressInSubview()
			|| shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) {
		return OCCLUDER_NONE;
	}
	const texgen_t texgen = shader->Texgen();
	if ( texgen == TG_SKYBOX_CUBE || texgen == TG_WOBBLESKY_CUBE || texgen == TG_GLASSWARP
			|| texgen == TG_SCREEN || texgen == TG_SCREEN2 ) {
		return OCCLUDER_NONE;
	}
	// The depth pass leaves a surface out when no stage is on, so one has to be
	// on by a constant.
	bool alwaysOn = false;
	for ( int i = 0; i < shader->GetNumStages(); i++ ) {
		const shaderStage_t *stage = shader->GetStage( i );
		if ( stage == NULL ) {
			continue;
		}
		if ( stage->hasAlphaTest ) {
			return OCCLUDER_NONE;
		}
		float condition = 0.0f;
		if ( shader->GetConstantRegisterValue( stage->conditionRegister, condition ) && condition != 0.0f ) {
			alwaysOn = true;
		}
	}
	if ( !alwaysOn ) {
		return OCCLUDER_NONE;
	}
	return shader->GetCullType() == CT_BACK_SIDED ? OCCLUDER_BACK : OCCLUDER_FRONT;
}

/*
====================
occMaterials_t::Add

A GUI and a film run only while they are drawn, so either would show another
moment after it had been left out. Surfaces that show the scene behind them
share one copy of it, made when the first of them is drawn. Subviews share
images too.
====================
*/
void occMaterials_t::Add( const idMaterial *shader ) {
	if ( shader == NULL ) {
		return;
	}
	const texgen_t texgen = shader->Texgen();
	if ( shader->Deform() != DFRM_NONE || shader->HasGui() || shader->HasSubview()
			|| shader->TestMaterialFlag( MF_NEED_CURRENT_RENDER ) || shader->GetSort() == SS_SUBVIEW || shader->GetSort() >= SS_POST_PROCESS
			|| texgen == TG_SKYBOX_CUBE || texgen == TG_WOBBLESKY_CUBE ) {
		cullable = false;
	}
	if ( shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) {
		offset = Max( offset, idMath::Fabs( shader->GetPolygonOffset() ) );
	}
	for ( int i = 0; i < shader->GetNumStages(); i++ ) {
		const shaderStage_t *stage = shader->GetStage( i );
		if ( stage != NULL ) {
			cullable = cullable && stage->texture.cinematic == NULL;
			offset = Max( offset, idMath::Fabs( stage->privatePolygonOffset ) );
		}
	}
}

/*
====================
R_Occ_EntityMaterials

A dynamic model shows its materials only once it has been built, and it is
thrown away whenever the entity moves or takes another pose, so the answer is
kept with what it depends on. NULL when it is not known.
====================
*/
static const occMaterials_t *R_Occ_EntityMaterials( const idRenderEntityLocal *def ) {
	const renderEntity_t &parms = def->parms;
	occEntityInfo_t &info = g_occWorld.entities[ def->index ];
	if ( info.model != parms.hModel || info.skin != parms.customSkin || info.shader != parms.customShader
			|| info.overlay != parms.overlayShader || info.suppressed != parms.suppressSurfaceMask ) {
		const idRenderModel *model = def->dynamicModel;
		if ( model == NULL ) {
			if ( parms.hModel->IsDynamicModel() != DM_STATIC || parms.callback != NULL ) {
				return NULL;
			}
			model = parms.hModel;
		}
		info.model = parms.hModel;
		info.skin = parms.customSkin;
		info.shader = parms.customShader;
		info.overlay = parms.overlayShader;
		info.suppressed = parms.suppressSurfaceMask;
		info.materials = occMaterials_t();
		info.materials.Add( parms.overlayShader );
		for ( int i = 0; i < model->NumSurfaces(); i++ ) {
			const modelSurface_t *surf = model->Surface( i );
			if ( surf != NULL ) {
				info.materials.Add( R_RemapShaderBySkin( surf->shader, parms.customSkin, parms.customShader ) );
			}
		}
	}
	return &info.materials;
}

// Marks and overlays come and go on the same model.
static bool R_Occ_EntityCullable( const idRenderEntityLocal *def, float &offset ) {
	for ( int i = 0; i < MAX_RENDERENTITY_GUI; i++ ) {
		if ( def->parms.gui[ i ] != NULL ) {
			return false;
		}
	}
	const occMaterials_t *materials = R_Occ_EntityMaterials( def );
	if ( materials == NULL ) {
		return false;
	}
	offset = def->decals != NULL || def->overlay != NULL ? idMaterial::LargestPolygonOffset() : materials->offset;
	return materials->cullable;
}

static bool R_Occ_EntityIsDynamic( const idRenderEntityLocal *def ) {
	return def->parms.hModel->IsDynamicModel() != DM_STATIC || def->parms.callback != NULL;
}

static void R_Occ_BuildWorld( const idRenderWorldLocal *world ) {
	const auto start = std::chrono::steady_clock::now();
	occWorld_t &w = g_occWorld;
	w = occWorld_t();
	w.world = world;
	for ( int i = 0; i < world->entityDefs.Num(); i++ ) {
		const idRenderEntityLocal *def = world->entityDefs[ i ];
		if ( def == NULL || def->parms.hModel == NULL || !def->parms.hModel->IsStaticWorldModel() ) {
			continue;
		}
		const idRenderModel *model = def->parms.hModel;
		occArea_t area;
		area.def = def;
		area.model = model;
		area.defIndex = i;
		area.firstSurface = static_cast<int>( w.surfaces.size() );
		area.numSurfaces = model->NumSurfaces();
		const int areaIndex = static_cast<int>( w.areas.size() );
		w.areas.push_back( area );

		for ( int s = 0; s < area.numSurfaces; s++ ) {
			const modelSurface_t *surf = model->Surface( s );
			const srfTriangles_t *tri = surf != NULL ? surf->geometry : NULL;
			occSurface_t info = {};
			info.shader = surf != NULL ? surf->shader : NULL;
			info.area = areaIndex;
			info.surfIndex = s;
			occMaterials_t materials;
			materials.Add( info.shader );
			info.cullable = materials.cullable && info.shader != NULL && info.shader->IsDrawn()
				&& tri != NULL && tri->numIndexes > 0 && !tri->bounds.IsCleared();
			info.offset = materials.offset;
			const bool hasGeometry = tri != NULL && tri->verts != NULL && tri->indexes != NULL && tri->numIndexes >= 3;
			info.side = hasGeometry ? R_Occ_OccluderSide( info.shader ) : OCCLUDER_NONE;
			if ( info.cullable ) {
				const idVec3 center = tri->bounds.GetCenter();
				const idVec3 extents = tri->bounds[ 1 ] - center;
				for ( int k = 0; k < 3; k++ ) {
					info.center[ k ] = center[ k ];
					info.extents[ k ] = extents[ k ];
				}
				info.numTris = tri->numIndexes / 3;
			}
			const int surface = static_cast<int>( w.surfaces.size() );
			w.surfaces.push_back( info );
			if ( info.side == OCCLUDER_NONE ) {
				continue;
			}
			// Triangles are wound clockwise seen from their front.
			const int second = info.side == OCCLUDER_FRONT ? 2 : 1;
			const int third = 3 - second;
			for ( int k = 0; k + 2 < tri->numIndexes; k += 3 ) {
				w.mesh.AddTriangle( tri->verts[ tri->indexes[ k ] ].xyz.ToFloatPtr(),
					tri->verts[ tri->indexes[ k + second ] ].xyz.ToFloatPtr(),
					tri->verts[ tri->indexes[ k + third ] ].xyz.ToFloatPtr(), surface );
			}
		}
	}
	w.mesh.Finish();
	w.occludes = std::make_unique<std::atomic<uint32_t>[]>( w.surfaces.size() );
	w.areaRects = std::make_unique<std::atomic<uint64_t>[]>( w.areas.size() );
	w.buildMsec = R_Occ_MicrosSince( start ) * 0.001f;
	common->DPrintf( "occlusion: %d occluder triangles, %d areas, %.1f KB, %.1f ms\n", w.mesh.NumTris(),
		static_cast<int>( w.areas.size() ), w.mesh.MemoryUsed() / 1024.0f, w.buildMsec );
}

// Whether the areas are still the entities and models the mesh was made from.
static bool R_Occ_WorldIsCurrent( const idRenderWorldLocal *world ) {
	if ( g_occWorld.world != world ) {
		return false;
	}
	for ( const occArea_t &area : g_occWorld.areas ) {
		if ( area.defIndex >= world->entityDefs.Num() || world->entityDefs[ area.defIndex ] != area.def
				|| area.def->parms.hModel != area.model ) {
			return false;
		}
	}
	return true;
}

/*
====================
occQuery_t

The view, and the object being asked about.
====================
*/
struct occQuery_t {
	OcclusionView_t		view;
	float				offsetShift;		// for a polygon offset of one, or negative when there is no telling
	float				rows[ 3 ][ 3 ];		// x, y and w of the view projection, for directions
	float				width;
	float				height;

	idScreenRect		rect;				// where the object may be drawn
	idScreenRect		covered;			// pixels of rect that the cone reaches
	const OcclusionCone_t *cone;
	mutable int			surfaceChecked;
	mutable bool		surfaceDrawn;
	mutable int			areaChecked;
	mutable bool		areaDrawn;			// at least in part
	mutable bool		areaCovers;			// all of covered
	mutable OcclusionPixels_t areaPixels;

	void	Begin( const viewDef_t *viewDef ) {
		float vp[ 16 ];
		myGlMultMatrix( viewDef->worldSpace.modelViewMatrix, viewDef->projectionMatrix, vp );
		for ( int i = 0; i < 3; i++ ) {
			rows[ 0 ][ i ] = vp[ i * 4 + 0 ];
			rows[ 1 ][ i ] = vp[ i * 4 + 1 ];
			rows[ 2 ][ i ] = vp[ i * 4 + 3 ];
			view.eye[ i ] = viewDef->renderView.vieworg[ i ];
			view.forward[ i ] = viewDef->renderView.viewaxis[ 0 ][ i ];
		}
		// A crammed near plane is closer than this, which only errs towards seen.
		view.nearDepth = r_znear.GetFloat() + 0.5f;
		const float nearPlane = -0.5f * viewDef->projectionMatrix[ 14 ];
		offsetShift = r_offsetFactor.GetFloat() == 0.0f && nearPlane > 0.01f
			? OffsetShift( idMath::Fabs( r_offsetUnits.GetFloat() ), nearPlane ) : -1.0f;
		width = static_cast<float>( viewDef->viewport.x2 - viewDef->viewport.x1 + 1 );
		height = static_cast<float>( viewDef->viewport.y2 - viewDef->viewport.y1 + 1 );
	}

	// Four planes through the eye around a pixel rectangle and two more pixels.
	void	WindowPlanes( float planes[ 4 ][ 3 ] ) const {
		const float x0 = 2.0f * ( rect.x1 - 2 ) / width - 1.0f;
		const float x1 = 2.0f * ( rect.x2 + 3 ) / width - 1.0f;
		const float y0 = 2.0f * ( rect.y1 - 2 ) / height - 1.0f;
		const float y1 = 2.0f * ( rect.y2 + 3 ) / height - 1.0f;
		for ( int i = 0; i < 3; i++ ) {
			planes[ 0 ][ i ] = rows[ 0 ][ i ] - x0 * rows[ 2 ][ i ];
			planes[ 1 ][ i ] = x1 * rows[ 2 ][ i ] - rows[ 0 ][ i ];
			planes[ 2 ][ i ] = rows[ 1 ][ i ] - y0 * rows[ 2 ][ i ];
			planes[ 3 ][ i ] = y1 * rows[ 2 ][ i ] - rows[ 1 ][ i ];
		}
	}

	void	SetCone( const OcclusionCone_t &c ) {
		cone = &c;
		surfaceChecked = -1;
		surfaceDrawn = false;
		areaChecked = -1;
		areaDrawn = false;
		areaCovers = false;
		covered = rect;
		float mins[ 2 ] = { 1.0e30f, 1.0e30f };
		float maxs[ 2 ] = { -1.0e30f, -1.0e30f };
		for ( int i = 0; i < c.numCorners; i++ ) {
			const float w = Dot3( rows[ 2 ], c.corner[ i ] );
			if ( w <= 1.0e-6f ) {
				return;
			}
			for ( int k = 0; k < 2; k++ ) {
				const float ndc = Dot3( rows[ k ], c.corner[ i ] ) / w;
				mins[ k ] = Min( mins[ k ], ndc );
				maxs[ k ] = Max( maxs[ k ], ndc );
			}
		}
		covered.x1 = Max( rect.x1, static_cast<short>( idMath::ClampFloat( -32000.0f, 32000.0f, ( mins[ 0 ] + 1.0f ) * 0.5f * width - 1.0f ) ) );
		covered.x2 = Min( rect.x2, static_cast<short>( idMath::ClampFloat( -32000.0f, 32000.0f, ( maxs[ 0 ] + 1.0f ) * 0.5f * width + 1.0f ) ) );
		covered.y1 = Max( rect.y1, static_cast<short>( idMath::ClampFloat( -32000.0f, 32000.0f, ( mins[ 1 ] + 1.0f ) * 0.5f * height - 1.0f ) ) );
		covered.y2 = Min( rect.y2, static_cast<short>( idMath::ClampFloat( -32000.0f, 32000.0f, ( maxs[ 1 ] + 1.0f ) * 0.5f * height + 1.0f ) ) );
	}

	// An area is drawn inside the portals it was seen through, cut down to the
	// outline of its bounds. That outline is rounded, and may leave out the last
	// row or column of the area's own pixels.
	idScreenRect	AreaRect( int area ) const {
		const occWorld_t &w = g_occWorld;
		idScreenRect rect;
		uint64_t bits = w.areaRects[ area ].load( std::memory_order_relaxed );
		if ( bits == OCC_RECT_UNKNOWN ) {
			const idRenderEntityLocal *def = w.areas[ area ].def;
			rect.Clear();
			if ( def->viewCount == tr.viewCount && def->viewEntity != NULL
					&& def->parms.customShader == NULL && def->parms.customSkin == NULL
					&& def->parms.suppressSurfaceMask == 0 ) {
				rect = R_EntityDrawnScissor( def->viewEntity );
			}
			const short corners[ 4 ] = { rect.x1, rect.y1, rect.x2, rect.y2 };
			memcpy( &bits, corners, sizeof( bits ) );
			w.areaRects[ area ].store( bits, std::memory_order_relaxed );
			return rect;
		}
		short corners[ 4 ];
		memcpy( corners, &bits, sizeof( bits ) );
		rect.x1 = corners[ 0 ];
		rect.y1 = corners[ 1 ];
		rect.x2 = corners[ 2 ];
		rect.y2 = corners[ 3 ];
		return rect;
	}

	bool	operator()( int surface, const float rel[ 3 ][ 3 ] ) const {
		if ( surface != surfaceChecked ) {
			surfaceChecked = surface;
			surfaceDrawn = SurfaceDrawn( surface );
		}
		if ( !surfaceDrawn || areaCovers ) {
			return surfaceDrawn;
		}
		const OcclusionPixels_t wanted = { covered.x1, covered.y1, covered.x2, covered.y2 };
		return TriangleDrawnWithin( rows, width, height, rel, wanted, areaPixels );
	}

	// Whether the surface occludes and its area is drawn at all.
	bool	SurfaceDrawn( int surface ) const {
		const occWorld_t &w = g_occWorld;
		const occSurface_t &s = w.surfaces[ surface ];
		uint32_t occludes = w.occludes[ surface ].load( std::memory_order_relaxed );
		if ( ( occludes >> 1 ) != w.viewStamp ) {
			occludes = w.viewStamp * 2u + ( R_Occ_OccluderSide( s.shader ) == s.side ? 1u : 0u );
			w.occludes[ surface ].store( occludes, std::memory_order_relaxed );
		}
		if ( ( occludes & 1u ) == 0u ) {
			return false;
		}
		if ( s.area != areaChecked ) {
			areaChecked = s.area;
			const idScreenRect r = AreaRect( s.area );
			areaDrawn = !r.IsEmpty();
			areaCovers = areaDrawn && r.x1 <= covered.x1 && r.x2 >= covered.x2 && r.y1 <= covered.y1 && r.y2 >= covered.y2;
			areaPixels = { r.x1, r.y1, r.x2, r.y2 };
		}
		return areaDrawn;
	}
};

/*
====================
R_Occ_Answer
====================
*/
static void R_Occ_Answer( occQuery_t &query, occAsk_t &ask, OcclusionScratch_t &scratch ) {
	query.rect = ask.rect;
	float planes[ 4 ][ 3 ];
	query.WindowPlanes( planes );
	OcclusionCone_t cone;
	if ( BuildCone( query.view, ask.box, planes, cone ) != OCC_CONE_OK ) {
		ask.settled = true;
		return;
	}
	query.SetCone( cone );
	bool searched;
	ask.hidden = BoxHidden( g_occWorld.mesh, query.view, ask.box, cone, ask.item->seed, ask.search, query, scratch, searched );
	ask.settled = ask.hidden || ask.search;
}

struct occBatch_t {
	const occQuery_t *	query;
	const int *			order;			// indexes into occWorld_t::asks, or NULL for all of them
	int					count;
	std::atomic<int>	next;
};

static void R_Occ_LaneJob( const idFrameJobContext &ctx ) {
	idScopedFrameAllocWorker workerAlloc( ctx.workerIndex );
	occWorld_t &w = g_occWorld;
	occBatch_t &batch = *static_cast<occBatch_t *>( ctx.data );
	for ( int lane = ctx.rangeStart; lane < ctx.rangeEnd; lane++ ) {
		occQuery_t query = *batch.query;
		for ( ;; ) {
			const int first = batch.next.fetch_add( OCC_LANE_BATCH, std::memory_order_relaxed );
			if ( first >= batch.count ) {
				break;
			}
			for ( int i = first; i < Min( first + OCC_LANE_BATCH, batch.count ); i++ ) {
				R_Occ_Answer( query, w.asks[ batch.order != NULL ? batch.order[ i ] : i ], w.scratch[ lane ] );
			}
		}
	}
}

/*
====================
R_Occ_AnswerAll

Answers every question in occWorld_t::asks. An answer does not depend on the
lane that gives it, and the searches go to the first objects in the list, so the
result is the same with any number of workers.
====================
*/
static void R_Occ_AnswerAll( const occQuery_t &query, int frame, int &searchesLeft ) {
	occWorld_t &w = g_occWorld;
	const auto run = [ &query ]( const int *order, int count ) {
		occBatch_t batch;
		batch.query = &query;
		batch.order = order;
		batch.count = count;
		batch.next.store( 0, std::memory_order_relaxed );
		if ( count < OCC_INLINE_ASKS ) {
			const idFrameJobContext here = { &batch, 0, 1, 0, 0 };
			R_Occ_LaneJob( here );
		} else {
			common->RunFrameParallelForNamed( OCC_LANES, R_Occ_LaneJob, &batch, 1, JOB_LANE_FOREGROUND, "Occlusion", JOB_TRACE_CAT_RENDER );
		}
	};

	// What was hidden before mostly still is, behind the same triangle.
	for ( occAsk_t &ask : w.asks ) {
		ask.search = !ask.item->hidden && searchesLeft > 0;
		searchesLeft -= ask.search ? 1 : 0;
	}
	run( NULL, static_cast<int>( w.asks.size() ) );

	w.unsettled.clear();
	for ( size_t i = 0; i < w.asks.size() && searchesLeft > 0; i++ ) {
		if ( !w.asks[ i ].settled ) {
			w.asks[ i ].search = true;
			w.unsettled.push_back( static_cast<int>( i ) );
			searchesLeft--;
		}
	}
	run( w.unsettled.data(), static_cast<int>( w.unsettled.size() ) );

	for ( occAsk_t &ask : w.asks ) {
		// an object left over for lack of searches stays due
		if ( ask.settled ) {
			ItemTested( *ask.item, frame, ask.salt, ask.hidden );
		}
	}
}

static void R_Occ_Ask( const occQuery_t &query, OcclusionItem_t &item, int salt, OcclusionBox_t &box, float offset,
		const idScreenRect &rect, viewLight_t *vLight, viewEntity_t *vEnt, int surface ) {
	occAsk_t ask;
	if ( offset > 0.0f ) {
		if ( query.offsetShift < 0.0f ) {
			return;
		}
		PullBox( query.view.eye, query.offsetShift * offset, box );
	}
	PadBox( query.view.eye, box );
	ask.box = box;
	ask.rect = rect;
	ask.item = &item;
	ask.vLight = vLight;
	ask.vEnt = vEnt;
	ask.surface = surface;
	ask.salt = salt;
	ask.search = false;
	ask.settled = false;
	ask.hidden = false;
	g_occWorld.asks.push_back( ask );
}

} // namespace

/*
====================
R_Occlusion_WorldLoaded

Gathers the occluders while the level loads, so that the first view does not
have to.
====================
*/
void R_Occlusion_WorldLoaded( const idRenderWorldLocal *world ) {
	if ( world != NULL && world->numPortalAreas > 0 && r_occlusionCulling.GetInteger() > 0 && r_occlusionSoftware.GetBool() ) {
		R_Occ_BuildWorld( world );
	}
}

void R_Occlusion_WorldFreed( const idRenderWorldLocal *world ) {
	if ( g_occWorld.world == world ) {
		g_occWorld = occWorld_t();
	}
}

/*
====================
R_Occ_FeaturesShareTheView

Some features choose among all the lights or surfaces of a view: the nearest
few, as many as a buffer holds, or none if one of them does not qualify. What
is out of sight takes part in the choice, so none of it may be missing.
====================
*/
static bool R_Occ_FeaturesShareTheView( void ) {
#ifdef OPENQ4_RENDERER_VK_MODULE
	// Which lights it takes decides how a surface is drawn, not how it looks. The
	// automatic mode (1) is there to be faster, so it does not turn this off.
	if ( r_vkClusteredForwardPlus.GetInteger() >= 2 ) {
		return true;
	}
#else
	if ( r_rendererModernExecutor.GetBool() || r_rendererModernVisible.GetBool() || r_rendererModernVisibleDepth.GetBool()
			|| RendererBootstrap_ShouldAutoPromoteModernVisible() ) {
		return true;
	}
#endif
	return r_smokeLighting.GetBool() || r_decalSurfaceResponse.GetBool()
		|| r_transparencyOverdrawCap.GetBool()
		// without the cap, batching runs only where no governor decides (R_TransparencyBatch_ProcessView)
		|| ( r_transparencyBatching.GetBool()
			&& ( r_transparencyCapSkip.GetInteger() == 0 || r_showTransparencyOverdraw.GetInteger() == 1 ) )
		|| r_rendererClusteredDecals.GetBool() || r_pbrLinearScene.GetBool()
		|| ( r_pbrMaterials.GetBool() && idMaterial::AnyTranslucentPBR() );
}

/*
====================
R_Occ_ViewIsPlain

The stage leaves alone the views whose picture is not that of the opaque world
from the eye, and the frames in which something else reads the objects a view
does not show.
====================
*/
static bool R_Occ_ViewIsPlain( const viewDef_t *viewDef ) {
	if ( R_Occ_FeaturesShareTheView() ) {
		return false;
	}
	if ( viewDef->isXraySubview || viewDef->isEditor || viewDef->isMirror || viewDef->obliqueNearPlane
			|| ( viewDef->renderFlags & ( RF_PORTAL_SKY | RF_INDEPENDENT_VIEW ) ) != 0 ) {
		return false;
	}
	if ( r_showOverDraw.GetBool() || r_singleEntity.GetInteger() >= 0 || r_singleSurface.GetInteger() >= 0
			|| r_singleArea.GetBool() || r_skipEntities.GetBool() || !r_usePortals.GetBool()
			|| r_skipEntity.GetString()[ 0 ] != '\0' || r_onlyEntities.GetString()[ 0 ] != '\0'
			|| R_ShouldDisableEntityCullingForLevelshot() ) {
		return false;
	}
	if ( tr.primaryRenderView.globalMaterial != NULL || r_materialOverride.GetString()[ 0 ] != '\0' ) {
		return false;
	}
	// Traced light and fill lights come from surfaces and lights out of sight.
	return !r_emissiveFillLights.GetBool() && !R_RayTracing_IsActiveInFrontEnd();
}

static void R_Occ_SetBox( const idVec3 &center, const idVec3 &extents, OcclusionBox_t &box ) {
	memset( &box, 0, sizeof( box ) );
	for ( int k = 0; k < 3; k++ ) {
		box.center[ k ] = center[ k ];
		box.extents[ k ] = extents[ k ];
		box.axis[ k ][ k ] = 1.0f;
	}
}

// A box in model space, seen in the world. The columns of the matrix may scale.
static bool R_Occ_SetModelBox( const float *modelMatrix, const idBounds &bounds, float pad, OcclusionBox_t &box ) {
	const idVec3 center = bounds.GetCenter();
	for ( int k = 0; k < 3; k++ ) {
		const float *column = modelMatrix + k * 4;
		const float scale = Length3( column );
		if ( scale < 1.0e-4f ) {
			return false;
		}
		box.extents[ k ] = ( bounds[ 1 ][ k ] - center[ k ] ) * scale + pad;
		for ( int i = 0; i < 3; i++ ) {
			box.axis[ k ][ i ] = column[ i ] / scale;
		}
		box.center[ k ] = modelMatrix[ 0 + k ] * center.x + modelMatrix[ 4 + k ] * center.y
			+ modelMatrix[ 8 + k ] * center.z + modelMatrix[ 12 + k ];
	}
	return fabsf( Dot3( box.axis[ 0 ], box.axis[ 1 ] ) ) < 1.0e-3f && fabsf( Dot3( box.axis[ 1 ], box.axis[ 2 ] ) ) < 1.0e-3f
		&& fabsf( Dot3( box.axis[ 2 ], box.axis[ 0 ] ) ) < 1.0e-3f;
}

/*
====================
R_Occ_SetLightBox

Everything a light does to the picture lies inside its volume. Lights that are
not bounded by one, or that the picture shows by themselves, are left alone. So
are those that reach a model with a depth hack: a weapon held through a wall is
drawn before the wall, with the light it has behind it.
====================
*/
static bool R_Occ_SetLightBox( const idRenderLightLocal *light, const idVec3 &eye, OcclusionBox_t &box ) {
	const idMaterial *shader = light->lightShader;
	if ( shader == NULL || light->frustumTris == NULL || light->frustumTris->bounds.IsCleared()
			|| light->parms.globalLight || light->parms.parallel
			|| light->parms.allowLightInViewID != 0 || light->parms.suppressLightInViewID != 0
			|| shader->IsAmbientLight() || shader->IsFogLight() || shader->IsBlendLight() || shader->HasSpecularProbe() ) {
		return false;
	}
	occMaterials_t film;
	film.Add( shader );
	if ( !film.cullable ) {
		return false;
	}
	const idBounds &bounds = light->frustumTris->bounds;
	if ( bounds.Expand( 16.0f ).ContainsPoint( eye ) ) {
		return false;
	}
	for ( const idBounds &model : g_occWorld.depthHacked ) {
		if ( bounds.IntersectsBounds( model ) ) {
			return false;
		}
	}
	const idVec3 center = bounds.GetCenter();
	R_Occ_SetBox( center, bounds[ 1 ] - center, box );
	return true;
}

/*
====================
occHaze_t

Volumetric haze shows a light in the air of the view while the surfaces that it
lights are out of sight, but only a light that lights something. A light that
may scatter therefore keeps every object it reaches. The lights also share a
budget, so with more of them than it holds none can go.
====================
*/
struct occHaze_t {
	volumetricViewSettings_t	settings;

	void	Begin( const viewDef_t *viewDef ) {
		std::vector<idBounds> &lights = g_occWorld.hazeLights;
		lights.clear();
		R_Volumetric_BuildViewSettings( viewDef, NULL, settings );
		if ( !settings.active ) {
			return;
		}
		for ( viewLight_t *vLight = viewDef->viewLights; vLight != NULL; vLight = vLight->next ) {
			if ( !Scatters( vLight ) ) {
				continue;
			}
			const srfTriangles_t *frustum = vLight->lightDef != NULL ? vLight->lightDef->frustumTris : NULL;
			const bool bounded = frustum != NULL && !frustum->bounds.IsCleared();
			lights.push_back( bounded ? frustum->bounds.Expand( 16.0f ) : idBounds( vec3_origin ).Expand( 1.0e6f ) );
		}
	}

	// A light with a stencil shadow volume scatters only by a setting.
	bool	Scatters( viewLight_t *vLight ) const {
		const idMaterial *shader = vLight->lightDef != NULL ? vLight->lightDef->lightShader : NULL;
		if ( shader != NULL && ( shader->IsAmbientLight() || shader->IsFogLight() || shader->IsBlendLight() ) ) {
			return false;
		}
		return settings.stencilPolicy != 0 || !R_LightDrawsPrelightVolume( vLight );
	}

	bool	Holds( const OcclusionBox_t &box ) const {
		const std::vector<idBounds> &lights = g_occWorld.hazeLights;
		if ( lights.empty() ) {
			return false;
		}
		idVec3 center, extents;
		for ( int i = 0; i < 3; i++ ) {
			center[ i ] = box.center[ i ];
			extents[ i ] = 0.0f;
			for ( int k = 0; k < 3; k++ ) {
				extents[ i ] += fabsf( box.axis[ k ][ i ] ) * box.extents[ k ];
			}
		}
		const idBounds bounds( center - extents, center + extents );
		for ( const idBounds &light : lights ) {
			if ( light.IntersectsBounds( bounds ) ) {
				return true;
			}
		}
		return false;
	}

	bool	Holds( viewLight_t *vLight ) const {
		return settings.active && settings.maxLights > 0
			&& static_cast<int>( g_occWorld.hazeLights.size() ) > settings.maxLights && Scatters( vLight );
	}
};

/*
====================
R_Occ_ViewIsSmall

A view that the portals already hold to a room or two.
====================
*/
static bool R_Occ_ViewIsSmall( const viewDef_t *viewDef ) {
	const int minEntities = r_occlusionMinEntities.GetInteger();
	const int minSurfaces = r_occlusionMinSurfaces.GetInteger();
	int entities = 0, surfaces = 0, lights = 0;
	for ( const viewEntity_t *vEnt = viewDef->viewEntitys; vEnt != NULL; vEnt = vEnt->next ) {
		if ( vEnt->entityDef == NULL || vEnt->entityDef->parms.hModel == NULL || vEnt->scissorRect.IsEmpty() ) {
			continue;
		}
		if ( vEnt->entityDef->parms.hModel->IsStaticWorldModel() ) {
			surfaces += vEnt->entityDef->parms.hModel->NumSurfaces();
		} else {
			entities++;
		}
		if ( entities >= minEntities || surfaces >= minSurfaces ) {
			return false;
		}
	}
	for ( const viewLight_t *vLight = viewDef->viewLights; vLight != NULL && lights < 8; vLight = vLight->next ) {
		lights++;
	}
	return lights < 8;
}

/*
====================
R_Occlusion_CullViewFrontEnd
====================
*/
void R_Occlusion_CullViewFrontEnd( viewDef_t *viewDef ) {
	const int mode = r_occlusionCulling.GetInteger();
	if ( mode <= 0 || !r_occlusionSoftware.GetBool() || viewDef == NULL ) {
		return;
	}
	const idRenderWorldLocal *world = static_cast<const idRenderWorldLocal *>( viewDef->renderWorld );
	if ( world == NULL || world != tr.primaryWorld || world->numPortalAreas <= 0 || !R_Occ_ViewIsPlain( viewDef ) ) {
		std::lock_guard<std::mutex> lock( g_occStatsMutex );
		g_occStats.viewsSkippedSpecial++;
		return;
	}

	occWorld_t &w = g_occWorld;
	const bool mainView = !viewDef->isSubview;
	if ( mode == 1 && w.world == world && !w.governor.ShouldRun() ) {
		if ( mainView ) {
			w.governor.Frame( 0.0f, 0.0f );
		}
		std::lock_guard<std::mutex> lock( g_occStatsMutex );
		g_occStats.viewsResting++;
		return;
	}
	if ( mode == 1 && R_Occ_ViewIsSmall( viewDef ) ) {
		std::lock_guard<std::mutex> lock( g_occStatsMutex );
		g_occStats.viewsSkippedIndoor++;
		return;
	}
	if ( !R_Occ_WorldIsCurrent( world ) ) {
		R_Occ_BuildWorld( world );
	}
	if ( w.mesh.NumTris() == 0 ) {
		return;
	}
	if ( !R_ShadowMapViewHasRoom( viewDef ) ) {
		std::lock_guard<std::mutex> lock( g_occStatsMutex );
		g_occStats.viewsSkippedSpecial++;
		return;
	}

	const auto start = std::chrono::steady_clock::now();
	const int slotFrame = tr.frameCount;
	if ( w.slotFrame != slotFrame ) {
		w.slotFrame = slotFrame;
		w.nextSlot = 0;
	}
	occViewSlot_t &slot = w.slots[ Min( w.nextSlot++, OCC_VIEW_SLOTS - 1 ) ];
	slot.entities.resize( world->entityDefs.Num() );
	w.entities.resize( world->entityDefs.Num() );
	slot.lights.resize( world->lightDefs.Num() );
	slot.surfaces.resize( w.surfaces.size() );
	if ( ++w.viewStamp > 0x7FFFFFFFu ) {
		for ( size_t i = 0; i < w.surfaces.size(); i++ ) {
			w.occludes[ i ].store( 0u, std::memory_order_relaxed );
		}
		w.viewStamp = 1;
	}
	for ( OcclusionScratch_t &scratch : w.scratch ) {
		scratch.trisVisited = 0;
	}
	for ( size_t i = 0; i < w.areas.size(); i++ ) {
		w.areaRects[ i ].store( OCC_RECT_UNKNOWN, std::memory_order_relaxed );
	}

	occQuery_t query;
	query.Begin( viewDef );
	int searchesLeft = mode == 1 ? OCC_AUTO_SEARCHES : OCC_FORCE_SEARCHES;
	occHaze_t haze;
	haze.Begin( viewDef );

	uint32_t entitiesTested = 0, entitiesCulled = 0, animatedCulled = 0;
	uint32_t lightsTested = 0, lightsCulled = 0;
	uint32_t surfacesTested = 0, surfacesCulled = 0;
	uint64_t trisCulled = 0;
	float saving = 0.0f;
	const idVec3 &eye = viewDef->renderView.vieworg;

	w.depthHacked.clear();
	for ( const viewEntity_t *vEnt = viewDef->viewEntitys; vEnt != NULL; vEnt = vEnt->next ) {
		if ( vEnt->entityDef != NULL && ( vEnt->weaponDepthHack || vEnt->modelDepthHack != 0.0f ) ) {
			const renderEntity_t &parms = vEnt->entityDef->parms;
			idBounds bounds( parms.origin );
			if ( !vEnt->entityDef->referenceBounds.IsCleared() ) {
				bounds.FromTransformedBounds( vEnt->entityDef->referenceBounds, parms.origin, parms.axis );
			}
			w.depthHacked.push_back( bounds.Expand( 16.0f ) );
		}
	}

	// Lights. A render demo records the lights of the view, so none is dropped
	// from one. A mark drawn in front of the wall that hides it is lit there.
	w.asks.clear();
	const float anyOffset = idMaterial::LargestPolygonOffset();
	if ( session == NULL || session->writeDemo == NULL ) {
		for ( viewLight_t *vLight = viewDef->viewLights; vLight != NULL; vLight = vLight->next ) {
			const idRenderLightLocal *light = vLight->lightDef;
			OcclusionBox_t box;
			if ( light != NULL && light->index >= 0 && light->index < static_cast<int>( slot.lights.size() ) && !vLight->scissorRect.IsEmpty()
					&& ItemIsDue( slot.lights[ light->index ], slotFrame ) && R_Occ_SetLightBox( light, eye, box )
					&& !haze.Holds( vLight ) ) {
				R_Occ_Ask( query, slot.lights[ light->index ], light->index, box, anyOffset, vLight->scissorRect, vLight, NULL, -1 );
			}
		}
		R_Occ_AnswerAll( query, slotFrame, searchesLeft );
		lightsTested = static_cast<uint32_t>( w.asks.size() );
		size_t answer = 0;
		for ( viewLight_t **link = &viewDef->viewLights; *link != NULL; ) {
			viewLight_t *vLight = *link;
			// the questions are in the order of the list
			const bool asked = answer < w.asks.size() && w.asks[ answer ].vLight == vLight;
			if ( !asked || !w.asks[ answer++ ].hidden ) {
				link = &vLight->next;
				continue;
			}
			idRenderLightLocal *light = vLight->lightDef;
			// as R_AddLightSurfaces drops a light that is switched off
			*link = vLight->next;
			light->viewCount = -1;
			lightsCulled++;
			saving += light->lightShader->LightCastsShadows() && !light->parms.noShadows
				? OCC_SAVED_SHADOWED_LIGHT_US : OCC_SAVED_LIGHT_US;
		}
	}
	if ( lightsCulled > 0 ) {
		haze.Begin( viewDef );
	}

	// Entities. One that is hidden can still cast shadows into the view. Where
	// the motion of each entity counts, the frame before the one that shows it
	// has to have drawn it. An outline is drawn around the entity, and may show
	// through walls.
	w.asks.clear();
	const bool allStay = viewDef->temporalJitterEnabled || r_motionBlur.GetBool() || R_CelOutlineEnabled();
	for ( viewEntity_t *vEnt = allStay ? NULL : viewDef->viewEntitys; vEnt != NULL; vEnt = vEnt->next ) {
		const idRenderEntityLocal *def = vEnt->entityDef;
		if ( def == NULL || vEnt->scissorRect.IsEmpty() || def->index < 0 || def->index >= static_cast<int>( slot.entities.size() )
				|| !ItemIsDue( slot.entities[ def->index ], slotFrame ) ) {
			continue;
		}
		const renderEntity_t &parms = def->parms;
		if ( parms.hModel == NULL || parms.hModel->IsStaticWorldModel() || def->referenceBounds.IsCleared()
				|| vEnt->weaponDepthHack || vEnt->modelDepthHack != 0.0f || parms.weaponDepthHackInViewID != 0
				|| parms.allowSurfaceInViewID != 0 || parms.remoteRenderView != NULL
				|| ( parms.outlineColor[ 3 ] > 0.0f && parms.outlineWidth > 0.0f ) ) {
			continue;
		}
		float offset;
		if ( !R_Occ_EntityCullable( def, offset ) ) {
			continue;
		}
		// An animated pose may leave its bounds a little.
		OcclusionBox_t box;
		if ( R_Occ_SetModelBox( vEnt->modelMatrix, def->referenceBounds, R_Occ_EntityIsDynamic( def ) ? 4.0f : 0.0f, box ) && !haze.Holds( box ) ) {
			R_Occ_Ask( query, slot.entities[ def->index ], def->index, box, offset, vEnt->scissorRect, NULL, vEnt, -1 );
		}
	}
	entitiesTested = static_cast<uint32_t>( w.asks.size() );

	// Surfaces of the world itself, which an area otherwise draws as a whole.
	for ( const occArea_t &area : w.areas ) {
		viewEntity_t *vEnt = area.def->viewCount == tr.viewCount ? area.def->viewEntity : NULL;
		if ( vEnt == NULL || vEnt->scissorRect.IsEmpty() ) {
			continue;
		}
		vEnt->occludedSurfaceMask = NULL;
		vEnt->occludedSurfaceCount = 0;
		for ( int s = area.firstSurface; s < area.firstSurface + area.numSurfaces; s++ ) {
			const occSurface_t &surface = w.surfaces[ s ];
			if ( !surface.cullable || !ItemIsDue( slot.surfaces[ s ], slotFrame ) ) {
				continue;
			}
			OcclusionBox_t box;
			R_Occ_SetBox( idVec3( surface.center[ 0 ], surface.center[ 1 ], surface.center[ 2 ] ),
				idVec3( surface.extents[ 0 ], surface.extents[ 1 ], surface.extents[ 2 ] ), box );
			if ( !haze.Holds( box ) ) {
				R_Occ_Ask( query, slot.surfaces[ s ], s, box, surface.offset, vEnt->scissorRect, NULL, vEnt, s );
			}
		}
	}
	surfacesTested = static_cast<uint32_t>( w.asks.size() ) - entitiesTested;

	R_Occ_AnswerAll( query, slotFrame, searchesLeft );
	for ( const occAsk_t &ask : w.asks ) {
		if ( !ask.hidden ) {
			continue;
		}
		viewEntity_t *vEnt = ask.vEnt;
		if ( ask.surface < 0 ) {
			if ( R_ShadowMapReceiverIsPlain( vEnt->entityDef ) ) {
				vEnt->occluded = true;
				entitiesCulled++;
				animatedCulled += vEnt->entityDef->parms.joints != NULL ? 1 : 0;
				saving += R_Occ_EntityIsDynamic( vEnt->entityDef ) ? OCC_SAVED_DYNAMIC_ENTITY_US : OCC_SAVED_STATIC_ENTITY_US;
			}
			continue;
		}
		const occSurface_t &surface = w.surfaces[ ask.surface ];
		if ( vEnt->occludedSurfaceMask == NULL ) {
			vEnt->occludedSurfaceCount = w.areas[ surface.area ].numSurfaces;
			vEnt->occludedSurfaceMask = static_cast<byte *>( R_ClearedFrameAlloc( vEnt->occludedSurfaceCount ) );
		}
		vEnt->occludedSurfaceMask[ surface.surfIndex ] = 1;
		surfacesCulled++;
		trisCulled += surface.numTris;
		saving += OCC_SAVED_SURFACE_US;
	}

	const float micros = R_Occ_MicrosSince( start );
	uint32_t trisVisited = 0;
	for ( const OcclusionScratch_t &scratch : w.scratch ) {
		trisVisited += static_cast<uint32_t>( scratch.trisVisited );
	}
	if ( mainView ) {
		w.governor.Frame( OCC_COST_VIEW_US + OCC_COST_QUESTION_US * ( lightsTested + entitiesTested + surfacesTested )
			+ OCC_COST_TRI_US * trisVisited, saving );
	}

	std::lock_guard<std::mutex> lock( g_occStatsMutex );
	g_occStats.viewsEvaluated++;
	g_occStats.trisVisited += trisVisited;
	g_occStats.entitiesTested += entitiesTested;
	g_occStats.entitiesCulled += entitiesCulled;
	g_occStats.animatedCulled += animatedCulled;
	g_occStats.lightsTested += lightsTested;
	g_occStats.lightsCulled += lightsCulled;
	g_occStats.worldSurfsTested += surfacesTested;
	g_occStats.worldSurfsCulled += surfacesCulled;
	g_occStats.worldTrisCulled += trisCulled;
	if ( !mainView ) {
		g_occStats.subviewsEvaluated++;
		g_occStats.subviewObjectsCulled += entitiesCulled + lightsCulled + surfacesCulled;
	}
	g_occStats.totalCpuUs += micros;
	g_occStats.maxCpuUs = Max( g_occStats.maxCpuUs, micros );
	g_occStats.lastEntitiesCulled = entitiesCulled;
	g_occStats.lastLightsCulled = lightsCulled;
	g_occStats.lastWorldSurfsCulled = surfacesCulled;
	g_occStats.lastCpuUs = micros;
}

/*
====================
R_Occlusion_ModelsBuilt

A character that never holds still has no model yet when the stage asks about
it, so what its model is made of is noted here, where the view has built it.
====================
*/
void R_Occlusion_ModelsBuilt( const viewDef_t *viewDef ) {
	if ( !r_occlusionSoftware.GetBool() || g_occWorld.world == NULL || viewDef->renderWorld != g_occWorld.world ) {
		return;
	}
	const int count = static_cast<int>( g_occWorld.entities.size() );
	for ( const viewEntity_t *vEnt = viewDef->viewEntitys; vEnt != NULL; vEnt = vEnt->next ) {
		const idRenderEntityLocal *def = vEnt->entityDef;
		if ( def != NULL && def->dynamicModel != NULL && def->parms.hModel != NULL && def->index >= 0 && def->index < count ) {
			R_Occ_EntityMaterials( def );
		}
	}
}

void R_Occlusion_ResetStats( void ) {
	std::lock_guard<std::mutex> lock( g_occStatsMutex );
	char backendCopy[ 32 ];
	idStr::Copynz( backendCopy, g_occStats.gpuBackendName, sizeof( backendCopy ) );
	const bool indirectCount = g_occStats.gpuIndirectCountUsed;
	const bool twoPhase = g_occStats.gpuTwoPhaseActive;
	memset( &g_occStats, 0, sizeof( g_occStats ) );
	idStr::Copynz( g_occStats.gpuBackendName, backendCopy, sizeof( g_occStats.gpuBackendName ) );
	g_occStats.gpuIndirectCountUsed = indirectCount;
	g_occStats.gpuTwoPhaseActive = twoPhase;
}

void R_Occlusion_GetStats( occlusionStats_t &outStats ) {
	std::lock_guard<std::mutex> lock( g_occStatsMutex );
	outStats = g_occStats;
}

void R_Occlusion_ReportGpuPass(
		const char *backendName,
		bool indirectCountUsed,
		bool twoPhaseActive,
		uint32_t hizBuilt,
		uint32_t depthIndirectCalls,
		uint32_t depthCandidates,
		uint32_t clusteredIndirectCalls,
		uint32_t clusteredCandidates,
		uint32_t shadowIndirectCalls,
		uint32_t shadowCandidates ) {
	std::lock_guard<std::mutex> lock( g_occStatsMutex );
	if ( backendName != NULL && backendName[ 0 ] != '\0' ) {
		idStr::Copynz( g_occStats.gpuBackendName, backendName, sizeof( g_occStats.gpuBackendName ) );
	}
	g_occStats.gpuIndirectCountUsed = indirectCountUsed;
	g_occStats.gpuTwoPhaseActive = twoPhaseActive;
	g_occStats.gpuViews++;
	g_occStats.gpuHiZBuilds += hizBuilt;
	g_occStats.gpuDepthIndirectCalls += depthIndirectCalls;
	g_occStats.gpuDepthCandidates += depthCandidates;
	g_occStats.gpuClusteredIndirectCalls += clusteredIndirectCalls;
	g_occStats.gpuClusteredCandidates += clusteredCandidates;
	g_occStats.gpuShadowIndirectCalls += shadowIndirectCalls;
	g_occStats.gpuShadowCandidates += shadowCandidates;
}

void R_Occlusion_ReportGpuReadbackDeltas(
		uint32_t frustumCulled,
		uint32_t phase1Passed,
		uint32_t phase1Occluded,
		uint32_t phase2Rescued,
		uint32_t phase2Confirmed,
		uint32_t trisSubmitted,
		uint32_t trisCulled,
		uint32_t clusteredHiZCulled ) {
	std::lock_guard<std::mutex> lock( g_occStatsMutex );
	g_occStats.gpuDepthFrustumCulled += frustumCulled;
	g_occStats.gpuDepthPhase1Passed += phase1Passed;
	g_occStats.gpuDepthPhase1Occluded += phase1Occluded;
	g_occStats.gpuDepthPhase2Rescued += phase2Rescued;
	g_occStats.gpuDepthPhase2Confirmed += phase2Confirmed;
	g_occStats.gpuTrisSubmitted += trisSubmitted;
	g_occStats.gpuTrisCulled += trisCulled;
	g_occStats.gpuClusteredHiZCulled += clusteredHiZCulled;
}

void R_Occlusion_PrintStatus( bool reset ) {
	occlusionStats_t st;
	R_Occlusion_GetStats( st );
	const double avgCpuUs = st.viewsEvaluated > 0 ? st.totalCpuUs / static_cast<double>( st.viewsEvaluated ) : 0.0;
	static const char *governorNames[] = { "trying", "running", "resting" };
	common->Printf(
			"Occlusion culling: mode=%d sw=%d gpu=%d twoPhase=%d minEnt=%d minSurf=%d bias=%.5f\n",
			r_occlusionCulling.GetInteger(),
			r_occlusionSoftware.GetBool() ? 1 : 0,
			r_occlusionGpuDriven.GetBool() ? 1 : 0,
			r_occlusionTwoPhase.GetBool() ? 1 : 0,
			r_occlusionMinEntities.GetInteger(),
			r_occlusionMinSurfaces.GetInteger(),
			r_occlusionDepthBias.GetFloat() );
	common->Printf(
			"  Software: %d occluder tris (%d open edges, %.1f KB, built in %.1f ms), governor %s (cost %.1f us, saving %.1f us)\n"
			"    views=%llu small=%llu resting=%llu special=%llu avgCpu=%.1f us maxCpu=%.1f us trisVisited=%llu\n"
			"    entities=%llu/%llu culled, lights=%llu/%llu culled, worldSurfs=%llu/%llu culled (worldTrisCulled=%llu)\n"
			"    animated=%llu culled, subviews=%llu with %llu objects culled\n",
			g_occWorld.mesh.NumTris(), g_occWorld.mesh.NumOpenEdges(), g_occWorld.mesh.MemoryUsed() / 1024.0f, g_occWorld.buildMsec,
			governorNames[ g_occWorld.governor.State() ], g_occWorld.governor.LastCost(), g_occWorld.governor.LastSaving(),
			(unsigned long long)st.viewsEvaluated,
			(unsigned long long)st.viewsSkippedIndoor,
			(unsigned long long)st.viewsResting,
			(unsigned long long)st.viewsSkippedSpecial,
			avgCpuUs, st.maxCpuUs,
			(unsigned long long)st.trisVisited,
			(unsigned long long)st.entitiesCulled,
			(unsigned long long)st.entitiesTested,
			(unsigned long long)st.lightsCulled,
			(unsigned long long)st.lightsTested,
			(unsigned long long)st.worldSurfsCulled,
			(unsigned long long)st.worldSurfsTested,
			(unsigned long long)st.worldTrisCulled,
			(unsigned long long)st.animatedCulled,
			(unsigned long long)st.subviewsEvaluated,
			(unsigned long long)st.subviewObjectsCulled );
	common->Printf(
			"  GPU-Driven MDI (%s): views=%llu hizBuilds=%llu indirectCount=%d twoPhase=%d\n"
			"    depth(cmds=%llu cands=%llu frustum=%llu p1Pass=%llu p1Occ=%llu p2Rescue=%llu p2Conf=%llu)\n"
			"    clustered(cmds=%llu cands=%llu hizCulled=%llu) shadow(cmds=%llu cands=%llu)\n"
			"    gpuTris(submitted=%llu culled=%llu)\n",
			st.gpuBackendName[ 0 ] != '\0' ? st.gpuBackendName : "none",
			(unsigned long long)st.gpuViews,
			(unsigned long long)st.gpuHiZBuilds,
			st.gpuIndirectCountUsed ? 1 : 0,
			st.gpuTwoPhaseActive ? 1 : 0,
			(unsigned long long)st.gpuDepthIndirectCalls,
			(unsigned long long)st.gpuDepthCandidates,
			(unsigned long long)st.gpuDepthFrustumCulled,
			(unsigned long long)st.gpuDepthPhase1Passed,
			(unsigned long long)st.gpuDepthPhase1Occluded,
			(unsigned long long)st.gpuDepthPhase2Rescued,
			(unsigned long long)st.gpuDepthPhase2Confirmed,
			(unsigned long long)st.gpuClusteredIndirectCalls,
			(unsigned long long)st.gpuClusteredCandidates,
			(unsigned long long)st.gpuClusteredHiZCulled,
			(unsigned long long)st.gpuShadowIndirectCalls,
			(unsigned long long)st.gpuShadowCandidates,
			(unsigned long long)st.gpuTrisSubmitted,
			(unsigned long long)st.gpuTrisCulled );
	if ( reset ) {
		R_Occlusion_ResetStats();
	}
}

void R_Occlusion_Status_f( const idCmdArgs &args ) {
	const bool reset = args.Argc() > 1 && idStr::Icmp( args.Argv( 1 ), "reset" ) == 0;
	R_Occlusion_PrintStatus( reset );
}

void R_Occlusion_MaybePrintPeriodicStats( int frameCount ) {
	const int show = r_showOcclusionStats.GetInteger();
	if ( show <= 0 || ( frameCount % 60 ) != 0 ) {
		return;
	}
	if ( show >= 2 ) {
		R_Occlusion_PrintStatus( false );
		return;
	}
	occlusionStats_t st;
	R_Occlusion_GetStats( st );
	common->Printf(
			"occlusionStats frame=%d sw(ent=%u/%llu light=%u/%llu wsurf=%u/%llu cpu=%.1f us) gpu(hiz=%llu depthCmd=%llu/%llu clusCmd=%llu/%llu shdCmd=%llu/%llu occ=%llu resc=%llu trisCulled=%llu)\n",
			frameCount,
			st.lastEntitiesCulled, (unsigned long long)st.entitiesCulled,
			st.lastLightsCulled, (unsigned long long)st.lightsCulled,
			st.lastWorldSurfsCulled, (unsigned long long)st.worldSurfsCulled,
			st.lastCpuUs,
			(unsigned long long)st.gpuHiZBuilds,
			(unsigned long long)st.gpuDepthIndirectCalls,
			(unsigned long long)st.gpuDepthCandidates,
			(unsigned long long)st.gpuClusteredIndirectCalls,
			(unsigned long long)st.gpuClusteredCandidates,
			(unsigned long long)st.gpuShadowIndirectCalls,
			(unsigned long long)st.gpuShadowCandidates,
			(unsigned long long)st.gpuDepthPhase2Confirmed,
			(unsigned long long)st.gpuDepthPhase2Rescued,
			(unsigned long long)st.gpuTrisCulled );
}

bool R_Occlusion_FormatOverlayLine( char *buf, int bufSize ) {
	if ( buf == NULL || bufSize <= 0 || r_occlusionCulling.GetInteger() <= 0 ) {
		return false;
	}
	occlusionStats_t st;
	R_Occlusion_GetStats( st );
	idStr::snPrintf( buf, bufSize,
			"Occlusion(%s): sw ent-%u lgt-%u wsf-%u (%.1fus) | gpu MDI d:%llu/%llu c:%llu/%llu s:%llu/%llu hiz-%llu",
			st.gpuBackendName[ 0 ] != '\0' ? st.gpuBackendName : "SW",
			st.lastEntitiesCulled,
			st.lastLightsCulled,
			st.lastWorldSurfsCulled,
			st.lastCpuUs,
			(unsigned long long)st.gpuDepthIndirectCalls,
			(unsigned long long)st.gpuDepthCandidates,
			(unsigned long long)st.gpuClusteredIndirectCalls,
			(unsigned long long)st.gpuClusteredCandidates,
			(unsigned long long)st.gpuShadowIndirectCalls,
			(unsigned long long)st.gpuShadowCandidates,
			(unsigned long long)( st.gpuDepthPhase2Confirmed + st.gpuClusteredHiZCulled ) );
	return true;
}
