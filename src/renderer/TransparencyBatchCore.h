// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __TRANSPARENCY_BATCH_CORE_H__
#define __TRANSPARENCY_BATCH_CORE_H__

/*
===============================================================================

	Backend-neutral screen-tile transparency overdraw capping and cross-emitter
	particle batching core (REN-29), shared by the OpenGL and Vulkan front ends.

	Stages, in call order:
	1. BeginTransparencyView / ProjectTransparencyPrims: world to clip space,
	   near-plane clip (OpenGL and Vulkan clip space, z + w >= 0 and w > 0, so
	   quads that straddle the camera never get inverted bounds), frustum cull,
	   on-screen area and tile range. Ranges can run on separate threads.
	2. EstimateTransparencyCap: counts bounding-box layers per tile in constant
	   time per primitive. It bounds what capping could remove, so a caller can
	   leave the view alone (see TransparencyCapGovernor_t).
	3. A stable radix sort by view depth with a ( sourceSurf, sourcePrim ) tie
	   order, which removes emitter-origin sort popping.
	4. Tile capping, nearest primitive first. Each tile keeps the K nearest
	   layers of each optical stream, held as one bit per tile and row, so a
	   primitive that lies wholly in full tiles is dropped before any edge test.
	   Small particles below minTileCoverage never use up a layer, so sparks and
	   tracers are not dropped and do not punch holes in the smoke behind them.
	   Partly buried primitives are kept or dropped whole, and only large clouds
	   are cut, into maximal rectangles with a feathered one-tile border.
	5. Dual-stream scheduling and compaction. Primitives of one state share a
	   run only where that cannot change a pixel of the back-to-front order, so
	   runs that merge or split from frame to frame leave no visible step.
	6. EmitTransparencyVertices / EmitTransparencyIndexes write the survivors
	   straight into the caller's buffers.

	The absorbing and emissive streams follow RasterSmokeCore.h (REN-24). Work
	memory lives in TransparencyBatchWorkspace_t and is reused between frames.

===============================================================================
*/

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "RasterSmokeCore.h"
#include "TransparencyBatchSimd.h"
#include "../bse/BSE_ParallelEmit.h"

namespace openq4 {
namespace transparency {

static constexpr int MAX_TILES_X = 128;
static constexpr int MAX_TILES_Y = 128;
static constexpr int MAX_LAYERS_CAP = 64;
static constexpr int MAX_CLIP_POLY_VERTS = 16;

// Frames in which capping fades in or out. With 64 a fade changed a calm scene
// without tone mapping more per frame than the scene changed itself.
static constexpr int CAP_FADE_STEPS = 128;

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

// Corner positions in world space. A triangle repeats its last corner.
struct PrimPositions_t {
	float		xyz[4][4];		// the fourth component is unused
};

struct PrimAttributes_t {
	uint64_t				stateKey;
	uint32_t				stateIndex;
	uint32_t				sourceSurfIndex;
	uint32_t				sourcePrimIndex;
	float					avgAlpha;		// [0..1] conservative opacity estimate
	TransparencyStream_t	stream;
	uint8_t					vertCount;		// 3 (triangle) or 4 (quad)
	TransparencyFadeMode_t	fadeMode;		// FADE_AUTO / FADE_NONE / FADE_ALPHA / FADE_RGB
	bool					readsBackground;	// shaded with a picture of the scene taken before the first such draw
};

// One view's primitives in classic draw order.
struct PrimitiveSet_t {
	const PrimPositions_t *		positions;
	const PrimAttributes_t *	attributes;
	int							count;
	// Ascending primitive indexes in front of which the classic order draws
	// something that is not in the set. See BatchRun_t::breaksBefore.
	const uint32_t *			breaks = nullptr;
	int							breakCount = 0;
};

// Self-contained primitive for BuildTransparencyBatches.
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
	bool					readsBackground;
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
	int			capFade = 0;				// 0 caps in full, up to CAP_FADE_STEPS - 1 while the governor fades it
	bool		exactTileStats = true;		// false: do not test buried primitives just to count them
	SimdLevel_t	simdLevel = SIMD_LEVEL_AUTO;
};

struct BatchRun_t {
	uint64_t				stateKey;
	uint32_t				stateIndex;
	TransparencyStream_t	stream;
	uint32_t				firstIndex;
	uint32_t				indexCount;
	uint32_t				sourcePrimCount;
	uint32_t				emittedTriCount;
	uint32_t				breaksBefore;	// how many of the set's breaks are drawn before this run, the others follow the last run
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
	int			cappedTiles;				// these three cover every layer only with exactTileStats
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

static inline int PopCount64( uint64_t v ) {
	v = v - ( ( v >> 1 ) & 0x5555555555555555ull );
	v = ( v & 0x3333333333333333ull ) + ( ( v >> 2 ) & 0x3333333333333333ull );
	v = ( v + ( v >> 4 ) ) & 0x0F0F0F0F0F0F0F0Full;
	return static_cast<int>( ( v * 0x0101010101010101ull ) >> 56 );
}

// Grows a reused work buffer. It never shrinks one, because shrinking and
// growing again would clear the elements every frame.
template <typename T>
static inline void EnsureSize( std::vector<T> &v, size_t count ) {
	if ( v.size() < count ) {
		v.resize( count );
	}
}

/*
===============================================================================

	Homogeneous clipping of whole vertices, for the few large clouds that are
	cut along tile lines.

===============================================================================
*/

static constexpr int CLIP_VERT_FLOATS = 24;

struct ClipVert_t {
	float	clip[4];
	float	xyz[3];
	float	st[2];
	float	normal[3];
	float	tangent0[3];
	float	tangent1[3];
	float	color[4];
	float	pad[2];
};
static_assert( sizeof( ClipVert_t ) == CLIP_VERT_FLOATS * sizeof( float ), "ClipVert_t is interpolated as whole vectors" );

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
template <class V>
static inline void InterpolateClipVert( const ClipVert_t &aIn, float dAIn,
		const ClipVert_t &bIn, float dBIn, ClipVert_t &out ) {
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

	const float *pa = a.clip;
	const float *pb = b.clip;
	float *po = out.clip;
	const typename V::F vt = V::Set( t );
	for ( int i = 0; i < CLIP_VERT_FLOATS; i += 4 ) {
		const typename V::F va = V::Load( pa + i );
		V::Store( po + i, V::Add( va, V::Mul( V::Sub( V::Load( pb + i ), va ), vt ) ) );
	}
}

// A polygon as references to its corners. Clipping adds corners to a pool and
// passes the ones it keeps on by reference.
struct ClipPolygon_t {
	int					count;
	const ClipVert_t *	verts[MAX_CLIP_POLY_VERTS];
};

template <class V, typename EvalFn>
static inline void ClipPolygonPlane( const ClipPolygon_t &in, ClipPolygon_t &out,
		ClipVert_t *pool, int &poolUsed, EvalFn planeDist ) {
	out.count = 0;
	if ( in.count <= 0 ) {
		return;
	}
	const ClipVert_t *prev = in.verts[in.count - 1];
	float prevD = planeDist( *prev );
	bool prevInside = ( prevD >= 0.0f );

	for ( int i = 0; i < in.count; ++i ) {
		const ClipVert_t *curr = in.verts[i];
		const float currD = planeDist( *curr );
		const bool currInside = ( currD >= 0.0f );

		if ( currInside != prevInside && out.count < MAX_CLIP_POLY_VERTS ) {
			ClipVert_t &made = pool[poolUsed++];
			InterpolateClipVert<V>( *prev, prevD, *curr, currD, made );
			out.verts[out.count++] = &made;
		}
		if ( currInside && out.count < MAX_CLIP_POLY_VERTS ) {
			out.verts[out.count++] = curr;
		}
		prev = curr;
		prevD = currD;
		prevInside = currInside;
	}
}

// Room for the corners two successive planes can add.
static constexpr int CLIP_POOL_PAIR = MAX_CLIP_POLY_VERTS * 2;

// Clips to minBound <= coordinate <= maxBound on one NDC axis (0 = x, 1 = y).
template <class V, int AXIS>
static inline void ClipPolygonSlab( const ClipPolygon_t &in, float minBound, float maxBound,
		ClipPolygon_t &out, ClipVert_t pool[CLIP_POOL_PAIR] ) {
	int poolUsed = 0;
	ClipPolygon_t half;
	ClipPolygonPlane<V>( in, half, pool, poolUsed, [minBound]( const ClipVert_t &v ) {
		return v.clip[AXIS] - minBound * v.clip[3];
	} );
	if ( half.count < 3 ) {
		out.count = 0;
		return;
	}
	ClipPolygonPlane<V>( half, out, pool, poolUsed, [maxBound]( const ClipVert_t &v ) {
		return maxBound * v.clip[3] - v.clip[AXIS];
	} );
	if ( out.count < 3 ) {
		out.count = 0;
	}
}

template <class V>
static inline void ClipPolygonNear( const ClipPolygon_t &in, ClipPolygon_t &out, ClipVert_t pool[CLIP_POOL_PAIR] ) {
	// OpenGL/Vulkan projectionMatrix uses z_ndc in [-1, 1], so near plane is z + w >= 0.
	// Also enforce w >= 1e-4f to prevent division by zero right on the camera plane.
	int poolUsed = 0;
	ClipPolygon_t half;
	ClipPolygonPlane<V>( in, half, pool, poolUsed, []( const ClipVert_t &v ) {
		return v.clip[2] + v.clip[3];
	} );
	if ( half.count < 3 ) {
		out.count = 0;
		return;
	}
	ClipPolygonPlane<V>( half, out, pool, poolUsed, []( const ClipVert_t &v ) {
		return v.clip[3] - 1e-4f;
	} );
}

// Copying form for callers that hold plain vertex arrays.
template <class V = NativeVec4>
static inline int ClipPolygonToNdcBox( const ClipVert_t *nearClipped, int nearCount,
		float ndcMinX, float ndcMaxX, float ndcMinY, float ndcMaxY,
		ClipVert_t *outVerts ) {
	if ( nearCount < 3 || nearCount > MAX_CLIP_POLY_VERTS ) {
		return 0;
	}
	ClipPolygon_t in;
	in.count = nearCount;
	for ( int i = 0; i < nearCount; ++i ) {
		in.verts[i] = &nearClipped[i];
	}
	ClipVert_t poolX[CLIP_POOL_PAIR];
	ClipVert_t poolY[CLIP_POOL_PAIR];
	ClipPolygon_t column;
	ClipPolygon_t cell;
	ClipPolygonSlab<V, 0>( in, ndcMinX, ndcMaxX, column, poolX );
	if ( column.count < 3 ) {
		return 0;
	}
	ClipPolygonSlab<V, 1>( column, ndcMinY, ndcMaxY, cell, poolY );
	for ( int i = 0; i < cell.count; ++i ) {
		outVerts[i] = *cell.verts[i];
	}
	return cell.count;
}

static inline float ComputePolygonScreenAreaPx( const ClipPolygon_t &poly, float halfWidth, float halfHeight ) {
	if ( poly.count < 3 ) {
		return 0.0f;
	}
	float sx[MAX_CLIP_POLY_VERTS];
	float sy[MAX_CLIP_POLY_VERTS];
	for ( int i = 0; i < poly.count; ++i ) {
		const float *clip = poly.verts[i]->clip;
		const float invW = ( clip[3] > 1e-6f ) ? ( 1.0f / clip[3] ) : 0.0f;
		sx[i] = ( clip[0] * invW + 1.0f ) * halfWidth;
		sy[i] = ( clip[1] * invW + 1.0f ) * halfHeight;
	}
	float twiceArea = 0.0f;
	for ( int i = 0; i < poly.count; ++i ) {
		const int j = ( i + 1 < poly.count ) ? ( i + 1 ) : 0;
		twiceArea += sx[i] * sy[j] - sx[j] * sy[i];
	}
	return 0.5f * std::fabs( twiceArea );
}

// Area in NDC^2 of a 2D polygon inside an axis-aligned box.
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

static inline void ClipVertToBatchVert( const ClipVert_t &src, const float color[4], BatchVertex_t &dst ) {
	// xyz through tangent1 share one layout in both types.
	std::memcpy( dst.xyz, src.xyz, 14 * sizeof( float ) );
	dst.color[0] = FloatToByteClamped( color[0] );
	dst.color[1] = FloatToByteClamped( color[1] );
	dst.color[2] = FloatToByteClamped( color[2] );
	dst.color[3] = FloatToByteClamped( color[3] );
}
static_assert( offsetof( BatchVertex_t, color ) == 14 * sizeof( float ), "BatchVertex_t starts with 14 floats" );
static_assert( offsetof( ClipVert_t, color ) - offsetof( ClipVert_t, xyz ) == 14 * sizeof( float ),
	"ClipVert_t holds the same 14 floats in the same order" );

// Position-only near-plane clipper for the rare quads that straddle the camera.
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

/*
===============================================================================

	Projection and tile grid

===============================================================================
*/

static constexpr uint8_t PRIM_FLAG_VISIBLE        = 1u << 0;
static constexpr uint8_t PRIM_FLAG_FAST_AABB      = 1u << 1;	// fills its bounds well enough to be binned as a box
static constexpr uint8_t PRIM_FLAG_NEAR_STRADDLE  = 1u << 2;	// the outline must be rebuilt by near clipping
static constexpr uint8_t PRIM_FLAG_REVERSED       = 1u << 3;	// clockwise on screen
static constexpr uint8_t PRIM_FLAG_SMALL          = 1u << 4;	// small enough to be exempt from the cap
static constexpr uint8_t PRIM_FLAG_CROSSES_SCREEN = 1u << 5;

// Fewer corners than this leave the near plane as an outline.
static constexpr int MAX_OUTLINE_VERTS = 6;

// A projected primitive. One cache line; the edge equations are derived from
// the corners only for primitives that reach the edge test.
struct PreparedPrim_t {
	float					ndcX[4];
	float					ndcY[4];
	float					ndcMinX;		// bounds clamped to the screen
	float					ndcMinY;
	float					ndcMaxX;
	float					ndcMaxY;
	float					viewDepth;		// positive distance along camera forward
	float					uncappedAreaPx;
	uint8_t					tileMinX;
	uint8_t					tileMaxX;
	uint8_t					tileMinY;
	uint8_t					tileMaxY;
	TransparencyStream_t	stream;
	uint8_t					vertCount;
	uint8_t					flags;
	uint8_t					pad;
};
static_assert( sizeof( PreparedPrim_t ) == 64, "PreparedPrim_t is one cache line" );
static_assert( MAX_TILES_X <= 256 && MAX_TILES_Y <= 256, "tile coordinates are stored as bytes" );

struct TileGrid_t {
	int			tilesX;
	int			tilesY;
	int			numTiles;
	int			rowWords;			// 64-bit words in one row of tile bits
	float		tileNdcW;
	float		tileNdcH;
	float		invTileNdcArea;
	float		smallExemptAreaPx;
	float		halfW;
	float		halfH;
	// tile borders, padded so whole vectors can be read past the last column
	float		minX[MAX_TILES_X + 8];
	float		maxX[MAX_TILES_X + 8];
	float		minY[MAX_TILES_Y];
	float		maxY[MAX_TILES_Y];
};

static constexpr int MAX_ROW_WORDS = ( MAX_TILES_X + 63 ) / 64;

struct RowBits_t {
	uint64_t	w[MAX_ROW_WORDS];
};

static inline void BuildTileGrid( const BatchConfig_t &cfg, TileGrid_t &g ) {
	g.tilesX = ClampI( ( cfg.viewportWidth + cfg.tileSize - 1 ) / cfg.tileSize, 1, MAX_TILES_X );
	g.tilesY = ClampI( ( cfg.viewportHeight + cfg.tileSize - 1 ) / cfg.tileSize, 1, MAX_TILES_Y );
	g.numTiles = g.tilesX * g.tilesY;
	g.rowWords = ( g.tilesX + 63 ) / 64;
	g.tileNdcW = 2.0f / static_cast<float>( g.tilesX );
	g.tileNdcH = 2.0f / static_cast<float>( g.tilesY );
	g.invTileNdcArea = 1.0f / ( g.tileNdcW * g.tileNdcH );
	const float tileW = static_cast<float>( cfg.viewportWidth ) / static_cast<float>( g.tilesX );
	const float tileH = static_cast<float>( cfg.viewportHeight ) / static_cast<float>( g.tilesY );
	g.smallExemptAreaPx = ( tileW * tileH ) * cfg.minTileCoverage * 0.25f;
	g.halfW = 0.5f * static_cast<float>( cfg.viewportWidth );
	g.halfH = 0.5f * static_cast<float>( cfg.viewportHeight );
	const int paddedX = ( ( g.tilesX + 7 ) & ~7 );
	for ( int tx = 0; tx < paddedX; ++tx ) {
		g.minX[tx] = -1.0f + static_cast<float>( tx ) * g.tileNdcW;
		g.maxX[tx] = g.minX[tx] + g.tileNdcW;
	}
	for ( int ty = 0; ty < g.tilesY; ++ty ) {
		g.minY[ty] = -1.0f + static_cast<float>( ty ) * g.tileNdcH;
		g.maxY[ty] = g.minY[ty] + g.tileNdcH;
	}
}

struct ProjectionSetup_t {
	const TileGrid_t *	grid;
	float				mvp[16];
	float				eyeZ[4];		// third row of the view matrix
	float				minTileCoverage;
};

// Projects one primitive that crosses the camera plane and returns its corner
// count in front of it, or 0. outDepth is the mean depth of those corners.
static inline int ProjectNearClipped( const ProjectionSetup_t &setup, const PrimPositions_t &pos, int vertCount,
		float outX[MAX_OUTLINE_VERTS], float outY[MAX_OUTLINE_VERTS], float &outDepth ) {
	const float *m = setup.mvp;
	ClipPos_t raw[4];
	for ( int v = 0; v < vertCount; ++v ) {
		const float x = pos.xyz[v][0];
		const float y = pos.xyz[v][1];
		const float z = pos.xyz[v][2];
		raw[v].clip[0] = m[0] * x + m[4] * y + m[8] * z + m[12];
		raw[v].clip[1] = m[1] * x + m[5] * y + m[9] * z + m[13];
		raw[v].clip[2] = m[2] * x + m[6] * y + m[10] * z + m[14];
		raw[v].clip[3] = m[3] * x + m[7] * y + m[11] * z + m[15];
		raw[v].depth = -( setup.eyeZ[0] * x + setup.eyeZ[1] * y + setup.eyeZ[2] * z + setup.eyeZ[3] );
	}
	ClipPos_t clipped[MAX_CLIP_POLY_VERTS];
	int count = ClipPosNear( raw, vertCount, clipped );
	if ( count < 3 ) {
		return 0;
	}
	if ( count > MAX_OUTLINE_VERTS ) {
		count = MAX_OUTLINE_VERTS;
	}
	float depthSum = 0.0f;
	for ( int v = 0; v < count; ++v ) {
		const float invW = 1.0f / clipped[v].clip[3];
		outX[v] = clipped[v].clip[0] * invW;
		outY[v] = clipped[v].clip[1] * invW;
		depthSum += ( clipped[v].depth > 0.0f ) ? clipped[v].depth : clipped[v].clip[3];
	}
	outDepth = MaxF( 1e-3f, depthSum / static_cast<float>( count ) );
	return count;
}

// On-screen area in NDC^2 of a convex outline of four corners, by integrating
// clamped height along each edge. Only the fill statistics and the estimate
// use it: anything near a decision threshold is measured by clipping instead.
template <class V>
static inline float ScreenAreaOfQuad( typename V::F x0, typename V::F y0 ) {
	typedef typename V::F F;
	const F one = V::Set( 1.0f );
	const F minusOne = V::Set( -1.0f );
	const F half = V::Set( 0.5f );
	const F zero = V::Set( 0.0f );
	const F x1 = V::Next( x0 );
	const F y1 = V::Next( y0 );
	const F xa = V::Min( V::Max( x0, minusOne ), one );
	const F xb = V::Min( V::Max( x1, minusOne ), one );
	const F run = V::Sub( x1, x0 );
	const F slope = V::Div( V::Sub( y1, y0 ), V::Select( V::Equal( run, zero ), one, run ) );
	const F ya = V::Add( y0, V::Mul( V::Sub( xa, x0 ), slope ) );
	const F yb = V::Add( y0, V::Mul( V::Sub( xb, x0 ), slope ) );
	const F ca = V::Min( V::Max( ya, minusOne ), one );
	const F cb = V::Min( V::Max( yb, minusOne ), one );
	// integral of clamp( y, -1, 1 ) from 0 to y
	const F ga = V::Add( V::Mul( half, V::Mul( ca, ca ) ), V::Mul( ca, V::Sub( ya, ca ) ) );
	const F gb = V::Add( V::Mul( half, V::Mul( cb, cb ) ), V::Mul( cb, V::Sub( yb, cb ) ) );
	const F rise = V::Sub( yb, ya );
	const F flatLimit = V::Set( 1e-3f );
	const F absRise = V::Max( rise, V::Neg( rise ) );
	const typename V::M flat = V::Less( absRise, flatLimit );
	const F mean = V::Select( flat, V::Mul( half, V::Add( ca, cb ) ),
		V::Div( V::Sub( gb, ga ), V::Select( flat, one, rise ) ) );
	float part[4];
	V::Store( part, V::Mul( V::Sub( xb, xa ), mean ) );
	return std::fabs( part[0] + part[1] + part[2] + part[3] );
}

// Fills in everything that follows from the on-screen outline. rawBounds are
// ( min x, min y, max x, max y ) before clamping. Returns false when nothing
// of the primitive is on screen.
template <class V>
static inline bool FinishPreparedPrim( const ProjectionSetup_t &setup, const float *outlineX, const float *outlineY,
		int outlineCount, typename V::F rawBounds, float signedArea2, bool quadOutline, PreparedPrim_t &out ) {
	typedef typename V::F F;
	const TileGrid_t &g = *setup.grid;
	const F one = V::Set( 1.0f );
	const F minusOne = V::Set( -1.0f );
	const unsigned int below = V::Bits( V::Less( rawBounds, minusOne ) );
	const unsigned int above = V::Bits( V::Less( one, rawBounds ) );
	if ( ( ( below & 0xCu ) | ( above & 0x3u ) ) != 0u ) {
		return false;
	}
	const F bounds = V::Select( V::Less( rawBounds, minusOne ), minusOne, V::Min( rawBounds, one ) );
	V::Store( &out.ndcMinX, bounds );
	if ( out.ndcMaxX <= out.ndcMinX || out.ndcMaxY <= out.ndcMinY ) {
		return false;
	}

	const bool inside = ( ( below & 0x3u ) | ( above & 0xCu ) ) == 0u;
	const float polyAreaNdc = 0.5f * std::fabs( signedArea2 );
	float areaPx;
	if ( inside ) {
		areaPx = polyAreaNdc * g.halfW * g.halfH;
	} else {
		out.flags |= PRIM_FLAG_CROSSES_SCREEN;
		float areaNdc = -1.0f;
		if ( quadOutline ) {
			areaNdc = ScreenAreaOfQuad<V>( V::Load( outlineX ), V::Load( outlineY ) );
		}
		// Clip exactly whenever the area could decide something.
		if ( !( areaNdc * g.halfW * g.halfH >= g.smallExemptAreaPx * 1.1f + 1.0f ) ) {
			areaNdc = ComputePolyTileOverlapAreaNdc( outlineX, outlineY, outlineCount, -1.0f, 1.0f, -1.0f, 1.0f );
		}
		areaPx = areaNdc * g.halfW * g.halfH;
	}
	if ( areaPx <= 0.01f ) {
		return false;
	}
	out.uncappedAreaPx = areaPx;
	if ( setup.minTileCoverage > 0.0f && areaPx < g.smallExemptAreaPx ) {
		out.flags |= PRIM_FLAG_SMALL;
	}

	// Screen-aligned billboards (area >= 88% of NDC AABB) use O(1) AABB tile overlap.
	float raw[4];
	V::Store( raw, rawBounds );
	const float aabbAreaNdc = ( raw[2] - raw[0] ) * ( raw[3] - raw[1] );
	if ( aabbAreaNdc > 1e-9f && polyAreaNdc >= 0.88f * aabbAreaNdc ) {
		out.flags |= PRIM_FLAG_FAST_AABB;
	}
	if ( !( signedArea2 >= 0.0f ) ) {
		out.flags |= PRIM_FLAG_REVERSED;
	}

	// first tile = floor( min ), last tile = ceil( max ) - 1
	const float tilesX = static_cast<float>( g.tilesX );
	const float tilesY = static_cast<float>( g.tilesY );
	const float scale[4] = { tilesX, tilesY, tilesX, tilesY };
	int32_t cell[4];
	const unsigned int fraction = V::Truncate(
		V::Mul( V::Mul( V::Add( bounds, one ), V::Set( 0.5f ) ), V::Load( scale ) ), cell );
	const int tx0 = ClampI( cell[0], 0, g.tilesX - 1 );
	const int ty0 = ClampI( cell[1], 0, g.tilesY - 1 );
	const int tx1 = ClampI( cell[2] + ( ( fraction & 4u ) ? 1 : 0 ) - 1, tx0, g.tilesX - 1 );
	const int ty1 = ClampI( cell[3] + ( ( fraction & 8u ) ? 1 : 0 ) - 1, ty0, g.tilesY - 1 );
	out.tileMinX = static_cast<uint8_t>( tx0 );
	out.tileMaxX = static_cast<uint8_t>( tx1 );
	out.tileMinY = static_cast<uint8_t>( ty0 );
	out.tileMaxY = static_cast<uint8_t>( ty1 );
	out.flags |= PRIM_FLAG_VISIBLE;
	return true;
}

template <class V>
static inline void ProjectStraddler( const ProjectionSetup_t &setup, const PrimPositions_t &pos, PreparedPrim_t &out ) {
	float outlineX[MAX_OUTLINE_VERTS];
	float outlineY[MAX_OUTLINE_VERTS];
	float depth = 0.0f;
	const int count = ProjectNearClipped( setup, pos, out.vertCount, outlineX, outlineY, depth );
	if ( count < 3 ) {
		return;
	}
	out.flags |= PRIM_FLAG_NEAR_STRADDLE;
	out.viewDepth = depth;
	float bounds[4] = { 1e9f, 1e9f, -1e9f, -1e9f };
	float signedArea2 = 0.0f;
	for ( int v = 0; v < count; ++v ) {
		const int vn = ( v + 1 < count ) ? ( v + 1 ) : 0;
		bounds[0] = MinF( bounds[0], outlineX[v] );
		bounds[1] = MinF( bounds[1], outlineY[v] );
		bounds[2] = MaxF( bounds[2], outlineX[v] );
		bounds[3] = MaxF( bounds[3], outlineY[v] );
		signedArea2 += outlineX[v] * outlineY[vn] - outlineX[vn] * outlineY[v];
	}
	for ( int v = 0; v < 4; ++v ) {
		out.ndcX[v] = outlineX[v < count ? v : count - 1];
		out.ndcY[v] = outlineY[v < count ? v : count - 1];
	}
	FinishPreparedPrim<V>( setup, outlineX, outlineY, count, V::Load( bounds ), signedArea2, false, out );
}

// Stage 1 for primitives [begin, end). The four lanes are the four corners.
template <class V>
static inline void ProjectPrims( const ProjectionSetup_t &setup, const PrimPositions_t *positions,
		const PrimAttributes_t *attributes, int begin, int end, PreparedPrim_t *prepared ) {
	typedef typename V::F F;
	const float *m = setup.mvp;
	const F m0 = V::Set( m[0] ), m1 = V::Set( m[1] ), m2 = V::Set( m[2] ), m3 = V::Set( m[3] );
	const F m4 = V::Set( m[4] ), m5 = V::Set( m[5] ), m6 = V::Set( m[6] ), m7 = V::Set( m[7] );
	const F m8 = V::Set( m[8] ), m9 = V::Set( m[9] ), m10 = V::Set( m[10] ), m11 = V::Set( m[11] );
	const F m12 = V::Set( m[12] ), m13 = V::Set( m[13] ), m14 = V::Set( m[14] ), m15 = V::Set( m[15] );
	const F e0 = V::Set( setup.eyeZ[0] ), e1 = V::Set( setup.eyeZ[1] ), e2 = V::Set( setup.eyeZ[2] ), e3 = V::Set( setup.eyeZ[3] );
	const F zero = V::Set( 0.0f );
	const F one = V::Set( 1.0f );
	const F minW = V::Set( 1e-4f );

	for ( int i = begin; i < end; ++i ) {
		PreparedPrim_t &out = prepared[i];
		out.viewDepth = 0.0f;
		out.uncappedAreaPx = 0.0f;
		out.stream = attributes[i].stream;
		out.vertCount = ( attributes[i].vertCount == 4 ) ? 4u : 3u;
		out.flags = 0u;
		out.pad = 0u;

		F x, y, z;
		V::TransposeXYZ( positions[i].xyz, x, y, z );
		const F cx = V::Add( V::Add( V::Add( V::Mul( m0, x ), V::Mul( m4, y ) ), V::Mul( m8, z ) ), m12 );
		const F cy = V::Add( V::Add( V::Add( V::Mul( m1, x ), V::Mul( m5, y ) ), V::Mul( m9, z ) ), m13 );
		const F cz = V::Add( V::Add( V::Add( V::Mul( m2, x ), V::Mul( m6, y ) ), V::Mul( m10, z ) ), m14 );
		const F cw = V::Add( V::Add( V::Add( V::Mul( m3, x ), V::Mul( m7, y ) ), V::Mul( m11, z ) ), m15 );
		const F depth = V::Neg( V::Add( V::Add( V::Add( V::Mul( e0, x ), V::Mul( e1, y ) ), V::Mul( e2, z ) ), e3 ) );

		// zero times a finite number is zero; times an infinity or NaN it is NaN
		const F finite = V::Add( V::Add( V::Add( V::Mul( cx, zero ), V::Mul( cy, zero ) ),
			V::Add( V::Mul( cz, zero ), V::Mul( cw, zero ) ) ), V::Mul( depth, zero ) );
		const unsigned int finiteBits = V::Bits( V::Equal( finite, zero ) );
		const unsigned int inFrontBits = V::Bits( V::And( V::LessEqual( zero, V::Add( cz, cw ) ), V::LessEqual( minW, cw ) ) );
		if ( finiteBits != 0xFu || inFrontBits == 0u ) {
			continue;
		}
		if ( inFrontBits != 0xFu ) {
			ProjectStraddler<V>( setup, positions[i], out );
			continue;
		}

		float d[4];
		V::Store( d, depth );
		if ( out.vertCount == 4u ) {
			out.viewDepth = MaxF( 1e-3f, ( d[0] + d[1] + d[2] + d[3] ) / 4.0f );
		} else {
			out.viewDepth = MaxF( 1e-3f, ( d[0] + d[1] + d[2] ) / 3.0f );
		}

		const F invW = V::Div( one, cw );
		const F nx = V::Mul( cx, invW );
		const F ny = V::Mul( cy, invW );
		V::Store( out.ndcX, nx );
		V::Store( out.ndcY, ny );
		float cross[4];
		V::Store( cross, V::Sub( V::Mul( nx, V::Next( ny ) ), V::Mul( V::Next( nx ), ny ) ) );
		const float signedArea2 = cross[0] + cross[1] + cross[2] + cross[3];
		FinishPreparedPrim<V>( setup, out.ndcX, out.ndcY, out.vertCount, V::Bounds( nx, ny ), signedArea2, true, out );
	}
}

/*
===============================================================================

	Back-to-front order

===============================================================================
*/

struct SortKey_t {
	uint32_t	key;			// complemented depth bits: ascending keys run back to front
	uint32_t	primIndex;
};

static inline SortKey_t MakeSortKey( float viewDepth, uint32_t primIndex ) {
	// view depths are positive, so their bit patterns order like their values
	uint32_t bits;
	std::memcpy( &bits, &viewDepth, sizeof( bits ) );
	return SortKey_t{ ~bits, primIndex };
}

// Stable sort by key. scratch holds count entries.
static inline void SortByKey( SortKey_t *keys, SortKey_t *scratch, int count ) {
	if ( count <= 48 ) {
		for ( int i = 1; i < count; ++i ) {
			const SortKey_t v = keys[i];
			int j = i;
			for ( ; j > 0 && keys[j - 1].key > v.key; --j ) {
				keys[j] = keys[j - 1];
			}
			keys[j] = v;
		}
		return;
	}
	uint32_t histogram[4][256];
	std::memset( histogram, 0, sizeof( histogram ) );
	for ( int i = 0; i < count; ++i ) {
		const uint32_t k = keys[i].key;
		histogram[0][k & 0xFFu]++;
		histogram[1][( k >> 8 ) & 0xFFu]++;
		histogram[2][( k >> 16 ) & 0xFFu]++;
		histogram[3][k >> 24]++;
	}
	SortKey_t *src = keys;
	SortKey_t *dst = scratch;
	for ( int pass = 0; pass < 4; ++pass ) {
		uint32_t *h = histogram[pass];
		const int shift = pass * 8;
		if ( h[( src[0].key >> shift ) & 0xFFu] == static_cast<uint32_t>( count ) ) {
			continue;	// every key has this digit
		}
		uint32_t running = 0u;
		for ( int d = 0; d < 256; ++d ) {
			const uint32_t n = h[d];
			h[d] = running;
			running += n;
		}
		for ( int i = 0; i < count; ++i ) {
			dst[h[( src[i].key >> shift ) & 0xFFu]++] = src[i];
		}
		std::swap( src, dst );
	}
	if ( src != keys ) {
		std::memcpy( keys, src, static_cast<size_t>( count ) * sizeof( SortKey_t ) );
	}
}

// Primitives at one depth are ordered by ( sourceSurf, sourcePrim ). Input that
// already arrives in that order needs no work, because the sort is stable.
static inline void OrderEqualDepths( SortKey_t *keys, int count, const PrimAttributes_t *attributes ) {
	auto before = [attributes]( const SortKey_t &a, const SortKey_t &b ) {
		const PrimAttributes_t &pa = attributes[a.primIndex];
		const PrimAttributes_t &pb = attributes[b.primIndex];
		if ( pa.sourceSurfIndex != pb.sourceSurfIndex ) {
			return pa.sourceSurfIndex < pb.sourceSurfIndex;
		}
		return pa.sourcePrimIndex < pb.sourcePrimIndex;
	};
	for ( int i = 1; i < count; ) {
		if ( keys[i].key != keys[i - 1].key ) {
			++i;
			continue;
		}
		const int first = i - 1;
		while ( i < count && keys[i].key == keys[first].key ) {
			++i;
		}
		std::stable_sort( keys + first, keys + i, before );
	}
}

/*
===============================================================================

	Tile coverage

===============================================================================
*/

// Inward half-planes n.x * x + n.y * y + c of an outline, one lane per edge.
struct EdgeSet_t {
	int			count;
	float		nx[8];
	float		ny[8];
	float		c[8];
};

template <class V>
static inline void BuildQuadEdges( const PreparedPrim_t &p, EdgeSet_t &edges ) {
	typedef typename V::F F;
	const F x = V::Load( p.ndcX );
	const F y = V::Load( p.ndcY );
	const F orient = V::Set( ( p.flags & PRIM_FLAG_REVERSED ) ? -1.0f : 1.0f );
	const F nx = V::Mul( V::Neg( V::Sub( V::Next( y ), y ) ), orient );
	const F ny = V::Mul( V::Sub( V::Next( x ), x ), orient );
	V::Store( edges.nx, nx );
	V::Store( edges.ny, ny );
	V::Store( edges.c, V::Neg( V::Add( V::Mul( nx, x ), V::Mul( ny, y ) ) ) );
	edges.count = 4;
	if ( p.vertCount == 3u ) {
		// the edge between a triangle's repeated corners bounds nothing
		edges.nx[2] = 0.0f;
		edges.ny[2] = 0.0f;
		edges.c[2] = 1.0f;
	}
}

static inline void BuildOutlineEdges( const float *x, const float *y, int count, bool reversed, EdgeSet_t &edges ) {
	const float orient = reversed ? -1.0f : 1.0f;
	for ( int e = 0; e < count; ++e ) {
		const int en = ( e + 1 < count ) ? ( e + 1 ) : 0;
		const float ex = x[en] - x[e];
		const float ey = y[en] - y[e];
		edges.nx[e] = -ey * orient;
		edges.ny[e] = ex * orient;
		edges.c[e] = -( edges.nx[e] * x[e] + edges.ny[e] * y[e] );
	}
	for ( int e = count; e < 8; ++e ) {
		edges.nx[e] = 0.0f;
		edges.ny[e] = 0.0f;
		edges.c[e] = 1.0f;
	}
	edges.count = 8;
}

static constexpr float TILE_OVERLAP_EPSILON = 1e-7f;

static inline uint64_t RowMaskWord( int firstTile, int lastTile, int word ) {
	const int lo = ( firstTile > word * 64 ) ? ( firstTile - word * 64 ) : 0;
	const int hi = ( lastTile < word * 64 + 63 ) ? ( lastTile - word * 64 ) : 63;
	if ( lo > hi ) {
		return 0u;
	}
	return ( ~0ull >> ( 63 - ( hi - lo ) ) ) << lo;
}

// Sets a bit in touch[ty] for every tile the primitive overlaps, which is the
// set CoverTiles gives a non-zero coverage. edges is unused for boxes. Rows
// tileMinY..tileMaxY are written. Returns false when no tile is touched.
template <class V>
static bool TouchRows( const TileGrid_t &g, const PreparedPrim_t &p, const EdgeSet_t &edges, RowBits_t *touch ) {
	typedef typename V::F F;
	static constexpr int LANES = 4;
	const int firstChunk = p.tileMinX / LANES;
	const int numChunks = p.tileMaxX / LANES - firstChunk + 1;
	const F epsilon = V::Set( TILE_OVERLAP_EPSILON );
	const F zero = V::Set( 0.0f );
	const F primMinX = V::Set( p.ndcMinX );
	const F primMaxX = V::Set( p.ndcMaxX );
	const bool box = ( p.flags & PRIM_FLAG_FAST_AABB ) != 0u;
	const int edgeCount = box ? 0 : edges.count;

	unsigned int columnBits[MAX_TILES_X / LANES];
	F edgeX[8][MAX_TILES_X / LANES];
	RowBits_t columns;
	for ( int w = 0; w < MAX_ROW_WORDS; ++w ) {
		columns.w[w] = 0u;
	}
	for ( int k = 0; k < numChunks; ++k ) {
		const int tx = ( firstChunk + k ) * LANES;
		const F tileMin = V::Load( g.minX + tx );
		const F overlap = V::Sub( V::Min( V::Load( g.maxX + tx ), primMaxX ), V::Max( tileMin, primMinX ) );
		const uint64_t bits = ( static_cast<uint64_t>( V::Bits( V::Less( epsilon, overlap ) ) ) << ( tx & 63 ) )
			& RowMaskWord( p.tileMinX, p.tileMaxX, tx >> 6 );
		columns.w[tx >> 6] |= bits;
		columnBits[k] = static_cast<unsigned int>( bits >> ( tx & 63 ) );
		for ( int e = 0; e < edgeCount; ++e ) {
			const float nx = edges.nx[e];
			edgeX[e][k] = V::Add( V::Mul( V::Set( nx ), tileMin ), V::Set( ( nx >= 0.0f ) ? nx * g.tileNdcW : 0.0f ) );
		}
	}

	uint64_t any = 0u;
	for ( int ty = p.tileMinY; ty <= p.tileMaxY; ++ty ) {
		RowBits_t row;
		for ( int w = 0; w < MAX_ROW_WORDS; ++w ) {
			row.w[w] = 0u;
		}
		const float tileMinY = g.minY[ty];
		const float tileMaxY = g.maxY[ty];
		const float overlapY = MinF( tileMaxY, p.ndcMaxY ) - MaxF( tileMinY, p.ndcMinY );
		if ( overlapY > TILE_OVERLAP_EPSILON ) {
			if ( box ) {
				row = columns;
			} else {
				const F top = V::Set( tileMaxY );
				const F bottom = V::Set( tileMinY );
				F edgeY[8];
				for ( int e = 0; e < edgeCount; e += 4 ) {
					const F ny = V::Load( edges.ny + e );
					const F c = V::Load( edges.c + e );
					const F reach = V::Add( V::Mul( ny, V::Select( V::LessEqual( zero, ny ), top, bottom ) ), c );
					edgeY[e + 0] = V::template Splat<0>( reach );
					edgeY[e + 1] = V::template Splat<1>( reach );
					edgeY[e + 2] = V::template Splat<2>( reach );
					edgeY[e + 3] = V::template Splat<3>( reach );
				}
				for ( int k = 0; k < numChunks; ++k ) {
					const int tx = ( firstChunk + k ) * LANES;
					typename V::M inside = V::And(
						V::And( V::Less( epsilon, V::Add( edgeX[0][k], edgeY[0] ) ), V::Less( epsilon, V::Add( edgeX[1][k], edgeY[1] ) ) ),
						V::And( V::Less( epsilon, V::Add( edgeX[2][k], edgeY[2] ) ), V::Less( epsilon, V::Add( edgeX[3][k], edgeY[3] ) ) ) );
					for ( int e = 4; e < edgeCount; ++e ) {
						inside = V::And( inside, V::Less( epsilon, V::Add( edgeX[e][k], edgeY[e] ) ) );
					}
					row.w[tx >> 6] |= static_cast<uint64_t>( V::Bits( inside ) & columnBits[k] ) << ( tx & 63 );
				}
			}
		}
		touch[ty] = row;
		for ( int w = 0; w < MAX_ROW_WORDS; ++w ) {
			any |= row.w[w];
		}
	}
	return any != 0u;
}

#if defined( OPENQ4_TB_AVX2 )
// TouchRows eight tiles at a time.
OPENQ4_TB_AVX2_TARGET
static bool TouchRowsAvx2( const TileGrid_t &g, const PreparedPrim_t &p, const EdgeSet_t &edges, RowBits_t *touch ) {
	static constexpr int LANES = 8;
	const int firstChunk = p.tileMinX / LANES;
	const int numChunks = p.tileMaxX / LANES - firstChunk + 1;
	const __m256 epsilon = _mm256_set1_ps( TILE_OVERLAP_EPSILON );
	const __m256 primMinX = _mm256_set1_ps( p.ndcMinX );
	const __m256 primMaxX = _mm256_set1_ps( p.ndcMaxX );
	const bool box = ( p.flags & PRIM_FLAG_FAST_AABB ) != 0u;
	const int edgeCount = box ? 0 : edges.count;

	unsigned int columnBits[MAX_TILES_X / LANES];
	__m256 edgeX[8][MAX_TILES_X / LANES];
	RowBits_t columns;
	for ( int w = 0; w < MAX_ROW_WORDS; ++w ) {
		columns.w[w] = 0u;
	}
	const __m256 tileW = _mm256_set1_ps( g.tileNdcW );
	const __m256 nxAll = _mm256_loadu_ps( edges.nx );
	const __m256 stepAll = _mm256_and_ps( _mm256_cmp_ps( nxAll, _mm256_setzero_ps(), _CMP_GE_OQ ), _mm256_mul_ps( nxAll, tileW ) );
	float step[8];
	_mm256_storeu_ps( step, stepAll );
	for ( int k = 0; k < numChunks; ++k ) {
		const int tx = ( firstChunk + k ) * LANES;
		const __m256 tileMin = _mm256_loadu_ps( g.minX + tx );
		const __m256 overlap = _mm256_sub_ps( _mm256_min_ps( _mm256_loadu_ps( g.maxX + tx ), primMaxX ),
			_mm256_max_ps( tileMin, primMinX ) );
		const unsigned int laneBits = static_cast<unsigned int>( _mm256_movemask_ps( _mm256_cmp_ps( epsilon, overlap, _CMP_LT_OQ ) ) );
		const uint64_t bits = ( static_cast<uint64_t>( laneBits ) << ( tx & 63 ) )
			& RowMaskWord( p.tileMinX, p.tileMaxX, tx >> 6 );
		columns.w[tx >> 6] |= bits;
		columnBits[k] = static_cast<unsigned int>( bits >> ( tx & 63 ) );
		for ( int e = 0; e < edgeCount; ++e ) {
			edgeX[e][k] = _mm256_add_ps( _mm256_mul_ps( _mm256_broadcast_ss( &edges.nx[e] ), tileMin ), _mm256_broadcast_ss( &step[e] ) );
		}
	}

	uint64_t any = 0u;
	const __m256 nyAll = _mm256_loadu_ps( edges.ny );
	const __m256 cAll = _mm256_loadu_ps( edges.c );
	const __m256 upward = _mm256_cmp_ps( nyAll, _mm256_setzero_ps(), _CMP_GE_OQ );
	for ( int ty = p.tileMinY; ty <= p.tileMaxY; ++ty ) {
		RowBits_t row;
		for ( int w = 0; w < MAX_ROW_WORDS; ++w ) {
			row.w[w] = 0u;
		}
		const float tileMinY = g.minY[ty];
		const float tileMaxY = g.maxY[ty];
		const float overlapY = MinF( tileMaxY, p.ndcMaxY ) - MaxF( tileMinY, p.ndcMinY );
		if ( overlapY > TILE_OVERLAP_EPSILON ) {
			if ( box ) {
				row = columns;
			} else {
				float edgeY[8];
				_mm256_storeu_ps( edgeY, _mm256_add_ps( _mm256_mul_ps( nyAll,
					_mm256_blendv_ps( _mm256_set1_ps( tileMinY ), _mm256_set1_ps( tileMaxY ), upward ) ), cAll ) );
				const __m256 y0 = _mm256_broadcast_ss( &edgeY[0] );
				const __m256 y1 = _mm256_broadcast_ss( &edgeY[1] );
				const __m256 y2 = _mm256_broadcast_ss( &edgeY[2] );
				const __m256 y3 = _mm256_broadcast_ss( &edgeY[3] );
				for ( int k = 0; k < numChunks; ++k ) {
					const int tx = ( firstChunk + k ) * LANES;
					__m256 inside = _mm256_and_ps(
						_mm256_and_ps( _mm256_cmp_ps( epsilon, _mm256_add_ps( edgeX[0][k], y0 ), _CMP_LT_OQ ),
							_mm256_cmp_ps( epsilon, _mm256_add_ps( edgeX[1][k], y1 ), _CMP_LT_OQ ) ),
						_mm256_and_ps( _mm256_cmp_ps( epsilon, _mm256_add_ps( edgeX[2][k], y2 ), _CMP_LT_OQ ),
							_mm256_cmp_ps( epsilon, _mm256_add_ps( edgeX[3][k], y3 ), _CMP_LT_OQ ) ) );
					for ( int e = 4; e < edgeCount; ++e ) {
						inside = _mm256_and_ps( inside,
							_mm256_cmp_ps( epsilon, _mm256_add_ps( edgeX[e][k], _mm256_broadcast_ss( &edgeY[e] ) ), _CMP_LT_OQ ) );
					}
					row.w[tx >> 6] |= static_cast<uint64_t>( static_cast<unsigned int>( _mm256_movemask_ps( inside ) ) & columnBits[k] ) << ( tx & 63 );
				}
			}
		}
		touch[ty] = row;
		for ( int w = 0; w < MAX_ROW_WORDS; ++w ) {
			any |= row.w[w];
		}
	}
	_mm256_zeroupper();
	return any != 0u;
}
#endif

typedef bool ( *touchRows_t )( const TileGrid_t &g, const PreparedPrim_t &p, const EdgeSet_t &edges, RowBits_t *touch );

// Coverage of every tile in the primitive's tile range as 1..255, or 0 for the
// tiles it does not reach. Small primitives are measured by clipping, the rest
// by a cheap estimate. Returns the number of tiles touched.
static inline int CoverTiles( const TileGrid_t &g, const PreparedPrim_t &p, const EdgeSet_t &edges,
		const float *outlineX, const float *outlineY, int outlineCount, uint8_t *coverage, float &maxCoverage ) {
	const int width = p.tileMaxX - p.tileMinX + 1;
	const bool smallPrim = ( p.flags & PRIM_FLAG_SMALL ) != 0u;
	const bool box = ( p.flags & PRIM_FLAG_FAST_AABB ) != 0u;
	int touched = 0;
	maxCoverage = 0.0f;
	for ( int ty = p.tileMinY; ty <= p.tileMaxY; ++ty, coverage += width ) {
		const float tileMinY = g.minY[ty];
		const float tileMaxY = g.maxY[ty];
		const float overlapY = MinF( tileMaxY, p.ndcMaxY ) - MaxF( tileMinY, p.ndcMinY );
		if ( overlapY <= TILE_OVERLAP_EPSILON ) {
			std::memset( coverage, 0, static_cast<size_t>( width ) );
			continue;
		}
		for ( int tx = p.tileMinX; tx <= p.tileMaxX; ++tx ) {
			uint8_t &dst = coverage[tx - p.tileMinX];
			dst = 0u;
			const float tileMinX = g.minX[tx];
			const float tileMaxX = g.maxX[tx];
			const float overlapX = MinF( tileMaxX, p.ndcMaxX ) - MaxF( tileMinX, p.ndcMinX );
			if ( overlapX <= TILE_OVERLAP_EPSILON ) {
				continue;
			}
			float cov;
			if ( box ) {
				cov = ClampF( ( overlapX * overlapY ) * g.invTileNdcArea, 0.0f, 1.0f );
			} else {
				bool outside = false;
				bool full = true;
				for ( int e = 0; e < edges.count; ++e ) {
					const float nx = edges.nx[e];
					const float ny = edges.ny[e];
					const float base = nx * tileMinX;
					const float farthest = base + ( ( nx >= 0.0f ) ? nx * g.tileNdcW : 0.0f )
						+ ( ny * ( ( ny >= 0.0f ) ? tileMaxY : tileMinY ) + edges.c[e] );
					if ( farthest <= TILE_OVERLAP_EPSILON ) {
						outside = true;
						break;
					}
					const float nearest = base + ( ( nx < 0.0f ) ? nx * g.tileNdcW : 0.0f )
						+ ( ny * ( ( ny >= 0.0f ) ? tileMinY : tileMaxY ) + edges.c[e] );
					full = full && !( nearest < 0.0f );
				}
				if ( outside ) {
					continue;
				}
				cov = 1.0f;
				if ( !full ) {
					if ( smallPrim ) {
						const float overlapNdc = ComputePolyTileOverlapAreaNdc( outlineX, outlineY, outlineCount,
							tileMinX, tileMaxX, tileMinY, tileMaxY );
						if ( overlapNdc <= 1e-9f ) {
							continue;
						}
						cov = ClampF( overlapNdc * g.invTileNdcArea, 0.0f, 1.0f );
					} else {
						cov = ClampF( overlapX * ( overlapY * g.invTileNdcArea ) * 0.55f, 0.05f, 1.0f );
					}
				}
			}
			maxCoverage = MaxF( maxCoverage, cov );
			dst = static_cast<uint8_t>( ClampI( static_cast<int>( cov * 255.0f + 0.5f ), 1, 255 ) );
			++touched;
		}
	}
	return touched;
}

// CoverTiles for a primitive that is not small and whose touched tiles are
// already known. Adds up the coverage of the touched and the kept tiles, and
// stores the coverage bytes when coverage is not null.
template <class V>
static inline void MeasureTiles( const TileGrid_t &g, const PreparedPrim_t &p, const EdgeSet_t &edges,
		const RowBits_t *touch, const RowBits_t *kept, uint8_t *coverage, uint32_t &touchedSum, uint32_t &keptSum ) {
	typedef typename V::F F;
	static constexpr int LANES = 4;
	const int firstChunk = p.tileMinX / LANES;
	const int numChunks = p.tileMaxX / LANES - firstChunk + 1;
	const int width = p.tileMaxX - p.tileMinX + 1;
	const bool box = ( p.flags & PRIM_FLAG_FAST_AABB ) != 0u;
	const int edgeCount = box ? 0 : edges.count;
	const F zero = V::Set( 0.0f );
	const F one = V::Set( 1.0f );
	const F primMinX = V::Set( p.ndcMinX );
	const F primMaxX = V::Set( p.ndcMaxX );
	const F scale = V::Set( 255.0f );
	const F half = V::Set( 0.5f );
	// Whole numbers up to 255 * MAX_TILES_X * MAX_TILES_Y are exact in a float.
	static_assert( 255 * MAX_TILES_X * MAX_TILES_Y < ( 1 << 24 ), "coverage sums are exact" );
	F touchedLanes = zero;
	F keptLanes = zero;

	F overlapX[MAX_TILES_X / LANES];
	F edgeX[8][MAX_TILES_X / LANES];
	for ( int k = 0; k < numChunks; ++k ) {
		const int tx = ( firstChunk + k ) * LANES;
		const F tileMin = V::Load( g.minX + tx );
		overlapX[k] = V::Sub( V::Min( V::Load( g.maxX + tx ), primMaxX ), V::Max( tileMin, primMinX ) );
		for ( int e = 0; e < edgeCount; ++e ) {
			const float nx = edges.nx[e];
			edgeX[e][k] = V::Add( V::Mul( V::Set( nx ), tileMin ), V::Set( ( nx < 0.0f ) ? nx * g.tileNdcW : 0.0f ) );
		}
	}
	for ( int ty = p.tileMinY; ty <= p.tileMaxY; ++ty ) {
		const float tileMinY = g.minY[ty];
		const float tileMaxY = g.maxY[ty];
		const float overlapY = MinF( tileMaxY, p.ndcMaxY ) - MaxF( tileMinY, p.ndcMinY );
		const F boxHeight = V::Set( overlapY );
		const F invArea = V::Set( g.invTileNdcArea );
		const F edgeHeight = V::Set( overlapY * g.invTileNdcArea );
		F edgeY[8];
		for ( int e = 0; e < edgeCount; ++e ) {
			const float ny = edges.ny[e];
			edgeY[e] = V::Set( ny * ( ( ny >= 0.0f ) ? tileMinY : tileMaxY ) + edges.c[e] );
		}
		for ( int k = 0; k < numChunks; ++k ) {
			const int tx = ( firstChunk + k ) * LANES;
			const unsigned int touchBits = static_cast<unsigned int>( touch[ty].w[tx >> 6] >> ( tx & 63 ) ) & 0xFu;
			F quantized = zero;
			if ( touchBits != 0u ) {
				F cov;
				if ( box ) {
					cov = V::Min( V::Max( V::Mul( V::Mul( overlapX[k], boxHeight ), invArea ), zero ), one );
				} else {
					typename V::M partial = V::Less( V::Add( edgeX[0][k], edgeY[0] ), zero );
					for ( int e = 1; e < edgeCount; ++e ) {
						partial = V::Or( partial, V::Less( V::Add( edgeX[e][k], edgeY[e] ), zero ) );
					}
					const F estimate = V::Min( V::Max( V::Mul( V::Mul( overlapX[k], edgeHeight ), V::Set( 0.55f ) ), V::Set( 0.05f ) ), one );
					cov = V::Select( partial, estimate, one );
				}
				quantized = V::Min( V::Max( V::RoundToZero( V::Add( V::Mul( cov, scale ), half ) ), one ), scale );
				quantized = V::Select( V::FromBits( touchBits ), quantized, zero );
				touchedLanes = V::Add( touchedLanes, quantized );
				if ( kept != nullptr ) {
					const unsigned int keptBits = static_cast<unsigned int>( kept[ty].w[tx >> 6] >> ( tx & 63 ) ) & 0xFu;
					keptLanes = V::Add( keptLanes, V::Select( V::FromBits( keptBits ), quantized, zero ) );
				}
			}
			if ( coverage != nullptr ) {
				float lanes[LANES];
				V::Store( lanes, quantized );
				uint8_t *row = coverage + ( ty - p.tileMinY ) * width - p.tileMinX;
				for ( int i = 0; i < LANES; ++i ) {
					if ( tx + i >= p.tileMinX && tx + i <= p.tileMaxX ) {
						row[tx + i] = static_cast<uint8_t>( lanes[i] );
					}
				}
			}
		}
	}
	float lanes[LANES];
	V::Store( lanes, touchedLanes );
	touchedSum = static_cast<uint32_t>( lanes[0] + lanes[1] + lanes[2] + lanes[3] );
	V::Store( lanes, keptLanes );
	keptSum = static_cast<uint32_t>( lanes[0] + lanes[1] + lanes[2] + lanes[3] );
}

/*
===============================================================================

	Work records

===============================================================================
*/

static constexpr uint32_t NOT_CLIPPED = 0xFFFFFFFFu;

// A primitive that is drawn, whole or as slice clipSlice. It only has less than
// FULL_STRENGTH while the cap fades.
static constexpr uint32_t FULL_STRENGTH = 255u;

struct Survivor_t {
	uint32_t	primIndex;
	uint32_t	clipSlice;
	uint32_t	strength;
};

struct ClipSlice_t {
	uint32_t	vertOffset;
	uint32_t	vertCount;
	uint32_t	indexOffset;
	uint32_t	indexCount;
};

// The part of a cloud inside one tile column, shared by the tiles of that column.
struct ClipColumn_t {
	bool			valid;
	ClipPolygon_t	poly;
	ClipVert_t		pool[CLIP_POOL_PAIR];
};

struct SchedNode_t {
	uint32_t	survivor;
	uint32_t	nextNode;
};

// A draw that primitives of its state can still join.
struct SchedRun_t {
	uint64_t				stateKey;
	uint32_t				stateIndex;
	TransparencyStream_t	stream;
	uint32_t				count;
	uint32_t				headNode;
	uint32_t				tailNode;
};

struct FlushedRun_t {
	uint64_t				stateKey;
	uint32_t				stateIndex;
	TransparencyStream_t	stream;
	uint32_t				itemBegin;
	uint32_t				itemCount;
	uint32_t				breaksBefore;
};

struct StreamEmitItem_t {
	uint32_t	primIndex;
	uint32_t	clipSlice;
	uint32_t	baseVert;
	uint32_t	vertCount;
	uint32_t	baseIndex;
	uint32_t	indexCount;
	uint32_t	strength;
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
	BatchConfig_t							config;			// sanitized by BeginTransparencyView
	detail::TileGrid_t						grid;
	detail::ProjectionSetup_t				projection;
	std::vector<detail::PreparedPrim_t>		prepared;
	std::vector<detail::SortKey_t>			sortKeys;
	std::vector<detail::SortKey_t>			sortScratch;
	std::vector<int32_t>					layerCounts;	// both streams, built by EstimateTransparencyCap

	// Tile capping. One bit per tile, rowWords words per row.
	std::vector<uint64_t>					fullTiles[2];
	std::vector<uint64_t>					layerPlanes[2];	// binary layer counters, one bit plane per word
	std::vector<uint64_t>					rawPlanes;
	std::vector<uint64_t>					cappedTileBits;
	std::vector<uint64_t>					opaqueTiles;	// closed by opacity, next layer still marks the depth
	std::vector<uint64_t>					opaqueNow;
	std::vector<float>						tileTransmittance;
	std::vector<uint16_t>					tileKept;
	std::vector<uint8_t>					coverage;
	std::vector<uint8_t>					tileRawHeat;
	std::vector<uint8_t>					tileCappedHeat;

	std::vector<detail::Survivor_t>			survivors;		// nearest first
	std::vector<detail::ClipSlice_t>		clipSlices;
	std::vector<BatchVertex_t>				clipScratchVerts;
	std::vector<uint32_t>					clipScratchIndexes;
	std::vector<uint8_t>					featherCornerWeights;
	std::vector<uint8_t>					featherTileClass;
	std::vector<detail::ClipColumn_t>		clipColumns;

	std::vector<uint32_t>					classicPrims;	// what a fade still draws in the classic order
	std::vector<detail::SchedNode_t>		schedNodes;
	std::vector<detail::SchedRun_t>			schedRuns;		// in draw order
	std::vector<detail::FlushedRun_t>		flushedRuns;
	std::vector<detail::StreamEmitItem_t>	streamItems[2];
	std::vector<openq4::bse::ParticleEmitSpan> emitSpans;

	// The plan: outRuns in draw order over emittedVerts vertices and one index
	// stream per optical class.
	std::vector<BatchRun_t>					outRuns;
	uint32_t								emittedVerts;
	uint32_t								emittedIndexes[2];
	BatchStats_t							stats;

	// Only BuildTransparencyBatches fills these.
	std::vector<PrimPositions_t>			inputPositions;
	std::vector<PrimAttributes_t>			inputAttributes;
	std::vector<BatchVertex_t>				outVerts;
	std::vector<uint32_t>					outAbsorbingIndexes;
	std::vector<uint32_t>					outEmissiveIndexes;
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

namespace detail {

static inline BatchConfig_t SanitizeConfig( const BatchConfig_t &raw ) {
	BatchConfig_t cfg = raw;
	cfg.tileSize = ClampI( cfg.tileSize > 0 ? cfg.tileSize : 64, 16, 256 );
	cfg.maxLayersPerTile = ClampI( cfg.maxLayersPerTile > 0 ? cfg.maxLayersPerTile : 8, 1, MAX_LAYERS_CAP );
	cfg.minTileCoverage = ClampF( cfg.minTileCoverage, 0.0f, 1.0f );
	cfg.opacityCutoff = ClampF( cfg.opacityCutoff, 0.50f, 1.0f );
	cfg.capFade = ClampI( cfg.capFade, 0, CAP_FADE_STEPS - 1 );
	cfg.simdLevel = ResolveSimdLevel( cfg.simdLevel );
	if ( cfg.parallelThreshold <= 0 ) {
		cfg.parallelThreshold = 256;
	}
	return cfg;
}

// Conservative effective opacity (0.25x accounts for soft circular smoke sprite textures).
static inline float EffectiveLayerOpacity( float avgAlpha, float coverage ) {
	return ClampF( avgAlpha * coverage * 0.25f, 0.0f, 0.85f );
}

static inline int LayersKeptBeforeOpacityCutoff( const BatchConfig_t &cfg ) {
	return ( cfg.maxLayersPerTile < 4 ) ? cfg.maxLayersPerTile : 4;
}

// True when so many of the most opaque layers possible would reach the opacity
// cutoff before the layer cap. Otherwise no tile can, whatever it holds.
static inline bool OpacityCutoffCanFire( const BatchConfig_t &cfg ) {
	if ( cfg.opacityCutoff >= 0.999f ) {
		return false;
	}
	const int cap = cfg.maxLayersPerTile;
	const int minKeep = LayersKeptBeforeOpacityCutoff( cfg );
	float transmittance = 1.0f;
	for ( int kept = 0; kept < cap; ++kept ) {
		if ( kept >= minKeep && ( 1.0f - transmittance ) >= cfg.opacityCutoff ) {
			return true;
		}
		transmittance *= ( 1.0f - EffectiveLayerOpacity( 1.0f, 1.0f ) );
	}
	return false;
}

} // namespace detail

/*
===============================================================================

	Stage 1: projection

===============================================================================
*/
// Sets up ws for primCount primitives of one view. Returns false when there is
// nothing to do.
inline bool BeginTransparencyView( const float worldViewMatrix[16], const float worldViewProjMatrix[16],
		const BatchConfig_t &rawConfig, int primCount, TransparencyBatchWorkspace_t &ws ) {
	ws.config = detail::SanitizeConfig( rawConfig );
	if ( primCount <= 0 || ws.config.viewportWidth <= 0 || ws.config.viewportHeight <= 0 ) {
		return false;
	}
	detail::BuildTileGrid( ws.config, ws.grid );
	std::memcpy( ws.projection.mvp, worldViewProjMatrix, sizeof( ws.projection.mvp ) );
	ws.projection.grid = &ws.grid;
	ws.projection.eyeZ[0] = worldViewMatrix[2];
	ws.projection.eyeZ[1] = worldViewMatrix[6];
	ws.projection.eyeZ[2] = worldViewMatrix[10];
	ws.projection.eyeZ[3] = worldViewMatrix[14];
	ws.projection.minTileCoverage = ws.config.minTileCoverage;
	detail::EnsureSize( ws.prepared, static_cast<size_t>( primCount ) );
	return true;
}

// Projects primitives [begin, end). Separate ranges may run on separate threads.
inline void ProjectTransparencyPrims( const PrimitiveSet_t &set, int begin, int end, TransparencyBatchWorkspace_t &ws ) {
	if ( ws.config.simdLevel == SIMD_LEVEL_SCALAR ) {
		detail::ProjectPrims<detail::ScalarVec4>( ws.projection, set.positions, set.attributes, begin, end, ws.prepared.data() );
	} else {
		detail::ProjectPrims<detail::NativeVec4>( ws.projection, set.positions, set.attributes, begin, end, ws.prepared.data() );
	}
}

/*
===============================================================================

	Stage 2: what capping could save

===============================================================================
*/
struct CapEstimate_t {
	int			prims;				// visible primitives
	int			peakLayers;			// most layers of one stream over one tile, by bounding box
	double		visibleAreaPx;
	double		savedAreaPx;		// expected fill that capping removes

	void Clear() {
		prims = 0;
		peakLayers = 0;
		visibleAreaPx = 0.0;
		savedAreaPx = 0.0;
	}
};

namespace detail {

// True when no tile can find enough coverage in a small primitive to cap it.
// Coverage is measured per tile, from the bounding box or by clipping, so the
// small area alone does not say so for boxes, twisted quads and cut outlines.
static inline bool SurelyExempt( const TileGrid_t &g, const BatchConfig_t &cfg, const PreparedPrim_t &p ) {
	if ( ( p.flags & ( PRIM_FLAG_CROSSES_SCREEN | PRIM_FLAG_NEAR_STRADDLE ) ) != 0u ) {
		return false;
	}
	if ( ( p.flags & PRIM_FLAG_FAST_AABB ) != 0u ) {
		const float boxArea = ( p.ndcMaxX - p.ndcMinX ) * ( p.ndcMaxY - p.ndcMinY );
		return boxArea * g.invTileNdcArea < cfg.minTileCoverage * 0.999f;
	}
	if ( p.vertCount == 4u ) {
		int left = 0;
		for ( int v = 0; v < 4; ++v ) {
			const int a = ( v + 1 ) & 3;
			const int b = ( v + 2 ) & 3;
			const float turn = ( p.ndcX[a] - p.ndcX[v] ) * ( p.ndcY[b] - p.ndcY[a] )
				- ( p.ndcY[a] - p.ndcY[v] ) * ( p.ndcX[b] - p.ndcX[a] );
			left += ( turn >= 0.0f ) ? 1 : 0;
		}
		if ( left != 0 && left != 4 ) {
			return false;
		}
	}
	return p.uncappedAreaPx < g.smallExemptAreaPx * 0.999f;
}

} // namespace detail

// Adds primitives [begin, end), one independently capped sort band, to estimate.
// A bounding box covers every tile its primitive touches, so peakLayers is an
// upper bound.
inline void EstimateTransparencyCap( int begin, int end, TransparencyBatchWorkspace_t &ws, CapEstimate_t &estimate ) {
	const detail::TileGrid_t &g = ws.grid;
	const int stride = g.tilesX + 1;
	const size_t streamCells = static_cast<size_t>( stride ) * static_cast<size_t>( g.tilesY + 1 );
	ws.layerCounts.assign( streamCells * 2u, 0 );
	double area[2] = { 0.0, 0.0 };

	for ( int i = begin; i < end; ++i ) {
		const detail::PreparedPrim_t &p = ws.prepared[static_cast<size_t>( i )];
		if ( ( p.flags & detail::PRIM_FLAG_VISIBLE ) == 0u ) {
			continue;
		}
		estimate.prims++;
		estimate.visibleAreaPx += p.uncappedAreaPx;
		if ( ( p.flags & detail::PRIM_FLAG_SMALL ) != 0u && detail::SurelyExempt( g, ws.config, p ) ) {
			continue;
		}
		area[p.stream] += p.uncappedAreaPx;
		int32_t *cells = &ws.layerCounts[streamCells * p.stream];
		int32_t *top = cells + p.tileMinY * stride;
		int32_t *bottom = cells + ( p.tileMaxY + 1 ) * stride;
		top[p.tileMinX]++;
		top[p.tileMaxX + 1]--;
		bottom[p.tileMinX]--;
		bottom[p.tileMaxX + 1]++;
	}

	const int cap = ws.config.maxLayersPerTile;
	for ( int s = 0; s < 2; ++s ) {
		if ( area[s] <= 0.0 ) {
			continue;
		}
		int32_t *cells = &ws.layerCounts[streamCells * static_cast<size_t>( s )];
		int64_t total = 0;
		int64_t excess = 0;
		int peak = 0;
		for ( int ty = 0; ty < g.tilesY; ++ty ) {
			int32_t *row = cells + ty * stride;
			const int32_t *above = ( ty > 0 ) ? ( row - stride ) : nullptr;
			int32_t running = 0;
			for ( int tx = 0; tx < g.tilesX; ++tx ) {
				running += row[tx];
				const int32_t layers = running + ( above ? above[tx] : 0 );
				row[tx] = layers;
				total += layers;
				excess += ( layers > cap ) ? ( layers - cap ) : 0;
				peak = ( layers > peak ) ? layers : peak;
			}
		}
		estimate.peakLayers = ( peak > estimate.peakLayers ) ? peak : estimate.peakLayers;
		if ( total > 0 ) {
			estimate.savedAreaPx += area[s] * ( static_cast<double>( excess ) / static_cast<double>( total ) );
		}
	}
}

// Processing time that capping takes against the classic path, as measured in
// running games on a laptop CPU: reading, sorting, capping and writing the
// primitives, and what is left of the draws that the exact order splits. Merging
// draws gives back little of it, because a draw is cheap next to its primitives.
static inline double EstimateCapCostNs( const CapEstimate_t &estimate ) {
	return 40000.0 + 250.0 * estimate.prims;
}

/*
===============================================================================

	Decides per view whether capping runs. It is skipped, and the view left to
	the classic path, when the estimate says it cannot repay its processing time.

	The two images differ, and so do their draw orders. So a view that is on
	screen never changes from one to the other in one step, but fades for
	CAP_FADE_STEPS frames, each way. The saving must also stay below the lower
	threshold for CAP_RELEASE_FRAMES frames before capping lets go.

===============================================================================
*/
static constexpr int CAP_RELEASE_FRAMES = 60;
static constexpr double CAP_ENGAGE_RATIO = 1.5;
static constexpr double CAP_RELEASE_RATIO = 0.75;

struct TransparencyCapGovernor_t {
	bool		onScreen;		// the previous frame showed this view
	bool		capping;
	int			capFade;
	int			idleFrames;		// frames in a row in which capping did not pay

	void Clear() {
		onScreen = false;
		capping = false;
		capFade = 0;
		idleFrames = 0;
	}
};

// Advances one frame. savedNs and costNs are the estimated nanoseconds that
// capping saves and takes. Returns the capFade to plan this view with, or -1 to
// leave it to the classic path.
static inline int StepTransparencyCapGovernor( TransparencyCapGovernor_t &gov, double savedNs, double costNs ) {
	const bool onScreen = gov.onScreen;
	gov.onScreen = true;
	if ( !gov.capping ) {
		if ( savedNs < costNs * CAP_ENGAGE_RATIO ) {
			return -1;
		}
		gov.capping = true;
		gov.capFade = onScreen ? CAP_FADE_STEPS : 0;
		gov.idleFrames = 0;
	}

	gov.idleFrames = ( savedNs >= costNs * CAP_RELEASE_RATIO ) ? 0 : ( gov.idleFrames + 1 );
	if ( gov.idleFrames >= CAP_RELEASE_FRAMES ) {
		gov.capFade++;
		if ( gov.capFade >= CAP_FADE_STEPS ) {
			gov.Clear();
			gov.onScreen = true;
			return -1;
		}
	} else if ( gov.capFade > 0 ) {
		gov.capFade--;
	}
	return gov.capFade;
}

namespace detail {

/*
===============================================================================

	Stage 4: tile capping

===============================================================================
*/

// Layer counters start at LAYER_COUNTER_FULL - cap, so the top plane is the
// set of tiles that have reached the cap.
static constexpr int LAYER_PLANES = 8;
static constexpr int LAYER_COUNTER_FULL = 1 << ( LAYER_PLANES - 1 );
static constexpr int RAW_PLANES = 20;
static_assert( MAX_LAYERS_CAP < LAYER_COUNTER_FULL, "the layer counter holds the largest cap" );

// Adds one to the counter of every tile in bits.
static inline void CountTiles( uint64_t *planes, int numPlanes, uint64_t bits ) {
	for ( int b = 0; bits != 0u && b < numPlanes; ++b ) {
		const uint64_t carry = planes[b] & bits;
		planes[b] ^= bits;
		bits = carry;
	}
}

static inline int ReadTileCounter( const uint64_t *planes, int numPlanes, int bit ) {
	int value = 0;
	for ( int b = 0; b < numPlanes; ++b ) {
		value |= static_cast<int>( ( planes[b] >> bit ) & 1u ) << b;
	}
	return value;
}

template <class V>
static inline void AppendClippedPolygon( const ClipPolygon_t &poly, const float ( *colors )[4],
		TransparencyBatchWorkspace_t &ws, ClipSlice_t &slice ) {
	const uint32_t fanBase = slice.vertCount;
	for ( int v = 0; v < poly.count; ++v ) {
		BatchVertex_t bv;
		ClipVertToBatchVert( *poly.verts[v], colors ? colors[v] : poly.verts[v]->color, bv );
		ws.clipScratchVerts.push_back( bv );
	}
	for ( int t = 1; t + 1 < poly.count; ++t ) {
		ws.clipScratchIndexes.push_back( fanBase );
		ws.clipScratchIndexes.push_back( fanBase + static_cast<uint32_t>( t ) );
		ws.clipScratchIndexes.push_back( fanBase + static_cast<uint32_t>( t + 1 ) );
	}
	slice.vertCount += static_cast<uint32_t>( poly.count );
	slice.indexCount += static_cast<uint32_t>( ( poly.count - 2 ) * 3 );
}

// The stages of alpha blends fade by alpha only, which avoids dark halos on
// smoke. Additive and screen blends fade by colour.
static inline bool FadesAlphaOnly( TransparencyFadeMode_t fadeMode, TransparencyStream_t stream ) {
	return fadeMode == FADE_ALPHA || ( fadeMode == FADE_AUTO && stream == STREAM_ABSORBING );
}

static inline void ScaleColor( uint8_t color[4], TransparencyFadeMode_t fadeMode, TransparencyStream_t stream, uint32_t strength ) {
	const bool alphaOnly = FadesAlphaOnly( fadeMode, stream );
	for ( int c = alphaOnly ? 3 : 0; c < ( alphaOnly ? 4 : 3 ); ++c ) {
		color[c] = static_cast<uint8_t>( ( color[c] * strength + FULL_STRENGTH / 2u ) / FULL_STRENGTH );
	}
}

// Cuts a large cloud down to its surviving tiles, given one bit per screen tile
// for the tiles it touches and for those it keeps. Returns the slice index, or
// NOT_CLIPPED when nothing is left of it.
//
// A bilinear weight field over the tile corners is 0 at every corner that
// touches an evicted tile and 1 elsewhere. Tiles with four full corners merge
// into maximal rectangles at full strength; the one-tile border fades to zero,
// so no tile seam shows and no triangle enters an evicted tile.
template <class V, typename FetchFn>
static inline uint32_t ClipToSurvivingTiles( const PrimitiveSet_t &set, uint32_t primIndex, const PreparedPrim_t &p,
		const RowBits_t *touch, const RowBits_t *kept, TransparencyBatchWorkspace_t &ws, FetchFn &fetchVerts,
		float &emittedAreaPx ) {
	const TileGrid_t &g = ws.grid;
	const float *m = ws.projection.mvp;
	BatchVertex_t source[4];
	fetchVerts( primIndex, source );

	ClipVert_t corners[4];
	ClipPolygon_t outline;
	outline.count = p.vertCount;
	for ( int v = 0; v < outline.count; ++v ) {
		const float x = set.positions[primIndex].xyz[v][0];
		const float y = set.positions[primIndex].xyz[v][1];
		const float z = set.positions[primIndex].xyz[v][2];
		ClipVert_t &cv = corners[v];
		cv.clip[0] = m[0] * x + m[4] * y + m[8] * z + m[12];
		cv.clip[1] = m[1] * x + m[5] * y + m[9] * z + m[13];
		cv.clip[2] = m[2] * x + m[6] * y + m[10] * z + m[14];
		cv.clip[3] = m[3] * x + m[7] * y + m[11] * z + m[15];
		std::memcpy( cv.xyz, source[v].xyz, 14 * sizeof( float ) );
		for ( int c = 0; c < 4; ++c ) {
			cv.color[c] = static_cast<float>( source[v].color[c] );
		}
		cv.pad[0] = cv.pad[1] = 0.0f;
		outline.verts[v] = &cv;
	}
	ClipVert_t nearPool[CLIP_POOL_PAIR];
	if ( ( p.flags & PRIM_FLAG_NEAR_STRADDLE ) != 0u ) {
		const ClipPolygon_t whole = outline;
		ClipPolygonNear<V>( whole, outline, nearPool );
		if ( outline.count < 3 ) {
			return NOT_CLIPPED;
		}
	}

	const int bw = p.tileMaxX - p.tileMinX + 1;
	const int bh = p.tileMaxY - p.tileMinY + 1;
	const int gw = bw + 1;
	auto hasTile = [&p]( const RowBits_t *rows, int rx, int ry ) -> bool {
		const int tx = p.tileMinX + rx;
		return ( ( rows[p.tileMinY + ry].w[tx >> 6] >> ( tx & 63 ) ) & 1u ) != 0u;
	};

	ws.featherCornerWeights.assign( static_cast<size_t>( gw * ( bh + 1 ) ), 1u );
	uint8_t *weights = ws.featherCornerWeights.data();
	for ( int ry = 0; ry < bh; ++ry ) {
		for ( int rx = 0; rx < bw; ++rx ) {
			if ( hasTile( touch, rx, ry ) && !hasTile( kept, rx, ry ) ) {
				weights[ry * gw + rx] = 0u;
				weights[ry * gw + rx + 1] = 0u;
				weights[( ry + 1 ) * gw + rx] = 0u;
				weights[( ry + 1 ) * gw + rx + 1] = 0u;
			}
		}
	}

	// 1 = full weight, 2 = feathered border, 0 = nothing to draw
	ws.featherTileClass.assign( static_cast<size_t>( bw * bh ), 0u );
	uint8_t *tileClass = ws.featherTileClass.data();
	for ( int ry = 0; ry < bh; ++ry ) {
		for ( int rx = 0; rx < bw; ++rx ) {
			if ( hasTile( kept, rx, ry ) ) {
				const int sum = weights[ry * gw + rx] + weights[ry * gw + rx + 1]
					+ weights[( ry + 1 ) * gw + rx] + weights[( ry + 1 ) * gw + rx + 1];
				tileClass[ry * bw + rx] = ( sum == 4 ) ? 1u : ( sum > 0 ? 2u : 0u );
			}
		}
	}

	ClipSlice_t slice;
	slice.vertOffset = static_cast<uint32_t>( ws.clipScratchVerts.size() );
	slice.vertCount = 0u;
	slice.indexOffset = static_cast<uint32_t>( ws.clipScratchIndexes.size() );
	slice.indexCount = 0u;
	emittedAreaPx = 0.0f;

	// Full-weight tiles as disjoint maximal rectangles.
	for ( int ry = 0; ry < bh; ++ry ) {
		int rx = 0;
		while ( rx < bw ) {
			while ( rx < bw && tileClass[ry * bw + rx] != 1u ) {
				++rx;
			}
			if ( rx >= bw ) {
				break;
			}
			const int rx0 = rx;
			while ( rx < bw && tileClass[ry * bw + rx] == 1u ) {
				++rx;
			}
			const int rx1 = rx - 1;
			int ry1 = ry;
			while ( ry1 + 1 < bh ) {
				bool fullRow = true;
				for ( int x = rx0; x <= rx1 && fullRow; ++x ) {
					fullRow = ( tileClass[( ry1 + 1 ) * bw + x] == 1u );
				}
				if ( !fullRow ) {
					break;
				}
				++ry1;
			}
			for ( int y = ry; y <= ry1; ++y ) {
				std::memset( &tileClass[y * bw + rx0], 0, static_cast<size_t>( rx1 - rx0 + 1 ) );
			}

			ClipVert_t poolX[CLIP_POOL_PAIR];
			ClipVert_t poolY[CLIP_POOL_PAIR];
			ClipPolygon_t column;
			ClipPolygon_t cell;
			ClipPolygonSlab<V, 0>( outline, -1.0f + static_cast<float>( p.tileMinX + rx0 ) * g.tileNdcW,
				-1.0f + static_cast<float>( p.tileMinX + rx1 + 1 ) * g.tileNdcW, column, poolX );
			if ( column.count < 3 ) {
				continue;
			}
			ClipPolygonSlab<V, 1>( column, -1.0f + static_cast<float>( p.tileMinY + ry ) * g.tileNdcH,
				-1.0f + static_cast<float>( p.tileMinY + ry1 + 1 ) * g.tileNdcH, cell, poolY );
			const float areaPx = ComputePolygonScreenAreaPx( cell, g.halfW, g.halfH );
			if ( areaPx <= 0.01f ) {
				continue;
			}
			emittedAreaPx += areaPx;
			AppendClippedPolygon<V>( cell, nullptr, ws, slice );
		}
	}

	// Border tiles.
	const bool fadeAlphaOnly = FadesAlphaOnly( set.attributes[primIndex].fadeMode, p.stream );
	const float invTileW = 1.0f / g.tileNdcW;
	const float invTileH = 1.0f / g.tileNdcH;
	EnsureSize( ws.clipColumns, static_cast<size_t>( bw ) );
	for ( int rx = 0; rx < bw; ++rx ) {
		ws.clipColumns[static_cast<size_t>( rx )].valid = false;
	}
	for ( int ry = 0; ry < bh; ++ry ) {
		const float minY = g.minY[p.tileMinY + ry];
		const float maxY = g.maxY[p.tileMinY + ry];
		for ( int rx = 0; rx < bw; ++rx ) {
			if ( tileClass[ry * bw + rx] != 2u ) {
				continue;
			}
			const float minX = g.minX[p.tileMinX + rx];
			ClipColumn_t &column = ws.clipColumns[static_cast<size_t>( rx )];
			if ( !column.valid ) {
				ClipPolygonSlab<V, 0>( outline, minX, g.maxX[p.tileMinX + rx], column.poly, column.pool );
				column.valid = true;
			}
			if ( column.poly.count < 3 ) {
				continue;
			}
			ClipVert_t pool[CLIP_POOL_PAIR];
			ClipPolygon_t cell;
			ClipPolygonSlab<V, 1>( column.poly, minY, maxY, cell, pool );
			const float areaPx = ComputePolygonScreenAreaPx( cell, g.halfW, g.halfH );
			if ( areaPx <= 0.01f ) {
				continue;
			}
			emittedAreaPx += areaPx;

			const float w00 = static_cast<float>( weights[ry * gw + rx] );
			const float w10 = static_cast<float>( weights[ry * gw + rx + 1] );
			const float w01 = static_cast<float>( weights[( ry + 1 ) * gw + rx] );
			const float w11 = static_cast<float>( weights[( ry + 1 ) * gw + rx + 1] );
			float colors[MAX_CLIP_POLY_VERTS][4];
			for ( int v = 0; v < cell.count; ++v ) {
				const ClipVert_t &cv = *cell.verts[v];
				const float invW = 1.0f / cv.clip[3];
				const float u = ClampF( ( cv.clip[0] * invW - minX ) * invTileW, 0.0f, 1.0f );
				const float t = ClampF( ( cv.clip[1] * invW - minY ) * invTileH, 0.0f, 1.0f );
				const float weight = ( 1.0f - u ) * ( 1.0f - t ) * w00
					+ u * ( 1.0f - t ) * w10
					+ ( 1.0f - u ) * t * w01
					+ u * t * w11;
				const float rgbWeight = fadeAlphaOnly ? 1.0f : weight;
				colors[v][0] = cv.color[0] * rgbWeight;
				colors[v][1] = cv.color[1] * rgbWeight;
				colors[v][2] = cv.color[2] * rgbWeight;
				colors[v][3] = cv.color[3] * ( fadeAlphaOnly ? weight : 1.0f );
			}
			AppendClippedPolygon<V>( cell, colors, ws, slice );
		}
	}

	if ( slice.indexCount == 0u ) {
		return NOT_CLIPPED;
	}
	ws.clipSlices.push_back( slice );
	return static_cast<uint32_t>( ws.clipSlices.size() - 1u );
}

// Fills ws.survivors, nearest first, from ws.sortKeys. WORDS is the grid's
// rowWords.
template <class V, int WORDS, typename FetchFn>
static inline void CapTiles( const PrimitiveSet_t &set, int visibleCount, touchRows_t touchRows,
		TransparencyBatchWorkspace_t &ws, FetchFn &fetchVerts ) {
	const TileGrid_t &g = ws.grid;
	const BatchConfig_t &cfg = ws.config;
	const int cap = cfg.maxLayersPerTile;
	const bool exact = cfg.exactTileStats;
	const bool cutoffCanFire = OpacityCutoffCanFire( cfg );
	const int minKeep = LayersKeptBeforeOpacityCutoff( cfg );
	const size_t rowWordCount = static_cast<size_t>( g.tilesY * WORDS );

	for ( int s = 0; s < 2; ++s ) {
		ws.fullTiles[s].assign( rowWordCount, 0u );
		EnsureSize( ws.layerPlanes[s], rowWordCount * LAYER_PLANES );
		uint64_t *planes = ws.layerPlanes[s].data();
		const int start = LAYER_COUNTER_FULL - cap;
		for ( size_t w = 0; w < rowWordCount; ++w ) {
			for ( int b = 0; b < LAYER_PLANES; ++b ) {
				*planes++ = ( ( start >> b ) & 1 ) ? ~0ull : 0ull;
			}
		}
	}
	ws.cappedTileBits.assign( rowWordCount, 0u );
	ws.opaqueTiles.assign( rowWordCount, 0u );
	if ( exact ) {
		ws.rawPlanes.assign( rowWordCount * RAW_PLANES, 0u );
	}
	if ( cutoffCanFire ) {
		ws.opaqueNow.assign( rowWordCount, 0u );
		ws.tileTransmittance.assign( static_cast<size_t>( g.numTiles ), 1.0f );
		ws.tileKept.assign( static_cast<size_t>( g.numTiles ), 0u );
	}
	EnsureSize( ws.coverage, static_cast<size_t>( g.numTiles ) );
	uint8_t *coverage = ws.coverage.data();

	uint64_t *const cappedBits = ws.cappedTileBits.data();
	uint64_t *const opaqueTiles = ws.opaqueTiles.data();
	bool opaqueWaiting = false;
	float opaqueDepth = 0.0f;
	double emittedPixels = 0.0;
	EdgeSet_t edges = {};
	RowBits_t touch[MAX_TILES_Y];
	RowBits_t kept[MAX_TILES_Y];

	for ( int order = visibleCount - 1; order >= 0; --order ) {
		const uint32_t primIndex = ws.sortKeys[static_cast<size_t>( order )].primIndex;
		PreparedPrim_t &p = ws.prepared[primIndex];
		const int s = p.stream;
		uint64_t *const full = ws.fullTiles[s].data();
		const int ty0 = p.tileMinY;
		const int ty1 = p.tileMaxY;

		// Emissive layers strictly behind the depth where smoke turned a tile
		// opaque are hidden.
		if ( opaqueWaiting && p.viewDepth > opaqueDepth ) {
			for ( size_t w = 0; w < rowWordCount; ++w ) {
				ws.fullTiles[STREAM_EMISSIVE][w] |= ws.opaqueNow[w];
				ws.opaqueNow[w] = 0u;
			}
			opaqueWaiting = false;
		}

		const bool smallPrim = ( p.flags & PRIM_FLAG_SMALL ) != 0u;
		if ( !smallPrim && !exact ) {
			uint64_t open = 0u;
			for ( int w = 0; w < WORDS; ++w ) {
				const uint64_t range = RowMaskWord( p.tileMinX, p.tileMaxX, w );
				uint64_t openWord = 0u;
				for ( int ty = ty0; ty <= ty1; ++ty ) {
					openWord |= ~full[ty * WORDS + w];
				}
				if ( cutoffCanFire && s == STREAM_ABSORBING ) {
					for ( int ty = ty0; ty <= ty1; ++ty ) {
						openWord |= opaqueTiles[ty * WORDS + w];
					}
				}
				open |= openWord & range;
			}
			if ( open == 0u ) {
				ws.stats.droppedPrims++;
				continue;
			}
		}

		// Outline and edges. Only primitives that cross the camera plane have
		// an outline other than their own corners.
		const float *outlineX = p.ndcX;
		const float *outlineY = p.ndcY;
		int outlineCount = p.vertCount;
		float nearX[MAX_OUTLINE_VERTS];
		float nearY[MAX_OUTLINE_VERTS];
		if ( ( p.flags & PRIM_FLAG_NEAR_STRADDLE ) != 0u ) {
			float depth;
			outlineCount = ProjectNearClipped( ws.projection, set.positions[primIndex], p.vertCount, nearX, nearY, depth );
			outlineX = nearX;
			outlineY = nearY;
			BuildOutlineEdges( nearX, nearY, outlineCount, ( p.flags & PRIM_FLAG_REVERSED ) != 0u, edges );
		} else if ( ( p.flags & PRIM_FLAG_FAST_AABB ) == 0u ) {
			BuildQuadEdges<V>( p, edges );
		}

		const int width = p.tileMaxX - p.tileMinX + 1;
		float maxCoverage = 0.0f;
		bool touched;
		if ( smallPrim ) {
			touched = CoverTiles( g, p, edges, outlineX, outlineY, outlineCount, coverage, maxCoverage ) > 0;
			const uint8_t *cov = coverage;
			for ( int ty = ty0; ty <= ty1; ++ty ) {
				for ( int w = 0; w < MAX_ROW_WORDS; ++w ) {
					touch[ty].w[w] = 0u;
				}
				for ( int tx = p.tileMinX; tx <= p.tileMaxX; ++tx, ++cov ) {
					touch[ty].w[tx >> 6] |= static_cast<uint64_t>( *cov != 0u ? 1u : 0u ) << ( tx & 63 );
				}
			}
		} else {
			touched = touchRows( g, p, edges, touch );
		}
		if ( !touched ) {
			p.flags &= static_cast<uint8_t>( ~PRIM_FLAG_VISIBLE );
			ws.stats.culledOffscreenPrims++;
			continue;
		}
		if ( exact ) {
			for ( int ty = ty0; ty <= ty1; ++ty ) {
				for ( int w = 0; w < WORDS; ++w ) {
					CountTiles( &ws.rawPlanes[static_cast<size_t>( ( ty * WORDS + w ) * RAW_PLANES )], RAW_PLANES, touch[ty].w[w] );
				}
			}
		}
		if ( smallPrim && maxCoverage < cfg.minTileCoverage ) {
			ws.stats.exemptSmallPrims++;
			ws.stats.survivingPrims++;
			emittedPixels += p.uncappedAreaPx;
			ws.survivors.push_back( { primIndex, NOT_CLIPPED, FULL_STRENGTH } );
			continue;
		}

		uint32_t totalCoverage = 0u;
		uint32_t keptCoverage = 0u;
		if ( !smallPrim && cutoffCanFire && s == STREAM_ABSORBING ) {
			MeasureTiles<V>( g, p, edges, touch, nullptr, coverage, totalCoverage, keptCoverage );
		}

		uint64_t anyKept = 0u;
		uint64_t anyLost = 0u;
		uint64_t *planes = &ws.layerPlanes[s][static_cast<size_t>( ty0 * WORDS * LAYER_PLANES )];
		for ( int ty = ty0; ty <= ty1; ++ty ) {
			for ( int w = 0; w < WORDS; ++w, planes += LAYER_PLANES ) {
				const int cell = ty * WORDS + w;
				const uint64_t bits = touch[ty].w[w];
				const uint64_t keep = bits & ~full[cell];
				const uint64_t lost = bits & full[cell];
				kept[ty].w[w] = keep;
				anyKept |= keep;
				if ( keep != 0u ) {
					CountTiles( planes, LAYER_PLANES, keep );
					full[cell] |= planes[LAYER_PLANES - 1];
				}
				if ( lost != 0u ) {
					anyLost |= lost;
					cappedBits[cell] |= lost;
					ws.stats.droppedTileLayerSlots += PopCount64( lost );
				}
				if ( !cutoffCanFire || s != STREAM_ABSORBING ) {
					continue;
				}
				const uint64_t marks = bits & opaqueTiles[cell];
				if ( marks != 0u ) {
					opaqueTiles[cell] &= ~marks;
					ws.opaqueNow[static_cast<size_t>( cell )] |= marks;
					opaqueWaiting = true;
					opaqueDepth = p.viewDepth;
				}
				for ( uint64_t rest = keep; rest != 0u; rest &= rest - 1u ) {
					const int bit = PopCount64( ( rest & ( ~rest + 1u ) ) - 1u );
					const int tx = w * 64 + bit;
					const size_t tile = static_cast<size_t>( ty * g.tilesX + tx );
					const float cov = static_cast<float>( coverage[( ty - ty0 ) * width + ( tx - p.tileMinX )] ) * ( 1.0f / 255.0f );
					float &transmittance = ws.tileTransmittance[tile];
					transmittance *= ( 1.0f - EffectiveLayerOpacity( ClampF( set.attributes[primIndex].avgAlpha, 0.0f, 1.0f ), cov ) );
					const int layers = ++ws.tileKept[tile];
					if ( layers < cap && layers >= minKeep && ( 1.0f - transmittance ) >= cfg.opacityCutoff ) {
						full[cell] |= 1ull << bit;
						// Only occlude bright HDR emissives behind truly dense opaque soot
						// (>= 99% attenuation), never behind translucent smoke puffs.
						if ( transmittance <= 0.01f ) {
							opaqueTiles[cell] |= 1ull << bit;
						}
					}
				}
			}
		}

		if ( anyKept == 0u ) {
			ws.stats.droppedPrims++;
			continue;
		}
		uint32_t clipSlice = NOT_CLIPPED;
		float emittedAreaPx = p.uncappedAreaPx;
		if ( anyLost != 0u ) {
			// Partly buried: decide by the share of its coverage that survived.
			int touchedTiles = 0;
			for ( int ty = ty0; ty <= ty1; ++ty ) {
				for ( int w = 0; w < WORDS; ++w ) {
					touchedTiles += PopCount64( touch[ty].w[w] );
				}
			}
			if ( smallPrim ) {
				totalCoverage = 0u;
				keptCoverage = 0u;
				const uint8_t *cov = coverage;
				for ( int ty = ty0; ty <= ty1; ++ty ) {
					for ( int tx = p.tileMinX; tx <= p.tileMaxX; ++tx, ++cov ) {
						totalCoverage += *cov;
						keptCoverage += ( ( kept[ty].w[tx >> 6] >> ( tx & 63 ) ) & 1u ) ? *cov : 0u;
					}
				}
			} else {
				MeasureTiles<V>( g, p, edges, touch, kept, nullptr, totalCoverage, keptCoverage );
			}
			const float keptShare = static_cast<float>( keptCoverage ) / static_cast<float>( totalCoverage );
			// Sprites of up to 16 tiles and stages that cannot fade are never cut:
			// they stay whole while at least half of them shows. Larger clouds
			// that are mostly buried go as a whole too.
			const bool neverCut = touchedTiles <= 16 || set.attributes[primIndex].fadeMode == FADE_NONE;
			if ( keptShare < ( neverCut ? 0.50f : 0.45f ) ) {
				ws.stats.droppedPrims++;
				continue;
			}
			if ( !neverCut ) {
				clipSlice = ClipToSurvivingTiles<V>( set, primIndex, p, touch, kept, ws, fetchVerts, emittedAreaPx );
				if ( clipSlice == NOT_CLIPPED ) {
					ws.stats.droppedPrims++;
					continue;
				}
				ws.stats.clippedPrims++;
			}
		}
		ws.stats.survivingPrims++;
		emittedPixels += emittedAreaPx;
		ws.survivors.push_back( { primIndex, clipSlice, FULL_STRENGTH } );
	}
	ws.stats.emittedScreenPixels = emittedPixels;

	for ( size_t w = 0; w < rowWordCount; ++w ) {
		ws.stats.cappedTiles += PopCount64( cappedBits[w] );
	}
	if ( exact ) {
		for ( int ty = 0; ty < g.tilesY; ++ty ) {
			for ( int tx = 0; tx < g.tilesX; ++tx ) {
				const size_t cell = static_cast<size_t>( ty * WORDS + ( tx >> 6 ) );
				const int bit = tx & 63;
				const int raw = ReadTileCounter( &ws.rawPlanes[cell * RAW_PLANES], RAW_PLANES, bit );
				const int layers = 2 * ( cap - LAYER_COUNTER_FULL )
					+ ReadTileCounter( &ws.layerPlanes[0][cell * LAYER_PLANES], LAYER_PLANES, bit )
					+ ReadTileCounter( &ws.layerPlanes[1][cell * LAYER_PLANES], LAYER_PLANES, bit );
				if ( raw > ws.stats.peakTileLayers ) {
					ws.stats.peakTileLayers = raw;
				}
				const size_t tile = static_cast<size_t>( ty * g.tilesX + tx );
				ws.tileRawHeat[tile] = static_cast<uint8_t>( ClampI( raw, 0, 255 ) );
				ws.tileCappedHeat[tile] = static_cast<uint8_t>( ClampI( layers, 0, 255 ) );
			}
		}
	}
}

// Everything visible is drawn whole: batching without a cap.
static inline void KeepAllPrims( int visibleCount, TransparencyBatchWorkspace_t &ws ) {
	const TileGrid_t &g = ws.grid;
	const bool exact = ws.config.exactTileStats;
	double emittedPixels = 0.0;
	for ( int order = visibleCount - 1; order >= 0; --order ) {
		const uint32_t primIndex = ws.sortKeys[static_cast<size_t>( order )].primIndex;
		const PreparedPrim_t &p = ws.prepared[primIndex];
		emittedPixels += p.uncappedAreaPx;
		ws.survivors.push_back( { primIndex, NOT_CLIPPED, FULL_STRENGTH } );
		if ( !exact ) {
			continue;
		}
		for ( int ty = p.tileMinY; ty <= p.tileMaxY; ++ty ) {
			uint8_t *heat = &ws.tileRawHeat[static_cast<size_t>( ty * g.tilesX )];
			for ( int tx = p.tileMinX; tx <= p.tileMaxX; ++tx ) {
				heat[tx] += ( heat[tx] < 255u ) ? 1u : 0u;
				ws.stats.peakTileLayers = ( heat[tx] > ws.stats.peakTileLayers ) ? heat[tx] : ws.stats.peakTileLayers;
			}
		}
	}
	if ( exact ) {
		ws.tileCappedHeat = ws.tileRawHeat;
	}
	ws.stats.survivingPrims = visibleCount;
	ws.stats.emittedScreenPixels = emittedPixels;
}

/*
===============================================================================

	Stage 5: draw order

	The exact order is back to front. A primitive may leave its place in it and
	join an earlier run of its state when nothing that is drawn after that run
	depends on it: absorbing primitives (alpha smoke and soot) depend on
	everything they overlap, emissive ones commute with each other. So every
	pixel blends the same layers in the same order as without merging. Nothing
	joins a run in front of the first one that reads the background either,
	because it would then show up in that picture.

===============================================================================
*/
static constexpr uint32_t INVALID_NODE = 0xFFFFFFFFu;

// How many runs back a primitive looks for its state. Dense smoke is in the way
// long before, and distant sprites gain little from looking farther.
static constexpr size_t MERGE_REACH = 16u;

// Overlap is tested on a screen grid of its own, one bit per cell.
static constexpr int COVER_COLUMNS = 64;
static constexpr int COVER_ROWS = 36;
// More than rounding in the rasterizer can move a corner, in NDC.
static constexpr float COVER_MARGIN = 1e-3f;

static inline int CoverCell( float ndc, int cells ) {
	return ClampI( static_cast<int>( ( ndc + 1.0f ) * 0.5f * static_cast<float>( cells ) ), 0, cells - 1 );
}

static inline void SetEmitItem( const TransparencyBatchWorkspace_t &ws, const Survivor_t &s, StreamEmitItem_t &item ) {
	item.primIndex = s.primIndex;
	item.clipSlice = s.clipSlice;
	item.strength = s.strength;
	if ( s.clipSlice == NOT_CLIPPED ) {
		item.vertCount = ws.prepared[s.primIndex].vertCount;
		item.indexCount = ( item.vertCount == 4u ) ? 6u : 3u;
	} else {
		item.vertCount = ws.clipSlices[s.clipSlice].vertCount;
		item.indexCount = ws.clipSlices[s.clipSlice].indexCount;
	}
}

static inline void ScheduleBatches( const PrimitiveSet_t &set, TransparencyBatchWorkspace_t &ws ) {
	const size_t count = ws.survivors.size();
	EnsureSize( ws.schedNodes, count );
	ws.schedRuns.clear();
	uint64_t covers[MERGE_REACH][COVER_ROWS];	// of the last runs

	size_t firstOpen = 0u;		// earlier runs take no more primitives
	bool backgroundRead = false;
	uint32_t node = 0u;
	for ( size_t order = count; order-- > 0u; ++node ) {
		const uint32_t primIndex = ws.survivors[order].primIndex;
		const PreparedPrim_t &p = ws.prepared[primIndex];
		const PrimAttributes_t &a = set.attributes[primIndex];
		const uint64_t columns = RowMaskWord( CoverCell( p.ndcMinX - COVER_MARGIN, COVER_COLUMNS ),
			CoverCell( p.ndcMaxX + COVER_MARGIN, COVER_COLUMNS ), 0 );
		const int firstRow = CoverCell( p.ndcMinY - COVER_MARGIN, COVER_ROWS );
		const int lastRow = CoverCell( p.ndcMaxY + COVER_MARGIN, COVER_ROWS );

		const size_t runs = ws.schedRuns.size();
		if ( a.readsBackground && !backgroundRead ) {
			backgroundRead = true;
			firstOpen = runs;
		}
		const size_t oldest = ( runs > firstOpen + MERGE_REACH ) ? ( runs - MERGE_REACH ) : firstOpen;
		size_t target = runs;
		for ( size_t r = runs; r-- > oldest; ) {
			const SchedRun_t &run = ws.schedRuns[r];
			if ( run.stream == p.stream && run.stateIndex == a.stateIndex ) {
				target = r;
				break;
			}
			if ( run.stream == STREAM_EMISSIVE && p.stream == STREAM_EMISSIVE ) {
				continue;
			}
			const uint64_t *cover = covers[r % MERGE_REACH];
			uint64_t covered = 0u;
			for ( int row = firstRow; row <= lastRow; ++row ) {
				covered |= cover[row];
			}
			if ( ( covered & columns ) != 0u ) {
				break;
			}
		}

		ws.schedNodes[node] = { static_cast<uint32_t>( order ), INVALID_NODE };
		uint64_t *cover = covers[target % MERGE_REACH];
		if ( target == runs ) {
			ws.schedRuns.push_back( { a.stateKey, a.stateIndex, p.stream, 1u, node, node } );
			std::memset( cover, 0, sizeof( covers[0] ) );
		} else {
			SchedRun_t &run = ws.schedRuns[target];
			ws.schedNodes[run.tailNode].nextNode = node;
			run.tailNode = node;
			run.count++;
		}
		for ( int row = firstRow; row <= lastRow; ++row ) {
			cover[row] |= columns;
		}
	}

	ws.flushedRuns.clear();
	for ( int s = 0; s < 2; ++s ) {
		ws.streamItems[s].clear();
		ws.streamItems[s].reserve( count );
	}
	for ( const SchedRun_t &run : ws.schedRuns ) {
		std::vector<StreamEmitItem_t> &items = ws.streamItems[run.stream];
		ws.flushedRuns.push_back( { run.stateKey, run.stateIndex, run.stream, static_cast<uint32_t>( items.size() ), run.count, 0u } );
		for ( uint32_t n = run.headNode; n != INVALID_NODE; n = ws.schedNodes[n].nextNode ) {
			StreamEmitItem_t item = {};
			SetEmitItem( ws, ws.survivors[ws.schedNodes[n].survivor], item );
			items.push_back( item );
		}
	}
}

// How strongly a fade still draws a primitive at its classic place.
//
// Many weak layers of smoke hide nearly as much as a few strong ones, so the
// strength falls fast at first and slowly at the end. Fire falls faster: it must
// be gone before the smoke in front of it lets it through, or the picture flashes.
static inline uint32_t ClassicStrength( TransparencyFadeMode_t fadeMode, TransparencyStream_t stream, int capFade ) {
	if ( fadeMode == FADE_NONE ) {
		return ( capFade * 2 >= CAP_FADE_STEPS ) ? FULL_STRENGTH : 0u;
	}
	const float left = static_cast<float>( capFade ) / static_cast<float>( CAP_FADE_STEPS );
	const float strength = left * left * ( stream == STREAM_EMISSIVE ? left : 1.0f );
	return static_cast<uint32_t>( strength * static_cast<float>( FULL_STRENGTH ) + 0.5f );
}

// A weaker copy of a cut primitive.
static inline uint32_t CopyClipSlice( TransparencyBatchWorkspace_t &ws, uint32_t clipSlice, TransparencyFadeMode_t fadeMode,
		TransparencyStream_t stream, uint32_t strength ) {
	ClipSlice_t slice = ws.clipSlices[clipSlice];
	const uint32_t source = slice.vertOffset;
	slice.vertOffset = static_cast<uint32_t>( ws.clipScratchVerts.size() );
	for ( uint32_t v = 0; v < slice.vertCount; ++v ) {
		BatchVertex_t vert = ws.clipScratchVerts[source + v];
		ScaleColor( vert.color, fadeMode, stream, strength );
		ws.clipScratchVerts.push_back( vert );
	}
	ws.clipSlices.push_back( slice );
	return static_cast<uint32_t>( ws.clipSlices.size() - 1u );
}

static inline void AppendInOrder( const PrimitiveSet_t &set, const Survivor_t &survivor, uint32_t breaksBefore,
		TransparencyBatchWorkspace_t &ws ) {
	const PrimAttributes_t &a = set.attributes[survivor.primIndex];
	const TransparencyStream_t stream = static_cast<TransparencyStream_t>( ws.prepared[survivor.primIndex].stream );
	std::vector<StreamEmitItem_t> &items = ws.streamItems[stream];
	if ( ws.flushedRuns.empty() || ws.flushedRuns.back().stream != stream || ws.flushedRuns.back().stateIndex != a.stateIndex
			|| ws.flushedRuns.back().breaksBefore != breaksBefore ) {
		ws.flushedRuns.push_back( { a.stateKey, a.stateIndex, stream, static_cast<uint32_t>( items.size() ), 0u, breaksBefore } );
	}
	StreamEmitItem_t item = {};
	SetEmitItem( ws, survivor, item );
	items.push_back( item );
	ws.flushedRuns.back().itemCount++;
}

// Without batching the exact order is kept and only neighbours are merged.
//
// A fade, with or without batching, leads from the classic draw order to the
// depth order. What the cap keeps is drawn first, stronger from frame to frame,
// and all primitives follow at their classic places, weaker by the same share.
// Nothing changes its place, so no fire comes out from behind the smoke that
// hides it in both pictures. The breaks stay where the classic order has them,
// behind everything that the cap keeps, which is where the depth order draws them.
static inline void ScheduleInOrder( const PrimitiveSet_t &set, TransparencyBatchWorkspace_t &ws ) {
	const int capFade = ws.config.capFade;
	const size_t count = ws.survivors.size() + ( capFade > 0 ? ws.classicPrims.size() : 0u );
	for ( int s = 0; s < 2; ++s ) {
		ws.streamItems[s].clear();
		ws.streamItems[s].reserve( count );
	}
	ws.flushedRuns.clear();

	for ( size_t i = ws.survivors.size(); i-- > 0u; ) {
		Survivor_t survivor = ws.survivors[i];
		if ( capFade > 0 ) {
			const TransparencyFadeMode_t fadeMode = set.attributes[survivor.primIndex].fadeMode;
			const TransparencyStream_t stream = static_cast<TransparencyStream_t>( ws.prepared[survivor.primIndex].stream );
			survivor.strength = FULL_STRENGTH - ClassicStrength( fadeMode, stream, capFade );
			if ( survivor.strength == 0u ) {
				continue;
			}
			if ( survivor.clipSlice != NOT_CLIPPED && survivor.strength != FULL_STRENGTH ) {
				survivor.clipSlice = CopyClipSlice( ws, survivor.clipSlice, fadeMode, stream, survivor.strength );
			}
		}
		AppendInOrder( set, survivor, 0u, ws );
	}
	if ( capFade > 0 ) {
		uint32_t breaksBefore = 0u;
		for ( const uint32_t primIndex : ws.classicPrims ) {
			while ( breaksBefore < static_cast<uint32_t>( set.breakCount ) && set.breaks[breaksBefore] <= primIndex ) {
				++breaksBefore;
			}
			const uint32_t strength = ClassicStrength( set.attributes[primIndex].fadeMode,
				static_cast<TransparencyStream_t>( ws.prepared[primIndex].stream ), capFade );
			if ( strength != 0u ) {
				AppendInOrder( set, { primIndex, NOT_CLIPPED, strength }, breaksBefore, ws );
			}
		}
	}
}

// Assigns every item its place in the shared vertex buffer and its stream's
// index buffer (BSE_ParallelEmit.h contract), then builds the draw runs.
template <class V>
static inline void CompactRuns( const PrimitiveSet_t &set, TransparencyBatchWorkspace_t &ws ) {
	for ( int s = 0; s < 2; ++s ) {
		std::vector<StreamEmitItem_t> &items = ws.streamItems[s];
		if ( items.empty() ) {
			continue;
		}
		EnsureSize( ws.emitSpans, items.size() );
		const openq4::bse::ParticleEmitPlanTotals totals = openq4::bse::BuildParticleEmitPrefixPlan(
			static_cast<int>( items.size() ), 0, 0, false,
			0x7FFFFFF0 - static_cast<int>( ws.emittedVerts ), 0x7FFFFFF0,
			[&items]( int idx, int, int &outVerts, int &outIndexes ) -> bool {
				outVerts = static_cast<int>( items[static_cast<size_t>( idx )].vertCount );
				outIndexes = static_cast<int>( items[static_cast<size_t>( idx )].indexCount );
				return outVerts > 0 && outIndexes > 0;
			},
			ws.emitSpans.data() );
		for ( int e = 0; e < totals.emittedCount; ++e ) {
			const openq4::bse::ParticleEmitSpan &span = ws.emitSpans[static_cast<size_t>( e )];
			StreamEmitItem_t &item = items[static_cast<size_t>( span.sourceIndex )];
			item.baseVert = ws.emittedVerts + static_cast<uint32_t>( span.baseVert );
			item.baseIndex = static_cast<uint32_t>( span.baseIndex );
		}
		items.resize( static_cast<size_t>( totals.emittedCount ) );
		ws.emittedVerts += static_cast<uint32_t>( totals.totalVerts );
		ws.emittedIndexes[s] = static_cast<uint32_t>( totals.totalIndexes );
	}

	for ( const FlushedRun_t &fr : ws.flushedRuns ) {
		const std::vector<StreamEmitItem_t> &items = ws.streamItems[fr.stream];
		const uint32_t limit = static_cast<uint32_t>( items.size() );
		const uint32_t end = ( fr.itemBegin + fr.itemCount <= limit ) ? ( fr.itemBegin + fr.itemCount ) : limit;
		if ( fr.itemBegin >= end ) {
			continue;
		}
		BatchRun_t run;
		run.stateKey = fr.stateKey;
		run.stateIndex = fr.stateIndex;
		run.stream = fr.stream;
		run.firstIndex = items[fr.itemBegin].baseIndex;
		run.indexCount = 0u;
		run.sourcePrimCount = end - fr.itemBegin;
		run.breaksBefore = fr.breaksBefore;
		typename V::F boundsMin = V::Set( 1e30f );
		typename V::F boundsMax = V::Set( -1e30f );
		for ( uint32_t i = fr.itemBegin; i < end; ++i ) {
			const StreamEmitItem_t &item = items[i];
			run.indexCount += item.indexCount;
			for ( uint32_t v = 0; v < item.vertCount; ++v ) {
				// The fourth float is padding or the first texture coordinate.
				const typename V::F xyz = V::Load( ( item.clipSlice == NOT_CLIPPED ) ? set.positions[item.primIndex].xyz[v]
					: ws.clipScratchVerts[ws.clipSlices[item.clipSlice].vertOffset + v].xyz );
				boundsMin = V::Min( boundsMin, xyz );
				boundsMax = V::Max( boundsMax, xyz );
			}
		}
		float lanes[4];
		V::Store( lanes, boundsMin );
		std::memcpy( run.boundsMin, lanes, sizeof( run.boundsMin ) );
		V::Store( lanes, boundsMax );
		std::memcpy( run.boundsMax, lanes, sizeof( run.boundsMax ) );
		run.emittedTriCount = run.indexCount / 3u;

		ws.outRuns.push_back( run );
	}
}

template <class V, typename FetchFn>
static inline void CapTilesForGrid( const PrimitiveSet_t &set, int visibleCount, touchRows_t touchRows,
		TransparencyBatchWorkspace_t &ws, FetchFn &fetchVerts ) {
	if ( ws.grid.rowWords == 1 ) {
		CapTiles<V, 1>( set, visibleCount, touchRows, ws, fetchVerts );
	} else {
		CapTiles<V, MAX_ROW_WORDS>( set, visibleCount, touchRows, ws, fetchVerts );
	}
}

} // namespace detail

/*
===============================================================================

	Stages 3 to 5 for primitives [begin, end) of a projected set.

	capFade is the governor's answer: 0 to cap, up to CAP_FADE_STEPS - 1 while
	that fades, or a negative number to draw everything. fetchVerts( primIndex, verts ) supplies
	the full corners of the few primitives that are cut.

===============================================================================
*/
template <typename FetchFn>
inline void PlanTransparencyBatches( const PrimitiveSet_t &set, int begin, int end, int capFade,
		TransparencyBatchWorkspace_t &ws, FetchFn &&fetchVerts ) {
	const detail::TileGrid_t &g = ws.grid;
	BatchConfig_t &cfg = ws.config;
	cfg.capFade = detail::ClampI( capFade, 0, CAP_FADE_STEPS - 1 );
	ws.survivors.clear();
	ws.clipSlices.clear();
	ws.clipScratchVerts.clear();
	ws.clipScratchIndexes.clear();
	ws.outRuns.clear();
	ws.streamItems[STREAM_ABSORBING].clear();
	ws.streamItems[STREAM_EMISSIVE].clear();
	ws.emittedVerts = 0u;
	ws.emittedIndexes[0] = ws.emittedIndexes[1] = 0u;
	std::memset( &ws.stats, 0, sizeof( ws.stats ) );
	ws.stats.tilesX = g.tilesX;
	ws.stats.tilesY = g.tilesY;
	ws.stats.tileSize = cfg.tileSize;
	ws.stats.maxLayersPerTile = cfg.maxLayersPerTile;
	ws.stats.inputPrims = end - begin;
	if ( cfg.exactTileStats ) {
		ws.tileRawHeat.assign( static_cast<size_t>( g.numTiles ), 0u );
		ws.tileCappedHeat.assign( static_cast<size_t>( g.numTiles ), 0u );
	}

	detail::EnsureSize( ws.sortKeys, static_cast<size_t>( end - begin ) );
	int visibleCount = 0;
	double uncappedPixels = 0.0;
	for ( int i = begin; i < end; ++i ) {
		const detail::PreparedPrim_t &p = ws.prepared[static_cast<size_t>( i )];
		if ( ( p.flags & detail::PRIM_FLAG_VISIBLE ) != 0u ) {
			ws.sortKeys[static_cast<size_t>( visibleCount++ )] = detail::MakeSortKey( p.viewDepth, static_cast<uint32_t>( i ) );
			uncappedPixels += p.uncappedAreaPx;
		}
	}
	ws.stats.culledOffscreenPrims = ( end - begin ) - visibleCount;
	ws.stats.uncappedScreenPixels = uncappedPixels;
	if ( visibleCount == 0 ) {
		return;
	}
	detail::EnsureSize( ws.sortScratch, static_cast<size_t>( visibleCount ) );
	detail::SortByKey( ws.sortKeys.data(), ws.sortScratch.data(), visibleCount );
	detail::OrderEqualDepths( ws.sortKeys.data(), visibleCount, set.attributes );

	const bool fading = cfg.capFade > 0;
	if ( fading ) {
		// Listed before capping, which hides primitives that touch no tile.
		ws.classicPrims.clear();
		for ( int i = begin; i < end; ++i ) {
			if ( ( ws.prepared[static_cast<size_t>( i )].flags & detail::PRIM_FLAG_VISIBLE ) != 0u ) {
				ws.classicPrims.push_back( static_cast<uint32_t>( i ) );
			}
		}
	}
	if ( capFade < 0 ) {
		detail::KeepAllPrims( visibleCount, ws );
	} else if ( cfg.simdLevel == SIMD_LEVEL_SCALAR ) {
		detail::CapTilesForGrid<detail::ScalarVec4>( set, visibleCount, detail::TouchRows<detail::ScalarVec4>, ws, fetchVerts );
	} else {
		detail::touchRows_t touchRows = detail::TouchRows<detail::NativeVec4>;
#if defined( OPENQ4_TB_AVX2 )
		if ( cfg.simdLevel == SIMD_LEVEL_AVX2 ) {
			touchRows = detail::TouchRowsAvx2;
		}
#endif
		detail::CapTilesForGrid<detail::NativeVec4>( set, visibleCount, touchRows, ws, fetchVerts );
	}
	if ( cfg.enableBatching && !fading ) {
		detail::ScheduleBatches( set, ws );
	} else {
		detail::ScheduleInOrder( set, ws );
	}
	if ( fading ) {
		ws.stats.emittedScreenPixels += uncappedPixels;
	}
	if ( cfg.simdLevel == SIMD_LEVEL_SCALAR ) {
		detail::CompactRuns<detail::ScalarVec4>( set, ws );
	} else {
		detail::CompactRuns<detail::NativeVec4>( set, ws );
	}

	ws.stats.emittedVerts = static_cast<int>( ws.emittedVerts );
	ws.stats.emittedAbsorbingTris = static_cast<int>( ws.emittedIndexes[STREAM_ABSORBING] / 3u );
	ws.stats.emittedEmissiveTris = static_cast<int>( ws.emittedIndexes[STREAM_EMISSIVE] / 3u );
	for ( const BatchRun_t &run : ws.outRuns ) {
		( run.stream == STREAM_ABSORBING ? ws.stats.absorbingRuns : ws.stats.emissiveRuns )++;
	}
}

/*
===============================================================================

	Stage 6: output

===============================================================================
*/

// Weakens a corner that a fading cap still draws.
static inline void ScaleVertexStrength( uint8_t color[4], TransparencyFadeMode_t fadeMode, TransparencyStream_t stream,
		uint32_t strength ) {
	if ( strength != detail::FULL_STRENGTH ) {
		detail::ScaleColor( color, fadeMode, stream, strength );
	}
}

// writeWhole( primIndex, vertCount, baseVert, strength ) copies a primitive's
// own corners and passes them to ScaleVertexStrength.
// writeClipped( verts, vertCount, baseVert ) copies those of a cut one.
template <typename WholeFn, typename ClippedFn, typename ParallelForFn>
inline void EmitTransparencyVertices( const TransparencyBatchWorkspace_t &ws, WholeFn &&writeWhole,
		ClippedFn &&writeClipped, ParallelForFn &&parallelFor ) {
	for ( int s = 0; s < 2; ++s ) {
		const std::vector<detail::StreamEmitItem_t> &items = ws.streamItems[s];
		const int itemCount = static_cast<int>( items.size() );
		auto worker = [&ws, &items, &writeWhole, &writeClipped]( int begin, int end ) {
			for ( int i = begin; i < end; ++i ) {
				const detail::StreamEmitItem_t &item = items[static_cast<size_t>( i )];
				if ( item.clipSlice == detail::NOT_CLIPPED ) {
					writeWhole( item.primIndex, item.vertCount, item.baseVert, item.strength );
				} else {
					writeClipped( &ws.clipScratchVerts[ws.clipSlices[item.clipSlice].vertOffset], item.vertCount, item.baseVert );
				}
			}
		};
		if ( itemCount >= ws.config.parallelThreshold ) {
			parallelFor( itemCount, worker );
		} else if ( itemCount > 0 ) {
			worker( 0, itemCount );
		}
	}
}

// Writes ws.emittedIndexes[stream] indexes.
template <typename IndexType>
inline void EmitTransparencyIndexes( const TransparencyBatchWorkspace_t &ws, TransparencyStream_t stream, IndexType *out ) {
	for ( const detail::StreamEmitItem_t &item : ws.streamItems[stream] ) {
		IndexType *dst = out + item.baseIndex;
		const uint32_t base = item.baseVert;
		if ( item.clipSlice == detail::NOT_CLIPPED ) {
			dst[0] = static_cast<IndexType>( base );
			dst[1] = static_cast<IndexType>( base + 1u );
			dst[2] = static_cast<IndexType>( base + 2u );
			if ( item.vertCount == 4u ) {
				dst[3] = static_cast<IndexType>( base );
				dst[4] = static_cast<IndexType>( base + 2u );
				dst[5] = static_cast<IndexType>( base + 3u );
			}
		} else {
			const uint32_t *src = &ws.clipScratchIndexes[ws.clipSlices[item.clipSlice].indexOffset];
			for ( uint32_t k = 0; k < item.indexCount; ++k ) {
				dst[k] = static_cast<IndexType>( base + src[k] );
			}
		}
	}
}

/*
===============================================================================

	All stages in one call for self-contained input, writing outVerts,
	outAbsorbingIndexes and outEmissiveIndexes. The input is one sort band.

===============================================================================
*/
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
	if ( inputs == nullptr || inputCount <= 0 || ( !rawConfig.enableBatching && !rawConfig.enableOverdrawCap ) ) {
		return;
	}

	detail::EnsureSize( ws.inputPositions, static_cast<size_t>( inputCount ) );
	detail::EnsureSize( ws.inputAttributes, static_cast<size_t>( inputCount ) );
	for ( int i = 0; i < inputCount; ++i ) {
		const InputPrimitive_t &in = inputs[i];
		PrimAttributes_t &a = ws.inputAttributes[static_cast<size_t>( i )];
		a.stateKey = in.stateKey;
		a.stateIndex = in.stateIndex;
		a.sourceSurfIndex = in.sourceSurfIndex;
		a.sourcePrimIndex = in.sourcePrimIndex;
		a.avgAlpha = in.avgAlpha;
		a.stream = ( in.stream == STREAM_EMISSIVE ) ? STREAM_EMISSIVE : STREAM_ABSORBING;
		a.vertCount = ( in.vertCount == 4u ) ? 4u : 3u;
		a.fadeMode = in.fadeMode;
		a.readsBackground = in.readsBackground;
		for ( int v = 0; v < 4; ++v ) {
			const float *xyz = in.verts[( v < a.vertCount ) ? v : 2].xyz;
			float *dst = ws.inputPositions[static_cast<size_t>( i )].xyz[v];
			dst[0] = xyz[0];
			dst[1] = xyz[1];
			dst[2] = xyz[2];
			dst[3] = 0.0f;
		}
	}
	const PrimitiveSet_t set = { ws.inputPositions.data(), ws.inputAttributes.data(), inputCount };
	if ( !BeginTransparencyView( worldViewMatrix, worldViewProjMatrix, rawConfig, inputCount, ws ) ) {
		return;
	}
	auto project = [&set, &ws]( int begin, int end ) {
		ProjectTransparencyPrims( set, begin, end, ws );
	};
	if ( inputCount >= ws.config.parallelThreshold ) {
		parallelFor( inputCount, project );
	} else {
		project( 0, inputCount );
	}
	PlanTransparencyBatches( set, 0, inputCount, ws.config.enableOverdrawCap ? ws.config.capFade : -1, ws,
		[inputs]( uint32_t primIndex, BatchVertex_t verts[4] ) {
			std::memcpy( verts, inputs[primIndex].verts, sizeof( inputs[primIndex].verts ) );
		} );

	ws.outVerts.resize( ws.emittedVerts );
	ws.outAbsorbingIndexes.resize( ws.emittedIndexes[STREAM_ABSORBING] );
	ws.outEmissiveIndexes.resize( ws.emittedIndexes[STREAM_EMISSIVE] );
	BatchVertex_t *out = ws.outVerts.data();
	EmitTransparencyVertices( ws,
		[inputs, out]( uint32_t primIndex, uint32_t vertCount, uint32_t baseVert, uint32_t strength ) {
			std::memcpy( out + baseVert, inputs[primIndex].verts, vertCount * sizeof( BatchVertex_t ) );
			for ( uint32_t v = 0; v < vertCount; ++v ) {
				ScaleVertexStrength( out[baseVert + v].color, inputs[primIndex].fadeMode, inputs[primIndex].stream, strength );
			}
		},
		[out]( const BatchVertex_t *verts, uint32_t vertCount, uint32_t baseVert ) {
			std::memcpy( out + baseVert, verts, vertCount * sizeof( BatchVertex_t ) );
		},
		parallelFor );
	EmitTransparencyIndexes( ws, STREAM_ABSORBING, ws.outAbsorbingIndexes.data() );
	EmitTransparencyIndexes( ws, STREAM_EMISSIVE, ws.outEmissiveIndexes.data() );
}

} // namespace transparency
} // namespace openq4

#endif /* !__TRANSPARENCY_BATCH_CORE_H__ */
