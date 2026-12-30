// Copyright (C) 2026 DarkMatter Productions
//

#include "src/renderer/TransparencyBatchCore.h"
#include "tools/tests/native/TransparencyQuadSets.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

using namespace openq4::transparency;

static int g_failures = 0;

#define EXPECT_TRUE( cond, msg ) \
	do { \
		if ( !( cond ) ) { \
			std::fprintf( stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg ); \
			++g_failures; \
		} \
	} while ( 0 )

static void BuildSimpleCameraMatrices( float mv[16], float mvp[16], float aspect = 16.0f / 9.0f ) {
	// Camera at origin looking down -Z (OpenGL convention), X right, Y up.
	std::memset( mv, 0, sizeof( float ) * 16 );
	mv[0] = 1.0f;
	mv[5] = 1.0f;
	mv[10] = 1.0f;
	mv[15] = 1.0f;

	// Standard 90 deg vertical FOV infinite-far projection matching R_SetupProjection.
	const float zNear = 3.0f;
	const float f = 1.0f; // cot(45 deg)
	std::memset( mvp, 0, sizeof( float ) * 16 );
	mvp[0] = f / aspect;
	mvp[5] = f;
	mvp[10] = -0.999f;
	mvp[11] = -1.0f;
	mvp[14] = -2.0f * zNear;
}

static InputPrimitive_t MakeScreenAlignedQuad(
		float ndcX0, float ndcX1,
		float ndcY0, float ndcY1,
		float dist,
		float aspect,
		uint32_t stateIndex,
		uint32_t surfIndex,
		uint32_t primIndex,
		TransparencyStream_t stream,
		uint8_t alphaByte = 160 ) {
	InputPrimitive_t p;
	std::memset( &p, 0, sizeof( p ) );
	p.stateKey = 0x100000ULL + stateIndex;
	p.stateIndex = stateIndex;
	p.sourceSurfIndex = surfIndex;
	p.sourcePrimIndex = primIndex;
	p.stream = stream;
	p.vertCount = 4;
	p.avgAlpha = static_cast<float>( alphaByte ) / 255.0f;

	// For f = 1.0, x_world = ndcX * aspect * dist, y_world = ndcY * dist, z_world = -dist.
	const float x0 = ndcX0 * aspect * dist;
	const float x1 = ndcX1 * aspect * dist;
	const float y0 = ndcY0 * dist;
	const float y1 = ndcY1 * dist;
	const float z = -dist;

	const float xs[4] = { x0, x1, x1, x0 };
	const float ys[4] = { y0, y0, y1, y1 };
	const float us[4] = { 0.0f, 1.0f, 1.0f, 0.0f };
	const float vs[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
	for ( int i = 0; i < 4; ++i ) {
		p.verts[i].xyz[0] = xs[i];
		p.verts[i].xyz[1] = ys[i];
		p.verts[i].xyz[2] = z;
		p.verts[i].st[0] = us[i];
		p.verts[i].st[1] = vs[i];
		p.verts[i].normal[2] = 1.0f;
		p.verts[i].tangent0[0] = 1.0f;
		p.verts[i].tangent1[1] = 1.0f;
		p.verts[i].color[0] = 220;
		p.verts[i].color[1] = 200;
		p.verts[i].color[2] = 180;
		p.verts[i].color[3] = alphaByte;
	}
	return p;
}

static BatchConfig_t DefaultConfig( bool batching, bool cap, int maxLayers = 8, int tileSize = 64 ) {
	BatchConfig_t cfg;
	cfg.enableBatching = batching;
	cfg.enableOverdrawCap = cap;
	cfg.viewportWidth = 1280;
	cfg.viewportHeight = 720;
	cfg.tileSize = tileSize;
	cfg.maxLayersPerTile = maxLayers;
	cfg.minTileCoverage = 0.20f;
	cfg.opacityCutoff = 0.96f;
	cfg.parallelThreshold = 256;
	return cfg;
}

static void TestEmptyAndInvalidInputs() {
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp );
	TransparencyBatchWorkspace_t ws;

	// Null / zero count
	BuildTransparencyBatches( nullptr, 0, mv, mvp, DefaultConfig( true, true ), ws );
	EXPECT_TRUE( ws.outVerts.empty() && ws.outRuns.empty(), "null/empty input produces empty output" );

	// Master-off config
	InputPrimitive_t q = MakeScreenAlignedQuad( -0.5f, 0.5f, -0.5f, 0.5f, 50.0f, 16.0f / 9.0f, 0, 0, 0, STREAM_ABSORBING );
	BuildTransparencyBatches( &q, 1, mv, mvp, DefaultConfig( false, false ), ws );
	EXPECT_TRUE( ws.outVerts.empty() && ws.outRuns.empty(), "disabled batching+cap produces empty output" );

	// Behind-camera, offscreen, zero-area, and NaN primitives
	std::vector<InputPrimitive_t> bad;
	bad.push_back( MakeScreenAlignedQuad( -0.5f, 0.5f, -0.5f, 0.5f, -20.0f, 16.0f / 9.0f, 0, 0, 0, STREAM_ABSORBING ) ); // behind camera
	bad.push_back( MakeScreenAlignedQuad( 2.0f, 3.0f, -0.5f, 0.5f, 50.0f, 16.0f / 9.0f, 0, 0, 1, STREAM_ABSORBING ) );    // offscreen right
	bad.push_back( MakeScreenAlignedQuad( 0.0f, 0.0f, 0.0f, 0.0f, 50.0f, 16.0f / 9.0f, 0, 0, 2, STREAM_ABSORBING ) );     // zero area
	InputPrimitive_t nanPrim = MakeScreenAlignedQuad( -0.2f, 0.2f, -0.2f, 0.2f, 50.0f, 16.0f / 9.0f, 0, 0, 3, STREAM_ABSORBING );
	nanPrim.verts[1].xyz[0] = std::nanf( "" );
	bad.push_back( nanPrim );

	BuildTransparencyBatches( bad.data(), static_cast<int>( bad.size() ), mv, mvp, DefaultConfig( true, true ), ws );
	EXPECT_TRUE( ws.outVerts.empty() && ws.outRuns.empty(), "all invalid/offscreen/behind/NaN primitives culled cleanly" );
	EXPECT_TRUE( ws.stats.culledOffscreenPrims == 4, "all 4 bad primitives counted as culled" );
}

static void TestCrossEmitterDepthSortAndBatching() {
	const float aspect = 16.0f / 9.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, aspect );
	TransparencyBatchWorkspace_t ws;

	// Emitter A (surf 0) has quads at z=300 and z=100; Emitter B (surf 1) has quads at z=400 and z=200.
	// Both share material stateIndex=7 (STREAM_ABSORBING).
	std::vector<InputPrimitive_t> prims;
	prims.push_back( MakeScreenAlignedQuad( -0.4f, 0.4f, -0.4f, 0.4f, 100.0f, aspect, 7, 0, 0, STREAM_ABSORBING ) );
	prims.push_back( MakeScreenAlignedQuad( -0.4f, 0.4f, -0.4f, 0.4f, 300.0f, aspect, 7, 0, 1, STREAM_ABSORBING ) );
	prims.push_back( MakeScreenAlignedQuad( -0.4f, 0.4f, -0.4f, 0.4f, 200.0f, aspect, 7, 1, 0, STREAM_ABSORBING ) );
	prims.push_back( MakeScreenAlignedQuad( -0.4f, 0.4f, -0.4f, 0.4f, 400.0f, aspect, 7, 1, 1, STREAM_ABSORBING ) );

	BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, DefaultConfig( true, false ), ws );
	EXPECT_TRUE( ws.outRuns.size() == 1, "overlapping same-material emitters coalesce into 1 absorbing run" );
	EXPECT_TRUE( ws.stats.absorbingRuns == 1 && ws.stats.emissiveRuns == 0, "run stream counts match" );
	EXPECT_TRUE( ws.outAbsorbingIndexes.size() == 24, "4 quads -> 24 absorbing indexes" );
	EXPECT_TRUE( ws.outVerts.size() == 16, "4 unclipped quads -> 16 verts" );

	// Verify exact back-to-front depth order: -400, -300, -200, -100.
	const float expectedZ[4] = { -400.0f, -300.0f, -200.0f, -100.0f };
	for ( int q = 0; q < 4; ++q ) {
		const uint32_t vIdx = ws.outAbsorbingIndexes[static_cast<size_t>( q * 6 )];
		const float actualZ = ws.outVerts[vIdx].xyz[2];
		EXPECT_TRUE( std::fabs( actualZ - expectedZ[q] ) < 1e-3f, "cross-emitter quads strictly sorted back-to-front" );
	}
}

static void TestDualStreamEmissiveAndAbsorbingSplit() {
	const float aspect = 16.0f / 9.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, aspect );
	TransparencyBatchWorkspace_t ws;

	// Verify RasterSmokeCore.h integration.
	EXPECT_TRUE( ClassifyTransparencyStream( true, openq4::PARTICLE_CLASS_EMISSIVE ) == STREAM_EMISSIVE,
		"additive emissive -> STREAM_EMISSIVE" );
	EXPECT_TRUE( ClassifyTransparencyStream( true, openq4::PARTICLE_CLASS_SCATTER_SMOKE ) == STREAM_EMISSIVE,
		"additive cloud_add -> STREAM_EMISSIVE (commutative)" );
	EXPECT_TRUE( ClassifyTransparencyStream( false, openq4::PARTICLE_CLASS_SCATTER_SMOKE ) == STREAM_ABSORBING,
		"alpha scatter smoke -> STREAM_ABSORBING" );
	EXPECT_TRUE( ClassifyTransparencyStream( false, openq4::PARTICLE_CLASS_ABSORBING_SOOT ) == STREAM_ABSORBING,
		"alpha absorbing soot -> STREAM_ABSORBING" );

	// Case A: Overlapping absorbing smoke and emissive fireballs interleaved in depth.
	// Foreground smoke MUST draw after deeper fireballs (physical attenuation), while
	// foreground sparks draw after smoke.
	std::vector<InputPrimitive_t> prims;
	prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 600.0f, aspect, 1, 0, 0, STREAM_ABSORBING ) );
	prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 550.0f, aspect, 10, 1, 0, STREAM_EMISSIVE ) );
	prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 520.0f, aspect, 11, 2, 0, STREAM_EMISSIVE ) );
	prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 510.0f, aspect, 10, 3, 0, STREAM_EMISSIVE ) );
	prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 400.0f, aspect, 2, 4, 0, STREAM_ABSORBING ) );
	prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 350.0f, aspect, 10, 5, 0, STREAM_EMISSIVE ) );

	BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, DefaultConfig( true, false ), ws );
	// Back-to-front runs:
	//   [0] Abs 1 (600)
	//   [1..2] Em 10 (550+510 in one run) & Em 11 (520) BEFORE Abs 2 (400)
	//   [3] Abs 2 (400)
	//   [4] Em 10 (350) foreground spark AFTER Abs 2!
	EXPECT_TRUE( ws.outRuns.size() == 5, "interleaved smoke/fire yields exact 5 depth-preserving runs" );
	EXPECT_TRUE( ws.outRuns[0].stream == STREAM_ABSORBING && ws.outRuns[0].stateIndex == 1, "far smoke draws first" );
	EXPECT_TRUE( ws.outRuns[1].stream == STREAM_EMISSIVE && ws.outRuns[1].stateIndex == 10 && ws.outRuns[1].sourcePrimCount == 2,
		"adjacent behind-smoke fireballs of same material coalesce into 1 emissive run before foreground smoke" );
	EXPECT_TRUE( ws.outRuns[2].stream == STREAM_EMISSIVE && ws.outRuns[2].stateIndex == 11, "second behind-smoke emissive flushes before foreground smoke" );
	EXPECT_TRUE( ws.outRuns[3].stream == STREAM_ABSORBING && ws.outRuns[3].stateIndex == 2, "foreground smoke draws AFTER deeper fireballs to attenuate them" );
	EXPECT_TRUE( ws.outRuns[4].stream == STREAM_EMISSIVE && ws.outRuns[4].stateIndex == 10, "foreground spark draws AFTER smoke" );
	EXPECT_TRUE( ws.outAbsorbingIndexes.size() == 12 && ws.outEmissiveIndexes.size() == 24, "dual index streams populated" );

	// Validate all indices in bounds of shared vertex buffer.
	for ( uint32_t idx : ws.outAbsorbingIndexes ) {
		EXPECT_TRUE( idx < ws.outVerts.size(), "absorbing index in shared VBO bounds" );
	}
	for ( uint32_t idx : ws.outEmissiveIndexes ) {
		EXPECT_TRUE( idx < ws.outVerts.size(), "emissive index in shared VBO bounds" );
	}

	// Case B: Non-occluded multi-emitter emissives (on left) beside disjoint smoke (on right)
	// MUST coalesce globally across all depths into 2 emissive runs (states 10 & 11).
	std::vector<InputPrimitive_t> disjointEm;
	for ( int i = 0; i < 12; ++i ) {
		disjointEm.push_back( MakeScreenAlignedQuad( -0.9f, -0.2f, -0.4f, 0.4f, 100.0f + 30.0f * i, aspect,
			( i % 2 == 0 ) ? 10u : 11u, static_cast<uint32_t>( i ), 0, STREAM_EMISSIVE ) );
		disjointEm.push_back( MakeScreenAlignedQuad( 0.3f, 0.9f, -0.4f, 0.4f, 115.0f + 30.0f * i, aspect,
			1u, static_cast<uint32_t>( 20 + i ), 0, STREAM_ABSORBING ) );
	}
	BuildTransparencyBatches( disjointEm.data(), static_cast<int>( disjointEm.size() ), mv, mvp, DefaultConfig( true, false ), ws );
	EXPECT_TRUE( ws.stats.absorbingRuns == 1 && ws.stats.emissiveRuns == 2,
		"disjoint smoke + 12 interleaved emissives coalesce into 1 absorbing + 2 emissive runs" );
}

static void TestRingBufferOverdrawCapKeepsNearestLayers() {
	const float aspect = 16.0f / 9.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, aspect );
	TransparencyBatchWorkspace_t ws;

	// 32 fullscreen absorbing smoke layers at depths 10..320 (scrambled input order).
	std::vector<InputPrimitive_t> prims;
	for ( int i = 0; i < 32; ++i ) {
		const int scrambled = ( i * 11 + 5 ) % 32;
		const float dist = 10.0f * static_cast<float>( scrambled + 1 ); // 10, 20, ..., 320
		prims.push_back( MakeScreenAlignedQuad( -1.0f, 1.0f, -1.0f, 1.0f, dist, aspect, 3,
			static_cast<uint32_t>( i ), 0, STREAM_ABSORBING, 90 ) );
	}

	BatchConfig_t cfg = DefaultConfig( true, true, 8, 64 );
	cfg.opacityCutoff = 1.0f; // pure ring-buffer cap K = 8
	BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, ws );

	EXPECT_TRUE( ws.stats.droppedPrims == 24, "24 farthest fullscreen layers dropped cleanly" );
	EXPECT_TRUE( ws.stats.survivingPrims == 8, "exact 8 nearest layers survive" );
	EXPECT_TRUE( ws.stats.cappedTiles == ws.stats.tilesX * ws.stats.tilesY, "every tile recorded as capped" );
	EXPECT_TRUE( ws.outAbsorbingIndexes.size() == 48, "8 surviving quads -> 48 indexes" );
	EXPECT_TRUE( ws.stats.emittedScreenPixels < ws.stats.uncappedScreenPixels * 0.26, "fill reduced by ~75%" );

	// Verify surviving depths are EXACTLY 80, 70, 60, 50, 40, 30, 20, 10 (back-to-front, foreground preserved!).
	for ( int q = 0; q < 8; ++q ) {
		const uint32_t vIdx = ws.outAbsorbingIndexes[static_cast<size_t>( q * 6 )];
		const float expectedZ = -10.0f * static_cast<float>( 8 - q );
		EXPECT_TRUE( std::fabs( ws.outVerts[vIdx].xyz[2] - expectedZ ) < 1e-3f,
			"ring buffer retains exact K nearest layers in back-to-front order" );
	}
}

static void TestPartialTileClippingWatertightAnd2DRectMerge() {
	const float aspect = 16.0f / 9.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, aspect );
	TransparencyBatchWorkspace_t ws;

	// Viewport 640x640 with tileSize 64 -> exact 10x10 tile grid (each tile = 0.2 NDC).
	BatchConfig_t cfg = DefaultConfig( true, true, 4, 64 );
	cfg.viewportWidth = 640;
	cfg.viewportHeight = 640;
	cfg.opacityCutoff = 1.0f;
	const float sqAspect = 1.0f;
	BuildSimpleCameraMatrices( mv, mvp, sqAspect );

	// 1 giant background quad covering tiles [1..8] x [1..8] (NDC [-0.8, 0.8] x [-0.8, 0.8]) at dist=200.
	// 4 foreground quads covering ONLY center tiles [4..5] x [4..5] (NDC [-0.2, 0.2] x [-0.2, 0.2]) at dist=50..80.
	std::vector<InputPrimitive_t> prims;
	prims.push_back( MakeScreenAlignedQuad( -0.8f, 0.8f, -0.8f, 0.8f, 200.0f, sqAspect, 1, 0, 0, STREAM_ABSORBING, 140 ) );
	for ( int i = 0; i < 4; ++i ) {
		prims.push_back( MakeScreenAlignedQuad( -0.2f, 0.2f, -0.2f, 0.2f, 50.0f + 10.0f * i, sqAspect, 2,
			static_cast<uint32_t>( i + 1 ), 0, STREAM_ABSORBING, 140 ) );
	}

	BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, ws );
	EXPECT_TRUE( ws.stats.clippedPrims == 1, "background quad partially clipped around hot center" );
	EXPECT_TRUE( ws.stats.survivingPrims == 5, "all 4 foreground quads + clipped background quad survive" );
	EXPECT_TRUE( ws.stats.cappedTiles == 4, "exact 2x2 center tiles capped" );

	// Interior full-weight tiles merge into maximal 2D rectangles (4 rects = 8 tris),
	// surrounded by the 12 1-tile C0-feathered border tiles (24 tris) -> 32 tris total,
	// far fewer than unmerged 60 tiles (120 tris), with smooth 0-alpha fade along the hole edge!
	EXPECT_TRUE( ws.outRuns.size() == 2, "2 runs: clipped background state 1, then foreground state 2" );
	EXPECT_TRUE( ws.outRuns[0].stateIndex == 1 && ws.outRuns[0].emittedTriCount == 32,
		"2D maximal interior merge (8 tris) + 12 bilinear-feathered border tiles (24 tris) == 32 tris" );

	// Verify NO clipped background triangle centroid falls inside the evicted center [-0.2, 0.2] x [-0.2, 0.2]
	// AND every vertex lying on the evicted hole boundary [-0.2, 0.2]^2 is feathered to alpha == 0!
	const BatchRun_t &bgRun = ws.outRuns[0];
	int zeroFeatheredHoleVerts = 0;
	int fullOpacityOuterVerts = 0;
	for ( uint32_t k = 0; k < bgRun.indexCount; k += 3 ) {
		const BatchVertex_t &v0 = ws.outVerts[ws.outAbsorbingIndexes[bgRun.firstIndex + k + 0]];
		const BatchVertex_t &v1 = ws.outVerts[ws.outAbsorbingIndexes[bgRun.firstIndex + k + 1]];
		const BatchVertex_t &v2 = ws.outVerts[ws.outAbsorbingIndexes[bgRun.firstIndex + k + 2]];
		const float cx = ( v0.xyz[0] + v1.xyz[0] + v2.xyz[0] ) / ( 3.0f * 200.0f );
		const float cy = ( v0.xyz[1] + v1.xyz[1] + v2.xyz[1] ) / ( 3.0f * 200.0f );
		const bool insideEvictedHole = ( cx > -0.199f && cx < 0.199f && cy > -0.199f && cy < 0.199f );
		EXPECT_TRUE( !insideEvictedHole, "no clipped background triangle enters evicted center hole" );
		const BatchVertex_t *vs[3] = { &v0, &v1, &v2 };
		for ( int vi = 0; vi < 3; ++vi ) {
			const float vx = vs[vi]->xyz[0] / 200.0f;
			const float vy = vs[vi]->xyz[1] / 200.0f;
			const bool onHoleBoundary = ( std::fabs( vx ) <= 0.201f && std::fabs( vy ) <= 0.201f );
			if ( onHoleBoundary ) {
				EXPECT_TRUE( vs[vi]->color[3] == 0u && vs[vi]->color[0] == 220u,
					"absorbing hole boundary feathers alpha to 0 while keeping RGB un-darkened (zero dark halo)" );
				zeroFeatheredHoleVerts++;
			} else if ( std::fabs( vx ) >= 0.799f || std::fabs( vy ) >= 0.799f ) {
				if ( vs[vi]->color[3] == 140u ) {
					fullOpacityOuterVerts++;
				}
			}
		}
	}
	EXPECT_TRUE( zeroFeatheredHoleVerts > 0 && fullOpacityOuterVerts > 0,
		"both feathered hole boundary verts and full-opacity outer verts verified" );

	// Verify watertight edge interpolation: opposite-sign plane clips along a diagonal edge
	// must produce bit-for-bit identical boundary vertices.
	detail::ClipVert_t tri[3];
	std::memset( tri, 0, sizeof( tri ) );
	tri[0].clip[0] = -0.7f; tri[0].clip[1] = -0.5f; tri[0].clip[2] = 0.0f; tri[0].clip[3] = 1.0f;
	tri[0].xyz[0] = -70.0f; tri[0].xyz[1] = -50.0f; tri[0].xyz[2] = -100.0f; tri[0].st[0] = 0.0f; tri[0].st[1] = 0.0f;
	tri[1].clip[0] = 0.9f;  tri[1].clip[1] = 0.3f;  tri[1].clip[2] = 0.1f; tri[1].clip[3] = 1.2f;
	tri[1].xyz[0] = 90.0f;  tri[1].xyz[1] = 30.0f;  tri[1].xyz[2] = -120.0f; tri[1].st[0] = 1.0f; tri[1].st[1] = 0.4f;
	tri[2].clip[0] = -0.1f; tri[2].clip[1] = 0.8f;  tri[2].clip[2] = 0.2f; tri[2].clip[3] = 1.1f;
	tri[2].xyz[0] = -10.0f; tri[2].xyz[1] = 80.0f;  tri[2].xyz[2] = -110.0f; tri[2].st[0] = 0.3f; tri[2].st[1] = 1.0f;

	detail::ClipVert_t leftPoly[MAX_CLIP_POLY_VERTS];
	detail::ClipVert_t rightPoly[MAX_CLIP_POLY_VERTS];
	const float seamX = 0.2f;
	const int leftN = detail::ClipPolygonToNdcBox( tri, 3, -1.0f, seamX, -1.0f, 1.0f, leftPoly );
	const int rightN = detail::ClipPolygonToNdcBox( tri, 3, seamX, 1.0f, -1.0f, 1.0f, rightPoly );
	EXPECT_TRUE( leftN >= 3 && rightN >= 3, "diagonal triangle splits cleanly across shared tile edge" );

	int matchedBoundaryVerts = 0;
	for ( int i = 0; i < leftN; ++i ) {
		const float lndc = leftPoly[i].clip[0] / leftPoly[i].clip[3];
		if ( std::fabs( lndc - seamX ) > 1e-4f ) continue;
		for ( int j = 0; j < rightN; ++j ) {
			if ( std::memcmp( leftPoly[i].xyz, rightPoly[j].xyz, sizeof( float ) * 3 ) == 0
					&& std::memcmp( leftPoly[i].st, rightPoly[j].st, sizeof( float ) * 2 ) == 0 ) {
				matchedBoundaryVerts++;
				break;
			}
		}
	}
	EXPECT_TRUE( matchedBoundaryVerts == 2, "shared tile boundary vertices are bit-for-bit identical (watertight)" );
}

static void TestSmallParticleExemptionAndNearPlaneStraddle() {
	const float aspect = 16.0f / 9.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, aspect );
	TransparencyBatchWorkspace_t ws;

	std::vector<InputPrimitive_t> prims;
	// 6 full-screen smoke layers (dist 60..110) + 12 tiny foreground sparks (each 4x4 px in tile 0, dist 20..31).
	for ( int i = 0; i < 6; ++i ) {
		prims.push_back( MakeScreenAlignedQuad( -1.0f, 1.0f, -1.0f, 1.0f, 60.0f + 10.0f * i, aspect, 1,
			static_cast<uint32_t>( i ), 0, STREAM_ABSORBING, 120 ) );
	}
	for ( int i = 0; i < 12; ++i ) {
		prims.push_back( MakeScreenAlignedQuad( -0.99f, -0.98f, -0.99f, -0.98f, 20.0f + i, aspect, 2,
			static_cast<uint32_t>( 10 + i ), 0, STREAM_EMISSIVE, 255 ) );
	}

	// Add 1 near-plane straddling quad (2 corners behind camera z=+10, 2 corners in front z=-30).
	InputPrimitive_t straddle = MakeScreenAlignedQuad( -0.5f, 0.5f, -0.5f, 0.5f, 30.0f, aspect, 3, 50, 0, STREAM_ABSORBING, 128 );
	straddle.verts[0].xyz[2] = 10.0f;
	straddle.verts[1].xyz[2] = 10.0f;
	prims.push_back( straddle );

	BatchConfig_t cfg = DefaultConfig( true, true, 6, 64 );
	cfg.opacityCutoff = 1.0f;
	BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, ws );

	EXPECT_TRUE( ws.stats.exemptSmallPrims == 12, "all 12 tiny foreground sparks exempt from ring eviction" );
	// All 12 sparks + 6 nearest large absorbing quads survive (no spark lost, no smoke punched out by sparks).
	EXPECT_TRUE( ws.stats.emittedEmissiveTris == 24, "all 12 small emissive sparks preserved (24 tris)" );
	EXPECT_TRUE( ws.stats.emittedAbsorbingTris >= 12, "background smoke layers not falsely evicted by tiny sparks" );
	for ( const BatchVertex_t &v : ws.outVerts ) {
		EXPECT_TRUE( std::isfinite( v.xyz[0] ) && std::isfinite( v.xyz[1] ) && std::isfinite( v.xyz[2] )
			&& std::isfinite( v.st[0] ) && std::isfinite( v.st[1] ), "all vertices finite after near-plane straddle" );
	}
}

static void TestParallelDeterminismAndTSanSafety() {
	const float aspect = 16.0f / 9.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, aspect );

	// Build 1,024 mixed overlapping absorbing/emissive quads across 16 materials.
	std::vector<InputPrimitive_t> prims;
	prims.reserve( 1024 );
	uint32_t rng = 0x5EED1234u;
	auto nextF = [&rng]() -> float {
		rng = rng * 1664525u + 1013904223u;
		return static_cast<float>( rng & 0xFFFFu ) / 65535.0f;
	};

	for ( int i = 0; i < 1024; ++i ) {
		const float cx = nextF() * 1.8f - 0.9f;
		const float cy = nextF() * 1.8f - 0.9f;
		const float half = 0.08f + nextF() * 0.35f;
		const float dist = 15.0f + nextF() * 600.0f;
		const bool isEmissive = ( i % 3 ) == 0;
		const uint32_t stateIdx = isEmissive ? static_cast<uint32_t>( 100 + ( i % 6 ) ) : static_cast<uint32_t>( i % 8 );
		prims.push_back( MakeScreenAlignedQuad(
			cx - half, cx + half, cy - half, cy + half, dist, aspect,
			stateIdx, static_cast<uint32_t>( i / 4 ), static_cast<uint32_t>( i % 4 ),
			isEmissive ? STREAM_EMISSIVE : STREAM_ABSORBING,
			static_cast<uint8_t>( 60 + ( i % 160 ) ) ) );
	}

	BatchConfig_t cfg = DefaultConfig( true, true, 8, 64 );
	cfg.parallelThreshold = 32;

	TransparencyBatchWorkspace_t serialWs;
	BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, serialWs, SerialParallelFor_t() );

	// Real 4-thread parallel dispatcher exercising TSan across Phase 1 & Phase 4C.
	auto threadedFor = []( int count, auto &&fn ) {
		const int numThreads = 4;
		std::vector<std::thread> threads;
		threads.reserve( numThreads );
		const int chunk = ( count + numThreads - 1 ) / numThreads;
		for ( int t = 0; t < numThreads; ++t ) {
			const int begin = t * chunk;
			const int end = ( begin + chunk < count ) ? ( begin + chunk ) : count;
			if ( begin >= end ) break;
			threads.emplace_back( [begin, end, &fn]() {
				fn( begin, end );
			} );
		}
		for ( auto &th : threads ) {
			th.join();
		}
	};

	TransparencyBatchWorkspace_t parallelWs;
	for ( int iter = 0; iter < 4; ++iter ) {
		BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, parallelWs, threadedFor );
		EXPECT_TRUE( parallelWs.outVerts.size() == serialWs.outVerts.size(), "parallel vertex count == serial" );
		EXPECT_TRUE( parallelWs.outAbsorbingIndexes == serialWs.outAbsorbingIndexes, "parallel absorbing indexes == serial" );
		EXPECT_TRUE( parallelWs.outEmissiveIndexes == serialWs.outEmissiveIndexes, "parallel emissive indexes == serial" );
		EXPECT_TRUE( parallelWs.outRuns.size() == serialWs.outRuns.size(), "parallel run count == serial" );
		if ( parallelWs.outVerts.size() == serialWs.outVerts.size() && !serialWs.outVerts.empty() ) {
			EXPECT_TRUE( std::memcmp( parallelWs.outVerts.data(), serialWs.outVerts.data(),
				serialWs.outVerts.size() * sizeof( BatchVertex_t ) ) == 0,
				"parallel vertices bit-identical to serial" );
		}
		EXPECT_TRUE( parallelWs.stats.droppedPrims == serialWs.stats.droppedPrims
			&& parallelWs.stats.clippedPrims == serialWs.stats.clippedPrims
			&& parallelWs.stats.cappedTiles == serialWs.stats.cappedTiles,
			"parallel stats match serial exactly" );
	}
	EXPECT_TRUE( serialWs.stats.emissiveRuns > 0 && serialWs.stats.emissiveRuns < 200,
		"emissive runs coalesced cleanly while preserving foreground-smoke occlusion order" );
	EXPECT_TRUE( serialWs.stats.droppedPrims > 0 || serialWs.stats.clippedPrims > 0, "overdraw cap active on 1024 overlapping quads" );
	EXPECT_TRUE( serialWs.stats.emittedScreenPixels < serialWs.stats.uncappedScreenPixels, "overdraw cap measurably cuts screen pixel fill" );
}

static void TestWorkspaceReuseAcrossVaryingConfigs() {
	const float aspect = 16.0f / 9.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, aspect );
	TransparencyBatchWorkspace_t ws;

	std::vector<InputPrimitive_t> prims;
	for ( int i = 0; i < 40; ++i ) {
		prims.push_back( MakeScreenAlignedQuad( -0.7f, 0.7f, -0.7f, 0.7f, 20.0f + 5.0f * i, aspect,
			static_cast<uint32_t>( i % 3 ), static_cast<uint32_t>( i ), 0,
			( i % 4 == 0 ) ? STREAM_EMISSIVE : STREAM_ABSORBING, 150 ) );
	}

	const int tileSizes[4] = { 16, 32, 64, 128 };
	const int caps[5] = { 1, 4, 8, 16, 64 };
	for ( int t = 0; t < 4; ++t ) {
		for ( int c = 0; c < 5; ++c ) {
			BatchConfig_t cfg = DefaultConfig( true, true, caps[c], tileSizes[t] );
			cfg.viewportWidth = 800 + t * 240;
			cfg.viewportHeight = 600 + t * 180;
			BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, ws );
			EXPECT_TRUE( !ws.outVerts.empty() && !ws.outRuns.empty(), "workspace reuse across configs produces valid output" );
			for ( uint32_t idx : ws.outAbsorbingIndexes ) {
				EXPECT_TRUE( idx < ws.outVerts.size(), "absorbing index valid after workspace reuse" );
			}
			for ( uint32_t idx : ws.outEmissiveIndexes ) {
				EXPECT_TRUE( idx < ws.outVerts.size(), "emissive index valid after workspace reuse" );
			}
		}
	}
}

static void TestNonOverlappingAbsorbingRunCoalescing() {
	const float aspect = 16.0f / 9.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, aspect );
	TransparencyBatchWorkspace_t ws;

	// Case 1: Two non-overlapping smoke plumes (Material 1 on left [-0.9, -0.3], Material 2 on right [0.3, 0.9])
	// with strictly interleaved depths (100, 110, 120, ..., 290). Zero pixel overlap -> must coalesce into 2 runs!
	std::vector<InputPrimitive_t> disjoint;
	for ( int i = 0; i < 20; ++i ) {
		const bool leftSide = ( i % 2 ) == 0;
		const float x0 = leftSide ? -0.9f : 0.3f;
		const float x1 = leftSide ? -0.3f : 0.9f;
		const uint32_t stateIdx = leftSide ? 1u : 2u;
		disjoint.push_back( MakeScreenAlignedQuad( x0, x1, -0.4f, 0.4f, 100.0f + 10.0f * i, aspect,
			stateIdx, static_cast<uint32_t>( i ), 0, STREAM_ABSORBING, 160 ) );
	}
	BuildTransparencyBatches( disjoint.data(), static_cast<int>( disjoint.size() ), mv, mvp, DefaultConfig( true, false ), ws );
	EXPECT_TRUE( ws.stats.absorbingRuns == 2, "disjoint interleaved absorbing plumes coalesce from 20 -> 2 runs" );
	EXPECT_TRUE( ws.outAbsorbingIndexes.size() == 120, "all 20 quads preserved" );

	// Case 2: Overlapping different materials in the center MUST NOT reorder across each other!
	std::vector<InputPrimitive_t> overlap;
	overlap.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 300.0f, aspect, 1, 0, 0, STREAM_ABSORBING ) );
	overlap.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 200.0f, aspect, 2, 1, 0, STREAM_ABSORBING ) );
	overlap.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 100.0f, aspect, 1, 2, 0, STREAM_ABSORBING ) );
	BuildTransparencyBatches( overlap.data(), static_cast<int>( overlap.size() ), mv, mvp, DefaultConfig( true, false ), ws );
	EXPECT_TRUE( ws.stats.absorbingRuns == 3, "overlapping different absorbing materials keep exact interleaved order (3 runs)" );
}

static void TestFinalFlushOrderingAndFadeModes() {
	const float sqAspect = 1.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, sqAspect );
	TransparencyBatchWorkspace_t ws;

	// 1) An emissive fireball (220) stays behind the smoke just in front of it (200).
	{
		std::vector<InputPrimitive_t> prims;
		prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 220.0f, sqAspect, 10, 0, 0, STREAM_EMISSIVE, 255 ) );
		prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 200.0f, sqAspect, 1, 1, 0, STREAM_ABSORBING, 220 ) );
		BatchConfig_t cfg = DefaultConfig( true, false, 8, 64 );
		cfg.viewportWidth = 640;
		cfg.viewportHeight = 640;
		BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, ws );
		EXPECT_TRUE( ws.outRuns.size() == 2, "overlapping fire and smoke stay apart" );
		EXPECT_TRUE( ws.outRuns[0].stream == STREAM_EMISSIVE && ws.outRuns[1].stream == STREAM_ABSORBING,
			"deeper emissive fireball draws BEFORE nearer foreground absorbing smoke" );
	}

	// 2) FADE_RGB (emissive ONE|ONE) feathers RGB to 0 while keeping alpha intact;
	//    FADE_NONE (SVC_IGNORE / SVC_INVERSE_MODULATE) never slices or vertex-feathers.
	{
		BatchConfig_t cfg = DefaultConfig( true, true, 4, 64 );
		cfg.viewportWidth = 640;
		cfg.viewportHeight = 640;
		cfg.opacityCutoff = 1.0f;

		std::vector<InputPrimitive_t> emPrims;
		InputPrimitive_t bgEm = MakeScreenAlignedQuad( -0.8f, 0.8f, -0.8f, 0.8f, 200.0f, sqAspect, 1, 0, 0, STREAM_EMISSIVE, 200 );
		bgEm.fadeMode = FADE_RGB;
		emPrims.push_back( bgEm );
		for ( int i = 0; i < 4; ++i ) {
			emPrims.push_back( MakeScreenAlignedQuad( -0.2f, 0.2f, -0.2f, 0.2f, 50.0f + 10.0f * i, sqAspect, 2,
				static_cast<uint32_t>( i + 1 ), 0, STREAM_EMISSIVE, 200 ) );
		}
		BuildTransparencyBatches( emPrims.data(), static_cast<int>( emPrims.size() ), mv, mvp, cfg, ws );
		EXPECT_TRUE( ws.stats.clippedPrims == 1, "FADE_RGB emissive background quad clips cleanly" );
		int rgbZeroVerts = 0;
		const BatchRun_t &bgRun = ws.outRuns[0];
		for ( uint32_t k = 0; k < bgRun.indexCount; ++k ) {
			const BatchVertex_t &v = ws.outVerts[ws.outEmissiveIndexes[bgRun.firstIndex + k]];
			const float vx = v.xyz[0] / 200.0f;
			const float vy = v.xyz[1] / 200.0f;
			if ( std::fabs( vx ) <= 0.201f && std::fabs( vy ) <= 0.201f ) {
				EXPECT_TRUE( v.color[0] == 0u && v.color[1] == 0u && v.color[2] == 0u && v.color[3] == 200u,
					"FADE_RGB feathers RGB to 0 while keeping alpha unchanged" );
				rgbZeroVerts++;
			}
		}
		EXPECT_TRUE( rgbZeroVerts > 0, "FADE_RGB boundary verts verified" );

		// FADE_NONE (SVC_INVERSE_MODULATE / SVC_IGNORE): must NOT clip/feather.
		emPrims[0].fadeMode = FADE_NONE;
		BuildTransparencyBatches( emPrims.data(), static_cast<int>( emPrims.size() ), mv, mvp, cfg, ws );
		EXPECT_TRUE( ws.stats.clippedPrims == 0, "FADE_NONE stage never vertex-color feathers" );
		EXPECT_TRUE( ws.stats.survivingPrims == 5, "majority-visible FADE_NONE quad stays whole" );
	}
}

static void TestNearStraddleDepthBoundsAndSmallSubview() {
	const float sqAspect = 1.0f;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, sqAspect );
	TransparencyBatchWorkspace_t ws;

	// 1) Near-plane straddling quad MUST get positive clipped viewDepth (sorting behind z=-10).
	{
		std::vector<InputPrimitive_t> prims;
		InputPrimitive_t straddle = MakeScreenAlignedQuad( -0.9f, 0.9f, -0.9f, 0.9f, 40.0f, sqAspect, 1, 0, 0, STREAM_ABSORBING, 220 );
		straddle.verts[0].xyz[2] = 200.0f;
		straddle.verts[1].xyz[2] = 200.0f;
		prims.push_back( straddle );
		prims.push_back( MakeScreenAlignedQuad( -0.9f, 0.9f, -0.9f, 0.9f, 10.0f, sqAspect, 2, 1, 0, STREAM_ABSORBING, 220 ) );

		BatchConfig_t cfg = DefaultConfig( true, false, 8, 64 );
		cfg.viewportWidth = 640;
		cfg.viewportHeight = 640;
		BuildTransparencyBatches( prims.data(), 2, mv, mvp, cfg, ws );
		EXPECT_TRUE( ws.prepared[0].viewDepth > 0.0f, "near-plane straddling quad has positive clipped viewDepth" );
		EXPECT_TRUE( ws.outRuns.size() == 2 && ws.outRuns[0].stateIndex == 1 && ws.outRuns[1].stateIndex == 2,
			"near-plane straddling quad sorts behind strictly closer z=-10 quad" );
	}

	// 2) Clipped run bounds MUST tightly wrap surviving clipped vertices, not unclipped input bounds.
	{
		BatchConfig_t cfg = DefaultConfig( true, true, 4, 64 );
		cfg.viewportWidth = 640;
		cfg.viewportHeight = 640;
		cfg.opacityCutoff = 1.0f;

		std::vector<InputPrimitive_t> prims;
		prims.push_back( MakeScreenAlignedQuad( -1.0f, 1.0f, -1.0f, 1.0f, 200.0f, sqAspect, 1, 0, 0, STREAM_ABSORBING, 140 ) );
		for ( int i = 0; i < 4; ++i ) {
			prims.push_back( MakeScreenAlignedQuad( -1.0f, 0.0f, -1.0f, 1.0f, 50.0f + 10.0f * i, sqAspect, 2,
				static_cast<uint32_t>( i + 1 ), 0, STREAM_ABSORBING, 140 ) );
		}
		BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, ws );
		EXPECT_TRUE( ws.stats.clippedPrims == 1 && !ws.outRuns.empty(), "left-occluded background quad clipped" );
		EXPECT_TRUE( ws.outRuns[0].boundsMin[0] >= -1.0f,
			"clipped run boundsMin.x reflects surviving right half (>= 0), not unclipped -200" );
	}

	// 3) Tiny subview (32x32) with tileSize=64 must compute tileAreaPx = 1024 (not 4096)
	//    so quads covering 18.5% of the subview are capped, not falsely exempt.
	{
		BatchConfig_t subCfg = DefaultConfig( true, true, 1, 64 );
		subCfg.viewportWidth = 32;
		subCfg.viewportHeight = 32;
		subCfg.opacityCutoff = 1.0f;
		std::vector<InputPrimitive_t> prims;
		prims.push_back( MakeScreenAlignedQuad( -0.43f, 0.43f, -0.43f, 0.43f, 100.0f, sqAspect, 1, 0, 0, STREAM_ABSORBING, 200 ) );
		prims.push_back( MakeScreenAlignedQuad( -0.43f, 0.43f, -0.43f, 0.43f, 50.0f, sqAspect, 1, 1, 0, STREAM_ABSORBING, 200 ) );
		BuildTransparencyBatches( prims.data(), 2, mv, mvp, subCfg, ws );
		EXPECT_TRUE( ws.stats.exemptSmallPrims == 0 && ws.stats.droppedPrims == 1,
			"tiny 32x32 subview caps large 18.5%-area quads cleanly using actual tile pixel area" );
	}

	// 4) Non-multiple & ultrawide viewports (1366x768, 3440x1440, 1x1) stay bounds-safe.
	const int viewDims[3][2] = { { 1366, 768 }, { 3440, 1440 }, { 1, 1 } };
	std::vector<InputPrimitive_t> edgePrims;
	for ( int i = 0; i < 16; ++i ) {
		edgePrims.push_back( MakeScreenAlignedQuad( -0.9f, 0.9f, -0.9f, 0.9f, 20.0f + 10.0f * i, sqAspect,
			static_cast<uint32_t>( i % 2 ), static_cast<uint32_t>( i ), 0, STREAM_ABSORBING, 160 ) );
	}
	for ( int d = 0; d < 3; ++d ) {
		BatchConfig_t ecfg = DefaultConfig( true, true, 4, 16 );
		ecfg.viewportWidth = viewDims[d][0];
		ecfg.viewportHeight = viewDims[d][1];
		BuildTransparencyBatches( edgePrims.data(), static_cast<int>( edgePrims.size() ), mv, mvp, ecfg, ws );
		EXPECT_TRUE( ws.stats.tilesX >= 1 && ws.stats.tilesX <= MAX_TILES_X
			&& ws.stats.tilesY >= 1 && ws.stats.tilesY <= MAX_TILES_Y,
			"extreme/non-multiple viewport tile grid clamped within bounds" );
	}
}

static bool SameOutput( const TransparencyBatchWorkspace_t &a, const TransparencyBatchWorkspace_t &b ) {
	if ( a.outVerts.size() != b.outVerts.size() || a.outRuns.size() != b.outRuns.size()
			|| a.outAbsorbingIndexes != b.outAbsorbingIndexes || a.outEmissiveIndexes != b.outEmissiveIndexes ) {
		return false;
	}
	if ( !a.outVerts.empty()
			&& std::memcmp( a.outVerts.data(), b.outVerts.data(), a.outVerts.size() * sizeof( BatchVertex_t ) ) != 0 ) {
		return false;
	}
	for ( size_t r = 0; r < a.outRuns.size(); ++r ) {
		const BatchRun_t &ra = a.outRuns[r];
		const BatchRun_t &rb = b.outRuns[r];
		if ( ra.stateKey != rb.stateKey || ra.stateIndex != rb.stateIndex || ra.stream != rb.stream
				|| ra.firstIndex != rb.firstIndex || ra.indexCount != rb.indexCount
				|| ra.sourcePrimCount != rb.sourcePrimCount || ra.emittedTriCount != rb.emittedTriCount
				|| std::memcmp( ra.boundsMin, rb.boundsMin, sizeof( ra.boundsMin ) ) != 0
				|| std::memcmp( ra.boundsMax, rb.boundsMax, sizeof( ra.boundsMax ) ) != 0 ) {
			return false;
		}
	}
	return true;
}

static void RandomScene( transparencySets::Random_t &rnd, int kind, std::vector<InputPrimitive_t> &prims, BatchConfig_t &cfg ) {
	static const int widths[6] = { 1280, 2560, 3840, 640, 2048, 333 };
	static const int heights[6] = { 720, 1440, 2160, 480, 1536, 777 };
	static const int tiles[6] = { 16, 32, 64, 128, 192, 256 };
	const int size = rnd.Below( 6 );
	cfg = DefaultConfig( true, true, ( rnd.Below( 2 ) != 0 ) ? 8 : 1 + rnd.Below( 20 ), tiles[rnd.Below( 6 )] );
	cfg.enableBatching = rnd.Below( 6 ) != 0;
	cfg.viewportWidth = widths[size];
	cfg.viewportHeight = heights[size];
	if ( rnd.Below( 2 ) != 0 ) {
		cfg.minTileCoverage = rnd.Range( 0.0f, 1.0f );
		cfg.opacityCutoff = rnd.Range( 0.5f, 1.0f );
	}
	const uint32_t seed = rnd.Next();
	if ( kind == 0 ) {
		prims = transparencySets::MakeEmitters( { seed, 1 + rnd.Below( 12 ), 1 + rnd.Below( 300 ), 150.0f, 900.0f, 20.0f, 120.0f, 60.0f } );
	} else if ( kind == 1 ) {
		prims = transparencySets::MakeEmitters( { seed, 1 + rnd.Below( 12 ), 1 + rnd.Below( 300 ), 20.0f, 1200.0f, 2.0f, 60.0f, 80.0f } );
	} else if ( kind == 2 ) {
		prims = transparencySets::MakeOpaqueWall( seed, 40 + rnd.Below( 200 ) );
		cfg.maxLayersPerTile = 18 + rnd.Below( 47 );
		cfg.opacityCutoff = rnd.Range( 0.97f, 0.9985f );
	} else {
		prims = transparencySets::MakeHostile( seed, 1 + rnd.Below( 220 ) );
	}
}

// Every vector path must produce the scalar path's exact bytes, and counting
// tiles for display must not change what is drawn.
static void TestSimdLevelsMatchScalar() {
	float mv[16], mvp[16];
	transparencySets::BuildCamera( mv, mvp );
	TransparencyBatchWorkspace_t reference;
	TransparencyBatchWorkspace_t ws;
	transparencySets::Random_t rnd( 0xBEEFu );
	int clipped = 0;
	int dropped = 0;
	int exempt = 0;
	int straddling = 0;
	int cutoffTiles = 0;
	for ( int scene = 0; scene < 240; ++scene ) {
		std::vector<InputPrimitive_t> prims;
		BatchConfig_t cfg;
		RandomScene( rnd, scene % 4, prims, cfg );
		cfg.simdLevel = SIMD_LEVEL_SCALAR;
		cfg.exactTileStats = true;
		cfg.capFade = ( scene % 5 == 4 ) ? ( scene % CAP_FADE_STEPS ) : 0;
		BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, reference );
		clipped += reference.stats.clippedPrims;
		dropped += reference.stats.droppedPrims;
		exempt += reference.stats.exemptSmallPrims;
		cutoffTiles += ( scene % 4 == 2 ) ? reference.stats.cappedTiles : 0;
		for ( size_t i = 0; i < prims.size(); ++i ) {
			straddling += ( reference.prepared[i].flags & detail::PRIM_FLAG_NEAR_STRADDLE ) != 0u ? 1 : 0;
		}
		for ( int level = SIMD_LEVEL_SCALAR; level <= SIMD_LEVEL_AVX2; ++level ) {
			for ( int exact = 0; exact < 2; ++exact ) {
				cfg.simdLevel = static_cast<SimdLevel_t>( level );
				cfg.exactTileStats = exact != 0;
				BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, ws );
				EXPECT_TRUE( SameOutput( reference, ws ), "vector and scalar paths emit identical streams" );
				EXPECT_TRUE( ws.stats.survivingPrims == reference.stats.survivingPrims
					&& ws.stats.clippedPrims == reference.stats.clippedPrims
					&& ws.stats.exemptSmallPrims == reference.stats.exemptSmallPrims,
					"vector and scalar paths count the same survivors" );
				if ( exact != 0 ) {
					EXPECT_TRUE( ws.tileRawHeat == reference.tileRawHeat && ws.tileCappedHeat == reference.tileCappedHeat
						&& ws.stats.cappedTiles == reference.stats.cappedTiles
						&& ws.stats.droppedTileLayerSlots == reference.stats.droppedTileLayerSlots
						&& ws.stats.peakTileLayers == reference.stats.peakTileLayers,
						"vector and scalar paths count the same tile layers" );
				}
			}
		}
	}
	EXPECT_TRUE( clipped > 200 && dropped > 2000 && exempt > 500 && straddling > 200 && cutoffTiles > 500,
		"the random scenes reach clipping, dropping, exemption, near clipping and the opacity cutoff" );
}

// Checks the bit-mask capping against a direct "sort, then keep the K nearest
// per tile" model on sprites that fill whole tiles.
static void TestCappingMatchesDirectModel() {
	const int tiles = 20;
	float mv[16], mvp[16];
	BuildSimpleCameraMatrices( mv, mvp, 1.0f );
	TransparencyBatchWorkspace_t ws;
	transparencySets::Random_t rnd( 77u );
	for ( int scene = 0; scene < 60; ++scene ) {
		const int cap = 1 + rnd.Below( 9 );
		const int count = 20 + rnd.Below( 120 );
		BatchConfig_t cfg = DefaultConfig( false, true, cap, 32 );
		cfg.viewportWidth = tiles * 32;
		cfg.viewportHeight = tiles * 32;
		cfg.opacityCutoff = 1.0f;
		cfg.exactTileStats = ( scene & 1 ) != 0;

		struct box_t { int x0, x1, y0, y1; float dist; int stream; };
		std::vector<box_t> boxes;
		std::vector<InputPrimitive_t> prims;
		for ( int i = 0; i < count; ++i ) {
			box_t b;
			b.x0 = rnd.Below( tiles );
			b.x1 = b.x0 + rnd.Below( std::min( tiles - b.x0, 9 ) );
			b.y0 = rnd.Below( tiles );
			b.y1 = b.y0 + rnd.Below( std::min( tiles - b.y0, 9 ) );
			b.dist = 50.0f + static_cast<float>( ( i * 37 ) % 149 );	// all different: 149 is prime
			b.stream = rnd.Below( 2 );
			boxes.push_back( b );
			const float inset = 0.0005f;	// every tile still counts as fully covered
			const float scale = 2.0f / static_cast<float>( tiles );
			prims.push_back( MakeScreenAlignedQuad(
				-1.0f + ( static_cast<float>( b.x0 ) + inset ) * scale, -1.0f + ( static_cast<float>( b.x1 + 1 ) - inset ) * scale,
				-1.0f + ( static_cast<float>( b.y0 ) + inset ) * scale, -1.0f + ( static_cast<float>( b.y1 + 1 ) - inset ) * scale,
				b.dist, 1.0f, static_cast<uint32_t>( i ), static_cast<uint32_t>( i ), 0u,
				b.stream ? STREAM_EMISSIVE : STREAM_ABSORBING ) );
		}
		BuildTransparencyBatches( prims.data(), count, mv, mvp, cfg, ws );
		std::vector<uint32_t> drawnIndexes( static_cast<size_t>( count ), 0u );
		for ( const BatchRun_t &run : ws.outRuns ) {
			drawnIndexes[run.stateIndex] += run.indexCount;
		}

		for ( int i = 0; i < count; ++i ) {
			int touched = 0;
			int keptTiles = 0;
			for ( int ty = boxes[i].y0; ty <= boxes[i].y1; ++ty ) {
				for ( int tx = boxes[i].x0; tx <= boxes[i].x1; ++tx ) {
					int nearer = 0;
					for ( const box_t &o : boxes ) {
						nearer += ( o.stream == boxes[i].stream && o.dist < boxes[i].dist
							&& tx >= o.x0 && tx <= o.x1 && ty >= o.y0 && ty <= o.y1 ) ? 1 : 0;
					}
					++touched;
					keptTiles += ( nearer < cap ) ? 1 : 0;
				}
			}
			const float share = static_cast<float>( keptTiles ) / static_cast<float>( touched );
			const bool drawn = share >= ( ( touched <= 16 ) ? 0.50f : 0.45f );
			const bool whole = drawn && ( keptTiles == touched || touched <= 16 );
			EXPECT_TRUE( ( drawnIndexes[static_cast<size_t>( i )] > 0u ) == drawn, "the K nearest layers of each tile survive" );
			EXPECT_TRUE( !whole || drawnIndexes[static_cast<size_t>( i )] == 6u, "a surviving sprite is drawn whole" );
		}
	}
}

// Plans one set with a capFade, or uncapped for -1.
static void PlanSet( const std::vector<InputPrimitive_t> &prims, const float mv[16], const float mvp[16],
		BatchConfig_t cfg, int capFade, TransparencyBatchWorkspace_t &ws, bool batching = true ) {
	cfg.enableBatching = batching;
	cfg.enableOverdrawCap = capFade >= 0;
	cfg.capFade = std::max( capFade, 0 );
	BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, ws );
}

static CapEstimate_t EstimateSet( const std::vector<InputPrimitive_t> &prims, const float mv[16], const float mvp[16],
		BatchConfig_t cfg, TransparencyBatchWorkspace_t &ws ) {
	PlanSet( prims, mv, mvp, cfg, 0, ws );
	// project again: planning marks primitives that touch no tile as culled
	const PrimitiveSet_t set = { ws.inputPositions.data(), ws.inputAttributes.data(), static_cast<int>( prims.size() ) };
	CapEstimate_t estimate;
	estimate.Clear();
	if ( BeginTransparencyView( mv, mvp, cfg, set.count, ws ) ) {
		ProjectTransparencyPrims( set, 0, set.count, ws );
		EstimateTransparencyCap( 0, set.count, ws, estimate );
	}
	return estimate;
}

// The estimate's layer count is an upper bound: where it stays within the cap,
// capping must leave the image unchanged.
static void TestEstimateIsSafe() {
	float mv[16], mvp[16];
	transparencySets::BuildCamera( mv, mvp );
	TransparencyBatchWorkspace_t capped;
	TransparencyBatchWorkspace_t uncapped;
	transparencySets::Random_t rnd( 0x51DEu );
	int harmless = 0;
	int busy = 0;
	double estimated = 0.0;
	double saved = 0.0;
	for ( int scene = 0; scene < 300; ++scene ) {
		std::vector<InputPrimitive_t> prims;
		BatchConfig_t cfg;
		RandomScene( rnd, scene % 4, prims, cfg );
		if ( scene % 3 == 0 ) {
			prims.resize( std::min<size_t>( prims.size(), 12u ) );
		}
		cfg.enableBatching = true;
		const CapEstimate_t estimate = EstimateSet( prims, mv, mvp, cfg, capped );
		PlanSet( prims, mv, mvp, cfg, -1, uncapped );
		PlanSet( prims, mv, mvp, cfg, 0, capped );
		if ( estimate.peakLayers <= cfg.maxLayersPerTile && !detail::OpacityCutoffCanFire( cfg ) ) {
			++harmless;
			EXPECT_TRUE( SameOutput( capped, uncapped ), "a view within the cap is unchanged by capping" );
			EXPECT_TRUE( estimate.savedAreaPx == 0.0, "a view within the cap promises no saving" );
		} else {
			++busy;
		}
		if ( scene % 4 == 0 && cfg.maxLayersPerTile == 8 ) {
			estimated += estimate.savedAreaPx;
			saved += capped.stats.uncappedScreenPixels - capped.stats.emittedScreenPixels;
		}
	}
	EXPECT_TRUE( harmless > 30 && busy > 100, "the scenes include lossless and capped views" );
	EXPECT_TRUE( estimated > 0.5 * saved && estimated < 2.0 * saved, "the fill estimate is within a factor of two over many scenes" );
}

// The governor must not flicker, and changes a view that is on screen in steps.
static void TestCapGovernorHysteresis() {
	TransparencyCapGovernor_t gov;
	gov.Clear();

	// Below the upper threshold nothing starts, however long it lasts.
	for ( int f = 0; f < 200; ++f ) {
		EXPECT_TRUE( StepTransparencyCapGovernor( gov, 140.0, 100.0 ) == -1, "capping needs a clear gain to start" );
	}
	// Above it capping fades in and never turns back.
	for ( int f = CAP_FADE_STEPS - 1; f >= 0; --f ) {
		EXPECT_TRUE( StepTransparencyCapGovernor( gov, 160.0, 100.0 ) == f, "the cap fades in one step a frame" );
	}
	// A saving that swings across both thresholds keeps capping steady.
	for ( int f = 0; f < 1000; ++f ) {
		const double savedNs = ( f % CAP_RELEASE_FRAMES ) == 0 ? 90.0 : 10.0;
		EXPECT_TRUE( StepTransparencyCapGovernor( gov, savedNs, 100.0 ) == 0, "short drops do not release the cap" );
	}
	StepTransparencyCapGovernor( gov, 90.0, 100.0 );
	// A lasting drop lets go after the hold, in steps.
	for ( int f = 0; f < CAP_RELEASE_FRAMES - 1; ++f ) {
		EXPECT_TRUE( StepTransparencyCapGovernor( gov, 10.0, 100.0 ) == 0, "the cap holds before it lets go" );
	}
	for ( int f = 1; f < CAP_FADE_STEPS; ++f ) {
		EXPECT_TRUE( StepTransparencyCapGovernor( gov, 10.0, 100.0 ) == f, "the cap fades out one step a frame" );
	}
	EXPECT_TRUE( StepTransparencyCapGovernor( gov, 10.0, 100.0 ) == -1 && !gov.capping, "then the view is uncapped" );
	EXPECT_TRUE( StepTransparencyCapGovernor( gov, 160.0, 100.0 ) == CAP_FADE_STEPS - 1, "coming back takes a new fade" );
	// A gain that returns during the fade out turns it around in place.
	for ( int f = 0; f < CAP_RELEASE_FRAMES + 8; ++f ) {
		StepTransparencyCapGovernor( gov, 10.0, 100.0 );
	}
	const int reached = gov.capFade;
	EXPECT_TRUE( reached > 0 && StepTransparencyCapGovernor( gov, 160.0, 100.0 ) == reached - 1,
		"a fade turns around without a jump" );

	// There is no earlier frame to jump from in the first one.
	gov.Clear();
	EXPECT_TRUE( StepTransparencyCapGovernor( gov, 160.0, 100.0 ) == 0, "a new view starts with the cap" );

	// Whatever the savings do, the picture moves one step at a time.
	gov.Clear();
	StepTransparencyCapGovernor( gov, 0.0, 100.0 );
	transparencySets::Random_t rnd( 0x7A11u );
	int last = CAP_FADE_STEPS;
	int engaged = 0;
	int classic = 0;
	for ( int f = 0; f < 20000; ++f ) {
		const int phase = ( f / 300 ) % 4;
		const double savedNs = ( phase == 2 || rnd.Below( 5 ) == 0 ) ? 0.0 : ( phase == 0 ) ? 200.0 : ( phase == 1 ? 90.0 : 5.0 );
		const int step = StepTransparencyCapGovernor( gov, savedNs, 100.0 );
		const int now = gov.capping ? gov.capFade : CAP_FADE_STEPS;
		EXPECT_TRUE( step == ( gov.capping ? gov.capFade : -1 ), "the plan follows the state" );
		EXPECT_TRUE( now - last <= 1 && last - now <= 1, "the picture never moves by more than one step" );
		engaged += ( now == 0 ) ? 1 : 0;
		classic += ( now == CAP_FADE_STEPS ) ? 1 : 0;
		last = now;
	}
	EXPECT_TRUE( engaged > 1000 && classic > 1000, "the view was capped and uncapped for long times" );
}

// A small software rasterizer: soft sprites as a constant share of their opacity.
static constexpr int IMAGE_W = 160;
static constexpr int IMAGE_H = 90;

static void DrawTriangle( std::vector<float> &image, const float mvp[16], const BatchVertex_t *const corner[3], bool absorbing ) {
	float x[3], y[3], value[3];
	for ( int c = 0; c < 3; ++c ) {
		const BatchVertex_t &v = *corner[c];
		const float w = mvp[3] * v.xyz[0] + mvp[7] * v.xyz[1] + mvp[11] * v.xyz[2] + mvp[15];
		x[c] = ( ( mvp[0] * v.xyz[0] + mvp[4] * v.xyz[1] + mvp[8] * v.xyz[2] + mvp[12] ) / w * 0.5f + 0.5f ) * IMAGE_W;
		y[c] = ( ( mvp[1] * v.xyz[0] + mvp[5] * v.xyz[1] + mvp[9] * v.xyz[2] + mvp[13] ) / w * 0.5f + 0.5f ) * IMAGE_H;
		value[c] = static_cast<float>( absorbing ? v.color[3] : v.color[0] ) * 0.25f / 255.0f;
	}
	const float area = ( x[1] - x[0] ) * ( y[2] - y[0] ) - ( x[2] - x[0] ) * ( y[1] - y[0] );
	if ( std::fabs( area ) < 1e-6f ) {
		return;
	}
	const int x0 = std::max( 0, static_cast<int>( std::min( { x[0], x[1], x[2] } ) ) );
	const int x1 = std::min( IMAGE_W - 1, static_cast<int>( std::max( { x[0], x[1], x[2] } ) ) );
	const int y0 = std::max( 0, static_cast<int>( std::min( { y[0], y[1], y[2] } ) ) );
	const int y1 = std::min( IMAGE_H - 1, static_cast<int>( std::max( { y[0], y[1], y[2] } ) ) );
	for ( int py = y0; py <= y1; ++py ) {
		for ( int px = x0; px <= x1; ++px ) {
			const float cx = static_cast<float>( px ) + 0.5f;
			const float cy = static_cast<float>( py ) + 0.5f;
			const float b1 = ( ( cx - x[0] ) * ( y[2] - y[0] ) - ( x[2] - x[0] ) * ( cy - y[0] ) ) / area;
			const float b2 = ( ( x[1] - x[0] ) * ( cy - y[0] ) - ( cx - x[0] ) * ( y[1] - y[0] ) ) / area;
			if ( b1 < 0.0f || b2 < 0.0f || b1 + b2 > 1.0f ) {
				continue;
			}
			const float a = value[0] + b1 * ( value[1] - value[0] ) + b2 * ( value[2] - value[0] );
			float &pixel = image[static_cast<size_t>( py * IMAGE_W + px )];
			pixel = absorbing ? pixel * ( 1.0f - a ) + 20.0f * a : pixel + 40.0f * a;
		}
	}
}

static std::vector<float> FinishImage( std::vector<float> image ) {
	for ( float &pixel : image ) {
		pixel = std::min( pixel, 255.0f );
	}
	return image;
}

static std::vector<float> DrawPlan( const TransparencyBatchWorkspace_t &ws, const float mvp[16] ) {
	std::vector<float> image( static_cast<size_t>( IMAGE_W * IMAGE_H ), 60.0f );
	for ( const BatchRun_t &run : ws.outRuns ) {
		const bool absorbing = run.stream == STREAM_ABSORBING;
		const std::vector<uint32_t> &indexes = absorbing ? ws.outAbsorbingIndexes : ws.outEmissiveIndexes;
		for ( uint32_t k = run.firstIndex; k + 2u < run.firstIndex + run.indexCount; k += 3u ) {
			const BatchVertex_t *const corner[3] = { &ws.outVerts[indexes[k]], &ws.outVerts[indexes[k + 1u]], &ws.outVerts[indexes[k + 2u]] };
			DrawTriangle( image, mvp, corner, absorbing );
		}
	}
	return FinishImage( image );
}

// The picture without the feature: every primitive in the order it comes in.
static std::vector<float> DrawClassic( const std::vector<InputPrimitive_t> &prims, const float mvp[16] ) {
	std::vector<float> image( static_cast<size_t>( IMAGE_W * IMAGE_H ), 60.0f );
	for ( const InputPrimitive_t &p : prims ) {
		for ( int t = 0; t + 2 < static_cast<int>( p.vertCount ); ++t ) {
			const BatchVertex_t *const corner[3] = { &p.verts[0], &p.verts[t + 1], &p.verts[t + 2] };
			DrawTriangle( image, mvp, corner, p.stream == STREAM_ABSORBING );
		}
	}
	return FinishImage( image );
}

static double MeanChange( const std::vector<float> &a, const std::vector<float> &b ) {
	double sum = 0.0;
	for ( size_t i = 0; i < a.size(); ++i ) {
		sum += std::fabs( static_cast<double>( a[i] ) - static_cast<double>( b[i] ) );
	}
	return sum / static_cast<double>( a.size() );
}

// How far a picture lies outside of two others, for example by a flash of fire
// that neither of them shows.
static double MeanOutside( const std::vector<float> &image, const std::vector<float> &a, const std::vector<float> &b ) {
	double sum = 0.0;
	for ( size_t i = 0; i < image.size(); ++i ) {
		sum += std::max( 0.0f, std::max( std::min( a[i], b[i] ) - image[i], image[i] - std::max( a[i], b[i] ) ) );
	}
	return sum / static_cast<double>( image.size() );
}

// Drawn pictures of a whole fade: from the uncapped image to the capped one no
// step may stand out, no picture may stray from both, and the kept primitives
// never change.
static void TestCapFadesWithoutAStep() {
	float mv[16], mvp[16];
	transparencySets::BuildCamera( mv, mvp );
	const transparencySets::EmitterSet_t sets[] = {
		{ 11u, 18, 900, 180.0f, 900.0f, 40.0f, 110.0f, 60.0f },
		{ 12u, 18, 1884, 150.0f, 500.0f, 60.0f, 140.0f, 50.0f },
		{ 13u, 12, 1750, 200.0f, 1100.0f, 25.0f, 70.0f, 60.0f },
		{ 14u, 3, 240, 150.0f, 300.0f, 60.0f, 90.0f, 30.0f },
	};
	for ( int test = 0; test < 8; ++test ) {
		const transparencySets::EmitterSet_t &set = sets[test % 4];
		const bool batching = test < 4;
		const std::vector<InputPrimitive_t> prims = transparencySets::MakeEmitters( set );
		const BatchConfig_t cfg = DefaultConfig( batching, true );
		TransparencyBatchWorkspace_t ws;
		PlanSet( prims, mv, mvp, cfg, 0, ws, batching );
		const std::vector<float> capped = DrawPlan( ws, mvp );
		const BatchStats_t cappedStats = ws.stats;
		std::vector<float> last = DrawClassic( prims, mvp );	// what an uncapped view shows
		const std::vector<float> uncapped = last;
		const double whole = MeanChange( uncapped, capped );
		double largest = 0.0;
		double outside = 0.0;
		for ( int fade = CAP_FADE_STEPS - 1; fade >= 0; --fade ) {
			PlanSet( prims, mv, mvp, cfg, fade, ws, batching );
			EXPECT_TRUE( ws.stats.survivingPrims == cappedStats.survivingPrims && ws.stats.droppedPrims == cappedStats.droppedPrims,
				"fading does not change what the cap keeps" );
			const std::vector<float> image = DrawPlan( ws, mvp );
			largest = std::max( largest, MeanChange( last, image ) );
			outside = std::max( outside, MeanOutside( image, uncapped, capped ) );
			last = image;
		}
		std::printf( "  %s fade of %d sprites: whole change %.2f, largest step %.2f, outside %.2f\n",
			batching ? "batched" : "unbatched", set.sprites, whole, largest, outside );
		EXPECT_TRUE( whole > 0.5 && largest < whole * 0.1, "no step of the fade stands out" );
		EXPECT_TRUE( outside < whole * 0.25, "no picture of the fade strays from both ends" );
		EXPECT_TRUE( MeanChange( last, capped ) == 0.0, "the fade ends on the ordinary capped image" );
	}
}

// A fade draws what the cap keeps behind the classic picture.
// Surfaces that are not in the set stay where the classic order has them.
static void TestFadeKeepsForeignSurfacesInPlace() {
	float mv[16], mvp[16];
	transparencySets::BuildCamera( mv, mvp );
	std::vector<InputPrimitive_t> prims = transparencySets::MakeEmitters( { 21u, 10, 1200, 180.0f, 900.0f, 30.0f, 90.0f, 60.0f } );
	for ( size_t i = 0; i < prims.size(); i += 50u ) {
		prims[i].fadeMode = FADE_NONE;
	}
	const int count = static_cast<int>( prims.size() );
	const uint32_t breaks[4] = { 240u, 240u, 600u, 1100u };
	BatchConfig_t cfg = DefaultConfig( false, true );
	TransparencyBatchWorkspace_t ws;
	BuildTransparencyBatches( prims.data(), count, mv, mvp, cfg, ws );
	PrimitiveSet_t set = { ws.inputPositions.data(), ws.inputAttributes.data(), count };
	set.breaks = breaks;
	set.breakCount = 4;
	std::vector<int> lastClassic( prims.size(), 255 );
	for ( int fade = CAP_FADE_STEPS - 1; fade >= 0; --fade ) {
		EXPECT_TRUE( BeginTransparencyView( mv, mvp, cfg, count, ws ), "a view with primitives begins" );
		ProjectTransparencyPrims( set, 0, count, ws );
		PlanTransparencyBatches( set, 0, count, fade, ws, [&prims]( uint32_t primIndex, BatchVertex_t verts[4] ) {
			std::memcpy( verts, prims[primIndex].verts, sizeof( prims[primIndex].verts ) );
		} );
		std::vector<int> kept( prims.size(), 0 );
		for ( const detail::Survivor_t &survivor : ws.survivors ) {
			kept[survivor.primIndex] = 1;
		}
		// What the plan draws, run by run, with the breaks that come before it.
		uint32_t next[2] = { 0u, 0u };
		uint32_t passed = 0u;
		int64_t lastPrim = -1;
		std::vector<int> behind( prims.size(), 0 );
		std::vector<int> classic( prims.size(), 0 );
		for ( const detail::FlushedRun_t &run : ws.flushedRuns ) {
			EXPECT_TRUE( run.breaksBefore >= passed && run.breaksBefore <= 4u, "runs pass the breaks in order" );
			passed = run.breaksBefore;
			for ( uint32_t n = 0; n < run.itemCount; ++n ) {
				const detail::StreamEmitItem_t &item = ws.streamItems[run.stream][next[run.stream]++];
				const int strength = static_cast<int>( item.strength );
				EXPECT_TRUE( strength > 0, "nothing invisible is drawn" );
				const int classicStrength = static_cast<int>( detail::ClassicStrength( prims[item.primIndex].fadeMode, run.stream, fade ) );
				if ( lastPrim < 0 && kept[item.primIndex] != 0 && behind[item.primIndex] == 0 && strength == 255 - classicStrength ) {
					behind[item.primIndex] = strength;
					EXPECT_TRUE( passed == 0u, "what the cap keeps is behind the foreign surfaces" );
					continue;
				}
				uint32_t place = 0u;
				while ( place < 4u && breaks[place] <= item.primIndex ) {
					++place;
				}
				EXPECT_TRUE( passed == place && static_cast<int64_t>( item.primIndex ) > lastPrim, "the classic order stays as it is" );
				lastPrim = static_cast<int64_t>( item.primIndex );
				classic[item.primIndex] = strength;
			}
		}
		for ( size_t i = 0; i < prims.size(); ++i ) {
			const bool drawn = ( ws.prepared[i].flags & detail::PRIM_FLAG_VISIBLE ) != 0u;
			EXPECT_TRUE( kept[i] == 0 || behind[i] + classic[i] == 255, "both places together have the strength of one" );
			EXPECT_TRUE( !drawn || classic[i] <= lastClassic[i], "the classic picture only gets weaker" );
			EXPECT_TRUE( !drawn || fade < CAP_FADE_STEPS - 1 || classic[i] >= 240, "a fade starts next to the classic picture" );
			lastClassic[i] = classic[i];
		}
		EXPECT_TRUE( fade > 0 ? ( fade < CAP_FADE_STEPS / 16 || lastPrim >= 0 ) : lastPrim < 0, "the last step leaves only what the cap keeps" );
	}
}

// The survivors one by one in the exact depth order, without any run.
static std::vector<float> DrawInDepthOrder( const std::vector<InputPrimitive_t> &prims, const TransparencyBatchWorkspace_t &ws,
		const float mvp[16] ) {
	std::vector<float> image( static_cast<size_t>( IMAGE_W * IMAGE_H ), 60.0f );
	for ( size_t i = ws.survivors.size(); i-- > 0u; ) {
		const detail::Survivor_t &s = ws.survivors[i];
		const InputPrimitive_t &p = prims[s.primIndex];
		const bool absorbing = p.stream == STREAM_ABSORBING;
		if ( s.clipSlice == detail::NOT_CLIPPED ) {
			for ( int t = 0; t + 2 < static_cast<int>( p.vertCount ); ++t ) {
				const BatchVertex_t *const corner[3] = { &p.verts[0], &p.verts[t + 1], &p.verts[t + 2] };
				DrawTriangle( image, mvp, corner, absorbing );
			}
			continue;
		}
		const detail::ClipSlice_t &slice = ws.clipSlices[s.clipSlice];
		const BatchVertex_t *verts = &ws.clipScratchVerts[slice.vertOffset];
		const uint32_t *indexes = &ws.clipScratchIndexes[slice.indexOffset];
		for ( uint32_t k = 0; k + 2u < slice.indexCount; k += 3u ) {
			const BatchVertex_t *const corner[3] = { &verts[indexes[k]], &verts[indexes[k + 1u]], &verts[indexes[k + 2u]] };
			DrawTriangle( image, mvp, corner, absorbing );
		}
	}
	return FinishImage( image );
}

// Smoke and fire drift through each other while the camera moves in. In every
// frame the merged runs must show the exact depth order's picture. Where they do
// not, the error comes and goes as runs merge and split, which is a visible jump:
// the change of that error between two frames, printed as "jump".
static void TestMovingSceneHasNoOrderJump() {
	float mv[16], mvp[16];
	transparencySets::BuildCamera( mv, mvp );
	const transparencySets::EmitterSet_t sets[] = {
		{ 31u, 14, 420, 200.0f, 700.0f, 25.0f, 80.0f, 50.0f },
		{ 32u, 24, 700, 300.0f, 1200.0f, 12.0f, 50.0f, 40.0f },
		{ 33u, 8, 160, 150.0f, 400.0f, 30.0f, 70.0f, 40.0f },
	};
	for ( int test = 0; test < 6; ++test ) {
		const transparencySets::EmitterSet_t &set = sets[test % 3];
		const int capFade = test < 3 ? -1 : 0;
		std::vector<InputPrimitive_t> prims = transparencySets::MakeEmitters( set );
		transparencySets::Random_t rnd( set.seed * 7u );
		std::vector<float> drift( prims.size() * 3u );
		for ( float &d : drift ) {
			d = rnd.Range( -0.6f, 0.6f );
		}
		TransparencyBatchWorkspace_t ws;
		std::vector<float> lastMerged, lastExact, lastClassic;
		double jump = 0.0, error = 0.0, step = 0.0, classicStep = 0.0;
		size_t runs = 0u, fewest = ~static_cast<size_t>( 0u ), most = 0u;
		const int frames = 60;
		for ( int frame = 0; frame < frames; ++frame ) {
			for ( size_t i = 0; i < prims.size(); ++i ) {
				for ( int v = 0; v < 4; ++v ) {
					prims[i].verts[v].xyz[0] += drift[i * 3u];
					prims[i].verts[v].xyz[1] += drift[i * 3u + 1u];
					prims[i].verts[v].xyz[2] += drift[i * 3u + 2u] + 0.5f;
				}
			}
			PlanSet( prims, mv, mvp, DefaultConfig( true, true ), capFade, ws );
			runs += ws.outRuns.size();
			fewest = std::min( fewest, ws.outRuns.size() );
			most = std::max( most, ws.outRuns.size() );
			const std::vector<float> merged = DrawPlan( ws, mvp );
			const std::vector<float> exact = DrawInDepthOrder( prims, ws, mvp );
			const std::vector<float> classic = DrawClassic( prims, mvp );
			error = std::max( error, MeanChange( merged, exact ) );
			if ( frame > 0 ) {
				double sum = 0.0;
				for ( size_t i = 0; i < merged.size(); ++i ) {
					sum += std::fabs( ( merged[i] - exact[i] ) - ( lastMerged[i] - lastExact[i] ) );
				}
				jump = std::max( jump, sum / static_cast<double>( merged.size() ) );
				step = std::max( step, MeanChange( lastExact, exact ) );
				classicStep = std::max( classicStep, MeanChange( lastClassic, classic ) );
			}
			lastMerged = merged;
			lastExact = exact;
			lastClassic = classic;
		}
		std::printf( "  %d moving sprites, %s: %.1f runs a frame (%d to %d), order error %.4f, jump %.4f, "
			"largest step of the exact order %.2f and of the classic one %.2f\n",
			set.sprites, capFade < 0 ? "uncapped" : "capped", static_cast<double>( runs ) / frames, static_cast<int>( fewest ),
			static_cast<int>( most ), error, jump, step, classicStep );
		EXPECT_TRUE( most > fewest, "runs merge and split in the moving scene" );
		EXPECT_TRUE( error < 1e-3 && jump < 1e-3, "merging never changes the picture of the exact order" );
	}
}

// No primitive may pass one that it overlaps, unless both are emissive. This
// checks every pair by its bounds, also those that no pixel centre shows. And
// what is drawn before the first one that reads the background must be what the
// exact order draws before it.
static void TestMergingKeepsDependentOrder() {
	float mv[16], mvp[16];
	transparencySets::BuildCamera( mv, mvp );
	TransparencyBatchWorkspace_t ws;
	transparencySets::Random_t rnd( 0x0D3Bu );
	int64_t dependent = 0;
	int readers = 0;
	size_t runs = 0u;
	size_t drawn = 0u;
	for ( int scene = 0; scene < 200; ++scene ) {
		std::vector<InputPrimitive_t> prims;
		BatchConfig_t cfg;
		RandomScene( rnd, scene % 4, prims, cfg );
		for ( InputPrimitive_t &p : prims ) {
			p.readsBackground = scene % 2 != 0 && p.stream == STREAM_ABSORBING && p.stateIndex % 3u == 0u;
		}
		PlanSet( prims, mv, mvp, cfg, scene % 3 == 0 ? -1 : 0, ws );
		std::vector<int> place( prims.size(), -1 );
		uint32_t next[2] = { 0u, 0u };
		int drawnItems = 0;
		for ( const detail::FlushedRun_t &run : ws.flushedRuns ) {
			for ( uint32_t n = 0; n < run.itemCount; ++n ) {
				place[ws.streamItems[run.stream][next[run.stream]++].primIndex] = drawnItems++;
			}
		}
		EXPECT_TRUE( drawnItems == static_cast<int>( ws.survivors.size() ), "every survivor is drawn once" );
		runs += ws.outRuns.size();
		drawn += ws.survivors.size();
		size_t farther = 0u;
		for ( size_t i = ws.survivors.size(); i-- > 0u; ++farther ) {
			if ( prims[ws.survivors[i].primIndex].readsBackground ) {
				EXPECT_TRUE( place[ws.survivors[i].primIndex] == static_cast<int>( farther ),
					"merging leaves the picture that the first reader of the background sees" );
				readers += farther > 0u ? 1 : 0;
				break;
			}
		}
		for ( size_t near = 0; near < ws.survivors.size(); ++near ) {
			const uint32_t a = ws.survivors[near].primIndex;
			const detail::PreparedPrim_t &pa = ws.prepared[a];
			for ( size_t far = near + 1u; far < ws.survivors.size(); ++far ) {
				const uint32_t b = ws.survivors[far].primIndex;
				const detail::PreparedPrim_t &pb = ws.prepared[b];
				if ( ( pa.stream == STREAM_EMISSIVE && pb.stream == STREAM_EMISSIVE )
						|| pa.ndcMinX > pb.ndcMaxX || pb.ndcMinX > pa.ndcMaxX || pa.ndcMinY > pb.ndcMaxY || pb.ndcMinY > pa.ndcMaxY ) {
					continue;
				}
				++dependent;
				EXPECT_TRUE( place[b] >= 0 && place[b] < place[a], "the farther one of two dependent primitives is drawn first" );
			}
		}
	}
	EXPECT_TRUE( readers > 20, "the scenes hold primitives behind one that reads the background" );
	EXPECT_TRUE( dependent > 100000 && runs * 3u < drawn * 2u, "the scenes hold dependent primitives and merge many draws" );
}

// The staged calls an engine front end makes, with projection and vertex output
// on several threads and more than one sort band, against one call per band.
static void TestStagedBandsAcrossThreads() {
	float mv[16], mvp[16];
	transparencySets::BuildCamera( mv, mvp );
	std::vector<InputPrimitive_t> prims = transparencySets::MakeEmitters( { 5u, 14, 1500, 150.0f, 900.0f, 30.0f, 110.0f, 60.0f } );
	const std::vector<InputPrimitive_t> hostile = transparencySets::MakeHostile( 9u, 700 );
	const int firstBand = static_cast<int>( prims.size() );
	prims.insert( prims.end(), hostile.begin(), hostile.end() );
	const int count = static_cast<int>( prims.size() );

	auto threaded = []( int items, auto &&fn ) {
		std::atomic<int> next( 0 );
		std::vector<std::thread> threads;
		for ( int t = 0; t < 4; ++t ) {
			threads.emplace_back( [&next, &fn, items]() {
				for ( int begin = next.fetch_add( 61 ); begin < items; begin = next.fetch_add( 61 ) ) {
					fn( begin, std::min( begin + 61, items ) );
				}
			} );
		}
		for ( std::thread &t : threads ) {
			t.join();
		}
	};

	TransparencyBatchWorkspace_t inputs;
	BatchConfig_t cfg = DefaultConfig( true, true );
	cfg.parallelThreshold = 1;
	BuildTransparencyBatches( prims.data(), count, mv, mvp, cfg, inputs );
	const PrimitiveSet_t set = { inputs.inputPositions.data(), inputs.inputAttributes.data(), count };

	TransparencyBatchWorkspace_t ws;
	TransparencyBatchWorkspace_t single;
	EXPECT_TRUE( BeginTransparencyView( mv, mvp, cfg, count, ws ), "a view with primitives begins" );
	threaded( count, [&set, &ws]( int begin, int end ) { ProjectTransparencyPrims( set, begin, end, ws ); } );
	const int bands[3] = { 0, firstBand, count };
	for ( int b = 0; b < 2; ++b ) {
		PlanTransparencyBatches( set, bands[b], bands[b + 1], 0, ws, [&prims]( uint32_t primIndex, BatchVertex_t verts[4] ) {
			std::memcpy( verts, prims[primIndex].verts, sizeof( prims[primIndex].verts ) );
		} );
		ws.outVerts.assign( ws.emittedVerts, BatchVertex_t() );
		BatchVertex_t *out = ws.outVerts.data();
		EmitTransparencyVertices( ws,
			[&prims, out]( uint32_t primIndex, uint32_t vertCount, uint32_t baseVert, uint32_t ) {
				std::memcpy( out + baseVert, prims[primIndex].verts, vertCount * sizeof( BatchVertex_t ) );
			},
			[out]( const BatchVertex_t *verts, uint32_t vertCount, uint32_t baseVert ) {
				std::memcpy( out + baseVert, verts, vertCount * sizeof( BatchVertex_t ) );
			},
			threaded );
		ws.outAbsorbingIndexes.assign( ws.emittedIndexes[STREAM_ABSORBING], 0u );
		ws.outEmissiveIndexes.assign( ws.emittedIndexes[STREAM_EMISSIVE], 0u );
		EmitTransparencyIndexes( ws, STREAM_ABSORBING, ws.outAbsorbingIndexes.data() );
		EmitTransparencyIndexes( ws, STREAM_EMISSIVE, ws.outEmissiveIndexes.data() );
		BuildTransparencyBatches( prims.data() + bands[b], bands[b + 1] - bands[b], mv, mvp, cfg, single );
		EXPECT_TRUE( !ws.outRuns.empty() && SameOutput( ws, single ), "a band is planned as if it were alone" );
	}
}

} // namespace

int main() {
	TestEmptyAndInvalidInputs();
	TestCrossEmitterDepthSortAndBatching();
	TestDualStreamEmissiveAndAbsorbingSplit();
	TestRingBufferOverdrawCapKeepsNearestLayers();
	TestPartialTileClippingWatertightAnd2DRectMerge();
	TestSmallParticleExemptionAndNearPlaneStraddle();
	TestParallelDeterminismAndTSanSafety();
	TestWorkspaceReuseAcrossVaryingConfigs();
	TestNonOverlappingAbsorbingRunCoalescing();
	TestFinalFlushOrderingAndFadeModes();
	TestNearStraddleDepthBoundsAndSmallSubview();
	TestSimdLevelsMatchScalar();
	TestCappingMatchesDirectModel();
	TestEstimateIsSafe();
	TestCapGovernorHysteresis();
	TestCapFadesWithoutAStep();
	TestFadeKeepsForeignSurfacesInPlace();
	TestMovingSceneHasNoOrderJump();
	TestMergingKeepsDependentOrder();
	TestStagedBandsAcrossThreads();

	if ( g_failures > 0 ) {
		std::fprintf( stderr, "TransparencyBatchTest: %d failure(s)\n", g_failures );
		return EXIT_FAILURE;
	}
	std::printf( "TransparencyBatchTest: ALL 20/20 suites PASSED\n" );
	return EXIT_SUCCESS;
}
