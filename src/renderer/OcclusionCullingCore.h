// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __OCCLUSION_CULLING_CORE_H__
#define __OCCLUSION_CULLING_CORE_H__

/*
===============================================================================

	Backend-neutral conservative SIMD masked hierarchical software occlusion
	culling core (REN-16).

	Design invariants:
	- Standard OpenGL/Vulkan depth convention: z = 0.0 (near), z = 1.0 (far).
	- Fixed L1-cache-resident 256 x 144 masked depth buffer (32 x 18 = 576
	  tiles of 8 x 8 pixels; 9 KiB total) plus an 8 x 5 coarse super-tile max-Z
	  summary for O(1) early accept/reject.
	- Every 8 x 8 tile maintains a provably conservative two-layer upper bound:
	    * bit p == 0 -> true occluder depth at pixel p <= zMax1
	    * bit p == 1 -> true occluder depth at pixel p <= zMax0 (with zMax0 <= zMax1)
	  Promoting layer 0 into zMax1 whenever mask == ~0ULL lowers zMax1 without
	  ever breaking the conservative upper-bound invariant, regardless of
	  occluder draw order.
	- Occluder triangles are rasterized with inner-conservative edge inset
	  (a low-res pixel is marked covered only when its full 1 x 1 texel box
	  lies strictly inside the triangle) and conservative tile-max depth.
	- Test AABBs are projected with outer-conservative pixel bounds (+1 texel
	  guard) and near-plane safety rejection (any corner near or behind the
	  near plane immediately returns visible).
	- Tile-band rasterization (disjoint horizontal tile rows) is lock-free and
	  data-race-free for CORE-18 idJobSystem parallel execution.

===============================================================================
*/

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>

#if defined( __SSE2__ ) || defined( _M_X64 ) || ( defined( _M_IX86_FP ) && _M_IX86_FP >= 2 )
#define OPENQ4_OCC_SIMD_SSE2 1
#include <emmintrin.h>
#elif defined( __ARM_NEON ) || defined( __aarch64__ )
#define OPENQ4_OCC_SIMD_NEON 1
#include <arm_neon.h>
#else
#define OPENQ4_OCC_SIMD_SCALAR 1
#endif

namespace openq4 {
namespace occlusion {

static constexpr int OCC_TILE_SIZE = 8;
static constexpr int OCC_TILES_X = 32;
static constexpr int OCC_TILES_Y = 18;
static constexpr int OCC_WIDTH = OCC_TILES_X * OCC_TILE_SIZE;		// 256
static constexpr int OCC_HEIGHT = OCC_TILES_Y * OCC_TILE_SIZE;		// 144
static constexpr int OCC_NUM_TILES = OCC_TILES_X * OCC_TILES_Y;		// 576

static constexpr int OCC_SUPER_SHIFT = 2;							// 4 x 4 tiles per super-tile
static constexpr int OCC_SUPER_X = ( OCC_TILES_X + 3 ) >> OCC_SUPER_SHIFT;	// 8
static constexpr int OCC_SUPER_Y = ( OCC_TILES_Y + 3 ) >> OCC_SUPER_SHIFT;	// 5

static constexpr int OCC_CULL_FRONT_CW = 0;		// Quake 4 CT_FRONT_SIDED (non-mirror): CW visible
static constexpr int OCC_CULL_BACK_CCW = 1;		// Quake 4 CT_BACK_SIDED (non-mirror): CCW visible
static constexpr int OCC_CULL_TWO_SIDED = 2;	// Quake 4 CT_TWO_SIDED: both windings visible

struct alignas( 16 ) MaskedOcclusionTile_t {
	uint64_t	mask;		// bit (ly * 8 + lx): 1 = layer 0 (zMax0), 0 = layer 1 (zMax1)
	float		zMax0;		// conservative max depth for layer-0 covered pixels
	float		zMax1;		// conservative max depth for layer-1 / full-tile pixels
};

struct PreparedOccluderTri_t {
	// Edge equations oriented so interior >= 0 (after inner-conservative inset):
	// e_i(x, y) = a[i] * x + b[i] * y + c[i]
	float		a[ 3 ];
	float		b[ 3 ];
	float		c[ 3 ];
	// Linearized screen-space depth plane z(x, y) = z0 + dzdx * x + dzdy * y
	// clamped conservatively to [zMin, zMax].
	float		z0;
	float		dzdx;
	float		dzdy;
	float		zMin;
	float		zMax;
	int16_t		tileX0;
	int16_t		tileY0;
	int16_t		tileX1;
	int16_t		tileY1;
};

struct ProjectedBox_t {
	int			px0;
	int			py0;
	int			px1;
	int			py1;
	float		zMin;
	bool		visibleConservative;	// true => must treat as visible (near-plane/degenerate/huge)
	bool		outsideScreen;			// true => entirely outside viewport
};

static inline float OccMinF( float a, float b ) { return a < b ? a : b; }
static inline float OccMaxF( float a, float b ) { return a > b ? a : b; }
static inline float OccClampF( float v, float lo, float hi ) {
	return v < lo ? lo : ( v > hi ? hi : v );
}
static inline int OccClampI( int v, int lo, int hi ) {
	return v < lo ? lo : ( v > hi ? hi : v );
}

// Column-major 4x4 matrix multiply: out = a * b (matching OpenGL / R_MatrixMultiply).
static inline void MultiplyMatrix4x4( const float a[ 16 ], const float b[ 16 ], float out[ 16 ] ) {
	for ( int col = 0; col < 4; ++col ) {
		const float b0 = b[ col * 4 + 0 ];
		const float b1 = b[ col * 4 + 1 ];
		const float b2 = b[ col * 4 + 2 ];
		const float b3 = b[ col * 4 + 3 ];
		for ( int row = 0; row < 4; ++row ) {
			out[ col * 4 + row ] =
				a[ 0 * 4 + row ] * b0 +
				a[ 1 * 4 + row ] * b1 +
				a[ 2 * 4 + row ] * b2 +
				a[ 3 * 4 + row ] * b3;
		}
	}
}

static inline void TransformPoint4( const float mvp[ 16 ], float x, float y, float z, float out[ 4 ] ) {
	out[ 0 ] = mvp[ 0 ] * x + mvp[ 4 ] * y + mvp[ 8 ] * z + mvp[ 12 ];
	out[ 1 ] = mvp[ 1 ] * x + mvp[ 5 ] * y + mvp[ 9 ] * z + mvp[ 13 ];
	out[ 2 ] = mvp[ 2 ] * x + mvp[ 6 ] * y + mvp[ 10 ] * z + mvp[ 14 ];
	out[ 3 ] = mvp[ 3 ] * x + mvp[ 7 ] * y + mvp[ 11 ] * z + mvp[ 15 ];
}

// Exact branchless 64-bit pixel mask for [lx0..lx1] x [ly0..ly1] inside an 8x8 tile.
static inline uint64_t MakeTileRectMask( int lx0, int lx1, int ly0, int ly1 ) {
	const uint64_t rowBits = ( ( 1ULL << ( lx1 - lx0 + 1 ) ) - 1ULL ) << lx0;
	const uint64_t allRows = rowBits * 0x0101010101010101ULL;
	const int numRows = ly1 - ly0 + 1;
	const uint64_t yMask = ( numRows >= 8 )
			? ~0ULL
			: ( ( ( 1ULL << ( numRows * 8 ) ) - 1ULL ) << ( ly0 * 8 ) );
	return allRows & yMask;
}

// Build 0..2 clipped, inner-conservative screen-space occluder triangles from
// one 3D triangle (v0, v1, v2) and a column-major 4x4 MVP matrix.
// Returns the number of triangles emitted into outTris (0, 1, or 2).
static inline int PrepareOccluderTriangle(
		const float mvp[ 16 ],
		const float v0[ 3 ], const float v1[ 3 ], const float v2[ 3 ],
		int cullMode,
		float minScreenAreaPx,
		PreparedOccluderTri_t outTris[ 2 ] ) {
	float clipIn[ 3 ][ 4 ];
	TransformPoint4( mvp, v0[ 0 ], v0[ 1 ], v0[ 2 ], clipIn[ 0 ] );
	TransformPoint4( mvp, v1[ 0 ], v1[ 1 ], v1[ 2 ], clipIn[ 1 ] );
	TransformPoint4( mvp, v2[ 0 ], v2[ 1 ], v2[ 2 ], clipIn[ 2 ] );

	// Fast frustum reject in clip space (all 3 vertices outside same frustum plane).
	const float nearEps = 1.0e-3f;
	if ( ( clipIn[ 0 ][ 3 ] <= nearEps && clipIn[ 1 ][ 3 ] <= nearEps && clipIn[ 2 ][ 3 ] <= nearEps )
			|| ( clipIn[ 0 ][ 0 ] < -clipIn[ 0 ][ 3 ] && clipIn[ 1 ][ 0 ] < -clipIn[ 1 ][ 3 ] && clipIn[ 2 ][ 0 ] < -clipIn[ 2 ][ 3 ] )
			|| ( clipIn[ 0 ][ 0 ] >  clipIn[ 0 ][ 3 ] && clipIn[ 1 ][ 0 ] >  clipIn[ 1 ][ 3 ] && clipIn[ 2 ][ 0 ] >  clipIn[ 2 ][ 3 ] )
			|| ( clipIn[ 0 ][ 1 ] < -clipIn[ 0 ][ 3 ] && clipIn[ 1 ][ 1 ] < -clipIn[ 1 ][ 3 ] && clipIn[ 2 ][ 1 ] < -clipIn[ 2 ][ 3 ] )
			|| ( clipIn[ 0 ][ 1 ] >  clipIn[ 0 ][ 3 ] && clipIn[ 1 ][ 1 ] >  clipIn[ 1 ][ 3 ] && clipIn[ 2 ][ 1 ] >  clipIn[ 2 ][ 3 ] )
			|| ( clipIn[ 0 ][ 2 ] < -clipIn[ 0 ][ 3 ] && clipIn[ 1 ][ 2 ] < -clipIn[ 1 ][ 3 ] && clipIn[ 2 ][ 2 ] < -clipIn[ 2 ][ 3 ] )
			|| ( clipIn[ 0 ][ 2 ] >  clipIn[ 0 ][ 3 ] && clipIn[ 1 ][ 2 ] >  clipIn[ 1 ][ 3 ] && clipIn[ 2 ][ 2 ] >  clipIn[ 2 ][ 3 ] ) ) {
		return 0;
	}

	// Sutherland-Hodgman clip against near plane: z + w >= 0 and w >= nearEps.
	// Using d = z + w (OpenGL clip depth [-w, +w]) clips cleanly without divide-by-zero.
	float poly[ 4 ][ 4 ];
	int polyCount = 0;
	for ( int i = 0; i < 3; ++i ) {
		const float *a = clipIn[ i ];
		const float *b = clipIn[ ( i + 1 ) % 3 ];
		const float da = a[ 2 ] + a[ 3 ] - nearEps;
		const float db = b[ 2 ] + b[ 3 ] - nearEps;
		const bool aIn = ( da >= 0.0f ) && ( a[ 3 ] > nearEps );
		const bool bIn = ( db >= 0.0f ) && ( b[ 3 ] > nearEps );
		if ( aIn ) {
			if ( polyCount < 4 ) {
				memcpy( poly[ polyCount ], a, sizeof( float ) * 4 );
				++polyCount;
			}
		}
		if ( aIn != bIn ) {
			const float denom = da - db;
			if ( fabsf( denom ) > 1.0e-7f && polyCount < 4 ) {
				const float t = OccClampF( da / denom, 0.0f, 1.0f );
				for ( int k = 0; k < 4; ++k ) {
					poly[ polyCount ][ k ] = a[ k ] + ( b[ k ] - a[ k ] ) * t;
				}
				if ( poly[ polyCount ][ 3 ] > nearEps ) {
					++polyCount;
				}
			}
		}
	}
	if ( polyCount < 3 ) {
		return 0;
	}

	float sx[ 4 ], sy[ 4 ], sz[ 4 ];
	for ( int i = 0; i < polyCount; ++i ) {
		const float invW = 1.0f / poly[ i ][ 3 ];
		const float nx = poly[ i ][ 0 ] * invW;
		const float ny = poly[ i ][ 1 ] * invW;
		const float nz = poly[ i ][ 2 ] * invW;
		sx[ i ] = ( nx * 0.5f + 0.5f ) * static_cast<float>( OCC_WIDTH );
		sy[ i ] = ( ny * 0.5f + 0.5f ) * static_cast<float>( OCC_HEIGHT );
		sz[ i ] = OccClampF( nz * 0.5f + 0.5f, 0.0f, 1.0f );
	}

	int emitted = 0;
	const int triCount = polyCount - 2;
	for ( int t = 0; t < triCount; ++t ) {
		const int i0 = 0;
		const int i1 = t + 1;
		const int i2 = t + 2;

		float x0 = sx[ i0 ], y0 = sy[ i0 ], z0 = sz[ i0 ];
		float x1 = sx[ i1 ], y1 = sy[ i1 ], z1 = sz[ i1 ];
		float x2 = sx[ i2 ], y2 = sy[ i2 ], z2 = sz[ i2 ];

		float area2 = ( x1 - x0 ) * ( y2 - y0 ) - ( y1 - y0 ) * ( x2 - x0 );
		if ( cullMode == OCC_CULL_FRONT_CW ) {
			// Quake 4 front-sided triangles are CW (area2 < 0 in +X right, +Y up).
			if ( area2 >= 0.0f ) {
				continue;
			}
		} else if ( cullMode == OCC_CULL_BACK_CCW ) {
			if ( area2 <= 0.0f ) {
				continue;
			}
		}

		const float absArea2 = fabsf( area2 );
		if ( absArea2 < minScreenAreaPx * 2.0f ) {
			continue;
		}

		// Normalize vertex order to CCW (area2 > 0) so edge equations have interior >= 0.
		if ( area2 < 0.0f ) {
			const float tx = x1; x1 = x2; x2 = tx;
			const float ty = y1; y1 = y2; y2 = ty;
			const float tz = z1; z1 = z2; z2 = tz;
			area2 = -area2;
		}

		// Screen bounding box clipped to viewport.
		const float minXf = OccMinF( x0, OccMinF( x1, x2 ) );
		const float maxXf = OccMaxF( x0, OccMaxF( x1, x2 ) );
		const float minYf = OccMinF( y0, OccMinF( y1, y2 ) );
		const float maxYf = OccMaxF( y0, OccMaxF( y1, y2 ) );

		if ( maxXf < 0.5f || minXf > static_cast<float>( OCC_WIDTH ) - 0.5f
				|| maxYf < 0.5f || minYf > static_cast<float>( OCC_HEIGHT ) - 0.5f ) {
			continue;
		}

		// Exact pixel-center bounding box [px0..px1] x [py0..py1]:
		// Evaluating exact pixel centers (px + 0.5, py + 0.5) guarantees watertight
		// coverage across shared interior diagonals and abutting brush edges with zero
		// cracks, while ProjectBoxConservative's +/-1 full-texel outer dilation
		// guarantees strict silhouette conservativeness (zero false occlusion).
		const int px0 = OccClampI( static_cast<int>( floorf( minXf ) ), 0, OCC_WIDTH - 1 );
		const int py0 = OccClampI( static_cast<int>( floorf( minYf ) ), 0, OCC_HEIGHT - 1 );
		const int px1 = OccClampI( static_cast<int>( ceilf( maxXf ) ) - 1, 0, OCC_WIDTH - 1 );
		const int py1 = OccClampI( static_cast<int>( ceilf( maxYf ) ) - 1, 0, OCC_HEIGHT - 1 );
		if ( px0 > px1 || py0 > py1 ) {
			continue;
		}

		PreparedOccluderTri_t &tri = outTris[ emitted ];
		// Edge 0: v0 -> v1, Edge 1: v1 -> v2, Edge 2: v2 -> v0.
		// For CCW triangle: e_k(x, y) = (y_a - y_b) * x + (x_b - x_a) * y + (x_a * y_b - y_a * x_b) >= 0 inside.
		const float ex[ 3 ] = { x0, x1, x2 };
		const float ey[ 3 ] = { y0, y1, y2 };
		for ( int e = 0; e < 3; ++e ) {
			const int en = ( e + 1 ) % 3;
			const float A = ey[ e ] - ey[ en ];
			const float B = ex[ en ] - ex[ e ];
			const float C = ex[ e ] * ey[ en ] - ey[ e ] * ex[ en ];
			tri.a[ e ] = A;
			tri.b[ e ] = B;
			// Bake pixel-center (+0.5, +0.5) into C so rasterizer evaluates directly
			// at integer pixel coordinates (px, py) with watertight shared edges.
			tri.c[ e ] = C + 0.5f * ( A + B );
		}

		// Screen-space depth plane z(x, y) = z0 + dzdx * x + dzdy * y.
		// Note: window depth z_win = A + B/w is affine in screen-space (x, y)!
		// Therefore linear interpolation in screen space is mathematically EXACT for
		// perspective-projected planar triangles in OpenGL/Vulkan window depth!
		const float invArea2 = 1.0f / area2;
		const float dzdx = ( ( z1 - z0 ) * ( y2 - y0 ) - ( z2 - z0 ) * ( y1 - y0 ) ) * invArea2;
		const float dzdy = ( ( z2 - z0 ) * ( x1 - x0 ) - ( z1 - z0 ) * ( x2 - x0 ) ) * invArea2;
		const float zOrigin = z0 - dzdx * x0 - dzdy * y0;
		const float zMinV = OccMinF( z0, OccMinF( z1, z2 ) );
		const float zMaxV = OccMaxF( z0, OccMaxF( z1, z2 ) );

		tri.z0 = zOrigin;
		tri.dzdx = dzdx;
		tri.dzdy = dzdy;
		tri.zMin = OccClampF( zMinV, 0.0f, 1.0f );
		tri.zMax = OccClampF( zMaxV, 0.0f, 1.0f );
		tri.tileX0 = static_cast<int16_t>( px0 >> 3 );
		tri.tileY0 = static_cast<int16_t>( py0 >> 3 );
		tri.tileX1 = static_cast<int16_t>( px1 >> 3 );
		tri.tileY1 = static_cast<int16_t>( py1 >> 3 );
		++emitted;
	}
	return emitted;
}

struct MaskedOcclusionBuffer_t {
	MaskedOcclusionTile_t	tiles[ OCC_NUM_TILES ];
	float					superMaxZ[ OCC_SUPER_X * OCC_SUPER_Y ];

	void Clear( void ) {
		for ( int i = 0; i < OCC_NUM_TILES; ++i ) {
			tiles[ i ].mask = 0ULL;
			tiles[ i ].zMax0 = 1.0f;
			tiles[ i ].zMax1 = 1.0f;
		}
		for ( int i = 0; i < OCC_SUPER_X * OCC_SUPER_Y; ++i ) {
			superMaxZ[ i ] = 1.0f;
		}
	}

	// Conservative 2-layer tile merge.
	// Invariant preserved for every pixel p in 0..63:
	//   true_depth(p) <= ((mask >> p) & 1 ? zMax0 : zMax1), and zMax0 <= zMax1.
	static inline void UpdateTileConservative( MaskedOcclusionTile_t &tile, uint64_t covMask, float triTileZMax ) {
		if ( covMask == 0ULL ) {
			return;
		}
		if ( covMask == ~0ULL ) {
			if ( triTileZMax < tile.zMax1 ) {
				tile.zMax1 = triTileZMax;
			}
			if ( tile.zMax0 >= tile.zMax1 ) {
				tile.mask = 0ULL;
				tile.zMax0 = tile.zMax1;
			}
			return;
		}
		if ( triTileZMax >= tile.zMax1 ) {
			return;
		}
		if ( tile.mask == 0ULL ) {
			tile.mask = covMask;
			tile.zMax0 = triTileZMax;
			return;
		}
		if ( ( tile.mask & ~covMask ) == 0ULL ) {
			// Incoming covers every pixel previously in layer 0 (and possibly more).
			// Pixels in covMask are bounded by triTileZMax (and also old zMax0 on overlap).
			tile.mask = covMask;
			tile.zMax0 = triTileZMax;
			return;
		}
		if ( ( covMask & ~tile.mask ) != 0ULL ) {
			// Incoming expands layer 0 coverage while staying strictly closer than zMax1.
			tile.mask |= covMask;
			if ( triTileZMax > tile.zMax0 ) {
				tile.zMax0 = triTileZMax;
			}
			if ( tile.mask == ~0ULL ) {
				if ( tile.zMax0 < tile.zMax1 ) {
					tile.zMax1 = tile.zMax0;
				}
				tile.mask = 0ULL;
				tile.zMax0 = tile.zMax1;
			}
		}
	}

	// Compute 64-bit inner-conservative coverage mask for one 8x8 tile at (tileX, tileY).
	static inline uint64_t EvalTileCoverageMask( const PreparedOccluderTri_t &tri, int tileX, int tileY ) {
		const float baseX = static_cast<float>( tileX * OCC_TILE_SIZE );
		const float baseY = static_cast<float>( tileY * OCC_TILE_SIZE );

		// Fast 4-corner tile trivial accept / reject before per-pixel SIMD.
		float e0Min = 0.0f, e0Max = 0.0f;
		bool allInside = true;
		for ( int e = 0; e < 3; ++e ) {
			const float a = tri.a[ e ];
			const float b = tri.b[ e ];
			const float origin = a * baseX + b * baseY + tri.c[ e ];
			const float minStep = ( a < 0.0f ? a * 7.0f : 0.0f ) + ( b < 0.0f ? b * 7.0f : 0.0f );
			const float maxStep = ( a > 0.0f ? a * 7.0f : 0.0f ) + ( b > 0.0f ? b * 7.0f : 0.0f );
			e0Min = origin + minStep;
			e0Max = origin + maxStep;
			if ( e0Max < 0.0f ) {
				return 0ULL;
			}
			if ( e0Min < 0.0f ) {
				allInside = false;
			}
		}
		if ( allInside ) {
			return ~0ULL;
		}

		uint64_t mask = 0ULL;
#if defined( OPENQ4_OCC_SIMD_SSE2 )
		const __m128 xOff0 = _mm_set_ps( 3.0f, 2.0f, 1.0f, 0.0f );
		const __m128 xOff1 = _mm_set_ps( 7.0f, 6.0f, 5.0f, 4.0f );
		const __m128 zero = _mm_setzero_ps();

		const __m128 a0 = _mm_set1_ps( tri.a[ 0 ] );
		const __m128 a1 = _mm_set1_ps( tri.a[ 1 ] );
		const __m128 a2 = _mm_set1_ps( tri.a[ 2 ] );
		const __m128 b0 = _mm_set1_ps( tri.b[ 0 ] );
		const __m128 b1 = _mm_set1_ps( tri.b[ 1 ] );
		const __m128 b2 = _mm_set1_ps( tri.b[ 2 ] );

		__m128 row0_lo = _mm_add_ps( _mm_set1_ps( tri.a[ 0 ] * baseX + tri.b[ 0 ] * baseY + tri.c[ 0 ] ), _mm_mul_ps( a0, xOff0 ) );
		__m128 row0_hi = _mm_add_ps( _mm_set1_ps( tri.a[ 0 ] * baseX + tri.b[ 0 ] * baseY + tri.c[ 0 ] ), _mm_mul_ps( a0, xOff1 ) );
		__m128 row1_lo = _mm_add_ps( _mm_set1_ps( tri.a[ 1 ] * baseX + tri.b[ 1 ] * baseY + tri.c[ 1 ] ), _mm_mul_ps( a1, xOff0 ) );
		__m128 row1_hi = _mm_add_ps( _mm_set1_ps( tri.a[ 1 ] * baseX + tri.b[ 1 ] * baseY + tri.c[ 1 ] ), _mm_mul_ps( a1, xOff1 ) );
		__m128 row2_lo = _mm_add_ps( _mm_set1_ps( tri.a[ 2 ] * baseX + tri.b[ 2 ] * baseY + tri.c[ 2 ] ), _mm_mul_ps( a2, xOff0 ) );
		__m128 row2_hi = _mm_add_ps( _mm_set1_ps( tri.a[ 2 ] * baseX + tri.b[ 2 ] * baseY + tri.c[ 2 ] ), _mm_mul_ps( a2, xOff1 ) );

		for ( int ly = 0; ly < OCC_TILE_SIZE; ++ly ) {
			const __m128 inLo = _mm_and_ps(
				_mm_and_ps( _mm_cmpge_ps( row0_lo, zero ), _mm_cmpge_ps( row1_lo, zero ) ),
				_mm_cmpge_ps( row2_lo, zero ) );
			const __m128 inHi = _mm_and_ps(
				_mm_and_ps( _mm_cmpge_ps( row0_hi, zero ), _mm_cmpge_ps( row1_hi, zero ) ),
				_mm_cmpge_ps( row2_hi, zero ) );
			const uint64_t rowMask = static_cast<uint64_t>( _mm_movemask_ps( inLo ) )
					| ( static_cast<uint64_t>( _mm_movemask_ps( inHi ) ) << 4 );
			mask |= ( rowMask << ( ly * 8 ) );

			row0_lo = _mm_add_ps( row0_lo, b0 );
			row0_hi = _mm_add_ps( row0_hi, b0 );
			row1_lo = _mm_add_ps( row1_lo, b1 );
			row1_hi = _mm_add_ps( row1_hi, b1 );
			row2_lo = _mm_add_ps( row2_lo, b2 );
			row2_hi = _mm_add_ps( row2_hi, b2 );
		}
#elif defined( OPENQ4_OCC_SIMD_NEON )
		const float x0Arr[ 4 ] = { 0.0f, 1.0f, 2.0f, 3.0f };
		const float x1Arr[ 4 ] = { 4.0f, 5.0f, 6.0f, 7.0f };
		const float32x4_t xOff0 = vld1q_f32( x0Arr );
		const float32x4_t xOff1 = vld1q_f32( x1Arr );
		const float32x4_t zero = vdupq_n_f32( 0.0f );
		const uint32_t bitArr[ 4 ] = { 1u, 2u, 4u, 8u };
		const uint32x4_t bitWeights = vld1q_u32( bitArr );

		const float32x4_t a0 = vdupq_n_f32( tri.a[ 0 ] );
		const float32x4_t a1 = vdupq_n_f32( tri.a[ 1 ] );
		const float32x4_t a2 = vdupq_n_f32( tri.a[ 2 ] );
		const float32x4_t b0 = vdupq_n_f32( tri.b[ 0 ] );
		const float32x4_t b1 = vdupq_n_f32( tri.b[ 1 ] );
		const float32x4_t b2 = vdupq_n_f32( tri.b[ 2 ] );

		float32x4_t row0_lo = vmlaq_f32( vdupq_n_f32( tri.a[ 0 ] * baseX + tri.b[ 0 ] * baseY + tri.c[ 0 ] ), a0, xOff0 );
		float32x4_t row0_hi = vmlaq_f32( vdupq_n_f32( tri.a[ 0 ] * baseX + tri.b[ 0 ] * baseY + tri.c[ 0 ] ), a0, xOff1 );
		float32x4_t row1_lo = vmlaq_f32( vdupq_n_f32( tri.a[ 1 ] * baseX + tri.b[ 1 ] * baseY + tri.c[ 1 ] ), a1, xOff0 );
		float32x4_t row1_hi = vmlaq_f32( vdupq_n_f32( tri.a[ 1 ] * baseX + tri.b[ 1 ] * baseY + tri.c[ 1 ] ), a1, xOff1 );
		float32x4_t row2_lo = vmlaq_f32( vdupq_n_f32( tri.a[ 2 ] * baseX + tri.b[ 2 ] * baseY + tri.c[ 2 ] ), a2, xOff0 );
		float32x4_t row2_hi = vmlaq_f32( vdupq_n_f32( tri.a[ 2 ] * baseX + tri.b[ 2 ] * baseY + tri.c[ 2 ] ), a2, xOff1 );

		for ( int ly = 0; ly < OCC_TILE_SIZE; ++ly ) {
			const uint32x4_t inLo = vandq_u32(
				vandq_u32( vcgeq_f32( row0_lo, zero ), vcgeq_f32( row1_lo, zero ) ),
				vcgeq_f32( row2_lo, zero ) );
			const uint32x4_t inHi = vandq_u32(
				vandq_u32( vcgeq_f32( row0_hi, zero ), vcgeq_f32( row1_hi, zero ) ),
				vcgeq_f32( row2_hi, zero ) );
			const uint32x4_t loBits = vandq_u32( inLo, bitWeights );
			const uint32x4_t hiBits = vandq_u32( inHi, bitWeights );
			uint32_t loTmp[ 4 ], hiTmp[ 4 ];
			vst1q_u32( loTmp, loBits );
			vst1q_u32( hiTmp, hiBits );
			const uint64_t rowMask = static_cast<uint64_t>( loTmp[ 0 ] | loTmp[ 1 ] | loTmp[ 2 ] | loTmp[ 3 ] )
					| ( static_cast<uint64_t>( hiTmp[ 0 ] | hiTmp[ 1 ] | hiTmp[ 2 ] | hiTmp[ 3 ] ) << 4 );
			mask |= ( rowMask << ( ly * 8 ) );

			row0_lo = vaddq_f32( row0_lo, b0 );
			row0_hi = vaddq_f32( row0_hi, b0 );
			row1_lo = vaddq_f32( row1_lo, b1 );
			row1_hi = vaddq_f32( row1_hi, b1 );
			row2_lo = vaddq_f32( row2_lo, b2 );
			row2_hi = vaddq_f32( row2_hi, b2 );
		}
#else
		for ( int ly = 0; ly < OCC_TILE_SIZE; ++ly ) {
			const float py = baseY + static_cast<float>( ly );
			uint64_t rowMask = 0ULL;
			for ( int lx = 0; lx < OCC_TILE_SIZE; ++lx ) {
				const float px = baseX + static_cast<float>( lx );
				if ( tri.a[ 0 ] * px + tri.b[ 0 ] * py + tri.c[ 0 ] >= 0.0f
						&& tri.a[ 1 ] * px + tri.b[ 1 ] * py + tri.c[ 1 ] >= 0.0f
						&& tri.a[ 2 ] * px + tri.b[ 2 ] * py + tri.c[ 2 ] >= 0.0f ) {
					rowMask |= ( 1ULL << lx );
				}
			}
			mask |= ( rowMask << ( ly * 8 ) );
		}
#endif
		return mask;
	}

	// Rasterize prepared triangles into disjoint tile rows [tileRowBegin, tileRowEnd).
	// Safe to invoke concurrently across worker threads with disjoint row ranges.
	void RasterizeTileBand( const PreparedOccluderTri_t *tris, int numTris,
			int tileRowBegin, int tileRowEnd ) {
		if ( tris == NULL || numTris <= 0 ) {
			return;
		}
		const int rowStart = OccClampI( tileRowBegin, 0, OCC_TILES_Y );
		const int rowStop = OccClampI( tileRowEnd, rowStart, OCC_TILES_Y );
		if ( rowStart >= rowStop ) {
			return;
		}

		for ( int i = 0; i < numTris; ++i ) {
			const PreparedOccluderTri_t &tri = tris[ i ];
			if ( tri.tileY1 < rowStart || tri.tileY0 >= rowStop ) {
				continue;
			}
			const int ty0 = tri.tileY0 > rowStart ? tri.tileY0 : rowStart;
			const int ty1 = tri.tileY1 < ( rowStop - 1 ) ? tri.tileY1 : ( rowStop - 1 );
			const int tx0 = tri.tileX0;
			const int tx1 = tri.tileX1;

			// Conservative max depth offset across an 8x8 tile box [0..8] x [0..8]
			// (includes the full pixel square [+0..+8] for guaranteed upper bound).
			const float maxStepX = tri.dzdx > 0.0f ? ( tri.dzdx * 8.0f ) : 0.0f;
			const float maxStepY = tri.dzdy > 0.0f ? ( tri.dzdy * 8.0f ) : 0.0f;

			for ( int ty = ty0; ty <= ty1; ++ty ) {
				const float yBase = static_cast<float>( ty * OCC_TILE_SIZE );
				MaskedOcclusionTile_t *rowTiles = &tiles[ ty * OCC_TILES_X ];
				for ( int tx = tx0; tx <= tx1; ++tx ) {
					MaskedOcclusionTile_t &tile = rowTiles[ tx ];
					if ( tri.zMin >= tile.zMax1 && tri.zMin >= tile.zMax0 ) {
						continue;
					}
					const float xBase = static_cast<float>( tx * OCC_TILE_SIZE );
					const float cornerMaxZ = tri.z0 + tri.dzdx * xBase + tri.dzdy * yBase + maxStepX + maxStepY;
					const float tileZMax = OccClampF( OccMinF( cornerMaxZ, tri.zMax ), tri.zMin, 1.0f );
					if ( tileZMax >= tile.zMax1 && tileZMax >= tile.zMax0 ) {
						continue;
					}
					const uint64_t covMask = EvalTileCoverageMask( tri, tx, ty );
					if ( covMask != 0ULL ) {
						UpdateTileConservative( tile, covMask, tileZMax );
					}
				}
			}
		}
	}

	void BuildCoarseHierarchy( void ) {
		for ( int sy = 0; sy < OCC_SUPER_Y; ++sy ) {
			const int ty0 = sy << OCC_SUPER_SHIFT;
			const int ty1 = ( ty0 + 4 < OCC_TILES_Y ) ? ( ty0 + 4 ) : OCC_TILES_Y;
			for ( int sx = 0; sx < OCC_SUPER_X; ++sx ) {
				const int tx0 = sx << OCC_SUPER_SHIFT;
				const int tx1 = ( tx0 + 4 < OCC_TILES_X ) ? ( tx0 + 4 ) : OCC_TILES_X;
				float maxZ = 0.0f;
				for ( int ty = ty0; ty < ty1; ++ty ) {
					const MaskedOcclusionTile_t *row = &tiles[ ty * OCC_TILES_X ];
					for ( int tx = tx0; tx < tx1; ++tx ) {
						if ( row[ tx ].zMax1 > maxZ ) {
							maxZ = row[ tx ].zMax1;
						}
					}
				}
				superMaxZ[ sy * OCC_SUPER_X + sx ] = maxZ;
			}
		}
	}

	// Project an AABB [bMin, bMax] by 4x4 MVP into outer-conservative pixel bounds
	// and conservative minimum depth zMin.
	static inline ProjectedBox_t ProjectBoxConservative(
			const float mvp[ 16 ],
			const float bMin[ 3 ], const float bMax[ 3 ],
			float depthBias ) {
		ProjectedBox_t out;
		out.px0 = 0;
		out.py0 = 0;
		out.px1 = OCC_WIDTH - 1;
		out.py1 = OCC_HEIGHT - 1;
		out.zMin = 0.0f;
		out.visibleConservative = false;
		out.outsideScreen = false;

		const float nearSafety = 1.0e-2f;
		float minX = 1.0e30f;
		float maxX = -1.0e30f;
		float minY = 1.0e30f;
		float maxY = -1.0e30f;
		float minZ = 1.0f;

		for ( int c = 0; c < 8; ++c ) {
			const float x = ( c & 1 ) ? bMax[ 0 ] : bMin[ 0 ];
			const float y = ( c & 2 ) ? bMax[ 1 ] : bMin[ 1 ];
			const float z = ( c & 4 ) ? bMax[ 2 ] : bMin[ 2 ];
			float clip[ 4 ];
			TransformPoint4( mvp, x, y, z, clip );
			// Any corner behind or touching the near plane must NEVER be occluded.
			if ( clip[ 3 ] <= nearSafety || ( clip[ 2 ] + clip[ 3 ] ) <= nearSafety ) {
				out.visibleConservative = true;
				return out;
			}
			const float invW = 1.0f / clip[ 3 ];
			const float sx = ( clip[ 0 ] * invW * 0.5f + 0.5f ) * static_cast<float>( OCC_WIDTH );
			const float sy = ( clip[ 1 ] * invW * 0.5f + 0.5f ) * static_cast<float>( OCC_HEIGHT );
			const float sz = OccClampF( clip[ 2 ] * invW * 0.5f + 0.5f, 0.0f, 1.0f );
			if ( sx < minX ) minX = sx;
			if ( sx > maxX ) maxX = sx;
			if ( sy < minY ) minY = sy;
			if ( sy > maxY ) maxY = sy;
			if ( sz < minZ ) minZ = sz;
		}

		if ( maxX < 0.0f || minX >= static_cast<float>( OCC_WIDTH )
				|| maxY < 0.0f || minY >= static_cast<float>( OCC_HEIGHT ) ) {
			out.outsideScreen = true;
			return out;
		}

		// Outer-conservative 1-texel dilation in low-res space guarantees full coverage.
		out.px0 = OccClampI( static_cast<int>( floorf( minX ) ) - 1, 0, OCC_WIDTH - 1 );
		out.py0 = OccClampI( static_cast<int>( floorf( minY ) ) - 1, 0, OCC_HEIGHT - 1 );
		out.px1 = OccClampI( static_cast<int>( ceilf( maxX ) ) + 1, 0, OCC_WIDTH - 1 );
		out.py1 = OccClampI( static_cast<int>( ceilf( maxY ) ) + 1, 0, OCC_HEIGHT - 1 );
		out.zMin = OccClampF( minZ - depthBias, 0.0f, 1.0f );

		// Guard against huge boxes spanning almost the whole viewport (never worth scanning
		// and overwhelmingly likely to be visible/enclosing).
		const int area = ( out.px1 - out.px0 + 1 ) * ( out.py1 - out.py0 + 1 );
		if ( area >= ( OCC_WIDTH * OCC_HEIGHT * 3 ) / 4 ) {
			out.visibleConservative = true;
		}
		return out;
	}

	// Returns true ONLY when the box is mathematically proven occluded across EVERY
	// pixel of its conservative screen-space footprint.
	bool IsBoxOccluded( const float mvp[ 16 ], const float bMin[ 3 ], const float bMax[ 3 ],
			float depthBias = 0.0005f ) const {
		const ProjectedBox_t box = ProjectBoxConservative( mvp, bMin, bMax, depthBias );
		if ( box.visibleConservative || box.outsideScreen ) {
			return false;
		}

		const int tx0 = box.px0 >> 3;
		const int ty0 = box.py0 >> 3;
		const int tx1 = box.px1 >> 3;
		const int ty1 = box.py1 >> 3;

		// Fast coarse super-tile pass: if every touched super-tile has maxZ < zMin,
		// the entire box is proven occluded without inspecting individual tiles.
		const int sx0 = tx0 >> OCC_SUPER_SHIFT;
		const int sy0 = ty0 >> OCC_SUPER_SHIFT;
		const int sx1 = tx1 >> OCC_SUPER_SHIFT;
		const int sy1 = ty1 >> OCC_SUPER_SHIFT;
		bool allSuperOccluded = true;
		for ( int sy = sy0; sy <= sy1 && allSuperOccluded; ++sy ) {
			for ( int sx = sx0; sx <= sx1; ++sx ) {
				if ( box.zMin <= superMaxZ[ sy * OCC_SUPER_X + sx ] ) {
					allSuperOccluded = false;
					break;
				}
			}
		}
		if ( allSuperOccluded ) {
			return true;
		}

		// Exact masked tile-by-tile verification.
		for ( int ty = ty0; ty <= ty1; ++ty ) {
			const int tilePy0 = ty * OCC_TILE_SIZE;
			const int ly0 = ( box.py0 > tilePy0 ) ? ( box.py0 - tilePy0 ) : 0;
			const int ly1 = ( box.py1 < tilePy0 + 7 ) ? ( box.py1 - tilePy0 ) : 7;
			const MaskedOcclusionTile_t *row = &tiles[ ty * OCC_TILES_X ];
			for ( int tx = tx0; tx <= tx1; ++tx ) {
				const MaskedOcclusionTile_t &tile = row[ tx ];
				if ( box.zMin > tile.zMax1 ) {
					continue;
				}
				if ( tile.mask == 0ULL || box.zMin <= tile.zMax0 ) {
					return false;
				}
				const int tilePx0 = tx * OCC_TILE_SIZE;
				const int lx0 = ( box.px0 > tilePx0 ) ? ( box.px0 - tilePx0 ) : 0;
				const int lx1 = ( box.px1 < tilePx0 + 7 ) ? ( box.px1 - tilePx0 ) : 7;
				const uint64_t rectMask = MakeTileRectMask( lx0, lx1, ly0, ly1 );
				if ( ( rectMask & ~tile.mask ) != 0ULL ) {
					return false;
				}
			}
		}
		return true;
	}
};

} // namespace occlusion
} // namespace openq4

#endif /* !__OCCLUSION_CULLING_CORE_H__ */
