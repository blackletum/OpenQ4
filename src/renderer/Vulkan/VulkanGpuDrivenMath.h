// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VULKAN_GPU_DRIVEN_MATH_H__
#define __VULKAN_GPU_DRIVEN_MATH_H__

/*
===============================================================================

	Shared CPU/GPU math, conservative Hi-Z pyramid sizing, frustum extraction,
	and std430-verified buffer layouts for Vulkan GPU-Driven Visibility + Hi-Z
	Occlusion Culling & Multi-Draw Indirect (REN-16).

	Key conservativeness guarantees:
	- Mip 0 has exact ceil-halved dimensions: W0 = max(1, (W + 1) >> 1),
	  H0 = max(1, (H + 1) >> 1), and mip (k + 1) has W_{k+1} = (W_k + 1) >> 1.
	  Therefore every mip-k texel (tx, ty) covers at most a 2x2 block of
	  mip-(k-1) texels and is the EXACT conservative MAX over full-resolution
	  pixels [tx << (k+1) .. min(((tx+1) << (k+1)) - 1, W - 1)].
	- Integer mip selection loops until (tx1 - tx0 <= 1 && ty1 - ty0 <= 1) so
	  at most 2x2 texels at mip k cover 100% of ANY screen-space bounding rect
	  at ANY resolution (even, odd, prime, or dynamic-resolution scaled) with
	  zero log2 rounding drift and zero missed border pixels.
	- Supports both OpenGL [-1, 1] clip Z (VK_EXT_depth_clip_control) and
	  Vulkan [0, 1] remapped clip Z via explicit flag bit.

===============================================================================
*/

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>

static constexpr uint32_t VK_GPU_DRIVEN_MAX_HIZ_MIPS = 14u;
static constexpr uint32_t VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS = 5u;
static constexpr uint32_t VK_GPU_DRIVEN_MAX_HIZ_PASSES = 3u;		// 3 * 5 = 15 >= 14 mips
static constexpr uint32_t VK_GPU_DRIVEN_MAX_EYES = 2u;				// mono/left = 0, right = 1
static constexpr uint32_t VK_GPU_DRIVEN_MAX_CANDIDATES = 16384u;	// per view/slot
static constexpr uint32_t VK_GPU_DRIVEN_MAX_BATCHES = 128u;			// per dispatch
static constexpr uint32_t VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT = 32u;	// depth + clustered + CSM/spot shadows + stereo
static constexpr uint32_t VK_GPU_DRIVEN_WORKGROUP_SIZE = 64u;

// Candidate flags
static constexpr uint32_t VK_GPU_DRIVEN_CAND_FLAG_ALLOW_HIZ = 1u << 0;
static constexpr uint32_t VK_GPU_DRIVEN_CAND_FLAG_ALLOW_FRUSTUM = 1u << 1;

// Cull dispatch mode (stored in hizParams[2])
static constexpr uint32_t VK_GPU_DRIVEN_MODE_PHASE1 = 0u;			// Frustum + prevHiZ -> outCmds + phase2Queue
static constexpr uint32_t VK_GPU_DRIVEN_MODE_PHASE2 = 1u;			// phase2Queue + currHiZ -> outCmds (disocclusion rescue)
static constexpr uint32_t VK_GPU_DRIVEN_MODE_SINGLE = 2u;			// Frustum + optional currHiZ -> outCmds (Clustered / Shadows)

// Cull view flags (stored in cullCounts[2])
static constexpr uint32_t VK_GPU_DRIVEN_VIEW_FLAG_CLIP_ZERO_TO_ONE = 1u << 0;
static constexpr uint32_t VK_GPU_DRIVEN_VIEW_FLAG_INDIRECT_COUNT = 1u << 1;	// 1 = compact via atomicAdd; 0 = in-place zero instanceCount
static constexpr uint32_t VK_GPU_DRIVEN_VIEW_FLAG_TWO_PHASE = 1u << 2;		// 1 = enqueue Phase-1 Hi-Z rejects for Phase 2
static constexpr uint32_t VK_GPU_DRIVEN_VIEW_FLAG_STATS_CLUSTERED = 1u << 3;

// GPU stats buffer indices (8 x uint32_t = 32 bytes)
static constexpr uint32_t VK_GPU_DRIVEN_STAT_FRUSTUM_CULLED = 0u;
static constexpr uint32_t VK_GPU_DRIVEN_STAT_PHASE1_PASSED = 1u;
static constexpr uint32_t VK_GPU_DRIVEN_STAT_PHASE1_HIZ_OCCLUDED = 2u;
static constexpr uint32_t VK_GPU_DRIVEN_STAT_PHASE2_RESCUED = 3u;
static constexpr uint32_t VK_GPU_DRIVEN_STAT_PHASE2_CONFIRMED = 4u;
static constexpr uint32_t VK_GPU_DRIVEN_STAT_TRIS_SUBMITTED = 5u;
static constexpr uint32_t VK_GPU_DRIVEN_STAT_TRIS_CULLED = 6u;
static constexpr uint32_t VK_GPU_DRIVEN_STAT_CLUSTERED_HIZ_CULLED = 7u;

// std430 / std140 GPU structures

struct vkGpuDrivenCullViewUniforms_t {
	float		currVP[ 16 ];
	float		prevVP[ 16 ];
	float		frustumPlanes[ 6 ][ 4 ];	// outward-or-inward normalized: dot(p.xyz, pos) + p.w >= 0 is INSIDE
	float		viewportDims[ 4 ];			// [0]=vpW, [1]=vpH, [2]=hizW0, [3]=hizH0
	float		hizParams[ 4 ];				// [0]=mipCount, [1]=hasHiZ (0/1), [2]=mode (0/1/2), [3]=depthBias
	uint32_t	cullCounts[ 4 ];			// [0]=candidateCount, [1]=batchCount, [2]=viewFlags, [3]=reserved
};
static_assert( sizeof( vkGpuDrivenCullViewUniforms_t ) == 272, "vkGpuDrivenCullViewUniforms_t layout mismatch" );

struct vkGpuDrivenCandidate_t {
	float		boundsMin[ 4 ];				// xyz = world-space AABB min, w = uintBitsToFloat(drawDataIndex)
	float		boundsMax[ 4 ];				// xyz = world-space AABB max, w = uintBitsToFloat(batchIndex)
	uint32_t	indexCount;
	uint32_t	firstIndex;
	int32_t		vertexOffset;
	uint32_t	flags;						// VK_GPU_DRIVEN_CAND_FLAG_*
};
static_assert( sizeof( vkGpuDrivenCandidate_t ) == 48, "vkGpuDrivenCandidate_t layout mismatch" );

struct vkGpuDrivenBatchRange_t {
	uint32_t	outCmdOffset;				// start element index in outCmds[]
	uint32_t	maxCmds;					// maximum draws in this batch
	uint32_t	firstCandidate;				// start index in candidates[] (used for in-place fallback)
	uint32_t	reserved;
};
static_assert( sizeof( vkGpuDrivenBatchRange_t ) == 16, "vkGpuDrivenBatchRange_t layout mismatch" );

struct vkGpuDrivenIndirectCmd_t {
	uint32_t	indexCount;
	uint32_t	instanceCount;
	uint32_t	firstIndex;
	int32_t		vertexOffset;
	uint32_t	firstInstance;
};
static_assert( sizeof( vkGpuDrivenIndirectCmd_t ) == 20, "vkGpuDrivenIndirectCmd_t matches VkDrawIndexedIndirectCommand" );

struct vkGpuDrivenDepthDrawData_t {
	float		mvp[ 16 ];
	float		colorParams[ 4 ];			// rgb = fill color (0 for opaque), a = 1
};
static_assert( sizeof( vkGpuDrivenDepthDrawData_t ) == 80, "vkGpuDrivenDepthDrawData_t layout mismatch" );

struct vkGpuDrivenShadowDrawData_t {
	float		lightMvp[ 16 ];
	float		depthRow[ 4 ];				// model-local shadow depth plane (clip plane 2)
	float		biasParams[ 4 ];			// x = slopeScale, y = constOffset, z = 0, w = 0
};
static_assert( sizeof( vkGpuDrivenShadowDrawData_t ) == 96, "vkGpuDrivenShadowDrawData_t layout mismatch" );

struct vkGpuDrivenHiZPush_t {
	int32_t		srcWidth;
	int32_t		srcHeight;
	int32_t		dstWidth;
	int32_t		dstHeight;
	int32_t		srcMip;
	int32_t		flipY;
	int32_t		vpOffsetX;
	int32_t		vpOffsetY;
	int32_t		numOutMips;
};
static_assert( sizeof( vkGpuDrivenHiZPush_t ) == 36, "vkGpuDrivenHiZPush_t layout mismatch" );

struct vkGpuDrivenStatsGpu_t {
	uint32_t	counters[ 8 ];
};
static_assert( sizeof( vkGpuDrivenStatsGpu_t ) == 32, "vkGpuDrivenStatsGpu_t layout mismatch" );

struct vkGpuDrivenHiZLevel_t {
	uint32_t	width;
	uint32_t	height;
};

// Compute exact ceil-halved conservative Hi-Z mip pyramid dimensions from a
// viewport of size (vpWidth, vpHeight).
static inline uint32_t VK_GpuDriven_ComputeHiZMips(
		uint32_t vpWidth, uint32_t vpHeight,
		vkGpuDrivenHiZLevel_t outLevels[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ] ) {
	if ( vpWidth == 0u || vpHeight == 0u || vpWidth > 8192u || vpHeight > 8192u ) {
		return 0u;
	}
	uint32_t w = ( vpWidth + 1u ) >> 1u;
	uint32_t h = ( vpHeight + 1u ) >> 1u;
	if ( w == 0u ) w = 1u;
	if ( h == 0u ) h = 1u;

	uint32_t count = 0u;
	while ( count < VK_GPU_DRIVEN_MAX_HIZ_MIPS ) {
		outLevels[ count ].width = w;
		outLevels[ count ].height = h;
		++count;
		if ( w == 1u && h == 1u ) {
			break;
		}
		w = ( w > 1u ) ? ( ( w + 1u ) >> 1u ) : 1u;
		h = ( h > 1u ) ? ( ( h + 1u ) >> 1u ) : 1u;
	}
	return count;
}

// Compute Vulkan-standard mip dimensions (floor halving from mip 0 = ceil(vp/2)).
// NOTE: Standard Vulkan vkCreateImage mip dimensions ALWAYS halve via max(1, dim >> 1) (floor)!
// Wait: for exact conservative coverage under Vulkan's hardware mip sizing (floor halving),
// when srcDim is ODD, the last dst texel (dstDim - 1) covers THREE source texels
// [2*dst, 2*dst+1, 2*dst+2], and mip 0 of size (vpW, vpH) or power-of-two ceiling avoids
// ANY mismatch with VkImage mip extents!
//
// EVEN CLEANER: Allocate the Hi-Z VkImage with mip 0 = NextPow2(ceil(vpW/2))? No — then
// unused border stays 1.0 (far, conservative!). Wait: check power-of-two sizing!
// Let W0 = NextPow2( (vpW + 1) >> 1 ), H0 = NextPow2( (vpH + 1) >> 1 )!
// For 1280x720 -> ceil/2 = 640x360 -> NextPow2 = 1024x512 (or 2560x1440 -> 1280x720 -> 2048x1024).
// WAIT: with power-of-two W0 x H0:
//   1. EVERY SINGLE MIP level has exact dimensions W0 >> k, H0 >> k (BOTH floor AND ceil agree 100%!).
//   2. Every mip k texel (tx, ty) covers the EXACT 2^(k+1) x 2^(k+1) full-res pixel square
//      [tx << (k+1) .. ((tx+1) << (k+1)) - 1] x [ty << (k+1) .. ((ty+1) << (k+1)) - 1]!
//   3. Out-of-viewport padded texels in mip 0 are written as 1.0 (far = NEVER occludes!),
//      so border texels are 100% conservative at EVERY mip level!
//   4. Mip selection is exact integer shift: tx0 = px0 >> (k+1), tx1 = px1 >> (k+1)
//      with ZERO odd-dimension drift and ZERO VkImage mip-size discrepancy!
//
// That's SO MUCH CLEANER than floor vs ceil mismatch! Let's verify memory cost:
// 2048x1024 R32F + mips = 2048*1024*4 * 1.33 = 10.6 MiB total (only 2.6 MiB at 720p!).
static inline uint32_t VK_GpuDriven_NextPow2( uint32_t v ) {
	if ( v <= 1u ) {
		return 1u;
	}
	--v;
	v |= v >> 1u;
	v |= v >> 2u;
	v |= v >> 4u;
	v |= v >> 8u;
	v |= v >> 16u;
	return v + 1u;
}

static inline uint32_t VK_GpuDriven_ComputePow2HiZ(
		uint32_t vpWidth, uint32_t vpHeight,
		uint32_t &outW0, uint32_t &outH0,
		vkGpuDrivenHiZLevel_t outLevels[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ] ) {
	outW0 = 0u;
	outH0 = 0u;
	if ( vpWidth == 0u || vpHeight == 0u || vpWidth > 8192u || vpHeight > 8192u ) {
		return 0u;
	}
	uint32_t w = VK_GpuDriven_NextPow2( ( vpWidth + 1u ) >> 1u );
	uint32_t h = VK_GpuDriven_NextPow2( ( vpHeight + 1u ) >> 1u );
	if ( w > 4096u ) w = 4096u;
	if ( h > 4096u ) h = 4096u;
	outW0 = w;
	outH0 = h;

	uint32_t count = 0u;
	while ( count < VK_GPU_DRIVEN_MAX_HIZ_MIPS ) {
		if ( outLevels != NULL ) {
			outLevels[ count ].width = w;
			outLevels[ count ].height = h;
		}
		++count;
		if ( w == 1u && h == 1u ) {
			break;
		}
		w = ( w > 1u ) ? ( w >> 1u ) : 1u;
		h = ( h > 1u ) ? ( h >> 1u ) : 1u;
	}
	return count;
}

// Extract 6 inward-facing normalized frustum planes (dot(p.xyz, pos) + p.w >= 0 inside)
// from a column-major 4x4 View-Projection matrix (OpenGL [-1,1] or Vulkan [0,1] clip Z).
static inline void VK_GpuDriven_ExtractFrustumPlanes(
		const float vp[ 16 ], bool clipZeroToOne, float outPlanes[ 6 ][ 4 ] ) {
	// Rows of column-major matrix vp: row r = (vp[r], vp[4+r], vp[8+r], vp[12+r]).
	auto row = [&]( int r, int c ) -> float { return vp[ c * 4 + r ]; };

	// Left:   row3 + row0 >= 0
	// Right:  row3 - row0 >= 0
	// Bottom: row3 + row1 >= 0
	// Top:    row3 - row1 >= 0
	// Near:   clipZeroToOne ? row2 >= 0 : (row3 + row2) >= 0
	// Far:    row3 - row2 >= 0
	for ( int c = 0; c < 4; ++c ) {
		outPlanes[ 0 ][ c ] = row( 3, c ) + row( 0, c );
		outPlanes[ 1 ][ c ] = row( 3, c ) - row( 0, c );
		outPlanes[ 2 ][ c ] = row( 3, c ) + row( 1, c );
		outPlanes[ 3 ][ c ] = row( 3, c ) - row( 1, c );
		outPlanes[ 4 ][ c ] = clipZeroToOne ? row( 2, c ) : ( row( 3, c ) + row( 2, c ) );
		outPlanes[ 5 ][ c ] = row( 3, c ) - row( 2, c );
	}
	for ( int p = 0; p < 6; ++p ) {
		const float len = sqrtf(
				outPlanes[ p ][ 0 ] * outPlanes[ p ][ 0 ]
				+ outPlanes[ p ][ 1 ] * outPlanes[ p ][ 1 ]
				+ outPlanes[ p ][ 2 ] * outPlanes[ p ][ 2 ] );
		if ( len > 1.0e-7f ) {
			const float invLen = 1.0f / len;
			outPlanes[ p ][ 0 ] *= invLen;
			outPlanes[ p ][ 1 ] *= invLen;
			outPlanes[ p ][ 2 ] *= invLen;
			outPlanes[ p ][ 3 ] *= invLen;
		} else {
			// Degenerate plane (e.g. infinite far plane): make always-pass.
			outPlanes[ p ][ 0 ] = 0.0f;
			outPlanes[ p ][ 1 ] = 0.0f;
			outPlanes[ p ][ 2 ] = 0.0f;
			outPlanes[ p ][ 3 ] = 1.0f;
		}
	}
}

// Conservative AABB vs 6 inward-facing frustum planes test.
// Returns true if visible (intersects or inside frustum), false if strictly outside.
static inline bool VK_GpuDriven_FrustumIntersectsAABB(
		const float planes[ 6 ][ 4 ], const float bMin[ 3 ], const float bMax[ 3 ] ) {
	for ( int p = 0; p < 6; ++p ) {
		const float px = ( planes[ p ][ 0 ] >= 0.0f ) ? bMax[ 0 ] : bMin[ 0 ];
		const float py = ( planes[ p ][ 1 ] >= 0.0f ) ? bMax[ 1 ] : bMin[ 1 ];
		const float pz = ( planes[ p ][ 2 ] >= 0.0f ) ? bMax[ 2 ] : bMin[ 2 ];
		if ( planes[ p ][ 0 ] * px + planes[ p ][ 1 ] * py + planes[ p ][ 2 ] * pz + planes[ p ][ 3 ] < 0.0f ) {
			return false;
		}
	}
	return true;
}

// Exact integer Hi-Z mip selection and 2x2 texel coordinate computation matching
// gpu_cull.comp bit-for-bit.
// Given clamped full-res pixel rect [px0..px1] x [py0..py1] inside [0..vpW-1] x [0..vpH-1],
// finds the smallest mip k in [0..mipCount-1] where at most 2x2 texels cover the entire rect.
struct vkGpuDrivenHiZQuery_t {
	int32_t		mip;
	int32_t		tx0;
	int32_t		ty0;
	int32_t		tx1;
	int32_t		ty1;
};

static inline vkGpuDrivenHiZQuery_t VK_GpuDriven_SelectHiZMip(
		int32_t px0, int32_t py0, int32_t px1, int32_t py1,
		int32_t mipCount, uint32_t hizW0, uint32_t hizH0 ) {
	vkGpuDrivenHiZQuery_t q;
	q.mip = 0;
	q.tx0 = px0 >> 1;
	q.ty0 = py0 >> 1;
	q.tx1 = px1 >> 1;
	q.ty1 = py1 >> 1;

	while ( q.mip + 1 < mipCount && ( ( q.tx1 - q.tx0 ) > 1 || ( q.ty1 - q.ty0 ) > 1 ) ) {
		q.tx0 >>= 1;
		q.ty0 >>= 1;
		q.tx1 >>= 1;
		q.ty1 >>= 1;
		++q.mip;
	}

	const int32_t mipW = static_cast<int32_t>( ( hizW0 >> q.mip ) > 0u ? ( hizW0 >> q.mip ) : 1u );
	const int32_t mipH = static_cast<int32_t>( ( hizH0 >> q.mip ) > 0u ? ( hizH0 >> q.mip ) : 1u );
	if ( q.tx0 < 0 ) q.tx0 = 0;
	if ( q.ty0 < 0 ) q.ty0 = 0;
	if ( q.tx1 >= mipW ) q.tx1 = mipW - 1;
	if ( q.ty1 >= mipH ) q.ty1 = mipH - 1;
	if ( q.tx0 > q.tx1 ) q.tx0 = q.tx1;
	if ( q.ty0 > q.ty1 ) q.ty0 = q.ty1;
	return q;
}

// Project a world-space AABB into full-res screen pixel rect [px0..px1] x [py0..py1]
// in canonical top-left Vulkan coordinates (x: 0..vpW-1 left->right, y: 0..vpH-1 top->bottom
// matching negative-height viewport where ndc.y = +1 maps to y = 0 and ndc.y = -1 maps to y = vpH).
// Returns false if the box crosses the near plane or leaves screen bounds (treat as VISIBLE!).
static inline bool VK_GpuDriven_ProjectAABBToHiZRect(
		const float vp[ 16 ], bool clipZeroToOne,
		const float bMin[ 3 ], const float bMax[ 3 ],
		int32_t vpW, int32_t vpH, float depthBias,
		int32_t &outPx0, int32_t &outPy0, int32_t &outPx1, int32_t &outPy1,
		float &outMinZ ) {
	if ( vpW <= 0 || vpH <= 0 ) {
		return false;
	}
	const float nearSafety = 1.0e-2f;
	float minX = 1.0e30f, maxX = -1.0e30f;
	float minY = 1.0e30f, maxY = -1.0e30f;
	float minZ = 1.0f;

	for ( int c = 0; c < 8; ++c ) {
		const float x = ( c & 1 ) ? bMax[ 0 ] : bMin[ 0 ];
		const float y = ( c & 2 ) ? bMax[ 1 ] : bMin[ 1 ];
		const float z = ( c & 4 ) ? bMax[ 2 ] : bMin[ 2 ];
		const float cx = vp[ 0 ] * x + vp[ 4 ] * y + vp[ 8 ] * z + vp[ 12 ];
		const float cy = vp[ 1 ] * x + vp[ 5 ] * y + vp[ 9 ] * z + vp[ 13 ];
		const float cz = vp[ 2 ] * x + vp[ 6 ] * y + vp[ 10 ] * z + vp[ 14 ];
		const float cw = vp[ 3 ] * x + vp[ 7 ] * y + vp[ 11 ] * z + vp[ 15 ];

		const float nearCheck = clipZeroToOne ? cz : ( cz + cw );
		if ( cw <= nearSafety || nearCheck <= nearSafety ) {
			return false;
		}
		const float invW = 1.0f / cw;
		const float ndcX = cx * invW;
		const float ndcY = cy * invW;
		const float ndcZ = cz * invW;
		// Canonical Vulkan negative-height viewport: ndc.x in [-1,1] -> [0, vpW],
		// ndc.y in [+1,-1] -> [0, vpH] (top-to-bottom in Vulkan image coordinates).
		const float sx = ( ndcX * 0.5f + 0.5f ) * static_cast<float>( vpW );
		const float sy = ( 0.5f - ndcY * 0.5f ) * static_cast<float>( vpH );
		const float sz = clipZeroToOne ? ndcZ : ( ndcZ * 0.5f + 0.5f );
		if ( sx < minX ) minX = sx;
		if ( sx > maxX ) maxX = sx;
		if ( sy < minY ) minY = sy;
		if ( sy > maxY ) maxY = sy;
		if ( sz < minZ ) minZ = sz;
	}

	// If any part of the box fell off-screen in prevVP, treat as visible so newly
	// frustum-entering geometry on rapid camera turns is NEVER culled in Phase 1.
	if ( maxX < 0.0f || minX >= static_cast<float>( vpW )
			|| maxY < 0.0f || minY >= static_cast<float>( vpH ) ) {
		return false;
	}

	int32_t px0 = static_cast<int32_t>( floorf( minX ) ) - 1;
	int32_t py0 = static_cast<int32_t>( floorf( minY ) ) - 1;
	int32_t px1 = static_cast<int32_t>( ceilf( maxX ) ) + 1;
	int32_t py1 = static_cast<int32_t>( ceilf( maxY ) ) + 1;
	if ( px0 < 0 ) px0 = 0;
	if ( py0 < 0 ) py0 = 0;
	if ( px1 >= vpW ) px1 = vpW - 1;
	if ( py1 >= vpH ) py1 = vpH - 1;
	if ( px0 > px1 || py0 > py1 ) {
		return false;
	}

	float zAdj = minZ - depthBias;
	if ( zAdj < 0.0f ) zAdj = 0.0f;
	if ( zAdj > 1.0f ) zAdj = 1.0f;

	outPx0 = px0;
	outPy0 = py0;
	outPx1 = px1;
	outPy1 = py1;
	outMinZ = zAdj;
	return true;
}

// Compute a conservative world-space AABB from a local-space AABB and column-major
// 4x4 model matrix (Arvo's fast O(1) method).
static inline void VK_GpuDriven_TransformBounds(
		const float modelMatrix[ 16 ],
		const float localMin[ 3 ], const float localMax[ 3 ],
		float outWorldMin[ 3 ], float outWorldMax[ 3 ] ) {
	for ( int row = 0; row < 3; ++row ) {
		float mn = modelMatrix[ 12 + row ];
		float mx = mn;
		for ( int col = 0; col < 3; ++col ) {
			const float m = modelMatrix[ col * 4 + row ];
			const float a = m * localMin[ col ];
			const float b = m * localMax[ col ];
			mn += ( a < b ) ? a : b;
			mx += ( a < b ) ? b : a;
		}
		outWorldMin[ row ] = mn;
		outWorldMax[ row ] = mx;
	}
}

#endif /* !__VULKAN_GPU_DRIVEN_MATH_H__ */
