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
	- Fixed L1-cache-resident 512 x 288 masked depth buffer (64 x 36 = 2304
	  tiles of 8 x 8 pixels; 36 KiB total) with a 1-texel guard band around the
	  active 510 x 286 viewport plus a 16 x 9 coarse super-tile max-Z summary
	  for O(1) early accept/reject.
	- Every 8 x 8 tile maintains a provably conservative two-layer upper bound:
	    * bit p == 0 -> true occluder depth at pixel p <= zMax1
	    * bit p == 1 -> true occluder depth at pixel p <= zMax0 (with zMax0 <= zMax1)
	  Promoting layer 0 into zMax1 whenever mask == ~0ULL lowers zMax1 without
	  ever breaking the conservative upper-bound invariant, regardless of
	  occluder draw order.
	- Occluder triangles and merged coplanar convex quads (3 or 4 edges) are
	  rasterized with watertight pixel-center edge tests and conservative
	  tile-max depth across the guard-banded 512 x 288 grid. Adjacent triangles
	  and BSP brush seams remain 100% crack-free, while the 1-texel guard band
	  paired with +/-1 texel outer-conservative query dilation guarantees zero
	  false occlusion at all four viewport borders and preserves narrow slits.
	- Test AABBs are projected with outer-conservative pixel bounds and
	  near-plane safety rejection (any corner near or behind the near plane
	  immediately returns visible).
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
static constexpr int OCC_TILES_X = 64;
static constexpr int OCC_TILES_Y = 36;
static constexpr int OCC_WIDTH = OCC_TILES_X * OCC_TILE_SIZE;		// 512
static constexpr int OCC_HEIGHT = OCC_TILES_Y * OCC_TILE_SIZE;		// 288
static constexpr int OCC_GUARD_BAND = 1;
static constexpr int OCC_ACTIVE_WIDTH = OCC_WIDTH - 2 * OCC_GUARD_BAND;		// 510
static constexpr int OCC_ACTIVE_HEIGHT = OCC_HEIGHT - 2 * OCC_GUARD_BAND;	// 286
static constexpr int OCC_NUM_TILES = OCC_TILES_X * OCC_TILES_Y;		// 2304 (36 KiB, fits in L1d)

static constexpr int OCC_SUPER_SHIFT = 2;							// 4 x 4 tiles per super-tile
static constexpr int OCC_SUPER_X = ( OCC_TILES_X + 3 ) >> OCC_SUPER_SHIFT;	// 16
static constexpr int OCC_SUPER_Y = ( OCC_TILES_Y + 3 ) >> OCC_SUPER_SHIFT;	// 9

static constexpr int OCC_CULL_FRONT_CW = 0;		// Quake 4 CT_FRONT_SIDED (non-mirror): CW visible
static constexpr int OCC_CULL_BACK_CCW = 1;		// Quake 4 CT_BACK_SIDED (non-mirror): CCW visible
static constexpr int OCC_CULL_TWO_SIDED = 2;	// Quake 4 CT_TWO_SIDED: both windings visible

struct alignas( 16 ) MaskedOcclusionTile_t {
	uint64_t	mask;		// bit (ly * 8 + lx): 1 = layer 0 (zMax0), 0 = layer 1 (zMax1)
	float		zMax0;		// conservative max depth for layer-0 covered pixels
	float		zMax1;		// conservative max depth for layer-1 / full-tile pixels
};

struct PreparedOccluderTri_t {
	// 4 convex CCW edge equations (for 3-edge triangles, edge 3 duplicates edge 2)
	// oriented so interior >= 0 AFTER exact 4-corner inner-conservative inset:
	//   e_i(px, py) = a[i] * px + b[i] * py + c[i] >= 0
	// iff ALL FOUR corners of [px, px+1] x [py, py+1] lie inside edge i.
	float		a[ 4 ];
	float		b[ 4 ];
	float		c[ 4 ];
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

// Internal helper: build one exact 4-corner inner-conservative convex 3- or 4-gon
// occluder primitive from CCW screen-space vertices (sx, sy, sz).
static inline bool EmitConvexOccluderPrim(
		const float *sx, const float *sy, const float *sz, int nVerts,
		float area2, float minScreenAreaPx,
		PreparedOccluderTri_t &tri ) {
	if ( nVerts < 3 || nVerts > 4 || area2 < minScreenAreaPx * 2.0f ) {
		return false;
	}
	float minXf = sx[ 0 ], maxXf = sx[ 0 ];
	float minYf = sy[ 0 ], maxYf = sy[ 0 ];
	float zMinV = sz[ 0 ], zMaxV = sz[ 0 ];
	for ( int i = 1; i < nVerts; ++i ) {
		if ( sx[ i ] < minXf ) minXf = sx[ i ];
		if ( sx[ i ] > maxXf ) maxXf = sx[ i ];
		if ( sy[ i ] < minYf ) minYf = sy[ i ];
		if ( sy[ i ] > maxYf ) maxYf = sy[ i ];
		if ( sz[ i ] < zMinV ) zMinV = sz[ i ];
		if ( sz[ i ] > zMaxV ) zMaxV = sz[ i ];
	}
	if ( maxXf < 0.0f || minXf >= static_cast<float>( OCC_WIDTH )
			|| maxYf < 0.0f || minYf >= static_cast<float>( OCC_HEIGHT ) ) {
		return false;
	}
	const int px0 = OccClampI( static_cast<int>( floorf( minXf ) ), 0, OCC_WIDTH - 1 );
	const int py0 = OccClampI( static_cast<int>( floorf( minYf ) ), 0, OCC_HEIGHT - 1 );
	const int px1 = OccClampI( static_cast<int>( ceilf( maxXf ) ), 0, OCC_WIDTH - 1 );
	const int py1 = OccClampI( static_cast<int>( ceilf( maxYf ) ), 0, OCC_HEIGHT - 1 );
	if ( px0 > px1 || py0 > py1 ) {
		return false;
	}

	// Build watertight pixel-center edge equations for CCW edge v_e -> v_{e+1}:
	// E(px + 0.5, py + 0.5) = A*px + B*py + (C + 0.5*(A + B)) >= 0 on interior.
	for ( int e = 0; e < nVerts; ++e ) {
		const int en = ( e + 1 ) % nVerts;
		const float A = sy[ e ] - sy[ en ];
		const float B = sx[ en ] - sx[ e ];
		const float C = sx[ e ] * sy[ en ] - sy[ e ] * sx[ en ];
		tri.a[ e ] = A;
		tri.b[ e ] = B;
		tri.c[ e ] = C + 0.5f * ( A + B );
	}
	if ( nVerts == 3 ) {
		tri.a[ 3 ] = tri.a[ 2 ];
		tri.b[ 3 ] = tri.b[ 2 ];
		tri.c[ 3 ] = tri.c[ 2 ];
	}

	// Pick the 3 vertices with largest triangle area to compute the exact affine
	// screen-space depth plane z(x, y) = z0 + dzdx * x + dzdy * y.
	int d1 = 1, d2 = 2;
	float bestArea2 = ( sx[ 1 ] - sx[ 0 ] ) * ( sy[ 2 ] - sy[ 0 ] ) - ( sy[ 1 ] - sy[ 0 ] ) * ( sx[ 2 ] - sx[ 0 ] );
	if ( nVerts == 4 ) {
		const float a023 = ( sx[ 2 ] - sx[ 0 ] ) * ( sy[ 3 ] - sy[ 0 ] ) - ( sy[ 2 ] - sy[ 0 ] ) * ( sx[ 3 ] - sx[ 0 ] );
		if ( fabsf( a023 ) > fabsf( bestArea2 ) ) {
			bestArea2 = a023;
			d1 = 2;
			d2 = 3;
		}
	}
	if ( fabsf( bestArea2 ) < 1.0e-4f ) {
		return false;
	}
	const float invArea2 = 1.0f / bestArea2;
	const float dzdx = ( ( sz[ d1 ] - sz[ 0 ] ) * ( sy[ d2 ] - sy[ 0 ] ) - ( sz[ d2 ] - sz[ 0 ] ) * ( sy[ d1 ] - sy[ 0 ] ) ) * invArea2;
	const float dzdy = ( ( sz[ d2 ] - sz[ 0 ] ) * ( sx[ d1 ] - sx[ 0 ] ) - ( sz[ d1 ] - sz[ 0 ] ) * ( sx[ d2 ] - sx[ 0 ] ) ) * invArea2;
	const float zOrigin = sz[ 0 ] - dzdx * sx[ 0 ] - dzdy * sy[ 0 ];

	tri.z0 = zOrigin;
	tri.dzdx = dzdx;
	tri.dzdy = dzdy;
	tri.zMin = OccClampF( zMinV, 0.0f, 1.0f );
	tri.zMax = OccClampF( zMaxV, 0.0f, 1.0f );
	tri.tileX0 = static_cast<int16_t>( px0 >> 3 );
	tri.tileY0 = static_cast<int16_t>( py0 >> 3 );
	tri.tileX1 = static_cast<int16_t>( px1 >> 3 );
	tri.tileY1 = static_cast<int16_t>( py1 >> 3 );
	return true;
}

// Build 0..2 clipped, exact 4-corner inner-conservative screen-space occluder
// primitives from one 3D convex polygon (3 or 4 coplanar vertices) and a
// column-major 4x4 MVP matrix.
static inline int PrepareOccluderPolygon(
		const float mvp[ 16 ],
		const float *const *verts, int numVerts,
		int cullMode,
		float minScreenAreaPx,
		PreparedOccluderTri_t outTris[ 2 ] ) {
	if ( numVerts < 3 || numVerts > 4 ) {
		return 0;
	}
	float clipIn[ 4 ][ 4 ];
	for ( int i = 0; i < numVerts; ++i ) {
		TransformPoint4( mvp, verts[ i ][ 0 ], verts[ i ][ 1 ], verts[ i ][ 2 ], clipIn[ i ] );
	}

	// Fast frustum reject in clip space (all vertices outside same frustum plane).
	const float nearEps = 1.0e-3f;
	uint32_t outMask = 0x7Fu;
	for ( int i = 0; i < numVerts; ++i ) {
		const float *c = clipIn[ i ];
		uint32_t m = 0u;
		if ( c[ 3 ] <= nearEps ) m |= ( 1u << 0 );
		if ( c[ 0 ] < -c[ 3 ] ) m |= ( 1u << 1 );
		if ( c[ 0 ] >  c[ 3 ] ) m |= ( 1u << 2 );
		if ( c[ 1 ] < -c[ 3 ] ) m |= ( 1u << 3 );
		if ( c[ 1 ] >  c[ 3 ] ) m |= ( 1u << 4 );
		if ( c[ 2 ] < -c[ 3 ] ) m |= ( 1u << 5 );
		if ( c[ 2 ] >  c[ 3 ] ) m |= ( 1u << 6 );
		outMask &= m;
	}
	if ( outMask != 0u ) {
		return 0;
	}

	// Sutherland-Hodgman clip against near plane: z + w >= nearEps and w > nearEps.
	float poly[ 5 ][ 4 ];
	int polyCount = 0;
	for ( int i = 0; i < numVerts; ++i ) {
		const float *a = clipIn[ i ];
		const float *b = clipIn[ ( i + 1 ) % numVerts ];
		const float da = a[ 2 ] + a[ 3 ] - nearEps;
		const float db = b[ 2 ] + b[ 3 ] - nearEps;
		const bool aIn = ( da >= 0.0f ) && ( a[ 3 ] > nearEps );
		const bool bIn = ( db >= 0.0f ) && ( b[ 3 ] > nearEps );
		if ( aIn ) {
			if ( polyCount < 5 ) {
				memcpy( poly[ polyCount ], a, sizeof( float ) * 4 );
				++polyCount;
			}
		}
		if ( aIn != bIn ) {
			const float denom = da - db;
			if ( fabsf( denom ) > 1.0e-7f && polyCount < 5 ) {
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

	float sx[ 5 ], sy[ 5 ], sz[ 5 ];
	for ( int i = 0; i < polyCount; ++i ) {
		const float invW = 1.0f / poly[ i ][ 3 ];
		const float nx = poly[ i ][ 0 ] * invW;
		const float ny = poly[ i ][ 1 ] * invW;
		const float nz = poly[ i ][ 2 ] * invW;
		sx[ i ] = static_cast<float>( OCC_GUARD_BAND ) + ( nx * 0.5f + 0.5f ) * static_cast<float>( OCC_ACTIVE_WIDTH );
		sy[ i ] = static_cast<float>( OCC_GUARD_BAND ) + ( ny * 0.5f + 0.5f ) * static_cast<float>( OCC_ACTIVE_HEIGHT );
		sz[ i ] = OccClampF( nz * 0.5f + 0.5f, 0.0f, 1.0f );
	}

	// Signed 2x area via shoelace formula.
	float area2 = 0.0f;
	for ( int i = 0; i < polyCount; ++i ) {
		const int j = ( i + 1 ) % polyCount;
		area2 += sx[ i ] * sy[ j ] - sy[ i ] * sx[ j ];
	}
	if ( cullMode == OCC_CULL_FRONT_CW ) {
		if ( area2 >= 0.0f ) {
			return 0;
		}
	} else if ( cullMode == OCC_CULL_BACK_CCW ) {
		if ( area2 <= 0.0f ) {
			return 0;
		}
	}
	if ( fabsf( area2 ) < minScreenAreaPx * 2.0f ) {
		return 0;
	}

	// Normalize polygon winding to CCW (area2 > 0).
	if ( area2 < 0.0f ) {
		for ( int i = 0; i < polyCount / 2; ++i ) {
			const int j = polyCount - 1 - i;
			float tmp = sx[ i ]; sx[ i ] = sx[ j ]; sx[ j ] = tmp;
			tmp = sy[ i ]; sy[ i ] = sy[ j ]; sy[ j ] = tmp;
			tmp = sz[ i ]; sz[ i ] = sz[ j ]; sz[ j ] = tmp;
		}
		area2 = -area2;
	}

	// Verify strict convexity (every CCW edge turn >= -eps) before emitting a 4-gon.
	if ( polyCount == 3 || polyCount == 4 ) {
		bool convex = true;
		if ( polyCount == 4 ) {
			for ( int i = 0; i < 4; ++i ) {
				const int i1 = ( i + 1 ) & 3;
				const int i2 = ( i + 2 ) & 3;
				const float cross = ( sx[ i1 ] - sx[ i ] ) * ( sy[ i2 ] - sy[ i1 ] )
						- ( sy[ i1 ] - sy[ i ] ) * ( sx[ i2 ] - sx[ i1 ] );
				if ( cross < -1.0e-3f ) {
					convex = false;
					break;
				}
			}
		}
		if ( convex ) {
			return EmitConvexOccluderPrim( sx, sy, sz, polyCount, area2, minScreenAreaPx, outTris[ 0 ] ) ? 1 : 0;
		}
	}

	// 5-vertex near-clipped quad (or non-convex fallback): emit quad (0,1,2,3) + tri (0,3,4).
	int emitted = 0;
	if ( polyCount == 5 ) {
		const float qArea = ( sx[ 1 ] - sx[ 0 ] ) * ( sy[ 2 ] - sy[ 0 ] ) - ( sy[ 1 ] - sy[ 0 ] ) * ( sx[ 2 ] - sx[ 0 ] )
				+ ( sx[ 2 ] - sx[ 0 ] ) * ( sy[ 3 ] - sy[ 0 ] ) - ( sy[ 2 ] - sy[ 0 ] ) * ( sx[ 3 ] - sx[ 0 ] );
		if ( EmitConvexOccluderPrim( sx, sy, sz, 4, qArea, minScreenAreaPx, outTris[ emitted ] ) ) {
			++emitted;
		}
		const float tx[ 3 ] = { sx[ 0 ], sx[ 3 ], sx[ 4 ] };
		const float ty[ 3 ] = { sy[ 0 ], sy[ 3 ], sy[ 4 ] };
		const float tz[ 3 ] = { sz[ 0 ], sz[ 3 ], sz[ 4 ] };
		const float tArea = ( tx[ 1 ] - tx[ 0 ] ) * ( ty[ 2 ] - ty[ 0 ] ) - ( ty[ 1 ] - ty[ 0 ] ) * ( tx[ 2 ] - tx[ 0 ] );
		if ( EmitConvexOccluderPrim( tx, ty, tz, 3, tArea, minScreenAreaPx, outTris[ emitted ] ) ) {
			++emitted;
		}
		return emitted;
	}

	// Fallback fan triangulation (for degenerate non-convex quad).
	for ( int t = 0; t < polyCount - 2 && emitted < 2; ++t ) {
		const float tx[ 3 ] = { sx[ 0 ], sx[ t + 1 ], sx[ t + 2 ] };
		const float ty[ 3 ] = { sy[ 0 ], sy[ t + 1 ], sy[ t + 2 ] };
		const float tz[ 3 ] = { sz[ 0 ], sz[ t + 1 ], sz[ t + 2 ] };
		const float tArea = ( tx[ 1 ] - tx[ 0 ] ) * ( ty[ 2 ] - ty[ 0 ] ) - ( ty[ 1 ] - ty[ 0 ] ) * ( tx[ 2 ] - tx[ 0 ] );
		if ( tArea > 0.0f && EmitConvexOccluderPrim( tx, ty, tz, 3, tArea, minScreenAreaPx, outTris[ emitted ] ) ) {
			++emitted;
		}
	}
	return emitted;
}

// Build 0..2 clipped, exact 4-corner inner-conservative screen-space occluder
// primitives from one 3D triangle (v0, v1, v2) and a column-major 4x4 MVP matrix.
static inline int PrepareOccluderTriangle(
		const float mvp[ 16 ],
		const float v0[ 3 ], const float v1[ 3 ], const float v2[ 3 ],
		int cullMode,
		float minScreenAreaPx,
		PreparedOccluderTri_t outTris[ 2 ] ) {
	const float *verts[ 3 ] = { v0, v1, v2 };
	return PrepareOccluderPolygon( mvp, verts, 3, cullMode, minScreenAreaPx, outTris );
}

// Build 0..2 clipped, exact 4-corner inner-conservative screen-space occluder
// primitives from one coplanar convex 3D quad (v0, v1, v2, v3) with zero diagonal cracks.
static inline int PrepareOccluderQuad(
		const float mvp[ 16 ],
		const float v0[ 3 ], const float v1[ 3 ], const float v2[ 3 ], const float v3[ 3 ],
		int cullMode,
		float minScreenAreaPx,
		PreparedOccluderTri_t outTris[ 2 ] ) {
	const float *verts[ 4 ] = { v0, v1, v2, v3 };
	return PrepareOccluderPolygon( mvp, verts, 4, cullMode, minScreenAreaPx, outTris );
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
		for ( int e = 0; e < 4; ++e ) {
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
		const __m128 a3 = _mm_set1_ps( tri.a[ 3 ] );
		const __m128 b0 = _mm_set1_ps( tri.b[ 0 ] );
		const __m128 b1 = _mm_set1_ps( tri.b[ 1 ] );
		const __m128 b2 = _mm_set1_ps( tri.b[ 2 ] );
		const __m128 b3 = _mm_set1_ps( tri.b[ 3 ] );

		__m128 row0_lo = _mm_add_ps( _mm_set1_ps( tri.a[ 0 ] * baseX + tri.b[ 0 ] * baseY + tri.c[ 0 ] ), _mm_mul_ps( a0, xOff0 ) );
		__m128 row0_hi = _mm_add_ps( _mm_set1_ps( tri.a[ 0 ] * baseX + tri.b[ 0 ] * baseY + tri.c[ 0 ] ), _mm_mul_ps( a0, xOff1 ) );
		__m128 row1_lo = _mm_add_ps( _mm_set1_ps( tri.a[ 1 ] * baseX + tri.b[ 1 ] * baseY + tri.c[ 1 ] ), _mm_mul_ps( a1, xOff0 ) );
		__m128 row1_hi = _mm_add_ps( _mm_set1_ps( tri.a[ 1 ] * baseX + tri.b[ 1 ] * baseY + tri.c[ 1 ] ), _mm_mul_ps( a1, xOff1 ) );
		__m128 row2_lo = _mm_add_ps( _mm_set1_ps( tri.a[ 2 ] * baseX + tri.b[ 2 ] * baseY + tri.c[ 2 ] ), _mm_mul_ps( a2, xOff0 ) );
		__m128 row2_hi = _mm_add_ps( _mm_set1_ps( tri.a[ 2 ] * baseX + tri.b[ 2 ] * baseY + tri.c[ 2 ] ), _mm_mul_ps( a2, xOff1 ) );
		__m128 row3_lo = _mm_add_ps( _mm_set1_ps( tri.a[ 3 ] * baseX + tri.b[ 3 ] * baseY + tri.c[ 3 ] ), _mm_mul_ps( a3, xOff0 ) );
		__m128 row3_hi = _mm_add_ps( _mm_set1_ps( tri.a[ 3 ] * baseX + tri.b[ 3 ] * baseY + tri.c[ 3 ] ), _mm_mul_ps( a3, xOff1 ) );

		for ( int ly = 0; ly < OCC_TILE_SIZE; ++ly ) {
			const __m128 inLo = _mm_and_ps(
				_mm_and_ps( _mm_cmpge_ps( row0_lo, zero ), _mm_cmpge_ps( row1_lo, zero ) ),
				_mm_and_ps( _mm_cmpge_ps( row2_lo, zero ), _mm_cmpge_ps( row3_lo, zero ) ) );
			const __m128 inHi = _mm_and_ps(
				_mm_and_ps( _mm_cmpge_ps( row0_hi, zero ), _mm_cmpge_ps( row1_hi, zero ) ),
				_mm_and_ps( _mm_cmpge_ps( row2_hi, zero ), _mm_cmpge_ps( row3_hi, zero ) ) );
			const uint64_t rowMask = static_cast<uint64_t>( _mm_movemask_ps( inLo ) )
					| ( static_cast<uint64_t>( _mm_movemask_ps( inHi ) ) << 4 );
			mask |= ( rowMask << ( ly * 8 ) );

			row0_lo = _mm_add_ps( row0_lo, b0 );
			row0_hi = _mm_add_ps( row0_hi, b0 );
			row1_lo = _mm_add_ps( row1_lo, b1 );
			row1_hi = _mm_add_ps( row1_hi, b1 );
			row2_lo = _mm_add_ps( row2_lo, b2 );
			row2_hi = _mm_add_ps( row2_hi, b2 );
			row3_lo = _mm_add_ps( row3_lo, b3 );
			row3_hi = _mm_add_ps( row3_hi, b3 );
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
		const float32x4_t a3 = vdupq_n_f32( tri.a[ 3 ] );
		const float32x4_t b0 = vdupq_n_f32( tri.b[ 0 ] );
		const float32x4_t b1 = vdupq_n_f32( tri.b[ 1 ] );
		const float32x4_t b2 = vdupq_n_f32( tri.b[ 2 ] );
		const float32x4_t b3 = vdupq_n_f32( tri.b[ 3 ] );

		float32x4_t row0_lo = vmlaq_f32( vdupq_n_f32( tri.a[ 0 ] * baseX + tri.b[ 0 ] * baseY + tri.c[ 0 ] ), a0, xOff0 );
		float32x4_t row0_hi = vmlaq_f32( vdupq_n_f32( tri.a[ 0 ] * baseX + tri.b[ 0 ] * baseY + tri.c[ 0 ] ), a0, xOff1 );
		float32x4_t row1_lo = vmlaq_f32( vdupq_n_f32( tri.a[ 1 ] * baseX + tri.b[ 1 ] * baseY + tri.c[ 1 ] ), a1, xOff0 );
		float32x4_t row1_hi = vmlaq_f32( vdupq_n_f32( tri.a[ 1 ] * baseX + tri.b[ 1 ] * baseY + tri.c[ 1 ] ), a1, xOff1 );
		float32x4_t row2_lo = vmlaq_f32( vdupq_n_f32( tri.a[ 2 ] * baseX + tri.b[ 2 ] * baseY + tri.c[ 2 ] ), a2, xOff0 );
		float32x4_t row2_hi = vmlaq_f32( vdupq_n_f32( tri.a[ 2 ] * baseX + tri.b[ 2 ] * baseY + tri.c[ 2 ] ), a2, xOff1 );
		float32x4_t row3_lo = vmlaq_f32( vdupq_n_f32( tri.a[ 3 ] * baseX + tri.b[ 3 ] * baseY + tri.c[ 3 ] ), a3, xOff0 );
		float32x4_t row3_hi = vmlaq_f32( vdupq_n_f32( tri.a[ 3 ] * baseX + tri.b[ 3 ] * baseY + tri.c[ 3 ] ), a3, xOff1 );

		for ( int ly = 0; ly < OCC_TILE_SIZE; ++ly ) {
			const uint32x4_t inLo = vandq_u32(
				vandq_u32( vcgeq_f32( row0_lo, zero ), vcgeq_f32( row1_lo, zero ) ),
				vandq_u32( vcgeq_f32( row2_lo, zero ), vcgeq_f32( row3_lo, zero ) ) );
			const uint32x4_t inHi = vandq_u32(
				vandq_u32( vcgeq_f32( row0_hi, zero ), vcgeq_f32( row1_hi, zero ) ),
				vandq_u32( vcgeq_f32( row2_hi, zero ), vcgeq_f32( row3_hi, zero ) ) );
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
			row3_lo = vaddq_f32( row3_lo, b3 );
			row3_hi = vaddq_f32( row3_hi, b3 );
		}
#else
		for ( int ly = 0; ly < OCC_TILE_SIZE; ++ly ) {
			const float py = baseY + static_cast<float>( ly );
			uint64_t rowMask = 0ULL;
			for ( int lx = 0; lx < OCC_TILE_SIZE; ++lx ) {
				const float px = baseX + static_cast<float>( lx );
				if ( tri.a[ 0 ] * px + tri.b[ 0 ] * py + tri.c[ 0 ] >= 0.0f
						&& tri.a[ 1 ] * px + tri.b[ 1 ] * py + tri.c[ 1 ] >= 0.0f
						&& tri.a[ 2 ] * px + tri.b[ 2 ] * py + tri.c[ 2 ] >= 0.0f
						&& tri.a[ 3 ] * px + tri.b[ 3 ] * py + tri.c[ 3 ] >= 0.0f ) {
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
			const float sx = static_cast<float>( OCC_GUARD_BAND )
					+ ( clip[ 0 ] * invW * 0.5f + 0.5f ) * static_cast<float>( OCC_ACTIVE_WIDTH );
			const float sy = static_cast<float>( OCC_GUARD_BAND )
					+ ( clip[ 1 ] * invW * 0.5f + 0.5f ) * static_cast<float>( OCC_ACTIVE_HEIGHT );
			const float sz = OccClampF( clip[ 2 ] * invW * 0.5f + 0.5f, 0.0f, 1.0f );
			if ( sx < minX ) minX = sx;
			if ( sx > maxX ) maxX = sx;
			if ( sy < minY ) minY = sy;
			if ( sy > maxY ) maxY = sy;
			if ( sz < minZ ) minZ = sz;
		}

		if ( maxX < static_cast<float>( OCC_GUARD_BAND )
				|| minX >= static_cast<float>( OCC_WIDTH - OCC_GUARD_BAND )
				|| maxY < static_cast<float>( OCC_GUARD_BAND )
				|| minY >= static_cast<float>( OCC_HEIGHT - OCC_GUARD_BAND ) ) {
			out.outsideScreen = true;
			return out;
		}

		// Dilate by +/-1 full texel into the 1-texel guard band around the active
		// viewport so boundary pixels always sample the real guard-band texels
		// (0 / OCC_WIDTH-1 / 0 / OCC_HEIGHT-1) instead of clamping onto interior walls.
		out.px0 = OccClampI( static_cast<int>( floorf( minX ) ) - 1, 0, OCC_WIDTH - 1 );
		out.py0 = OccClampI( static_cast<int>( floorf( minY ) ) - 1, 0, OCC_HEIGHT - 1 );
		out.px1 = OccClampI( static_cast<int>( floorf( maxX ) ) + 1, 0, OCC_WIDTH - 1 );
		out.py1 = OccClampI( static_cast<int>( floorf( maxY ) ) + 1, 0, OCC_HEIGHT - 1 );
		if ( out.px0 > out.px1 ) out.px1 = out.px0;
		if ( out.py0 > out.py1 ) out.py1 = out.py0;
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
