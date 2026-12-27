// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __TRANSPARENCY_BATCH_CORE_H__
#define __TRANSPARENCY_BATCH_CORE_H__

/*
===============================================================================

	Backend-neutral screen-tile transparency overdraw capping and cross-emitter
	particle batching core (REN-29).

	Design invariants:
	- Clean-room tile-binned transparency ring buffer + cross-emitter batching
	  shared identically across OpenGL, Vulkan, and GLES front ends:
	  1. World-space projection & near-plane clip (OpenGL/Vulkan clip space
	     z + w >= 0, w > 0) so camera-straddling quads never produce inverted
	     screen bounds.
	  2. Global back-to-front depth sort across overlapping emitters by linear
	     view-space depth with deterministic (sourceSurf, sourcePrim) tie-break,
	     eliminating emitter-origin sort popping.
	  3. Split optical index streams cooperating with REN-24 (RasterSmokeCore.h):
	     - STREAM_ABSORBING: alpha-blended / order-dependent smoke, soot, dust
	       (emitted strictly back-to-front, coalescing adjacent same-state runs).
	     - STREAM_EMISSIVE: additive / commutative fire, sparks, plasma, flares
	       (coalesced globally per material state into 1 run per state).
	  4. Per-tile fixed ring buffer (capacity K = maxLayersPerTile per stream):
	     scanning back-to-front overwrites the oldest (farthest) slot in O(1),
	     retaining the exact K nearest layers per tile without missing
	     foreground FX. Small particles below minTileCoverage in <= 2 tiles are
	     exempt from ring eviction so sparks/tracers are never dropped or allowed
	     to punch holes in background smoke.
	  5. Disjoint 2D maximal surviving-rectangle decomposition + watertight
	     homogeneous clip-space polygon clipping (lexicographically ordered
	     edge interpolation guarantees bit-identical shared tile vertices).
	     Unclipped primitives (surviving all touched tiles) skip clipping
	     completely with zero vertex inflation.
	  6. Exclusive prefix-sum dual-stream compaction compatible with CORE-18
	     parallel workers and BSE_ParallelEmit.h spans, with persistent
	     workspace reuse (zero steady-state heap allocations).

===============================================================================
*/

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "RasterSmokeCore.h"
#include "../bse/BSE_ParallelEmit.h"

namespace openq4 {
namespace transparency {

static constexpr int MAX_TILES_X = 128;
static constexpr int MAX_TILES_Y = 128;
static constexpr int MAX_LAYERS_CAP = 64;
static constexpr int MAX_CLIP_POLY_VERTS = 16;

enum TransparencyStream_t : uint8_t {
	STREAM_ABSORBING = 0,
	STREAM_EMISSIVE = 1
};

// Per-primitive border-feathering channel semantics (prevents w^2 dark halos on
// SRC_ALPHA smoke and prevents inverted-white edges on SVC_INVERSE_MODULATE).
enum TransparencyFadeMode_t : uint8_t {
	FADE_AUTO = 0,		// STREAM_ABSORBING -> alpha only, STREAM_EMISSIVE -> RGB only
	FADE_NONE = 1,		// non-fadeable stage (SVC_IGNORE / SVC_INVERSE_MODULATE) -> keep/drop whole
	FADE_ALPHA = 2,		// SRC_ALPHA | ONE_MINUS_SRC_ALPHA or SRC_ALPHA | ONE -> scale alpha only
	FADE_RGB = 3		// ONE | ONE or ONE | ONE_MINUS_SRC_COLOR -> scale RGB only
};

struct BatchVertex_t {
	float		xyz[3];
	float		st[2];
	float		normal[3];
	float		tangent0[3];
	float		tangent1[3];
	uint8_t		color[4];
};

struct InputPrimitive_t {
	BatchVertex_t			verts[4];
	uint64_t				stateKey;
	uint32_t				stateIndex;
	uint32_t				sourceSurfIndex;
	uint32_t				sourcePrimIndex;
	TransparencyStream_t	stream;
	uint8_t					vertCount;		// 3 (triangle) or 4 (quad)
	TransparencyFadeMode_t	fadeMode;		// FADE_AUTO / FADE_NONE / FADE_ALPHA / FADE_RGB
	float					avgAlpha;		// [0..1] conservative opacity estimate
};

struct BatchConfig_t {
	bool		enableBatching;
	bool		enableOverdrawCap;
	int			viewportWidth;
	int			viewportHeight;
	int			tileSize;
	int			maxLayersPerTile;
	float		minTileCoverage;
	float		opacityCutoff;
	int			parallelThreshold;
};

struct BatchRun_t {
	uint64_t				stateKey;
	uint32_t				stateIndex;
	TransparencyStream_t	stream;
	uint32_t				firstIndex;
	uint32_t				indexCount;
	uint32_t				sourcePrimCount;
	uint32_t				emittedTriCount;
	float					boundsMin[3];
	float					boundsMax[3];
};

struct BatchStats_t {
	int			tilesX;
	int			tilesY;
	int			tileSize;
	int			maxLayersPerTile;
	int			inputPrims;
	int			culledOffscreenPrims;
	int			survivingPrims;
	int			droppedPrims;
	int			clippedPrims;
	int			exemptSmallPrims;
	int			emittedVerts;
	int			emittedAbsorbingTris;
	int			emittedEmissiveTris;
	int			absorbingRuns;
	int			emissiveRuns;
	int			cappedTiles;
	int			peakTileLayers;
	int			droppedTileLayerSlots;
	double		uncappedScreenPixels;
	double		emittedScreenPixels;
};

namespace detail {

static inline float ClampF( float v, float lo, float hi ) {
	return ( v < lo ) ? lo : ( ( v > hi ) ? hi : v );
}

static inline int ClampI( int v, int lo, int hi ) {
	return ( v < lo ) ? lo : ( ( v > hi ) ? hi : v );
}

static inline float MinF( float a, float b ) { return ( a < b ) ? a : b; }
static inline float MaxF( float a, float b ) { return ( a > b ) ? a : b; }

static inline uint8_t FloatToByteClamped( float v ) {
	if ( !( v > 0.0f ) ) {
		return 0u;
	}
	if ( v >= 255.0f ) {
		return 255u;
	}
	return static_cast<uint8_t>( v + 0.5f );
}

struct ClipVert_t {
	float	clip[4];
	float	xyz[3];
	float	st[2];
	float	normal[3];
	float	tangent0[3];
	float	tangent1[3];
	float	color[4];
};

static inline bool ClipVertLexLess( const ClipVert_t &a, const ClipVert_t &b ) {
	for ( int i = 0; i < 4; ++i ) {
		if ( a.clip[i] != b.clip[i] ) {
			return a.clip[i] < b.clip[i];
		}
	}
	for ( int i = 0; i < 3; ++i ) {
		if ( a.xyz[i] != b.xyz[i] ) {
			return a.xyz[i] < b.xyz[i];
		}
	}
	return a.st[0] < b.st[0];
}

// Watertight homogeneous edge interpolation: canonicalizes vertex order before
// computing t = dA / (dA - dB) so adjacent tiles clipping the same edge against
// opposite-sign plane distances produce bit-identical shared boundary vertices.
static inline ClipVert_t InterpolateClipVert( const ClipVert_t &aIn, float dAIn,
		const ClipVert_t &bIn, float dBIn ) {
	const bool swapOrder = ClipVertLexLess( bIn, aIn );
	const ClipVert_t &a = swapOrder ? bIn : aIn;
	const ClipVert_t &b = swapOrder ? aIn : bIn;
	const float dA = swapOrder ? dBIn : dAIn;
	const float dB = swapOrder ? dAIn : dBIn;

	const float denom = dA - dB;
	float t = 0.5f;
	if ( std::fabs( denom ) > 1e-12f ) {
		t = ClampF( dA / denom, 0.0f, 1.0f );
	}

	ClipVert_t out;
	for ( int i = 0; i < 4; ++i ) {
		out.clip[i] = a.clip[i] + ( b.clip[i] - a.clip[i] ) * t;
		out.color[i] = a.color[i] + ( b.color[i] - a.color[i] ) * t;
	}
	for ( int i = 0; i < 3; ++i ) {
		out.xyz[i] = a.xyz[i] + ( b.xyz[i] - a.xyz[i] ) * t;
		out.normal[i] = a.normal[i] + ( b.normal[i] - a.normal[i] ) * t;
		out.tangent0[i] = a.tangent0[i] + ( b.tangent0[i] - a.tangent0[i] ) * t;
		out.tangent1[i] = a.tangent1[i] + ( b.tangent1[i] - a.tangent1[i] ) * t;
	}
	out.st[0] = a.st[0] + ( b.st[0] - a.st[0] ) * t;
	out.st[1] = a.st[1] + ( b.st[1] - a.st[1] ) * t;
	return out;
}

template <typename EvalFn>
static inline int ClipPolygonPlane( const ClipVert_t *inVerts, int inCount,
		ClipVert_t *outVerts, EvalFn &&planeDist ) {
	if ( inCount <= 0 ) {
		return 0;
	}
	int outCount = 0;
	const ClipVert_t *prev = &inVerts[inCount - 1];
	float prevD = planeDist( *prev );
	bool prevInside = ( prevD >= 0.0f );

	for ( int i = 0; i < inCount; ++i ) {
		const ClipVert_t *curr = &inVerts[i];
		const float currD = planeDist( *curr );
		const bool currInside = ( currD >= 0.0f );

		if ( currInside != prevInside ) {
			if ( outCount < MAX_CLIP_POLY_VERTS ) {
				outVerts[outCount++] = InterpolateClipVert( *prev, prevD, *curr, currD );
			}
		}
		if ( currInside ) {
			if ( outCount < MAX_CLIP_POLY_VERTS ) {
				outVerts[outCount++] = *curr;
			}
		}
		prev = curr;
		prevD = currD;
		prevInside = currInside;
	}
	return outCount;
}

static inline int ClipPolygonNear( const ClipVert_t *inVerts, int inCount, ClipVert_t *outVerts ) {
	// OpenGL/Vulkan projectionMatrix uses z_ndc in [-1, 1], so near plane is z + w >= 0.
	// Also enforce w >= 1e-4f to prevent division by zero right on the camera plane.
	ClipVert_t tmp[MAX_CLIP_POLY_VERTS];
	const int n1 = ClipPolygonPlane( inVerts, inCount, tmp, []( const ClipVert_t &v ) {
		return v.clip[2] + v.clip[3];
	} );
	if ( n1 < 3 ) {
		return 0;
	}
	return ClipPolygonPlane( tmp, n1, outVerts, []( const ClipVert_t &v ) {
		return v.clip[3] - 1e-4f;
	} );
}

static inline int ClipPolygonToNdcBox( const ClipVert_t *nearClipped, int nearCount,
		float ndcMinX, float ndcMaxX, float ndcMinY, float ndcMaxY,
		ClipVert_t *outVerts ) {
	if ( nearCount < 3 ) {
		return 0;
	}
	ClipVert_t bufA[MAX_CLIP_POLY_VERTS];
	ClipVert_t bufB[MAX_CLIP_POLY_VERTS];

	int count = ClipPolygonPlane( nearClipped, nearCount, bufA, [ndcMinX]( const ClipVert_t &v ) {
		return v.clip[0] - ndcMinX * v.clip[3];
	} );
	if ( count < 3 ) {
		return 0;
	}
	count = ClipPolygonPlane( bufA, count, bufB, [ndcMaxX]( const ClipVert_t &v ) {
		return ndcMaxX * v.clip[3] - v.clip[0];
	} );
	if ( count < 3 ) {
		return 0;
	}
	count = ClipPolygonPlane( bufB, count, bufA, [ndcMinY]( const ClipVert_t &v ) {
		return v.clip[1] - ndcMinY * v.clip[3];
	} );
	if ( count < 3 ) {
		return 0;
	}
	count = ClipPolygonPlane( bufA, count, outVerts, [ndcMaxY]( const ClipVert_t &v ) {
		return ndcMaxY * v.clip[3] - v.clip[1];
	} );
	return ( count >= 3 ) ? count : 0;
}

static inline float ComputePolygonScreenAreaPx( const ClipVert_t *verts, int count,
		float halfWidth, float halfHeight ) {
	if ( count < 3 ) {
		return 0.0f;
	}
	float sx[MAX_CLIP_POLY_VERTS];
	float sy[MAX_CLIP_POLY_VERTS];
	for ( int i = 0; i < count; ++i ) {
		const float invW = ( verts[i].clip[3] > 1e-6f ) ? ( 1.0f / verts[i].clip[3] ) : 0.0f;
		sx[i] = ( verts[i].clip[0] * invW + 1.0f ) * halfWidth;
		sy[i] = ( verts[i].clip[1] * invW + 1.0f ) * halfHeight;
	}
	float twiceArea = 0.0f;
	for ( int i = 0; i < count; ++i ) {
		const int j = ( i + 1 < count ) ? ( i + 1 ) : 0;
		twiceArea += sx[i] * sy[j] - sx[j] * sy[i];
	}
	return 0.5f * std::fabs( twiceArea );
}

// Fast 2D convex polygon vs axis-aligned NDC tile box intersection test
// (clips the 2D NDC polygon against the tile box and returns exact overlap area
// in NDC^2 so rotated strips/beams never falsely claim empty corner tiles).
static inline float ComputePolyTileOverlapAreaNdc( const float *px, const float *py, int count,
		float minX, float maxX, float minY, float maxY ) {
	if ( count < 3 ) {
		return 0.0f;
	}
	float ax[MAX_CLIP_POLY_VERTS];
	float ay[MAX_CLIP_POLY_VERTS];
	float bx[MAX_CLIP_POLY_VERTS];
	float by[MAX_CLIP_POLY_VERTS];
	for ( int i = 0; i < count; ++i ) {
		ax[i] = px[i];
		ay[i] = py[i];
	}

	auto clipAxis = []( const float *ix, const float *iy, int n,
			float *ox, float *oy, auto insideDist ) -> int {
		int outN = 0;
		float px0 = ix[n - 1];
		float py0 = iy[n - 1];
		float d0 = insideDist( px0, py0 );
		bool in0 = ( d0 >= 0.0f );
		for ( int i = 0; i < n; ++i ) {
			const float px1 = ix[i];
			const float py1 = iy[i];
			const float d1 = insideDist( px1, py1 );
			const bool in1 = ( d1 >= 0.0f );
			if ( in0 != in1 && outN < MAX_CLIP_POLY_VERTS ) {
				const float denom = d0 - d1;
				const float t = ( std::fabs( denom ) > 1e-12f ) ? ClampF( d0 / denom, 0.0f, 1.0f ) : 0.5f;
				ox[outN] = px0 + ( px1 - px0 ) * t;
				oy[outN] = py0 + ( py1 - py0 ) * t;
				++outN;
			}
			if ( in1 && outN < MAX_CLIP_POLY_VERTS ) {
				ox[outN] = px1;
				oy[outN] = py1;
				++outN;
			}
			px0 = px1;
			py0 = py1;
			d0 = d1;
			in0 = in1;
		}
		return outN;
	};

	int n = clipAxis( ax, ay, count, bx, by, [minX]( float x, float ) { return x - minX; } );
	if ( n < 3 ) return 0.0f;
	n = clipAxis( bx, by, n, ax, ay, [maxX]( float x, float ) { return maxX - x; } );
	if ( n < 3 ) return 0.0f;
	n = clipAxis( ax, ay, n, bx, by, [minY]( float, float y ) { return y - minY; } );
	if ( n < 3 ) return 0.0f;
	n = clipAxis( bx, by, n, ax, ay, [maxY]( float, float y ) { return maxY - y; } );
	if ( n < 3 ) return 0.0f;

	float twiceArea = 0.0f;
	for ( int i = 0; i < n; ++i ) {
		const int j = ( i + 1 < n ) ? ( i + 1 ) : 0;
		twiceArea += ax[i] * ay[j] - ax[j] * ay[i];
	}
	return 0.5f * std::fabs( twiceArea );
}

static inline void ClipVertToBatchVert( const ClipVert_t &src, BatchVertex_t &dst ) {
	dst.xyz[0] = src.xyz[0];
	dst.xyz[1] = src.xyz[1];
	dst.xyz[2] = src.xyz[2];
	dst.st[0] = src.st[0];
	dst.st[1] = src.st[1];
	dst.normal[0] = src.normal[0];
	dst.normal[1] = src.normal[1];
	dst.normal[2] = src.normal[2];
	dst.tangent0[0] = src.tangent0[0];
	dst.tangent0[1] = src.tangent0[1];
	dst.tangent0[2] = src.tangent0[2];
	dst.tangent1[0] = src.tangent1[0];
	dst.tangent1[1] = src.tangent1[1];
	dst.tangent1[2] = src.tangent1[2];
	dst.color[0] = FloatToByteClamped( src.color[0] );
	dst.color[1] = FloatToByteClamped( src.color[1] );
	dst.color[2] = FloatToByteClamped( src.color[2] );
	dst.color[3] = FloatToByteClamped( src.color[3] );
}

// Lightweight 5-float near-plane clipper for Phase 1 projection (only invoked
// on the <0.1% of quads that straddle the camera near plane).
struct ClipPos_t {
	float	clip[4];
	float	depth;	// positive -eyeZ
};

template <typename EvalFn>
static inline int ClipPosPlane( const ClipPos_t *inVerts, int inCount,
		ClipPos_t *outVerts, EvalFn &&planeDist ) {
	if ( inCount <= 0 ) {
		return 0;
	}
	int outCount = 0;
	const ClipPos_t *prev = &inVerts[inCount - 1];
	float prevD = planeDist( *prev );
	bool prevInside = ( prevD >= 0.0f );

	for ( int i = 0; i < inCount; ++i ) {
		const ClipPos_t *curr = &inVerts[i];
		const float currD = planeDist( *curr );
		const bool currInside = ( currD >= 0.0f );

		if ( currInside != prevInside && outCount < MAX_CLIP_POLY_VERTS ) {
			const float denom = prevD - currD;
			const float t = ( std::fabs( denom ) > 1e-12f ) ? ClampF( prevD / denom, 0.0f, 1.0f ) : 0.5f;
			ClipPos_t &o = outVerts[outCount++];
			o.clip[0] = prev->clip[0] + ( curr->clip[0] - prev->clip[0] ) * t;
			o.clip[1] = prev->clip[1] + ( curr->clip[1] - prev->clip[1] ) * t;
			o.clip[2] = prev->clip[2] + ( curr->clip[2] - prev->clip[2] ) * t;
			o.clip[3] = prev->clip[3] + ( curr->clip[3] - prev->clip[3] ) * t;
			o.depth = prev->depth + ( curr->depth - prev->depth ) * t;
		}
		if ( currInside && outCount < MAX_CLIP_POLY_VERTS ) {
			outVerts[outCount++] = *curr;
		}
		prev = curr;
		prevD = currD;
		prevInside = currInside;
	}
	return outCount;
}

static inline int ClipPosNear( const ClipPos_t *inVerts, int inCount, ClipPos_t *outVerts ) {
	ClipPos_t tmp[MAX_CLIP_POLY_VERTS];
	const int n1 = ClipPosPlane( inVerts, inCount, tmp, []( const ClipPos_t &v ) {
		return v.clip[2] + v.clip[3];
	} );
	if ( n1 < 3 ) {
		return 0;
	}
	return ClipPosPlane( tmp, n1, outVerts, []( const ClipPos_t &v ) {
		return v.clip[3] - 1e-4f;
	} );
}

static constexpr uint8_t PRIM_FLAG_VISIBLE       = 1u << 0;
static constexpr uint8_t PRIM_FLAG_EXEMPT_SMALL  = 1u << 1;
static constexpr uint8_t PRIM_FLAG_FAST_AABB     = 1u << 2;
static constexpr uint8_t PRIM_FLAG_NEAR_STRADDLE = 1u << 3;

// Compact L1/L2-friendly prepared primitive (~192 bytes vs 1,696 bytes when
// embedding ClipVert_t[16]). Full ClipVert_t polygons are reconstructed
// on-demand in Phase 4A only for the small subset of primitives that actually
// enter feathered border clipping.
struct PreparedPrim_t {
	uint32_t				inputIndex;
	uint64_t				stateKey;
	uint32_t				stateIndex;
	uint32_t				sourceSurfIndex;
	uint32_t				sourcePrimIndex;
	uint32_t				touchedTileCount;
	uint32_t				survivingTileCount;
	uint32_t				maskOffset;
	float					viewDepth;		// positive distance along camera forward
	float					avgAlpha;
	float					uncappedAreaPx;
	float					ndcMinX;
	float					ndcMaxX;
	float					ndcMinY;
	float					ndcMaxY;
	float					edgeNx[6];
	float					edgeNy[6];
	float					edgeC[6];
	float					polyNdcX[6];
	float					polyNdcY[6];
	int16_t					tileMinX;
	int16_t					tileMaxX;
	int16_t					tileMinY;
	int16_t					tileMaxY;
	TransparencyStream_t	stream;
	TransparencyFadeMode_t	fadeMode;
	uint8_t					origVertCount;
	uint8_t					nearClipCount;
	uint8_t					flags;
};

struct SchedNode_t {
	uint32_t	sortedIndex;
	uint32_t	nextNode;
};

struct OpenBucket_t {
	uint64_t				stateKey;
	uint32_t				stateIndex;
	TransparencyStream_t	stream;
	int16_t					minX;
	int16_t					maxX;
	int16_t					minY;
	int16_t					maxY;
	float					minDepth;
	float					maxDepth;
	uint32_t				headNode;
	uint32_t				tailNode;
	uint32_t				firstSortedIndex;
	uint32_t				count;
};

struct FlushedRun_t {
	uint64_t				stateKey;
	uint32_t				stateIndex;
	TransparencyStream_t	stream;
	uint32_t				itemBegin;
	uint32_t				itemCount;
};

struct TileRingHeader_t {
	uint32_t	writeCount;
	uint32_t	writeCursor;
	uint32_t	rawTouches;
	uint32_t	keptCount;
};

struct SortKey_t {
	float		viewDepth;
	uint32_t	primIndex;
};

struct ClippedPrimSlice_t {
	uint32_t	scratchVertOffset;
	uint32_t	scratchVertCount;
	uint32_t	scratchIndexOffset;
	uint32_t	scratchIndexCount;
	float		emittedAreaPx;
	bool		wasClipped;
};

struct StreamEmitItem_t {
	uint32_t				sortedIndex;
	uint32_t				baseVert;
	uint32_t				vertCount;
	uint32_t				baseIndex;
	uint32_t				indexCount;
};

} // namespace detail

// Shared classification helper tying REN-29 dual-stream splitting cleanly to
// REN-24 optical classification (RasterSmokeCore.h).
static inline TransparencyStream_t ClassifyTransparencyStream(
		bool additiveBlend,
		ParticleOpticalClass_t opticalClass ) {
	if ( additiveBlend ) {
		return STREAM_EMISSIVE;
	}
	(void)opticalClass;
	return STREAM_ABSORBING;
}

// Persistent reusable workspace eliminating steady-state heap allocations.
struct TransparencyBatchWorkspace_t {
	std::vector<detail::PreparedPrim_t>		prepared;
	std::vector<detail::SortKey_t>			sortKeys;
	std::vector<uint32_t>					sortedOrder;
	std::vector<detail::TileRingHeader_t>	tileHeaders[2];
	std::vector<uint32_t>					tileRingEntries[2];
	std::vector<float>						tileRingDepths[2];
	std::vector<float>						tileRingCov[2];
	std::vector<uint8_t>					tileAbsorbMask;
	std::vector<float>						tileAbsorbOpaqueDepth;
	std::vector<uint8_t>					survMask;
	std::vector<uint8_t>					touchMask;
	std::vector<uint8_t>					tileRawHeat;
	std::vector<uint8_t>					tileCappedHeat;

	// Per-primitive clip outputs before final compaction.
	std::vector<detail::ClippedPrimSlice_t>	clipSlices;
	std::vector<BatchVertex_t>				clipScratchVerts;
	std::vector<uint32_t>					clipScratchIndexes;
	std::vector<uint8_t>					featherCornerWeights;
	std::vector<uint8_t>					featherTileClass;
	std::vector<detail::SchedNode_t>		schedNodes;
	std::vector<detail::OpenBucket_t>		openBuckets;
	std::vector<detail::FlushedRun_t>		flushedRuns;
	std::vector<detail::StreamEmitItem_t>	streamItems[2];
	std::vector<openq4::bse::ParticleEmitSpan> emitSpans;

	// Final compacted outputs consumed by OpenGL / Vulkan / GLES backends.
	std::vector<BatchVertex_t>				outVerts;
	std::vector<uint32_t>					outAbsorbingIndexes;
	std::vector<uint32_t>					outEmissiveIndexes;
	std::vector<BatchRun_t>					outRuns;
	BatchStats_t							stats;
};

// Default serial range dispatcher for standalone callers/tests.
struct SerialParallelFor_t {
	template <typename Fn>
	void operator()( int count, Fn &&fn ) const {
		if ( count > 0 ) {
			fn( 0, count );
		}
	}
};

// Executes the full REN-29 pipeline on a batch of eligible transparent/BSE
// primitives:
//   Phase 1: World -> clip projection, near-plane clipping, frustum culling,
//            exact screen AABB & tile grid range (parallelizable).
//   Phase 2: Global deterministic back-to-front depth sort across all emitters.
//   Phase 3: Per-tile fixed ring-buffer overdraw capping (separate absorbing
//            and emissive rings, small-particle exemption, optional transmittance
//            early-drop).
//   Phase 4: Disjoint 2D maximal surviving-rectangle decomposition, watertight
//            homogeneous clip-space clipping, dual-stream run coalescing, and
//            exclusive prefix-sum vertex/index compaction (parallel scatter).
template <typename ParallelForFn = SerialParallelFor_t>
inline void BuildTransparencyBatches(
		const InputPrimitive_t *inputs,
		int inputCount,
		const float worldViewMatrix[16],
		const float worldViewProjMatrix[16],
		const BatchConfig_t &rawConfig,
		TransparencyBatchWorkspace_t &ws,
		ParallelForFn &&parallelFor = SerialParallelFor_t() ) {
	ws.outVerts.clear();
	ws.outAbsorbingIndexes.clear();
	ws.outEmissiveIndexes.clear();
	ws.outRuns.clear();
	std::memset( &ws.stats, 0, sizeof( ws.stats ) );

	if ( inputs == nullptr || inputCount <= 0
			|| ( !rawConfig.enableBatching && !rawConfig.enableOverdrawCap )
			|| rawConfig.viewportWidth <= 0 || rawConfig.viewportHeight <= 0 ) {
		return;
	}

	BatchConfig_t cfg = rawConfig;
	cfg.tileSize = detail::ClampI( cfg.tileSize > 0 ? cfg.tileSize : 64, 16, 256 );
	cfg.maxLayersPerTile = detail::ClampI( cfg.maxLayersPerTile > 0 ? cfg.maxLayersPerTile : 8, 1, MAX_LAYERS_CAP );
	cfg.minTileCoverage = detail::ClampF( cfg.minTileCoverage, 0.0f, 1.0f );
	cfg.opacityCutoff = detail::ClampF( cfg.opacityCutoff, 0.50f, 1.0f );
	if ( cfg.parallelThreshold <= 0 ) {
		cfg.parallelThreshold = 256;
	}

	const int tilesX = detail::ClampI( ( cfg.viewportWidth + cfg.tileSize - 1 ) / cfg.tileSize, 1, MAX_TILES_X );
	const int tilesY = detail::ClampI( ( cfg.viewportHeight + cfg.tileSize - 1 ) / cfg.tileSize, 1, MAX_TILES_Y );
	const int numTiles = tilesX * tilesY;
	const float tileNdcW = 2.0f / static_cast<float>( tilesX );
	const float tileNdcH = 2.0f / static_cast<float>( tilesY );
	const float tileNdcArea = tileNdcW * tileNdcH;
	const float actualTileW = static_cast<float>( cfg.viewportWidth ) / static_cast<float>( tilesX );
	const float actualTileH = static_cast<float>( cfg.viewportHeight ) / static_cast<float>( tilesY );
	const float tileAreaPx = actualTileW * actualTileH;
	const float smallExemptAreaPx = tileAreaPx * cfg.minTileCoverage * 0.25f;
	const float halfW = 0.5f * static_cast<float>( cfg.viewportWidth );
	const float halfH = 0.5f * static_cast<float>( cfg.viewportHeight );

	ws.stats.tilesX = tilesX;
	ws.stats.tilesY = tilesY;
	ws.stats.tileSize = cfg.tileSize;
	ws.stats.maxLayersPerTile = cfg.maxLayersPerTile;
	ws.stats.inputPrims = inputCount;

	// -------------------------------------------------------------------------
	// Phase 1: Project xyz to clip space, near-plane clip only if straddling,
	//          frustum cull, exact viewport area & tile grid bounds (parallel).
	// -------------------------------------------------------------------------
	ws.prepared.resize( static_cast<size_t>( inputCount ) );
	const float mvp0 = worldViewProjMatrix[0], mvp1 = worldViewProjMatrix[1], mvp2 = worldViewProjMatrix[2], mvp3 = worldViewProjMatrix[3];
	const float mvp4 = worldViewProjMatrix[4], mvp5 = worldViewProjMatrix[5], mvp6 = worldViewProjMatrix[6], mvp7 = worldViewProjMatrix[7];
	const float mvp8 = worldViewProjMatrix[8], mvp9 = worldViewProjMatrix[9], mvp10 = worldViewProjMatrix[10], mvp11 = worldViewProjMatrix[11];
	const float mvp12 = worldViewProjMatrix[12], mvp13 = worldViewProjMatrix[13], mvp14 = worldViewProjMatrix[14], mvp15 = worldViewProjMatrix[15];
	const float mv2 = worldViewMatrix[2], mv6 = worldViewMatrix[6], mv10 = worldViewMatrix[10], mv14 = worldViewMatrix[14];

	auto prepWorker = [&]( int begin, int end ) {
		for ( int i = begin; i < end; ++i ) {
			const InputPrimitive_t &src = inputs[i];
			detail::PreparedPrim_t &dst = ws.prepared[static_cast<size_t>( i )];
			dst.inputIndex = static_cast<uint32_t>( i );
			dst.stateKey = src.stateKey;
			dst.stateIndex = src.stateIndex;
			dst.sourceSurfIndex = src.sourceSurfIndex;
			dst.sourcePrimIndex = src.sourcePrimIndex;
			dst.touchedTileCount = 0;
			dst.survivingTileCount = 0;
			dst.maskOffset = 0;
			dst.viewDepth = 0.0f;
			dst.avgAlpha = detail::ClampF( src.avgAlpha, 0.0f, 1.0f );
			dst.uncappedAreaPx = 0.0f;
			dst.tileMinX = 0;
			dst.tileMaxX = -1;
			dst.tileMinY = 0;
			dst.tileMaxY = -1;
			dst.stream = src.stream;
			dst.fadeMode = src.fadeMode;
			dst.origVertCount = ( src.vertCount == 4 ) ? 4u : 3u;
			dst.nearClipCount = 0;
			dst.flags = 0u;

			detail::ClipPos_t rawPos[4];
			float depthSum = 0.0f;
			bool finiteOk = true;
			bool allInFront = true;
			bool anyInFront = false;
			for ( int v = 0; v < static_cast<int>( dst.origVertCount ); ++v ) {
				const float x = src.verts[v].xyz[0];
				const float y = src.verts[v].xyz[1];
				const float z = src.verts[v].xyz[2];
				const float cx = mvp0 * x + mvp4 * y + mvp8 * z + mvp12;
				const float cy = mvp1 * x + mvp5 * y + mvp9 * z + mvp13;
				const float cz = mvp2 * x + mvp6 * y + mvp10 * z + mvp14;
				const float cw = mvp3 * x + mvp7 * y + mvp11 * z + mvp15;
				const float depth = -( mv2 * x + mv6 * y + mv10 * z + mv14 );
				if ( !std::isfinite( cx ) || !std::isfinite( cy ) || !std::isfinite( cz )
						|| !std::isfinite( cw ) || !std::isfinite( depth ) ) {
					finiteOk = false;
					break;
				}
				const bool vInFront = ( ( cz + cw ) >= 0.0f && cw >= 1e-4f );
				allInFront = allInFront && vInFront;
				anyInFront = anyInFront || vInFront;
				depthSum += depth;
				rawPos[v].clip[0] = cx;
				rawPos[v].clip[1] = cy;
				rawPos[v].clip[2] = cz;
				rawPos[v].clip[3] = cw;
				rawPos[v].depth = depth;
			}
			if ( !finiteOk || !anyInFront ) {
				continue;
			}

			int nearCount = 0;
			float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
			if ( allInFront ) {
				nearCount = static_cast<int>( dst.origVertCount );
				dst.viewDepth = detail::MaxF( 1e-3f, depthSum / static_cast<float>( nearCount ) );
				for ( int v = 0; v < nearCount; ++v ) {
					const float invW = 1.0f / rawPos[v].clip[3];
					const float nx = rawPos[v].clip[0] * invW;
					const float ny = rawPos[v].clip[1] * invW;
					dst.polyNdcX[v] = nx;
					dst.polyNdcY[v] = ny;
					minX = detail::MinF( minX, nx );
					maxX = detail::MaxF( maxX, nx );
					minY = detail::MinF( minY, ny );
					maxY = detail::MaxF( maxY, ny );
				}
			} else {
				detail::ClipPos_t clippedPos[MAX_CLIP_POLY_VERTS];
				nearCount = detail::ClipPosNear( rawPos, static_cast<int>( dst.origVertCount ), clippedPos );
				if ( nearCount < 3 ) {
					continue;
				}
				if ( nearCount > 6 ) {
					nearCount = 6;
				}
				dst.flags |= detail::PRIM_FLAG_NEAR_STRADDLE;
				float clippedDepthSum = 0.0f;
				for ( int v = 0; v < nearCount; ++v ) {
					const float invW = 1.0f / clippedPos[v].clip[3];
					const float nx = clippedPos[v].clip[0] * invW;
					const float ny = clippedPos[v].clip[1] * invW;
					dst.polyNdcX[v] = nx;
					dst.polyNdcY[v] = ny;
					minX = detail::MinF( minX, nx );
					maxX = detail::MaxF( maxX, nx );
					minY = detail::MinF( minY, ny );
					maxY = detail::MaxF( maxY, ny );
					clippedDepthSum += ( clippedPos[v].depth > 0.0f ) ? clippedPos[v].depth : clippedPos[v].clip[3];
				}
				dst.viewDepth = detail::MaxF( 1e-3f, clippedDepthSum / static_cast<float>( nearCount ) );
			}
			dst.nearClipCount = static_cast<uint8_t>( nearCount );

			if ( maxX < -1.0f || minX > 1.0f || maxY < -1.0f || minY > 1.0f ) {
				continue;
			}

			const float clampMinX = detail::ClampF( minX, -1.0f, 1.0f );
			const float clampMaxX = detail::ClampF( maxX, -1.0f, 1.0f );
			const float clampMinY = detail::ClampF( minY, -1.0f, 1.0f );
			const float clampMaxY = detail::ClampF( maxY, -1.0f, 1.0f );
			if ( clampMaxX <= clampMinX || clampMaxY <= clampMinY ) {
				continue;
			}

			float signedArea2Ndc = 0.0f;
			for ( int v = 0; v < nearCount; ++v ) {
				const int vn = ( v + 1 < nearCount ) ? ( v + 1 ) : 0;
				signedArea2Ndc += dst.polyNdcX[v] * dst.polyNdcY[vn] - dst.polyNdcX[vn] * dst.polyNdcY[v];
			}
			const float polyAreaNdc = 0.5f * std::fabs( signedArea2Ndc );
			float areaPx = 0.0f;
			if ( minX >= -1.0f && maxX <= 1.0f && minY >= -1.0f && maxY <= 1.0f ) {
				areaPx = polyAreaNdc * halfW * halfH;
			} else {
				const float clipAreaNdc = detail::ComputePolyTileOverlapAreaNdc(
					dst.polyNdcX, dst.polyNdcY, nearCount, -1.0f, 1.0f, -1.0f, 1.0f );
				areaPx = clipAreaNdc * halfW * halfH;
			}
			if ( areaPx <= 0.01f ) {
				continue;
			}
			dst.uncappedAreaPx = areaPx;
			dst.ndcMinX = clampMinX;
			dst.ndcMaxX = clampMaxX;
			dst.ndcMinY = clampMinY;
			dst.ndcMaxY = clampMaxY;

			// Screen-aligned billboards (area >= 88% of NDC AABB) use O(1) AABB tile overlap;
			// oblique/rotated quads precompute exact inward 2D SAT half-space edges.
			const float aabbAreaNdc = ( maxX - minX ) * ( maxY - minY );
			if ( aabbAreaNdc > 1e-9f && polyAreaNdc >= 0.88f * aabbAreaNdc ) {
				dst.flags |= detail::PRIM_FLAG_FAST_AABB;
			} else {
				const float orient = ( signedArea2Ndc >= 0.0f ) ? 1.0f : -1.0f;
				for ( int e = 0; e < nearCount; ++e ) {
					const int en = ( e + 1 < nearCount ) ? ( e + 1 ) : 0;
					const float ex = dst.polyNdcX[en] - dst.polyNdcX[e];
					const float ey = dst.polyNdcY[en] - dst.polyNdcY[e];
					const float nx = -ey * orient;
					const float ny = ex * orient;
					dst.edgeNx[e] = nx;
					dst.edgeNy[e] = ny;
					dst.edgeC[e] = -( nx * dst.polyNdcX[e] + ny * dst.polyNdcY[e] );
				}
			}

			const int tx0 = detail::ClampI( static_cast<int>( std::floor( ( clampMinX + 1.0f ) * 0.5f * static_cast<float>( tilesX ) ) ), 0, tilesX - 1 );
			const int tx1 = detail::ClampI( static_cast<int>( std::ceil( ( clampMaxX + 1.0f ) * 0.5f * static_cast<float>( tilesX ) ) ) - 1, tx0, tilesX - 1 );
			const int ty0 = detail::ClampI( static_cast<int>( std::floor( ( clampMinY + 1.0f ) * 0.5f * static_cast<float>( tilesY ) ) ), 0, tilesY - 1 );
			const int ty1 = detail::ClampI( static_cast<int>( std::ceil( ( clampMaxY + 1.0f ) * 0.5f * static_cast<float>( tilesY ) ) ) - 1, ty0, tilesY - 1 );

			dst.tileMinX = static_cast<int16_t>( tx0 );
			dst.tileMaxX = static_cast<int16_t>( tx1 );
			dst.tileMinY = static_cast<int16_t>( ty0 );
			dst.tileMaxY = static_cast<int16_t>( ty1 );
			dst.flags |= detail::PRIM_FLAG_VISIBLE;
		}
	};

	if ( inputCount >= cfg.parallelThreshold ) {
		parallelFor( inputCount, prepWorker );
	} else {
		prepWorker( 0, inputCount );
	}

	// -------------------------------------------------------------------------
	// Phase 2: Gather visible primitives & deterministic back-to-front sort
	// -------------------------------------------------------------------------
	ws.sortKeys.clear();
	ws.sortKeys.reserve( static_cast<size_t>( inputCount ) );
	double totalUncappedPixels = 0.0;
	for ( int i = 0; i < inputCount; ++i ) {
		const detail::PreparedPrim_t &pr = ws.prepared[static_cast<size_t>( i )];
		if ( ( pr.flags & detail::PRIM_FLAG_VISIBLE ) != 0u ) {
			ws.sortKeys.push_back( { pr.viewDepth, static_cast<uint32_t>( i ) } );
			totalUncappedPixels += static_cast<double>( pr.uncappedAreaPx );
		} else {
			ws.stats.culledOffscreenPrims++;
		}
	}
	ws.stats.uncappedScreenPixels = totalUncappedPixels;

	const int visCount = static_cast<int>( ws.sortKeys.size() );
	if ( visCount == 0 ) {
		return;
	}

	std::sort( ws.sortKeys.begin(), ws.sortKeys.end(), [&]( const detail::SortKey_t &a, const detail::SortKey_t &b ) {
		if ( a.viewDepth != b.viewDepth ) {
			return a.viewDepth > b.viewDepth; // Strictly farthest -> nearest (back-to-front)
		}
		const detail::PreparedPrim_t &pa = ws.prepared[a.primIndex];
		const detail::PreparedPrim_t &pb = ws.prepared[b.primIndex];
		if ( pa.sourceSurfIndex != pb.sourceSurfIndex ) {
			return pa.sourceSurfIndex < pb.sourceSurfIndex;
		}
		return pa.sourcePrimIndex < pb.sourcePrimIndex;
	} );
	ws.sortedOrder.resize( static_cast<size_t>( visCount ) );
	for ( int i = 0; i < visCount; ++i ) {
		ws.sortedOrder[static_cast<size_t>( i )] = ws.sortKeys[static_cast<size_t>( i )].primIndex;
	}

	// -------------------------------------------------------------------------
	// Phase 3: Screen-tile fixed ring-buffer overdraw capping
	// -------------------------------------------------------------------------
	ws.tileRawHeat.assign( static_cast<size_t>( numTiles ), 0u );
	ws.tileCappedHeat.assign( static_cast<size_t>( numTiles ), 0u );

	if ( cfg.enableOverdrawCap ) {
		const int K = cfg.maxLayersPerTile;
		const size_t ringTotal = static_cast<size_t>( numTiles ) * static_cast<size_t>( K );
		for ( int s = 0; s < 2; ++s ) {
			ws.tileHeaders[s].assign( static_cast<size_t>( numTiles ), { 0u, 0u, 0u, 0u } );
			ws.tileRingEntries[s].resize( ringTotal );
		}
		// Only allocate arrays actually consumed during ring readback.
		ws.tileRingCov[STREAM_ABSORBING].resize( ringTotal );
		ws.tileRingDepths[STREAM_EMISSIVE].resize( ringTotal );
		ws.tileAbsorbOpaqueDepth.assign( static_cast<size_t>( numTiles ), -1.0f );

		// Assign flat per-primitive surviving/touched mask slices (zero per-prim alloc).
		uint32_t totalMaskBytes = 0;
		for ( int sIdx = 0; sIdx < visCount; ++sIdx ) {
			detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[static_cast<size_t>( sIdx )]];
			const uint32_t bw = static_cast<uint32_t>( p.tileMaxX - p.tileMinX + 1 );
			const uint32_t bh = static_cast<uint32_t>( p.tileMaxY - p.tileMinY + 1 );
			p.maskOffset = totalMaskBytes;
			totalMaskBytes += bw * bh;
		}
		ws.touchMask.assign( totalMaskBytes, 0u );
		ws.survMask.assign( totalMaskBytes, 0u );

		// Phase 3A (parallel): Compute per-primitive exact SAT tile coverage masks.
		const float invTileNdcArea = 1.0f / tileNdcArea;
		auto touchMaskWorker = [&]( int begin, int end ) {
			for ( int sIdx = begin; sIdx < end; ++sIdx ) {
				detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[static_cast<size_t>( sIdx )]];
				const int bw = static_cast<int>( p.tileMaxX - p.tileMinX + 1 );
				const int nc = static_cast<int>( p.nearClipCount );
				const bool mayBeExemptSmall = ( cfg.minTileCoverage > 0.0f )
					&& ( p.uncappedAreaPx < smallExemptAreaPx );
				float maxTileCov = 0.0f;
				uint32_t touched = 0;

				if ( ( p.flags & detail::PRIM_FLAG_FAST_AABB ) != 0u ) {
					for ( int ty = p.tileMinY; ty <= p.tileMaxY; ++ty ) {
						const float tMinY = -1.0f + static_cast<float>( ty ) * tileNdcH;
						const float tMaxY = tMinY + tileNdcH;
						const float oy = detail::MinF( tMaxY, p.ndcMaxY ) - detail::MaxF( tMinY, p.ndcMinY );
						if ( oy <= 1e-7f ) {
							continue;
						}
						const uint32_t rowBase = p.maskOffset + static_cast<uint32_t>( ( ty - p.tileMinY ) * bw );
						for ( int tx = p.tileMinX; tx <= p.tileMaxX; ++tx ) {
							const float tMinX = -1.0f + static_cast<float>( tx ) * tileNdcW;
							const float tMaxX = tMinX + tileNdcW;
							const float ox = detail::MinF( tMaxX, p.ndcMaxX ) - detail::MaxF( tMinX, p.ndcMinX );
							if ( ox <= 1e-7f ) {
								continue;
							}
							const float cov = detail::ClampF( ( ox * oy ) * invTileNdcArea, 0.0f, 1.0f );
							if ( mayBeExemptSmall && cov > maxTileCov ) {
								maxTileCov = cov;
							}
							ws.touchMask[rowBase + static_cast<uint32_t>( tx - p.tileMinX )] =
								static_cast<uint8_t>( detail::ClampI( static_cast<int>( cov * 255.0f + 0.5f ), 1, 255 ) );
							touched++;
						}
					}
				} else {
					float edgePosXStep[6];
					float edgeNegXStep[6];
					for ( int e = 0; e < nc; ++e ) {
						const float nx = p.edgeNx[e];
						edgePosXStep[e] = ( nx >= 0.0f ) ? nx * tileNdcW : 0.0f;
						edgeNegXStep[e] = ( nx < 0.0f ) ? nx * tileNdcW : 0.0f;
					}
					for ( int ty = p.tileMinY; ty <= p.tileMaxY; ++ty ) {
						const float tMinY = -1.0f + static_cast<float>( ty ) * tileNdcH;
						const float tMaxY = tMinY + tileNdcH;
						const float oy = detail::MinF( tMaxY, p.ndcMaxY ) - detail::MaxF( tMinY, p.ndcMinY );
						if ( oy <= 1e-7f ) {
							continue;
						}
						float yMaxC[6];
						float yMinC[6];
						for ( int e = 0; e < nc; ++e ) {
							const float ny = p.edgeNy[e];
							const float c = p.edgeC[e];
							yMaxC[e] = ny * ( ( ny >= 0.0f ) ? tMaxY : tMinY ) + c;
							yMinC[e] = ny * ( ( ny >= 0.0f ) ? tMinY : tMaxY ) + c;
						}
						const uint32_t rowBase = p.maskOffset + static_cast<uint32_t>( ( ty - p.tileMinY ) * bw );
						const float oyInvArea = oy * invTileNdcArea;
						for ( int tx = p.tileMinX; tx <= p.tileMaxX; ++tx ) {
							const float tMinX = -1.0f + static_cast<float>( tx ) * tileNdcW;
							const float tMaxX = tMinX + tileNdcW;
							const float ox = detail::MinF( tMaxX, p.ndcMaxX ) - detail::MaxF( tMinX, p.ndcMinX );
							if ( ox <= 1e-7f ) {
								continue;
							}

							// Exact 2D convex-polygon vs AABB SAT test using hoisted Y terms (zero divisions).
							bool outside = false;
							bool allInside = true;
							for ( int e = 0; e < nc; ++e ) {
								const float nx = p.edgeNx[e];
								const float xBase = nx * tMinX;
								const float maxD = xBase + edgePosXStep[e] + yMaxC[e];
								if ( maxD <= 1e-7f ) {
									outside = true;
									break;
								}
								if ( allInside ) {
									const float minD = xBase + edgeNegXStep[e] + yMinC[e];
									if ( minD < 0.0f ) {
										allInside = false;
									}
								}
							}
							if ( outside ) {
								continue;
							}
							float cov = 1.0f;
							if ( !allInside ) {
								if ( mayBeExemptSmall ) {
									const float overlapNdc = detail::ComputePolyTileOverlapAreaNdc(
										p.polyNdcX, p.polyNdcY, nc, tMinX, tMaxX, tMinY, tMaxY );
									if ( overlapNdc <= 1e-9f ) {
										continue;
									}
									cov = detail::ClampF( overlapNdc * invTileNdcArea, 0.0f, 1.0f );
								} else {
									cov = detail::ClampF( ox * oyInvArea * 0.55f, 0.05f, 1.0f );
								}
							}
							if ( mayBeExemptSmall && cov > maxTileCov ) {
								maxTileCov = cov;
							}
							ws.touchMask[rowBase + static_cast<uint32_t>( tx - p.tileMinX )] =
								static_cast<uint8_t>( detail::ClampI( static_cast<int>( cov * 255.0f + 0.5f ), 1, 255 ) );
							touched++;
						}
					}
				}

				p.touchedTileCount = touched;
				if ( touched > 0u && mayBeExemptSmall && maxTileCov < cfg.minTileCoverage ) {
					p.flags |= detail::PRIM_FLAG_EXEMPT_SMALL;
				}
			}
		};

		const int touchParThreshold = ( cfg.parallelThreshold < 64 ) ? cfg.parallelThreshold : 64;
		if ( visCount >= touchParThreshold ) {
			parallelFor( visCount, touchMaskWorker );
		} else {
			touchMaskWorker( 0, visCount );
		}

		// Phase 3B (sequential integer ring push): Push sorted primitives back-to-front
		// into fixed-capacity per-tile ring buffers in O(1) per touched tile (zero modulo).
		const uint32_t kU32 = static_cast<uint32_t>( K );
		detail::TileRingHeader_t *absHdrs = ws.tileHeaders[STREAM_ABSORBING].data();
		detail::TileRingHeader_t *emHdrs = ws.tileHeaders[STREAM_EMISSIVE].data();
		uint32_t *absEntries = ws.tileRingEntries[STREAM_ABSORBING].data();
		uint32_t *emEntries = ws.tileRingEntries[STREAM_EMISSIVE].data();
		float *absCovs = ws.tileRingCov[STREAM_ABSORBING].data();
		float *emDepths = ws.tileRingDepths[STREAM_EMISSIVE].data();
		const uint8_t *touchData = ws.touchMask.data();
		uint8_t *survData = ws.survMask.data();

		for ( int sIdx = 0; sIdx < visCount; ++sIdx ) {
			detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[static_cast<size_t>( sIdx )]];
			if ( p.touchedTileCount == 0u ) {
				p.flags &= ~detail::PRIM_FLAG_VISIBLE;
				ws.stats.culledOffscreenPrims++;
				continue;
			}
			const int bw = static_cast<int>( p.tileMaxX - p.tileMinX + 1 );
			const int tx0 = static_cast<int>( p.tileMinX );
			const int tx1 = static_cast<int>( p.tileMaxX );
			const int ty0 = static_cast<int>( p.tileMinY );
			const int ty1 = static_cast<int>( p.tileMaxY );

			if ( ( p.flags & detail::PRIM_FLAG_EXEMPT_SMALL ) != 0u ) {
				ws.stats.exemptSmallPrims++;
				p.survivingTileCount = p.touchedTileCount;
				detail::TileRingHeader_t *hdrs = ( p.stream == STREAM_ABSORBING ) ? absHdrs : emHdrs;
				for ( int ty = ty0; ty <= ty1; ++ty ) {
					const uint32_t rowBase = p.maskOffset + static_cast<uint32_t>( ( ty - ty0 ) * bw );
					const int tileRow = ty * tilesX;
					for ( int tx = tx0; tx <= tx1; ++tx ) {
						const uint32_t localIdx = rowBase + static_cast<uint32_t>( tx - tx0 );
						if ( touchData[localIdx] != 0u ) {
							survData[localIdx] = 1u;
							hdrs[tileRow + tx].rawTouches++;
						}
					}
				}
				continue;
			}

			if ( p.stream == STREAM_ABSORBING ) {
				for ( int ty = ty0; ty <= ty1; ++ty ) {
					const uint32_t rowBase = p.maskOffset + static_cast<uint32_t>( ( ty - ty0 ) * bw );
					const int tileRow = ty * tilesX;
					for ( int tx = tx0; tx <= tx1; ++tx ) {
						const uint8_t covByte = touchData[rowBase + static_cast<uint32_t>( tx - tx0 )];
						if ( covByte == 0u ) {
							continue;
						}
						const int tileIdx = tileRow + tx;
						detail::TileRingHeader_t &hdr = absHdrs[tileIdx];
						const uint32_t ringSlot = static_cast<uint32_t>( tileIdx ) * kU32 + hdr.writeCursor;
						absEntries[ringSlot] = static_cast<uint32_t>( sIdx );
						absCovs[ringSlot] = static_cast<float>( covByte ) * ( 1.0f / 255.0f );
						hdr.writeCount++;
						hdr.rawTouches++;
						if ( ++hdr.writeCursor == kU32 ) {
							hdr.writeCursor = 0u;
						}
					}
				}
			} else {
				const float pDepth = p.viewDepth;
				for ( int ty = ty0; ty <= ty1; ++ty ) {
					const uint32_t rowBase = p.maskOffset + static_cast<uint32_t>( ( ty - ty0 ) * bw );
					const int tileRow = ty * tilesX;
					for ( int tx = tx0; tx <= tx1; ++tx ) {
						if ( touchData[rowBase + static_cast<uint32_t>( tx - tx0 )] == 0u ) {
							continue;
						}
						const int tileIdx = tileRow + tx;
						detail::TileRingHeader_t &hdr = emHdrs[tileIdx];
						const uint32_t ringSlot = static_cast<uint32_t>( tileIdx ) * kU32 + hdr.writeCursor;
						emEntries[ringSlot] = static_cast<uint32_t>( sIdx );
						emDepths[ringSlot] = pDepth;
						hdr.writeCount++;
						hdr.rawTouches++;
						if ( ++hdr.writeCursor == kU32 ) {
							hdr.writeCursor = 0u;
						}
					}
				}
			}
		}

		// Read back surviving top-K nearest layers per tile from each fixed ring buffer.
		const int minKeepBeforeOpacityCutoff = ( K < 4 ) ? K : 4;
		for ( int tileIdx = 0; tileIdx < numTiles; ++tileIdx ) {
			const int tx = tileIdx % tilesX;
			const int ty = tileIdx / tilesX;
			const uint32_t baseSlot = static_cast<uint32_t>( tileIdx ) * kU32;

			uint32_t tileRawTotal = 0;
			uint32_t tileKeptTotal = 0;
			bool tileWasCapped = false;

			// 1. Absorbing stream: walk nearest -> farthest through the ring buffer,
			//    retaining up to K layers and optionally stopping early once conservative
			//    nearer opacity saturates opacityCutoff.
			{
				detail::TileRingHeader_t &hdr = absHdrs[tileIdx];
				tileRawTotal += hdr.rawTouches;
				const uint32_t count = ( hdr.writeCount < kU32 ) ? hdr.writeCount : kU32;
				if ( hdr.writeCount > kU32 ) {
					tileWasCapped = true;
					ws.stats.droppedTileLayerSlots += static_cast<int>( hdr.writeCount - kU32 );
				}
				const uint32_t oldestIdx = ( hdr.writeCount > kU32 ) ? hdr.writeCursor : 0u;

				float transmittance = 1.0f;
				uint32_t kept = 0;
				for ( uint32_t back = 0; back < count; ++back ) {
					const uint32_t ringPos = ( oldestIdx + count - 1u - back ) % kU32;
					const uint32_t sIdx = absEntries[baseSlot + ringPos];
					const float cov = absCovs[baseSlot + ringPos];
					detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[sIdx]];

					if ( kept >= static_cast<uint32_t>( minKeepBeforeOpacityCutoff )
							&& cfg.opacityCutoff < 0.999f
							&& ( 1.0f - transmittance ) >= cfg.opacityCutoff ) {
						tileWasCapped = true;
						ws.stats.droppedTileLayerSlots += static_cast<int>( count - back );
						// Only occlude bright HDR emissives behind truly dense opaque soot
						// (>= 99% attenuation), never behind translucent smoke puffs.
						if ( transmittance <= 0.01f ) {
							ws.tileAbsorbOpaqueDepth[static_cast<size_t>( tileIdx )] = p.viewDepth;
						}
						break;
					}

					const int bw = static_cast<int>( p.tileMaxX - p.tileMinX + 1 );
					const uint32_t localIdx = p.maskOffset + static_cast<uint32_t>( ( ty - p.tileMinY ) * bw + ( tx - p.tileMinX ) );
					if ( survData[localIdx] == 0u ) {
						survData[localIdx] = 1u;
						p.survivingTileCount++;
					}
					kept++;

					// Conservative effective opacity (0.25x accounts for soft circular smoke sprite textures).
					const float effAlpha = detail::ClampF( p.avgAlpha * cov * 0.25f, 0.0f, 0.85f );
					transmittance *= ( 1.0f - effAlpha );
				}
				hdr.keptCount = kept;
				tileKeptTotal += kept;
			}

			// 2. Emissive stream: independent top-K ring buffer so foreground fire/sparks
			//    are never starved by smoke, while still capping dense additive explosions
			//    and dropping strictly occluded distant layers behind opaque soot walls.
			{
				detail::TileRingHeader_t &hdr = emHdrs[tileIdx];
				tileRawTotal += hdr.rawTouches;
				const uint32_t count = ( hdr.writeCount < kU32 ) ? hdr.writeCount : kU32;
				if ( hdr.writeCount > kU32 ) {
					tileWasCapped = true;
					ws.stats.droppedTileLayerSlots += static_cast<int>( hdr.writeCount - kU32 );
				}
				const uint32_t oldestIdx = ( hdr.writeCount > kU32 ) ? hdr.writeCursor : 0u;
				const float opaqueDepth = ws.tileAbsorbOpaqueDepth[static_cast<size_t>( tileIdx )];

				uint32_t kept = 0;
				for ( uint32_t back = 0; back < count; ++back ) {
					const uint32_t ringPos = ( oldestIdx + count - 1u - back ) % kU32;
					const uint32_t sIdx = emEntries[baseSlot + ringPos];
					const float depth = emDepths[baseSlot + ringPos];
					if ( opaqueDepth > 0.0f && depth > opaqueDepth ) {
						tileWasCapped = true;
						ws.stats.droppedTileLayerSlots++;
						continue;
					}
					detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[sIdx]];
					const int bw = static_cast<int>( p.tileMaxX - p.tileMinX + 1 );
					const uint32_t localIdx = p.maskOffset + static_cast<uint32_t>( ( ty - p.tileMinY ) * bw + ( tx - p.tileMinX ) );
					if ( survData[localIdx] == 0u ) {
						survData[localIdx] = 1u;
						p.survivingTileCount++;
					}
					kept++;
				}
				hdr.keptCount = kept;
				tileKeptTotal += kept;
			}

			if ( tileWasCapped ) {
				ws.stats.cappedTiles++;
			}
			if ( static_cast<int>( tileRawTotal ) > ws.stats.peakTileLayers ) {
				ws.stats.peakTileLayers = static_cast<int>( tileRawTotal );
			}
			ws.tileRawHeat[static_cast<size_t>( tileIdx )] = static_cast<uint8_t>( detail::ClampI( static_cast<int>( tileRawTotal ), 0, 255 ) );
			ws.tileCappedHeat[static_cast<size_t>( tileIdx )] = static_cast<uint8_t>( detail::ClampI( static_cast<int>( tileKeptTotal ), 0, 255 ) );
		}
	} else {
		// Overdraw capping disabled: pure lossless cross-emitter sorting & batching.
		for ( int sIdx = 0; sIdx < visCount; ++sIdx ) {
			detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[static_cast<size_t>( sIdx )]];
			p.touchedTileCount = 1;
			p.survivingTileCount = 1;
			for ( int ty = p.tileMinY; ty <= p.tileMaxY; ++ty ) {
				const int rowBase = ty * tilesX;
				for ( int tx = p.tileMinX; tx <= p.tileMaxX; ++tx ) {
					const int tileIdx = rowBase + tx;
					if ( ws.tileRawHeat[static_cast<size_t>( tileIdx )] < 255u ) {
						ws.tileRawHeat[static_cast<size_t>( tileIdx )]++;
						ws.tileCappedHeat[static_cast<size_t>( tileIdx )]++;
					}
					if ( static_cast<int>( ws.tileRawHeat[static_cast<size_t>( tileIdx )] ) > ws.stats.peakTileLayers ) {
						ws.stats.peakTileLayers = static_cast<int>( ws.tileRawHeat[static_cast<size_t>( tileIdx )] );
					}
				}
			}
		}
	}

	// -------------------------------------------------------------------------
	// Phase 4A: Zero-seam eviction + bilinear-feathered 2D surviving-rect clip
	// -------------------------------------------------------------------------
	ws.clipSlices.assign( static_cast<size_t>( visCount ), { 0u, 0u, 0u, 0u, 0.0f, false } );
	ws.clipScratchVerts.clear();
	ws.clipScratchIndexes.clear();

	double totalEmittedPixels = 0.0;
	for ( int sIdx = 0; sIdx < visCount; ++sIdx ) {
		const detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[static_cast<size_t>( sIdx )]];
		if ( ( p.flags & detail::PRIM_FLAG_VISIBLE ) == 0u ) {
			continue;
		}
		detail::ClippedPrimSlice_t &slice = ws.clipSlices[static_cast<size_t>( sIdx )];
		if ( p.survivingTileCount == 0 ) {
			ws.stats.droppedPrims++;
			continue;
		}
		if ( !cfg.enableOverdrawCap || ( p.flags & detail::PRIM_FLAG_EXEMPT_SMALL ) != 0u
				|| p.survivingTileCount >= p.touchedTileCount ) {
			// Fast path: 100% survived -> emit original unclipped quad/tri directly!
			slice.scratchVertCount = p.origVertCount;
			slice.scratchIndexCount = ( p.origVertCount == 4 ) ? 6u : 3u;
			slice.emittedAreaPx = p.uncappedAreaPx;
			slice.wasClipped = false;
			ws.stats.survivingPrims++;
			totalEmittedPixels += static_cast<double>( p.uncappedAreaPx );
			continue;
		}

		// Compute coverage-weighted survival fraction across touched tiles.
		const int bw = static_cast<int>( p.tileMaxX - p.tileMinX + 1 );
		const int bh = static_cast<int>( p.tileMaxY - p.tileMinY + 1 );
		const uint8_t *tMask = &ws.touchMask[p.maskOffset];
		const uint8_t *sMask = &ws.survMask[p.maskOffset];
		uint32_t totalCovSum = 0;
		uint32_t survCovSum = 0;
		for ( int i = 0; i < bw * bh; ++i ) {
			if ( tMask[i] != 0u ) {
				totalCovSum += tMask[i];
				if ( sMask[i] != 0u ) {
					survCovSum += tMask[i];
				}
			}
		}
		const float survFrac = ( totalCovSum > 0u )
			? ( static_cast<float>( survCovSum ) / static_cast<float>( totalCovSum ) )
			: 0.0f;

		// Small/medium sprites (<= 16 tiles) and non-fadeable stages (SVC_IGNORE /
		// SVC_INVERSE_MODULATE) NEVER get razor-sliced on tile lines: drop whole when
		// majority-buried, keep whole intact when majority-visible.
		if ( p.touchedTileCount <= 16u || p.fadeMode == FADE_NONE ) {
			if ( survFrac < 0.50f ) {
				ws.stats.droppedPrims++;
				continue;
			}
			slice.scratchVertCount = p.origVertCount;
			slice.scratchIndexCount = ( p.origVertCount == 4 ) ? 6u : 3u;
			slice.emittedAreaPx = p.uncappedAreaPx;
			slice.wasClipped = false;
			ws.stats.survivingPrims++;
			totalEmittedPixels += static_cast<double>( p.uncappedAreaPx );
			continue;
		}

		// Large screen-spanning clouds (> 16 tiles) that are mostly buried behind K
		// closer layers drop whole cleanly (no blocky staircase remnants).
		if ( survFrac < 0.45f ) {
			ws.stats.droppedPrims++;
			continue;
		}

		// Reconstruct full ClipVert_t polygon on-demand ONLY for the tiny subset
		// of large clouds entering feathered clipping.
		detail::ClipVert_t rawClipVerts[4];
		detail::ClipVert_t nearVertsBuf[MAX_CLIP_POLY_VERTS];
		const InputPrimitive_t &inp = inputs[p.inputIndex];
		for ( int v = 0; v < static_cast<int>( p.origVertCount ); ++v ) {
			const BatchVertex_t &bv = inp.verts[v];
			const float x = bv.xyz[0], y = bv.xyz[1], z = bv.xyz[2];
			detail::ClipVert_t &cv = rawClipVerts[v];
			cv.clip[0] = mvp0 * x + mvp4 * y + mvp8 * z + mvp12;
			cv.clip[1] = mvp1 * x + mvp5 * y + mvp9 * z + mvp13;
			cv.clip[2] = mvp2 * x + mvp6 * y + mvp10 * z + mvp14;
			cv.clip[3] = mvp3 * x + mvp7 * y + mvp11 * z + mvp15;
			cv.xyz[0] = x; cv.xyz[1] = y; cv.xyz[2] = z;
			cv.st[0] = bv.st[0]; cv.st[1] = bv.st[1];
			cv.normal[0] = bv.normal[0]; cv.normal[1] = bv.normal[1]; cv.normal[2] = bv.normal[2];
			cv.tangent0[0] = bv.tangent0[0]; cv.tangent0[1] = bv.tangent0[1]; cv.tangent0[2] = bv.tangent0[2];
			cv.tangent1[0] = bv.tangent1[0]; cv.tangent1[1] = bv.tangent1[1]; cv.tangent1[2] = bv.tangent1[2];
			cv.color[0] = static_cast<float>( bv.color[0] );
			cv.color[1] = static_cast<float>( bv.color[1] );
			cv.color[2] = static_cast<float>( bv.color[2] );
			cv.color[3] = static_cast<float>( bv.color[3] );
		}
		const detail::ClipVert_t *nearPolyVerts = rawClipVerts;
		int nearPolyCount = static_cast<int>( p.origVertCount );
		if ( ( p.flags & detail::PRIM_FLAG_NEAR_STRADDLE ) != 0u ) {
			nearPolyCount = detail::ClipPolygonNear( rawClipVerts, nearPolyCount, nearVertsBuf );
			if ( nearPolyCount < 3 ) {
				ws.stats.droppedPrims++;
				continue;
			}
			nearPolyVerts = nearVertsBuf;
		}

		// Large partially occluded cloud (>= 45% visible):
		// Build a C0-continuous bilinear corner-weight field W(gx, gy) in {0, 1}:
		//   W(gx, gy) = 0 if ANY adjacent tile touching corner (gx, gy) was evicted
		//                 (tMask != 0 && sMask == 0), else 1.
		// Interior surviving tiles (all 4 corners = 1) merge into maximal 2D rectangles
		// at 100% full color/alpha; 1-tile border tiles smoothly feather 1 -> 0 to the
		// evicted boundary so zero hard tile seams appear and zero triangles enter evicted tiles!
		const int gw = bw + 1;
		const int gh = bh + 1;
		ws.featherCornerWeights.assign( static_cast<size_t>( gw * gh ), 1u );
		for ( int ry = 0; ry < bh; ++ry ) {
			for ( int rx = 0; rx < bw; ++rx ) {
				const int cell = ry * bw + rx;
				if ( tMask[cell] != 0u && sMask[cell] == 0u ) {
					ws.featherCornerWeights[static_cast<size_t>( ry * gw + rx )] = 0u;
					ws.featherCornerWeights[static_cast<size_t>( ry * gw + rx + 1 )] = 0u;
					ws.featherCornerWeights[static_cast<size_t>( ( ry + 1 ) * gw + rx )] = 0u;
					ws.featherCornerWeights[static_cast<size_t>( ( ry + 1 ) * gw + rx + 1 )] = 0u;
				}
			}
		}

		// Classify surviving tiles: 1 = interior full-weight, 2 = border feather tile, 0 = skip.
		ws.featherTileClass.assign( static_cast<size_t>( bw * bh ), 0u );
		for ( int ry = 0; ry < bh; ++ry ) {
			for ( int rx = 0; rx < bw; ++rx ) {
				const int cell = ry * bw + rx;
				if ( sMask[cell] == 0u ) {
					continue;
				}
				const uint8_t w00 = ws.featherCornerWeights[static_cast<size_t>( ry * gw + rx )];
				const uint8_t w10 = ws.featherCornerWeights[static_cast<size_t>( ry * gw + rx + 1 )];
				const uint8_t w01 = ws.featherCornerWeights[static_cast<size_t>( ( ry + 1 ) * gw + rx )];
				const uint8_t w11 = ws.featherCornerWeights[static_cast<size_t>( ( ry + 1 ) * gw + rx + 1 )];
				const int wSum = w00 + w10 + w01 + w11;
				if ( wSum == 4 ) {
					ws.featherTileClass[static_cast<size_t>( cell )] = 1u;
				} else if ( wSum > 0 ) {
					ws.featherTileClass[static_cast<size_t>( cell )] = 2u;
				}
			}
		}

		slice.scratchVertOffset = static_cast<uint32_t>( ws.clipScratchVerts.size() );
		slice.scratchIndexOffset = static_cast<uint32_t>( ws.clipScratchIndexes.size() );
		slice.wasClipped = true;

		float clippedAreaPx = 0.0f;
		uint32_t localVertCount = 0;
		uint32_t localIndexCount = 0;
		uint8_t *clsMask = ws.featherTileClass.data();

		// 1) Merge interior full-weight tiles (class == 1) into disjoint maximal 2D rects.
		for ( int ry = 0; ry < bh; ++ry ) {
			int rx = 0;
			while ( rx < bw ) {
				while ( rx < bw && clsMask[ry * bw + rx] != 1u ) {
					++rx;
				}
				if ( rx >= bw ) {
					break;
				}
				const int rx0 = rx;
				while ( rx < bw && clsMask[ry * bw + rx] == 1u ) {
					++rx;
				}
				const int rx1 = rx - 1;

				int ry1 = ry;
				while ( ry1 + 1 < bh ) {
					bool fullRow = true;
					for ( int x = rx0; x <= rx1; ++x ) {
						if ( clsMask[( ry1 + 1 ) * bw + x] != 1u ) {
							fullRow = false;
							break;
						}
					}
					if ( !fullRow ) {
						break;
					}
					++ry1;
				}
				for ( int y = ry; y <= ry1; ++y ) {
					for ( int x = rx0; x <= rx1; ++x ) {
						clsMask[y * bw + x] = 0u;
					}
				}

				const float rectMinX = -1.0f + static_cast<float>( p.tileMinX + rx0 ) * tileNdcW;
				const float rectMaxX = -1.0f + static_cast<float>( p.tileMinX + rx1 + 1 ) * tileNdcW;
				const float rectMinY = -1.0f + static_cast<float>( p.tileMinY + ry ) * tileNdcH;
				const float rectMaxY = -1.0f + static_cast<float>( p.tileMinY + ry1 + 1 ) * tileNdcH;

				detail::ClipVert_t clippedPoly[MAX_CLIP_POLY_VERTS];
				const int polyN = detail::ClipPolygonToNdcBox(
					nearPolyVerts, nearPolyCount,
					rectMinX, rectMaxX, rectMinY, rectMaxY, clippedPoly );
				if ( polyN < 3 ) {
					continue;
				}
				const float polyArea = detail::ComputePolygonScreenAreaPx( clippedPoly, polyN, halfW, halfH );
				if ( polyArea <= 0.01f ) {
					continue;
				}
				clippedAreaPx += polyArea;

				const uint32_t fanBase = localVertCount;
				for ( int v = 0; v < polyN; ++v ) {
					BatchVertex_t bv;
					detail::ClipVertToBatchVert( clippedPoly[v], bv );
					ws.clipScratchVerts.push_back( bv );
				}
				for ( int t = 1; t + 1 < polyN; ++t ) {
					ws.clipScratchIndexes.push_back( fanBase );
					ws.clipScratchIndexes.push_back( fanBase + static_cast<uint32_t>( t ) );
					ws.clipScratchIndexes.push_back( fanBase + static_cast<uint32_t>( t + 1 ) );
				}
				localVertCount += static_cast<uint32_t>( polyN );
				localIndexCount += static_cast<uint32_t>( ( polyN - 2 ) * 3 );
			}
		}

		// 2) Emit 1-tile C0-continuous bilinear-feathered border tiles (class == 2).
		//    Scale ONLY alpha for SRC_ALPHA blends (preventing w^2 dark halos on smoke)
		//    and ONLY RGB for ONE/ONE additive or screen blends.
		const bool fadeAlphaOnly = ( p.fadeMode == FADE_ALPHA )
			|| ( p.fadeMode == FADE_AUTO && p.stream == STREAM_ABSORBING );
		const float invTileW = 1.0f / tileNdcW;
		const float invTileH = 1.0f / tileNdcH;
		for ( int ry = 0; ry < bh; ++ry ) {
			for ( int rx = 0; rx < bw; ++rx ) {
				if ( clsMask[ry * bw + rx] != 2u ) {
					continue;
				}
				const float rectMinX = -1.0f + static_cast<float>( p.tileMinX + rx ) * tileNdcW;
				const float rectMaxX = rectMinX + tileNdcW;
				const float rectMinY = -1.0f + static_cast<float>( p.tileMinY + ry ) * tileNdcH;
				const float rectMaxY = rectMinY + tileNdcH;

				detail::ClipVert_t clippedPoly[MAX_CLIP_POLY_VERTS];
				const int polyN = detail::ClipPolygonToNdcBox(
					nearPolyVerts, nearPolyCount,
					rectMinX, rectMaxX, rectMinY, rectMaxY, clippedPoly );
				if ( polyN < 3 ) {
					continue;
				}
				const float polyArea = detail::ComputePolygonScreenAreaPx( clippedPoly, polyN, halfW, halfH );
				if ( polyArea <= 0.01f ) {
					continue;
				}
				clippedAreaPx += polyArea;

				const float w00 = static_cast<float>( ws.featherCornerWeights[static_cast<size_t>( ry * gw + rx )] );
				const float w10 = static_cast<float>( ws.featherCornerWeights[static_cast<size_t>( ry * gw + rx + 1 )] );
				const float w01 = static_cast<float>( ws.featherCornerWeights[static_cast<size_t>( ( ry + 1 ) * gw + rx )] );
				const float w11 = static_cast<float>( ws.featherCornerWeights[static_cast<size_t>( ( ry + 1 ) * gw + rx + 1 )] );

				const uint32_t fanBase = localVertCount;
				for ( int v = 0; v < polyN; ++v ) {
					const float invW = 1.0f / clippedPoly[v].clip[3];
					const float vx = clippedPoly[v].clip[0] * invW;
					const float vy = clippedPoly[v].clip[1] * invW;
					const float u = detail::ClampF( ( vx - rectMinX ) * invTileW, 0.0f, 1.0f );
					const float vf = detail::ClampF( ( vy - rectMinY ) * invTileH, 0.0f, 1.0f );
					const float w = ( 1.0f - u ) * ( 1.0f - vf ) * w00
						+ u * ( 1.0f - vf ) * w10
						+ ( 1.0f - u ) * vf * w01
						+ u * vf * w11;
					if ( fadeAlphaOnly ) {
						clippedPoly[v].color[3] *= w;
					} else {
						clippedPoly[v].color[0] *= w;
						clippedPoly[v].color[1] *= w;
						clippedPoly[v].color[2] *= w;
					}
					BatchVertex_t bv;
					detail::ClipVertToBatchVert( clippedPoly[v], bv );
					ws.clipScratchVerts.push_back( bv );
				}
				for ( int t = 1; t + 1 < polyN; ++t ) {
					ws.clipScratchIndexes.push_back( fanBase );
					ws.clipScratchIndexes.push_back( fanBase + static_cast<uint32_t>( t ) );
					ws.clipScratchIndexes.push_back( fanBase + static_cast<uint32_t>( t + 1 ) );
				}
				localVertCount += static_cast<uint32_t>( polyN );
				localIndexCount += static_cast<uint32_t>( ( polyN - 2 ) * 3 );
			}
		}

		slice.scratchVertCount = localVertCount;
		slice.scratchIndexCount = localIndexCount;
		slice.emittedAreaPx = clippedAreaPx;
		if ( localIndexCount > 0 ) {
			ws.stats.survivingPrims++;
			ws.stats.clippedPrims++;
			totalEmittedPixels += static_cast<double>( clippedAreaPx );
		} else {
			ws.stats.droppedPrims++;
		}
	}
	ws.stats.emittedScreenPixels = totalEmittedPixels;

	// -------------------------------------------------------------------------
	// Phase 4B: Physically exact screen-overlap-safe interleaved dual-stream
	//           batch scheduling + exclusive prefix sums
	// -------------------------------------------------------------------------
	// Emissive primitives commute with other emissives, while absorbing primitives
	// (alpha smoke/soot) do NOT commute with either overlapping different-material
	// absorbing primitives OR overlapping emissive primitives (foreground smoke MUST
	// attenuate background fireballs!). Open buckets flush lazily only when an
	// incoming overlapping primitive imposes a real depth dependency, giving maximum
	// cross-emitter batching with 100% physically accurate compositing order.
	ws.streamItems[STREAM_ABSORBING].clear();
	ws.streamItems[STREAM_EMISSIVE].clear();
	ws.schedNodes.clear();
	ws.schedNodes.reserve( static_cast<size_t>( visCount ) );
	ws.openBuckets.clear();
	ws.flushedRuns.clear();

	static constexpr uint32_t INVALID_NODE = 0xFFFFFFFFu;
	auto boxesOverlap = []( int16_t aMinX, int16_t aMaxX, int16_t aMinY, int16_t aMaxY,
			int16_t bMinX, int16_t bMaxX, int16_t bMinY, int16_t bMaxY ) -> bool {
		return !( aMaxX < bMinX || bMaxX < aMinX || aMaxY < bMinY || bMaxY < aMinY );
	};

	auto flushOpenBucket = [&]( size_t bIdx ) {
		const detail::OpenBucket_t b = ws.openBuckets[bIdx];
		// Preserve deterministic relative order of remaining buckets by erasing cleanly.
		ws.openBuckets.erase( ws.openBuckets.begin() + static_cast<std::ptrdiff_t>( bIdx ) );
		auto &dstItems = ws.streamItems[static_cast<int>( b.stream )];
		const uint32_t itemBegin = static_cast<uint32_t>( dstItems.size() );
		uint32_t nodeIdx = b.headNode;
		while ( nodeIdx != INVALID_NODE ) {
			const detail::SchedNode_t &node = ws.schedNodes[nodeIdx];
			const detail::ClippedPrimSlice_t &sl = ws.clipSlices[node.sortedIndex];
			dstItems.push_back( { node.sortedIndex, 0u, sl.scratchVertCount, 0u, sl.scratchIndexCount } );
			nodeIdx = node.nextNode;
		}
		const uint32_t itemCount = static_cast<uint32_t>( dstItems.size() ) - itemBegin;
		if ( itemCount > 0u ) {
			ws.flushedRuns.push_back( { b.stateKey, b.stateIndex, b.stream, itemBegin, itemCount } );
		}
	};

	for ( int sIdx = 0; sIdx < visCount; ++sIdx ) {
		const detail::ClippedPrimSlice_t &slice = ws.clipSlices[static_cast<size_t>( sIdx )];
		if ( slice.scratchIndexCount == 0 ) {
			continue;
		}
		const detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[static_cast<size_t>( sIdx )]];
		// Coalesce tightly co-located particles swirling inside the same emitter volume
		// (within max(24 units, 10% of view depth)) while strictly flushing whenever a
		// deeper overlapping layer sits meaningfully behind foreground smoke/fire!
		const float flushDepthTol = detail::MaxF( 24.0f, 0.10f * p.viewDepth );

		if ( !cfg.enableBatching ) {
			// Cap-only rollback: flush any bucket that doesn't match exact (stream, stateIndex).
			for ( size_t b = 0; b < ws.openBuckets.size(); ) {
				if ( ws.openBuckets[b].stream != p.stream || ws.openBuckets[b].stateIndex != p.stateIndex ) {
					flushOpenBucket( b );
				} else {
					++b;
				}
			}
		} else if ( p.stream == STREAM_EMISSIVE ) {
			// Flush only overlapping absorbing buckets meaningfully behind this emissive primitive.
			// Other emissive buckets commute freely and remain open for cross-emitter batching.
			for ( size_t b = 0; b < ws.openBuckets.size(); ) {
				const detail::OpenBucket_t &ob = ws.openBuckets[b];
				if ( ob.stream == STREAM_ABSORBING
						&& ( ob.maxDepth - p.viewDepth ) > flushDepthTol
						&& boxesOverlap( ob.minX, ob.maxX, ob.minY, ob.maxY,
							p.tileMinX, p.tileMaxX, p.tileMinY, p.tileMaxY ) ) {
					flushOpenBucket( b );
				} else {
					++b;
				}
			}
		} else {
			// Absorbing primitive: flush any overlapping emissive bucket meaningfully behind
			// this smoke (so background fireballs draw before foreground smoke!) and any
			// overlapping absorbing bucket of a different material meaningfully behind it.
			for ( size_t b = 0; b < ws.openBuckets.size(); ) {
				const detail::OpenBucket_t &ob = ws.openBuckets[b];
				const bool conflict = ( ob.stream == STREAM_EMISSIVE )
					|| ( ob.stateIndex != p.stateIndex );
				if ( conflict
						&& ( ob.maxDepth - p.viewDepth ) > flushDepthTol
						&& boxesOverlap( ob.minX, ob.maxX, ob.minY, ob.maxY,
							p.tileMinX, p.tileMaxX, p.tileMinY, p.tileMaxY ) ) {
					flushOpenBucket( b );
				} else {
					++b;
				}
			}
		}

		// Append to matching open bucket or open a new one.
		const uint32_t newNodeIdx = static_cast<uint32_t>( ws.schedNodes.size() );
		ws.schedNodes.push_back( { static_cast<uint32_t>( sIdx ), INVALID_NODE } );

		size_t matchIdx = ws.openBuckets.size();
		for ( size_t b = 0; b < ws.openBuckets.size(); ++b ) {
			if ( ws.openBuckets[b].stream == p.stream && ws.openBuckets[b].stateIndex == p.stateIndex ) {
				matchIdx = b;
				break;
			}
		}
		if ( matchIdx < ws.openBuckets.size() ) {
			detail::OpenBucket_t &ob = ws.openBuckets[matchIdx];
			ws.schedNodes[ob.tailNode].nextNode = newNodeIdx;
			ob.tailNode = newNodeIdx;
			ob.count++;
			if ( p.tileMinX < ob.minX ) ob.minX = p.tileMinX;
			if ( p.tileMaxX > ob.maxX ) ob.maxX = p.tileMaxX;
			if ( p.tileMinY < ob.minY ) ob.minY = p.tileMinY;
			if ( p.tileMaxY > ob.maxY ) ob.maxY = p.tileMaxY;
			if ( p.viewDepth < ob.minDepth ) ob.minDepth = p.viewDepth;
			if ( p.viewDepth > ob.maxDepth ) ob.maxDepth = p.viewDepth;
		} else {
			ws.openBuckets.push_back( {
				p.stateKey,
				p.stateIndex,
				p.stream,
				p.tileMinX,
				p.tileMaxX,
				p.tileMinY,
				p.tileMaxY,
				p.viewDepth,
				p.viewDepth,
				newNodeIdx,
				newNodeIdx,
				static_cast<uint32_t>( sIdx ),
				1u
			} );
		}
	}

	// Flush remaining open buckets in strict back-to-front order (by firstSortedIndex ASC)
	// so deeper emissives never flush on top of nearer foreground absorbing smoke!
	if ( ws.openBuckets.size() > 1u ) {
		std::sort( ws.openBuckets.begin(), ws.openBuckets.end(),
			[]( const detail::OpenBucket_t &a, const detail::OpenBucket_t &b ) {
				return a.firstSortedIndex < b.firstSortedIndex;
			} );
	}
	while ( !ws.openBuckets.empty() ) {
		flushOpenBucket( 0u );
	}

	// Compute deterministic exclusive prefix sums into shared vertex buffer and
	// separate absorbing / emissive index streams (BSE_ParallelEmit.h contract).
	uint32_t runningVerts = 0;
	uint32_t runningStreamIndexes[2] = { 0u, 0u };
	uint32_t emittedItemsPerStream[2] = { 0u, 0u };

	for ( int s = 0; s < 2; ++s ) {
		auto &items = ws.streamItems[s];
		const int itemCount = static_cast<int>( items.size() );
		if ( itemCount == 0 ) {
			continue;
		}

		ws.emitSpans.resize( static_cast<size_t>( itemCount ) );
		const int maxRemainingVerts = 0x7FFFFFF0 - static_cast<int>( runningVerts );
		const int maxRemainingIndexes = 0x7FFFFFF0;
		const openq4::bse::ParticleEmitPlanTotals totals = openq4::bse::BuildParticleEmitPrefixPlan(
			itemCount,
			0,
			0,
			false,
			maxRemainingVerts,
			maxRemainingIndexes,
			[&]( int idx, int, int &outVerts, int &outIndexes ) -> bool {
				outVerts = static_cast<int>( items[static_cast<size_t>( idx )].vertCount );
				outIndexes = static_cast<int>( items[static_cast<size_t>( idx )].indexCount );
				return outVerts > 0 && outIndexes > 0;
			},
			ws.emitSpans.data() );

		for ( int e = 0; e < totals.emittedCount; ++e ) {
			const openq4::bse::ParticleEmitSpan &sp = ws.emitSpans[static_cast<size_t>( e )];
			detail::StreamEmitItem_t &item = items[static_cast<size_t>( sp.sourceIndex )];
			item.baseVert = runningVerts + static_cast<uint32_t>( sp.baseVert );
			item.baseIndex = static_cast<uint32_t>( sp.baseIndex );
		}

		items.resize( static_cast<size_t>( totals.emittedCount ) );
		emittedItemsPerStream[s] = static_cast<uint32_t>( totals.emittedCount );
		runningVerts += static_cast<uint32_t>( totals.totalVerts );
		runningStreamIndexes[s] = static_cast<uint32_t>( totals.totalIndexes );
	}

	if ( runningVerts == 0 ) {
		return;
	}

	// Emit BatchRun_t in exact flushed interleaved draw order, merging adjacent
	// runs that share both stream and stateIndex (possible after final flush).
	for ( const detail::FlushedRun_t &fr : ws.flushedRuns ) {
		const int s = static_cast<int>( fr.stream );
		const uint32_t limit = emittedItemsPerStream[s];
		if ( fr.itemBegin >= limit ) {
			continue;
		}
		const uint32_t endIdx = ( fr.itemBegin + fr.itemCount <= limit ) ? ( fr.itemBegin + fr.itemCount ) : limit;
		if ( endIdx <= fr.itemBegin ) {
			continue;
		}
		const auto &items = ws.streamItems[s];
		const uint32_t firstIndex = items[fr.itemBegin].baseIndex;
		uint32_t runIndexCount = 0;
		float bMin[3] = { 1e30f, 1e30f, 1e30f };
		float bMax[3] = { -1e30f, -1e30f, -1e30f };
		for ( uint32_t it = fr.itemBegin; it < endIdx; ++it ) {
			runIndexCount += items[it].indexCount;
			const uint32_t sIdx = items[it].sortedIndex;
			const detail::ClippedPrimSlice_t &sl = ws.clipSlices[sIdx];
			if ( sl.wasClipped ) {
				const BatchVertex_t *cv = &ws.clipScratchVerts[sl.scratchVertOffset];
				for ( uint32_t v = 0; v < sl.scratchVertCount; ++v ) {
					for ( int c = 0; c < 3; ++c ) {
						bMin[c] = detail::MinF( bMin[c], cv[v].xyz[c] );
						bMax[c] = detail::MaxF( bMax[c], cv[v].xyz[c] );
					}
				}
			} else {
				const detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[sIdx]];
				const InputPrimitive_t &inp = inputs[p.inputIndex];
				for ( int v = 0; v < static_cast<int>( p.origVertCount ); ++v ) {
					for ( int c = 0; c < 3; ++c ) {
						bMin[c] = detail::MinF( bMin[c], inp.verts[v].xyz[c] );
						bMax[c] = detail::MaxF( bMax[c], inp.verts[v].xyz[c] );
					}
				}
			}
		}

		if ( !ws.outRuns.empty() ) {
			BatchRun_t &prev = ws.outRuns.back();
			if ( prev.stream == fr.stream && prev.stateIndex == fr.stateIndex
					&& ( prev.firstIndex + prev.indexCount ) == firstIndex ) {
				prev.indexCount += runIndexCount;
				prev.sourcePrimCount += ( endIdx - fr.itemBegin );
				prev.emittedTriCount += runIndexCount / 3u;
				for ( int c = 0; c < 3; ++c ) {
					prev.boundsMin[c] = detail::MinF( prev.boundsMin[c], bMin[c] );
					prev.boundsMax[c] = detail::MaxF( prev.boundsMax[c], bMax[c] );
				}
				continue;
			}
		}

		BatchRun_t run;
		run.stateKey = fr.stateKey;
		run.stateIndex = fr.stateIndex;
		run.stream = fr.stream;
		run.firstIndex = firstIndex;
		run.indexCount = runIndexCount;
		run.sourcePrimCount = endIdx - fr.itemBegin;
		run.emittedTriCount = runIndexCount / 3u;
		for ( int c = 0; c < 3; ++c ) {
			run.boundsMin[c] = bMin[c];
			run.boundsMax[c] = bMax[c];
		}
		ws.outRuns.push_back( run );
	}

	// -------------------------------------------------------------------------
	// Phase 4C: Lock-free parallel scatter into shared VBO + dual index streams
	// -------------------------------------------------------------------------
	ws.outVerts.resize( runningVerts );
	ws.outAbsorbingIndexes.resize( runningStreamIndexes[STREAM_ABSORBING] );
	ws.outEmissiveIndexes.resize( runningStreamIndexes[STREAM_EMISSIVE] );

	for ( int s = 0; s < 2; ++s ) {
		const auto &items = ws.streamItems[s];
		const int itemCount = static_cast<int>( items.size() );
		if ( itemCount == 0 ) {
			continue;
		}
		uint32_t *dstIndexes = ( s == STREAM_ABSORBING )
			? ws.outAbsorbingIndexes.data()
			: ws.outEmissiveIndexes.data();

		auto scatterWorker = [&]( int begin, int end ) {
			for ( int i = begin; i < end; ++i ) {
				const detail::StreamEmitItem_t &item = items[static_cast<size_t>( i )];
				const detail::ClippedPrimSlice_t &slice = ws.clipSlices[item.sortedIndex];
				const detail::PreparedPrim_t &p = ws.prepared[ws.sortedOrder[item.sortedIndex]];

				BatchVertex_t *vOut = &ws.outVerts[item.baseVert];
				uint32_t *iOut = &dstIndexes[item.baseIndex];

				if ( !slice.wasClipped ) {
					const InputPrimitive_t &inp = inputs[p.inputIndex];
					for ( uint32_t v = 0; v < item.vertCount; ++v ) {
						vOut[v] = inp.verts[v];
					}
					if ( item.vertCount == 4u ) {
						iOut[0] = item.baseVert + 0u;
						iOut[1] = item.baseVert + 1u;
						iOut[2] = item.baseVert + 2u;
						iOut[3] = item.baseVert + 0u;
						iOut[4] = item.baseVert + 2u;
						iOut[5] = item.baseVert + 3u;
					} else {
						iOut[0] = item.baseVert + 0u;
						iOut[1] = item.baseVert + 1u;
						iOut[2] = item.baseVert + 2u;
					}
				} else {
					const BatchVertex_t *srcV = &ws.clipScratchVerts[slice.scratchVertOffset];
					const uint32_t *srcI = &ws.clipScratchIndexes[slice.scratchIndexOffset];
					std::memcpy( vOut, srcV, static_cast<size_t>( item.vertCount ) * sizeof( BatchVertex_t ) );
					for ( uint32_t k = 0; k < item.indexCount; ++k ) {
						iOut[k] = item.baseVert + srcI[k];
					}
				}
			}
		};

		if ( itemCount >= cfg.parallelThreshold ) {
			parallelFor( itemCount, scatterWorker );
		} else {
			scatterWorker( 0, itemCount );
		}
	}

	ws.stats.emittedVerts = static_cast<int>( runningVerts );
	ws.stats.emittedAbsorbingTris = static_cast<int>( runningStreamIndexes[STREAM_ABSORBING] / 3u );
	ws.stats.emittedEmissiveTris = static_cast<int>( runningStreamIndexes[STREAM_EMISSIVE] / 3u );
	for ( const BatchRun_t &run : ws.outRuns ) {
		if ( run.stream == STREAM_ABSORBING ) {
			ws.stats.absorbingRuns++;
		} else {
			ws.stats.emissiveRuns++;
		}
	}
}

} // namespace transparency
} // namespace openq4

#endif /* !__TRANSPARENCY_BATCH_CORE_H__ */
