// Copyright (C) 2026 DarkMatter Productions
//

#include "tr_local.h"
#include "OcclusionCulling.h"
#include "OcclusionCullingCore.h"
#include "Vulkan/VulkanGpuDrivenMath.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

static constexpr int OCC_MAX_OCCLUDER_SURFACES = 96;
static constexpr int OCC_MAX_RAW_TRIS_SCANNED = 4096;
static constexpr int OCC_MAX_PREPARED_TRIS = 1536;
static constexpr float OCC_MIN_OCCLUDER_TRI_AREA_PX = 24.0f;
static constexpr float OCC_MIN_OCCLUDER_SURF_EXTENT = 48.0f;

struct occWorldSurfCandidate_t {
	viewEntity_t *			vEntity;
	int						surfIndex;
	const srfTriangles_t *	tri;
	int						cullMode;
	float					score;		// projected solid-angle heuristic (larger = better occluder)
	bool					isOccluder;
};

struct occInputPrim_t {
	const idDrawVert *	verts;
	int					i0;
	int					i1;
	int					i2;
	int					i3;		// >= 0 => coplanar quad (i0,i1,i2,i3); < 0 => triangle
	int					cullMode;
	int					candIndex;
};

struct occPrepBatch_t {
	const float *									worldVP;
	const occInputPrim_t *							prims;
	openq4::occlusion::PreparedOccluderTri_t *		outSlots;	// 2 slots per prim
	uint8_t *										outCounts;	// 0, 1, or 2
};

struct occEntityQueryItem_t {
	viewEntity_t *	vEntity;
	byte			occluded;
};

struct occLightQueryItem_t {
	viewLight_t *	vLight;
	byte			occluded;
};

struct occWorldSurfQueryItem_t {
	viewEntity_t *	vEntity;
	int				surfIndex;
	int				numTris;
	float			bMin[ 3 ];
	float			bMax[ 3 ];
	byte			occluded;
};

struct occRasterBatch_t {
	openq4::occlusion::MaskedOcclusionBuffer_t *		buffer;
	const openq4::occlusion::PreparedOccluderTri_t *	tris;
	int													numTris;
};

struct occEntityQueryBatch_t {
	const openq4::occlusion::MaskedOcclusionBuffer_t *	buffer;
	const float *										projMatrix;
	occEntityQueryItem_t *								items;
	float												depthBias;
};

struct occLightQueryBatch_t {
	const openq4::occlusion::MaskedOcclusionBuffer_t *	buffer;
	const float *										worldVP;
	occLightQueryItem_t *								items;
	float												depthBias;
};

struct occWorldSurfQueryBatch_t {
	const openq4::occlusion::MaskedOcclusionBuffer_t *	buffer;
	const float *										worldVP;
	occWorldSurfQueryItem_t *							items;
	float												depthBias;
};

static std::mutex g_occStatsMutex;
static occlusionStats_t g_occStats = {};

static void R_Occ_PrepPrimsJob( const idFrameJobContext &ctx ) {
	occPrepBatch_t *batch = static_cast<occPrepBatch_t *>( ctx.data );
	const float *vp = batch->worldVP;
	for ( int i = ctx.rangeStart; i < ctx.rangeEnd; ++i ) {
		const occInputPrim_t &p = batch->prims[ i ];
		openq4::occlusion::PreparedOccluderTri_t *dst = &batch->outSlots[ i * 2 ];
		int emitted = 0;
		if ( p.i3 >= 0 ) {
			emitted = openq4::occlusion::PrepareOccluderQuad(
					vp,
					p.verts[ p.i0 ].xyz.ToFloatPtr(),
					p.verts[ p.i1 ].xyz.ToFloatPtr(),
					p.verts[ p.i2 ].xyz.ToFloatPtr(),
					p.verts[ p.i3 ].xyz.ToFloatPtr(),
					p.cullMode,
					OCC_MIN_OCCLUDER_TRI_AREA_PX,
					dst );
		} else {
			emitted = openq4::occlusion::PrepareOccluderTriangle(
					vp,
					p.verts[ p.i0 ].xyz.ToFloatPtr(),
					p.verts[ p.i1 ].xyz.ToFloatPtr(),
					p.verts[ p.i2 ].xyz.ToFloatPtr(),
					p.cullMode,
					OCC_MIN_OCCLUDER_TRI_AREA_PX,
					dst );
		}
		batch->outCounts[ i ] = static_cast<uint8_t>( emitted );
	}
}

// Attempt to merge consecutive coplanar convex triangles (a0,a1,a2) and (b0,b1,b2)
// sharing a directed opposite edge into one 4-vertex quad (q0,q1,q2,q3) preserving
// exact winding. Eliminates diagonal cracks and halves rasterizer primitive count.
static inline bool R_Occ_TryMergeCoplanarQuad(
		const idDrawVert *verts, int numVerts,
		int a0, int a1, int a2,
		int b0, int b1, int b2,
		int &q0, int &q1, int &q2, int &q3 ) {
	if ( b0 < 0 || b0 >= numVerts || b1 < 0 || b1 >= numVerts || b2 < 0 || b2 >= numVerts ) {
		return false;
	}
	const int ta[ 3 ] = { a0, a1, a2 };
	const int tb[ 3 ] = { b0, b1, b2 };
	int matchA = -1, matchB = -1;
	for ( int ea = 0; ea < 3; ++ea ) {
		const int au = ta[ ea ];
		const int av = ta[ ( ea + 1 ) % 3 ];
		for ( int eb = 0; eb < 3; ++eb ) {
			if ( tb[ eb ] == av && tb[ ( eb + 1 ) % 3 ] == au ) {
				matchA = ea;
				matchB = eb;
				break;
			}
		}
		if ( matchA >= 0 ) {
			break;
		}
	}
	if ( matchA < 0 ) {
		return false;
	}
	// Resulting 4-gon in original winding order:
	// ta[matchA] -> oppB -> ta[(matchA+1)%3] -> oppA
	const int v0 = ta[ matchA ];
	const int v1 = tb[ ( matchB + 2 ) % 3 ];
	const int v2 = ta[ ( matchA + 1 ) % 3 ];
	const int v3 = ta[ ( matchA + 2 ) % 3 ];
	if ( v0 == v1 || v1 == v2 || v2 == v3 || v3 == v0 || v0 == v2 || v1 == v3 ) {
		return false;
	}
	const idVec3 &p0 = verts[ v0 ].xyz;
	const idVec3 &p1 = verts[ v1 ].xyz;
	const idVec3 &p2 = verts[ v2 ].xyz;
	const idVec3 &p3 = verts[ v3 ].xyz;
	const idVec3 nA = ( p2 - p0 ).Cross( p3 - p0 );
	const idVec3 nB = ( p1 - p0 ).Cross( p2 - p0 );
	const float lenSqA = nA.LengthSqr();
	const float lenSqB = nB.LengthSqr();
	if ( lenSqA < 1.0e-4f || lenSqB < 1.0e-4f ) {
		return false;
	}
	const float dotN = nA * nB;
	if ( dotN <= 0.0f || ( dotN * dotN ) < 0.998f * lenSqA * lenSqB ) {
		return false;
	}
	// Verify all 4 corners lie on the same plane within 0.05 world units and are strictly convex.
	const idVec3 c0 = ( p1 - p0 ).Cross( p2 - p1 );
	const idVec3 c1 = ( p2 - p1 ).Cross( p3 - p2 );
	const idVec3 c2 = ( p3 - p2 ).Cross( p0 - p3 );
	const idVec3 c3 = ( p0 - p3 ).Cross( p1 - p0 );
	if ( ( c0 * nB ) <= 0.0f || ( c1 * nB ) <= 0.0f || ( c2 * nB ) <= 0.0f || ( c3 * nB ) <= 0.0f ) {
		return false;
	}
	q0 = v0;
	q1 = v1;
	q2 = v2;
	q3 = v3;
	return true;
}

static void R_Occ_RasterTileRowsJob( const idFrameJobContext &ctx ) {
	occRasterBatch_t *batch = static_cast<occRasterBatch_t *>( ctx.data );
	batch->buffer->RasterizeTileBand( batch->tris, batch->numTris, ctx.rangeStart, ctx.rangeEnd );
}

static void R_Occ_QueryEntitiesJob( const idFrameJobContext &ctx ) {
	occEntityQueryBatch_t *batch = static_cast<occEntityQueryBatch_t *>( ctx.data );
	const openq4::occlusion::MaskedOcclusionBuffer_t *buf = batch->buffer;
	const float *proj = batch->projMatrix;
	const float depthBias = batch->depthBias;

	for ( int i = ctx.rangeStart; i < ctx.rangeEnd; ++i ) {
		occEntityQueryItem_t &item = batch->items[ i ];
		viewEntity_t *vEnt = item.vEntity;
		const idRenderEntityLocal *def = vEnt->entityDef;
		float mvp[ 16 ];
		openq4::occlusion::MultiplyMatrix4x4( proj, vEnt->modelViewMatrix, mvp );

		// Pad dynamic / animated models conservatively to cover minor pose slack.
		const bool isDynamic = ( def->parms.hModel != NULL && def->parms.hModel->IsDynamicModel() != DM_STATIC )
				|| def->parms.callback != NULL;
		const float pad = isDynamic ? 4.0f : 1.0f;
		const idBounds &rb = def->referenceBounds;
		const float bMin[ 3 ] = { rb[ 0 ].x - pad, rb[ 0 ].y - pad, rb[ 0 ].z - pad };
		const float bMax[ 3 ] = { rb[ 1 ].x + pad, rb[ 1 ].y + pad, rb[ 1 ].z + pad };
		item.occluded = buf->IsBoxOccluded( mvp, bMin, bMax, depthBias ) ? 1 : 0;
	}
}

static void R_Occ_QueryLightsJob( const idFrameJobContext &ctx ) {
	occLightQueryBatch_t *batch = static_cast<occLightQueryBatch_t *>( ctx.data );
	const openq4::occlusion::MaskedOcclusionBuffer_t *buf = batch->buffer;
	const float *vp = batch->worldVP;
	const float depthBias = batch->depthBias;

	for ( int i = ctx.rangeStart; i < ctx.rangeEnd; ++i ) {
		occLightQueryItem_t &item = batch->items[ i ];
		const idBounds &lb = item.vLight->lightDef->frustumTris->bounds;
		const float pad = 4.0f;
		const float bMin[ 3 ] = { lb[ 0 ].x - pad, lb[ 0 ].y - pad, lb[ 0 ].z - pad };
		const float bMax[ 3 ] = { lb[ 1 ].x + pad, lb[ 1 ].y + pad, lb[ 1 ].z + pad };
		item.occluded = buf->IsBoxOccluded( vp, bMin, bMax, depthBias ) ? 1 : 0;
	}
}

static void R_Occ_QueryWorldSurfsJob( const idFrameJobContext &ctx ) {
	occWorldSurfQueryBatch_t *batch = static_cast<occWorldSurfQueryBatch_t *>( ctx.data );
	const openq4::occlusion::MaskedOcclusionBuffer_t *buf = batch->buffer;
	const float *vp = batch->worldVP;
	const float depthBias = batch->depthBias;

	for ( int i = ctx.rangeStart; i < ctx.rangeEnd; ++i ) {
		occWorldSurfQueryItem_t &item = batch->items[ i ];
		item.occluded = buf->IsBoxOccluded( vp, item.bMin, item.bMax, depthBias ) ? 1 : 0;
	}
}

// Strict static-world solid opaque occluder admissibility:
// ONLY immovable static .proc world geometry with opaque non-deformed non-alpha-tested
// materials may ever write into the software occlusion buffer.
static bool R_Occ_SurfaceEligibleAsOccluder( const idMaterial *shader, const srfTriangles_t *tri,
		bool isMirror, int &outCullMode ) {
	if ( shader == NULL || tri == NULL ) {
		return false;
	}
	if ( tri->verts == NULL || tri->indexes == NULL || tri->numVerts < 3 || tri->numIndexes < 3 ) {
		return false;
	}
	if ( !shader->IsDrawn() || shader->Coverage() != MC_OPAQUE ) {
		return false;
	}
	if ( shader->GetSort() != SS_OPAQUE ) {
		return false;
	}
	if ( shader->HasGui() || shader->Deform() != DFRM_NONE || shader->SuppressInSubview() ) {
		return false;
	}
	if ( shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) {
		return false;
	}
	const texgen_t tg = shader->Texgen();
	if ( tg == TG_SKYBOX_CUBE || tg == TG_WOBBLESKY_CUBE || tg == TG_GLASSWARP || tg == TG_SCREEN || tg == TG_SCREEN2 ) {
		return false;
	}
	// Require zero alpha-tested stages and at least one stage whose conditionRegister
	// is a compile-time non-zero constant (allows materials whose other stages animate
	// while rejecting toggled/conditioned walls and never assuming EXP_REG_NUM_PREDEFINED == 1).
	const int stageCount = shader->GetNumStages();
	if ( stageCount <= 0 ) {
		return false;
	}
	bool hasActiveStage = false;
	for ( int s = 0; s < stageCount; ++s ) {
		const shaderStage_t *st = shader->GetStage( s );
		if ( st == NULL ) {
			continue;
		}
		if ( st->hasAlphaTest ) {
			return false;
		}
		float condVal = 0.0f;
		if ( shader->GetConstantRegisterValue( st->conditionRegister, condVal ) && condVal != 0.0f ) {
			hasActiveStage = true;
		}
	}
	if ( !hasActiveStage ) {
		return false;
	}

	const idVec3 size = tri->bounds[ 1 ] - tri->bounds[ 0 ];
	if ( Max( size.x, Max( size.y, size.z ) ) < OCC_MIN_OCCLUDER_SURF_EXTENT ) {
		return false;
	}

	const cullType_t ct = shader->GetCullType();
	if ( ct == CT_TWO_SIDED ) {
		outCullMode = openq4::occlusion::OCC_CULL_TWO_SIDED;
	} else if ( ct == CT_BACK_SIDED ) {
		outCullMode = isMirror ? openq4::occlusion::OCC_CULL_FRONT_CW : openq4::occlusion::OCC_CULL_BACK_CCW;
	} else {
		outCullMode = isMirror ? openq4::occlusion::OCC_CULL_BACK_CCW : openq4::occlusion::OCC_CULL_FRONT_CW;
	}
	return true;
}

static bool R_Occ_WorldSurfaceEligibleForCull( const idMaterial *shader, const srfTriangles_t *tri ) {
	if ( shader == NULL || tri == NULL || tri->numIndexes <= 0 || tri->bounds.IsCleared() ) {
		return false;
	}
	if ( !shader->IsDrawn() ) {
		return false;
	}
	if ( shader->GetSort() == SS_SUBVIEW || shader->GetSort() >= SS_POST_PROCESS ) {
		return false;
	}
	const texgen_t tg = shader->Texgen();
	if ( tg == TG_SKYBOX_CUBE || tg == TG_WOBBLESKY_CUBE ) {
		return false;
	}
	if ( shader->Deform() != DFRM_NONE ) {
		return false;
	}
	return true;
}

} // namespace

void R_Occlusion_CullViewFrontEnd( viewDef_t *viewDef ) {
	const int mode = r_occlusionCulling.GetInteger();
	if ( mode <= 0 || !r_occlusionSoftware.GetBool() || viewDef == NULL ) {
		return;
	}

	// Skip special / diagnostic / oblique views where conservative software culling
	// does not apply cleanly (mirrors use oblique near plane; subviews/xray/levelshots
	// need unmodified visibility). VR stereo & asymmetricFov ARE supported!
	if ( viewDef->isXraySubview
			|| viewDef->isEditor
			|| viewDef->isMirror
			|| viewDef->obliqueNearPlane
			|| ( viewDef->renderFlags & ( RF_PORTAL_SKY | RF_INDEPENDENT_VIEW ) ) != 0
			|| r_showOverDraw.GetBool()
			|| r_singleEntity.GetInteger() >= 0
			|| r_singleSurface.GetInteger() >= 0
			|| r_singleArea.GetBool()
			|| r_skipEntities.GetBool()
			|| R_ShouldDisableEntityCullingForLevelshot() ) {
		std::lock_guard<std::mutex> lock( g_occStatsMutex );
		g_occStats.viewsSkippedSpecial++;
		return;
	}

	const auto tStart = std::chrono::steady_clock::now();

	// Reusable per-thread scratch (re-entrancy guarded for nested views).
	static thread_local openq4::occlusion::MaskedOcclusionBuffer_t scratchBuffer;
	static thread_local std::vector<occWorldSurfCandidate_t> scratchWorldSurfs;
	static thread_local std::vector<occInputPrim_t> scratchInputPrims;
	static thread_local std::vector<openq4::occlusion::PreparedOccluderTri_t> scratchPrepSlots;
	static thread_local std::vector<uint8_t> scratchPrepCounts;
	static thread_local std::vector<openq4::occlusion::PreparedOccluderTri_t> scratchPreparedTris;
	static thread_local std::vector<occEntityQueryItem_t> scratchEntities;
	static thread_local std::vector<occLightQueryItem_t> scratchLights;
	static thread_local std::vector<occWorldSurfQueryItem_t> scratchWorldQueries;
	static thread_local std::vector<byte> scratchOccluderSurfMark;
	static thread_local bool scratchInUse = false;

	if ( scratchInUse ) {
		return;
	}
	struct ScratchRelease {
		bool *flag;
		~ScratchRelease() { *flag = false; }
	} scratchGuard = { &scratchInUse };
	scratchInUse = true;

	scratchWorldSurfs.clear();
	scratchInputPrims.clear();
	scratchPreparedTris.clear();
	scratchEntities.clear();
	scratchLights.clear();
	scratchWorldQueries.clear();

	float worldVP[ 16 ];
	openq4::occlusion::MultiplyMatrix4x4( viewDef->projectionMatrix, viewDef->worldSpace.modelViewMatrix, worldVP );
	float frustumPlanes[ 6 ][ 4 ];
	VK_GpuDriven_ExtractFrustumPlanes( worldVP, false, frustumPlanes );

	const idVec3 viewOrg = viewDef->renderView.vieworg;
	const int viewID = viewDef->renderView.viewID;
	const bool writingDemo = ( session != NULL && session->writeDemo != NULL );
	const idMaterial *globalOverride = tr.primaryRenderView.globalMaterial;
	if ( globalOverride == NULL && r_materialOverride.GetString()[ 0 ] != '\0' ) {
		globalOverride = declManager->FindMaterial( r_materialOverride.GetString() );
	}

	// 1. Inventory candidate entities, static world surfaces, and non-global lights.
	int totalWorldSurfaces = 0;
	for ( viewEntity_t *vEnt = viewDef->viewEntitys; vEnt != NULL; vEnt = vEnt->next ) {
		vEnt->occludedSurfaceMask = NULL;
		vEnt->occludedSurfaceCount = 0;

		if ( vEnt->scissorRect.IsEmpty() ) {
			continue;
		}
		idRenderEntityLocal *def = vEnt->entityDef;
		if ( def == NULL || def->parms.hModel == NULL ) {
			continue;
		}

		if ( def->parms.hModel->IsStaticWorldModel() ) {
			idRenderModel *model = def->parms.hModel;
			const int numSurfs = model->NumSurfaces();
			totalWorldSurfaces += numSurfs;
			for ( int si = 0; si < numSurfs; ++si ) {
				const modelSurface_t *ms = model->Surface( si );
				if ( ms == NULL || ms->geometry == NULL || ms->geometry->numIndexes <= 0 ) {
					continue;
				}
				const idMaterial *shader = R_RemapShaderBySkin( ms->shader, def->parms.customSkin, def->parms.customShader );
				if ( globalOverride != NULL ) {
					shader = globalOverride;
				}
				int cullMode = openq4::occlusion::OCC_CULL_FRONT_CW;
				if ( R_Occ_SurfaceEligibleAsOccluder( shader, ms->geometry, viewDef->isMirror, cullMode ) ) {
					const idBounds &sb = ms->geometry->bounds;
					if ( !VK_GpuDriven_FrustumIntersectsAABB( frustumPlanes, sb[ 0 ].ToFloatPtr(), sb[ 1 ].ToFloatPtr() ) ) {
						continue;
					}
					const idVec3 diag = sb[ 1 ] - sb[ 0 ];
					const float distSq = ( sb.GetCenter() - viewOrg ).LengthSqr();
					occWorldSurfCandidate_t cand;
					cand.vEntity = vEnt;
					cand.surfIndex = si;
					cand.tri = ms->geometry;
					cand.cullMode = cullMode;
					cand.score = diag.LengthSqr() / Max( distSq, 64.0f );
					cand.isOccluder = false;
					scratchWorldSurfs.push_back( cand );
				}
			}
			continue;
		}

		// Never occlusion-cull view weapons, depth-hacked models, remote cameras,
		// suppressed/allow-in-view specials, or entities with invalid/enclosing bounds.
		if ( vEnt->weaponDepthHack || vEnt->modelDepthHack != 0.0f ) {
			continue;
		}
		if ( def->parms.remoteRenderView != NULL
				|| def->parms.allowSurfaceInViewID != 0
				|| def->parms.weaponDepthHackInViewID != 0 ) {
			continue;
		}
		if ( def->referenceBounds.IsCleared() ) {
			continue;
		}
		// Never cull an entity if the camera lies inside its conservative world AABB.
		idBounds worldBounds;
		worldBounds.FromTransformedBounds( def->referenceBounds, def->parms.origin, def->parms.axis );
		if ( worldBounds.Expand( 12.0f ).ContainsPoint( viewOrg ) ) {
			continue;
		}

		occEntityQueryItem_t eq;
		eq.vEntity = vEnt;
		eq.occluded = 0;
		scratchEntities.push_back( eq );
	}

	if ( !writingDemo ) {
		for ( viewLight_t *vLight = viewDef->viewLights; vLight != NULL; vLight = vLight->next ) {
			idRenderLightLocal *light = vLight->lightDef;
			if ( light == NULL || light->lightShader == NULL || light->frustumTris == NULL ) {
				continue;
			}
			if ( light->parms.globalLight || light->parms.parallel ) {
				continue;
			}
			const idMaterial *ls = light->lightShader;
			if ( ls->IsAmbientLight() || ls->IsFogLight() || ls->IsBlendLight() || ls->HasSpecularProbe() ) {
				continue;
			}
			if ( light->parms.allowLightInViewID != 0 || light->parms.suppressLightInViewID != 0 ) {
				continue;
			}
			if ( light->frustumTris->bounds.IsCleared()
					|| light->frustumTris->bounds.Expand( 16.0f ).ContainsPoint( viewOrg ) ) {
				continue;
			}
			occLightQueryItem_t lq;
			lq.vLight = vLight;
			lq.occluded = 0;
			scratchLights.push_back( lq );
		}
	}

	// Preserve tight indoor portal-culled rooms by skipping software rasterization
	// when portal visibility already tightly bounds the view (mode 1). Mode 2 forces
	// evaluation for diagnostics and verification on small maps.
	const int minEnts = Max( 0, r_occlusionMinEntities.GetInteger() );
	const int minSurfs = Max( 0, r_occlusionMinSurfaces.GetInteger() );
	const bool skipIndoor = ( mode == 1 )
			&& static_cast<int>( scratchEntities.size() ) < minEnts
			&& totalWorldSurfaces < minSurfs
			&& static_cast<int>( scratchLights.size() ) < 8;
	if ( skipIndoor || scratchWorldSurfs.empty() ) {
		std::lock_guard<std::mutex> lock( g_occStatsMutex );
		g_occStats.viewsSkippedIndoor++;
		return;
	}

	// 2. Sort frustum-visible occluder surfaces by projected solid-angle score
	//    descending so the largest nearby walls/hills fill the masked depth buffer
	//    first, merge consecutive coplanar triangles into crack-free quads, and
	//    prepare occluder primitives in parallel on CORE-18 workers.
	if ( scratchWorldSurfs.size() > 1 ) {
		std::sort( scratchWorldSurfs.begin(), scratchWorldSurfs.end(),
				[]( const occWorldSurfCandidate_t &a, const occWorldSurfCandidate_t &b ) {
					return a.score > b.score;
				} );
	}

	const int maxOccluders = Min( static_cast<int>( scratchWorldSurfs.size() ), OCC_MAX_OCCLUDER_SURFACES );
	int rawTrisScanned = 0;
	for ( int oi = 0; oi < maxOccluders && rawTrisScanned < OCC_MAX_RAW_TRIS_SCANNED; ++oi ) {
		const occWorldSurfCandidate_t &cand = scratchWorldSurfs[ oi ];
		const srfTriangles_t *tri = cand.tri;
		const idDrawVert *verts = tri->verts;
		const glIndex_t *indexes = tri->indexes;
		const int numIndexes = tri->numIndexes;
		const int numVerts = tri->numVerts;

		for ( int k = 0; k + 2 < numIndexes && rawTrisScanned < OCC_MAX_RAW_TRIS_SCANNED; ) {
			const int i0 = indexes[ k + 0 ];
			const int i1 = indexes[ k + 1 ];
			const int i2 = indexes[ k + 2 ];
			if ( i0 < 0 || i0 >= numVerts || i1 < 0 || i1 >= numVerts || i2 < 0 || i2 >= numVerts ) {
				k += 3;
				++rawTrisScanned;
				continue;
			}
			occInputPrim_t prim;
			prim.verts = verts;
			prim.cullMode = cand.cullMode;
			prim.candIndex = oi;
			int q0 = 0, q1 = 0, q2 = 0, q3 = 0;
			if ( k + 5 < numIndexes
					&& R_Occ_TryMergeCoplanarQuad( verts, numVerts,
						i0, i1, i2, indexes[ k + 3 ], indexes[ k + 4 ], indexes[ k + 5 ],
						q0, q1, q2, q3 ) ) {
				prim.i0 = q0;
				prim.i1 = q1;
				prim.i2 = q2;
				prim.i3 = q3;
				k += 6;
				rawTrisScanned += 2;
			} else {
				prim.i0 = i0;
				prim.i1 = i1;
				prim.i2 = i2;
				prim.i3 = -1;
				k += 3;
				++rawTrisScanned;
			}
			scratchInputPrims.push_back( prim );
		}
	}

	const int numInputPrims = static_cast<int>( scratchInputPrims.size() );
	if ( numInputPrims > 0 ) {
		scratchPrepSlots.resize( static_cast<size_t>( numInputPrims ) * 2u );
		scratchPrepCounts.resize( static_cast<size_t>( numInputPrims ) );
		occPrepBatch_t prepBatch;
		prepBatch.worldVP = worldVP;
		prepBatch.prims = scratchInputPrims.data();
		prepBatch.outSlots = scratchPrepSlots.data();
		prepBatch.outCounts = scratchPrepCounts.data();
		if ( R_ParallelFrontEndEnabled() && numInputPrims >= 256 ) {
			common->RunFrameParallelForNamed( numInputPrims, R_Occ_PrepPrimsJob, &prepBatch, 64,
					JOB_LANE_FOREGROUND, "OccPrep", JOB_TRACE_CAT_RENDER );
		} else {
			idFrameJobContext ctx = { &prepBatch, 0, numInputPrims, 0, 0 };
			R_Occ_PrepPrimsJob( ctx );
		}
		for ( int i = 0; i < numInputPrims && static_cast<int>( scratchPreparedTris.size() ) < OCC_MAX_PREPARED_TRIS; ++i ) {
			const uint8_t cnt = scratchPrepCounts[ i ];
			if ( cnt == 0u ) {
				continue;
			}
			scratchWorldSurfs[ scratchInputPrims[ i ].candIndex ].isOccluder = true;
			for ( uint8_t e = 0u; e < cnt && static_cast<int>( scratchPreparedTris.size() ) < OCC_MAX_PREPARED_TRIS; ++e ) {
				scratchPreparedTris.push_back( scratchPrepSlots[ i * 2 + e ] );
			}
		}
	}

	const int numPreparedTris = static_cast<int>( scratchPreparedTris.size() );
	if ( numPreparedTris <= 0 ) {
		std::lock_guard<std::mutex> lock( g_occStatsMutex );
		g_occStats.viewsSkippedIndoor++;
		return;
	}

	// 3. Rasterize prepared occluders into the L1-resident 512x288 guard-banded
	//    masked depth buffer across disjoint horizontal tile rows on CORE-18 workers.
	scratchBuffer.Clear();
	occRasterBatch_t rasterBatch;
	rasterBatch.buffer = &scratchBuffer;
	rasterBatch.tris = scratchPreparedTris.data();
	rasterBatch.numTris = numPreparedTris;
	if ( R_ParallelFrontEndEnabled() && numPreparedTris >= 128 ) {
		common->RunFrameParallelForNamed( openq4::occlusion::OCC_TILES_Y,
				R_Occ_RasterTileRowsJob, &rasterBatch, 6,
				JOB_LANE_FOREGROUND, "OccRaster", JOB_TRACE_CAT_RENDER );
	} else {
		scratchBuffer.RasterizeTileBand( scratchPreparedTris.data(), numPreparedTris, 0, openq4::occlusion::OCC_TILES_Y );
	}
	scratchBuffer.BuildCoarseHierarchy();

	const float depthBias = idMath::ClampFloat( 0.0f, 0.02f, r_occlusionDepthBias.GetFloat() );

	// 4. Query candidate entities in parallel.
	uint32_t entitiesCulled = 0u;
	if ( !scratchEntities.empty() ) {
		occEntityQueryBatch_t eb;
		eb.buffer = &scratchBuffer;
		eb.projMatrix = viewDef->projectionMatrix;
		eb.items = scratchEntities.data();
		eb.depthBias = depthBias;
		const int n = static_cast<int>( scratchEntities.size() );
		if ( R_ParallelFrontEndEnabled() && n >= 64 ) {
			common->RunFrameParallelForNamed( n, R_Occ_QueryEntitiesJob, &eb, 32,
					JOB_LANE_FOREGROUND, "OccEntQuery", JOB_TRACE_CAT_RENDER );
		} else {
			idFrameJobContext ctx = { &eb, 0, n, 0, 0 };
			R_Occ_QueryEntitiesJob( ctx );
		}

		// Commit on main thread: clearing scissorRect suppresses ambient/depth/receiver
		// work and non-shadow MD5 skinning while preserving shadow casting on visible lights!
		for ( int i = 0; i < n; ++i ) {
			if ( scratchEntities[ i ].occluded ) {
				scratchEntities[ i ].vEntity->scissorRect.Clear();
				++entitiesCulled;
			}
		}
	}

	// 5. Query candidate non-global lights in parallel.
	uint32_t lightsCulled = 0u;
	if ( !scratchLights.empty() ) {
		occLightQueryBatch_t lb;
		lb.buffer = &scratchBuffer;
		lb.worldVP = worldVP;
		lb.items = scratchLights.data();
		lb.depthBias = depthBias;
		const int n = static_cast<int>( scratchLights.size() );
		if ( R_ParallelFrontEndEnabled() && n >= 32 ) {
			common->RunFrameParallelForNamed( n, R_Occ_QueryLightsJob, &lb, 16,
					JOB_LANE_FOREGROUND, "OccLightQuery", JOB_TRACE_CAT_RENDER );
		} else {
			idFrameJobContext ctx = { &lb, 0, n, 0, 0 };
			R_Occ_QueryLightsJob( ctx );
		}

		// Unlink proven-occluded lights from viewDef->viewLights so neither interactions
		// nor shadow maps nor volumetrics are generated for them.
		for ( int i = 0; i < n; ++i ) {
			if ( scratchLights[ i ].occluded ) {
				scratchLights[ i ].vLight->lightDef->viewCount = -1;
				++lightsCulled;
			}
		}
		if ( lightsCulled > 0u ) {
			viewLight_t **ptr = &viewDef->viewLights;
			while ( *ptr != NULL ) {
				viewLight_t *vl = *ptr;
				if ( vl->lightDef != NULL && vl->lightDef->viewCount != tr.viewCount ) {
					*ptr = vl->next;
					continue;
				}
				ptr = &vl->next;
			}
		}
	}

	// 6. Query non-occluder static world sub-surfaces (for large open outdoor _area0 models).
	uint32_t worldSurfsCulled = 0u;
	uint64_t worldTrisCulled = 0u;
	for ( viewEntity_t *vEnt = viewDef->viewEntitys; vEnt != NULL; vEnt = vEnt->next ) {
		if ( vEnt->scissorRect.IsEmpty() || vEnt->entityDef == NULL || vEnt->entityDef->parms.hModel == NULL ) {
			continue;
		}
		if ( !vEnt->entityDef->parms.hModel->IsStaticWorldModel() ) {
			continue;
		}
		idRenderModel *model = vEnt->entityDef->parms.hModel;
		const int numSurfs = model->NumSurfaces();
		if ( numSurfs < 16 ) {
			continue;
		}
		// Build fast skip table for surfaces that were rasterized as occluders (never self-cull).
		scratchOccluderSurfMark.assign( static_cast<size_t>( numSurfs ), 0 );
		for ( size_t oi = 0; oi < scratchWorldSurfs.size(); ++oi ) {
			if ( scratchWorldSurfs[ oi ].isOccluder
					&& scratchWorldSurfs[ oi ].vEntity == vEnt
					&& scratchWorldSurfs[ oi ].surfIndex >= 0
					&& scratchWorldSurfs[ oi ].surfIndex < numSurfs ) {
				scratchOccluderSurfMark[ scratchWorldSurfs[ oi ].surfIndex ] = 1;
			}
		}

		const idRenderEntityLocal *def = vEnt->entityDef;
		for ( int si = 0; si < numSurfs; ++si ) {
			if ( scratchOccluderSurfMark[ si ] != 0 ) {
				continue;
			}
			const modelSurface_t *ms = model->Surface( si );
			if ( ms == NULL || ms->geometry == NULL ) {
				continue;
			}
			const idMaterial *shader = R_RemapShaderBySkin( ms->shader, def->parms.customSkin, def->parms.customShader );
			if ( globalOverride != NULL ) {
				shader = globalOverride;
			}
			if ( !R_Occ_WorldSurfaceEligibleForCull( shader, ms->geometry ) ) {
				continue;
			}
			if ( ms->geometry->bounds.Expand( 8.0f ).ContainsPoint( viewOrg ) ) {
				continue;
			}
			occWorldSurfQueryItem_t wq;
			wq.vEntity = vEnt;
			wq.surfIndex = si;
			wq.numTris = ms->geometry->numIndexes / 3;
			const float pad = 1.0f;
			wq.bMin[ 0 ] = ms->geometry->bounds[ 0 ].x - pad;
			wq.bMin[ 1 ] = ms->geometry->bounds[ 0 ].y - pad;
			wq.bMin[ 2 ] = ms->geometry->bounds[ 0 ].z - pad;
			wq.bMax[ 0 ] = ms->geometry->bounds[ 1 ].x + pad;
			wq.bMax[ 1 ] = ms->geometry->bounds[ 1 ].y + pad;
			wq.bMax[ 2 ] = ms->geometry->bounds[ 1 ].z + pad;
			wq.occluded = 0;
			scratchWorldQueries.push_back( wq );
		}
	}

	if ( !scratchWorldQueries.empty() ) {
		occWorldSurfQueryBatch_t wb;
		wb.buffer = &scratchBuffer;
		wb.worldVP = worldVP;
		wb.items = scratchWorldQueries.data();
		wb.depthBias = depthBias;
		const int n = static_cast<int>( scratchWorldQueries.size() );
		if ( R_ParallelFrontEndEnabled() && n >= 64 ) {
			common->RunFrameParallelForNamed( n, R_Occ_QueryWorldSurfsJob, &wb, 32,
					JOB_LANE_FOREGROUND, "OccSurfQuery", JOB_TRACE_CAT_RENDER );
		} else {
			idFrameJobContext ctx = { &wb, 0, n, 0, 0 };
			R_Occ_QueryWorldSurfsJob( ctx );
		}

		for ( int i = 0; i < n; ++i ) {
			if ( !scratchWorldQueries[ i ].occluded ) {
				continue;
			}
			viewEntity_t *vEnt = scratchWorldQueries[ i ].vEntity;
			const int numSurfs = vEnt->entityDef->parms.hModel->NumSurfaces();
			if ( vEnt->occludedSurfaceMask == NULL ) {
				vEnt->occludedSurfaceMask = static_cast<byte *>( R_ClearedFrameAlloc( numSurfs ) );
				vEnt->occludedSurfaceCount = numSurfs;
			}
			vEnt->occludedSurfaceMask[ scratchWorldQueries[ i ].surfIndex ] = 1;
			++worldSurfsCulled;
			worldTrisCulled += static_cast<uint64_t>( Max( 0, scratchWorldQueries[ i ].numTris ) );
		}
	}

	const auto tEnd = std::chrono::steady_clock::now();
	const uint64_t elapsedUs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::microseconds>( tEnd - tStart ).count() );

	{
		std::lock_guard<std::mutex> lock( g_occStatsMutex );
		g_occStats.viewsEvaluated++;
		g_occStats.occluderTrisPrepared += static_cast<uint64_t>( numPreparedTris );
		g_occStats.occluderTrisRasterized += static_cast<uint64_t>( numPreparedTris );
		g_occStats.entitiesTested += static_cast<uint64_t>( scratchEntities.size() );
		g_occStats.entitiesCulled += entitiesCulled;
		g_occStats.lightsTested += static_cast<uint64_t>( scratchLights.size() );
		g_occStats.lightsCulled += lightsCulled;
		g_occStats.worldSurfsTested += static_cast<uint64_t>( scratchWorldQueries.size() );
		g_occStats.worldSurfsCulled += worldSurfsCulled;
		g_occStats.worldTrisCulled += worldTrisCulled;
		g_occStats.totalCpuUs += elapsedUs;
		g_occStats.lastEntitiesCulled = entitiesCulled;
		g_occStats.lastLightsCulled = lightsCulled;
		g_occStats.lastWorldSurfsCulled = worldSurfsCulled;
		g_occStats.lastCpuUs = static_cast<uint32_t>( elapsedUs );
	}
	(void)viewID;
}

void R_Occlusion_ResetStats( void ) {
	std::lock_guard<std::mutex> lock( g_occStatsMutex );
	const char savedBackend[ 32 ] = { 0 };
	char backendCopy[ 32 ];
	idStr::Copynz( backendCopy, g_occStats.gpuBackendName, sizeof( backendCopy ) );
	const bool indirectCount = g_occStats.gpuIndirectCountUsed;
	const bool twoPhase = g_occStats.gpuTwoPhaseActive;
	memset( &g_occStats, 0, sizeof( g_occStats ) );
	idStr::Copynz( g_occStats.gpuBackendName, backendCopy, sizeof( g_occStats.gpuBackendName ) );
	g_occStats.gpuIndirectCountUsed = indirectCount;
	g_occStats.gpuTwoPhaseActive = twoPhase;
	(void)savedBackend;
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
	const double avgCpuUs = st.viewsEvaluated > 0
			? static_cast<double>( st.totalCpuUs ) / static_cast<double>( st.viewsEvaluated ) : 0.0;
	common->Printf(
			"Occlusion culling (REN-16): mode=%d sw=%d gpu=%d twoPhase=%d minEnt=%d minSurf=%d bias=%.5f\n",
			r_occlusionCulling.GetInteger(),
			r_occlusionSoftware.GetBool() ? 1 : 0,
			r_occlusionGpuDriven.GetBool() ? 1 : 0,
			r_occlusionTwoPhase.GetBool() ? 1 : 0,
			r_occlusionMinEntities.GetInteger(),
			r_occlusionMinSurfaces.GetInteger(),
			r_occlusionDepthBias.GetFloat() );
	common->Printf(
			"  SW Masked Hi-Z: views=%llu skipIndoor=%llu skipSpecial=%llu occTris=%llu avgCpu=%.1f us\n"
			"    entities=%llu/%llu culled, lights=%llu/%llu culled, worldSurfs=%llu/%llu culled (worldTrisCulled=%llu)\n",
			(unsigned long long)st.viewsEvaluated,
			(unsigned long long)st.viewsSkippedIndoor,
			(unsigned long long)st.viewsSkippedSpecial,
			(unsigned long long)st.occluderTrisRasterized,
			avgCpuUs,
			(unsigned long long)st.entitiesCulled,
			(unsigned long long)st.entitiesTested,
			(unsigned long long)st.lightsCulled,
			(unsigned long long)st.lightsTested,
			(unsigned long long)st.worldSurfsCulled,
			(unsigned long long)st.worldSurfsTested,
			(unsigned long long)st.worldTrisCulled );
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
			"occlusionStats frame=%d sw(ent=%u/%llu light=%u/%llu wsurf=%u/%llu cpu=%u us) gpu(hiz=%llu depthCmd=%llu/%llu clusCmd=%llu/%llu shdCmd=%llu/%llu occ=%llu resc=%llu trisCulled=%llu)\n",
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
			"REN-16 Occ(%s): sw ent-%u lgt-%u wsf-%u (%uus) | gpu MDI d:%llu/%llu c:%llu/%llu s:%llu/%llu hiz-%llu",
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
