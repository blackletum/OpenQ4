// Copyright (C) 2026 DarkMatter Productions
//

#include "src/renderer/TransparencyBatchCore.h"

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
	//   [1..2] Em 10 (550+510 coalesced!) & Em 11 (520) flushed BEFORE Abs 2 (400)!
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

	// 1) Final trailing flush MUST preserve back-to-front order even when
	//    emissive fireball (220) and foreground absorbing smoke (200) are within flushDepthTol.
	{
		std::vector<InputPrimitive_t> prims;
		prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 220.0f, sqAspect, 10, 0, 0, STREAM_EMISSIVE, 255 ) );
		prims.push_back( MakeScreenAlignedQuad( -0.3f, 0.3f, -0.3f, 0.3f, 200.0f, sqAspect, 1, 1, 0, STREAM_ABSORBING, 220 ) );
		BatchConfig_t cfg = DefaultConfig( true, false, 8, 64 );
		cfg.viewportWidth = 640;
		cfg.viewportHeight = 640;
		BuildTransparencyBatches( prims.data(), static_cast<int>( prims.size() ), mv, mvp, cfg, ws );
		EXPECT_TRUE( ws.outRuns.size() == 2, "final flush produces 2 runs" );
		EXPECT_TRUE( ws.outRuns[0].stream == STREAM_EMISSIVE && ws.outRuns[1].stream == STREAM_ABSORBING,
			"deeper emissive fireball flushes BEFORE nearer foreground absorbing smoke" );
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

	if ( g_failures > 0 ) {
		std::fprintf( stderr, "TransparencyBatchTest: %d failure(s)\n", g_failures );
		return EXIT_FAILURE;
	}
	std::printf( "TransparencyBatchTest: ALL 11/11 suites PASSED\n" );
	return EXIT_SUCCESS;
}
