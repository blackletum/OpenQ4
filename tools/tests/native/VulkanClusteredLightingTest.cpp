// Copyright (C) 2026 DarkMatter Productions
// Native unit & thread-safety test for Native Vulkan Clustered Forward+
// ABI contracts, inverse-transpose plane math, logarithmic depth slicing,
// frustum cluster AABBs, conservative 6-plane light binning, and scissor bounds.

#include "../../../src/renderer/Vulkan/VulkanClusteredMath.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

int g_passed = 0;
const char *g_case = "init";

void Require( bool cond, const char *msg ) {
	if ( !cond ) {
		std::fprintf( stderr, "VulkanClusteredLightingTest [%s]: %s\n", g_case, msg );
		std::exit( 1 );
	}
}

bool Near( float a, float b, float eps = 1.0e-4f ) {
	return std::fabs( a - b ) <= eps;
}

void TestABIGuarantees( void ) {
	g_case = "abi_guarantees";
	Require( VK_CLUSTERED_TILES_X == 32u && VK_CLUSTERED_TILES_Y == 18u && VK_CLUSTERED_SLICES_Z == 24u,
			"unexpected default cluster grid dims" );
	Require( VK_CLUSTERED_NUM_CLUSTERS == 13824u, "cluster count mismatch" );
	Require( VK_CLUSTERED_MAX_LIGHTS == 256u && VK_CLUSTERED_MASK_WORDS == 8u, "bitmask capacity mismatch" );
	Require( sizeof( vkClusteredPush_t ) <= 128u, "push constant exceeds 128B Vulkan floor" );
	Require( VK_CLUSTERED_MIN_BINDLESS_BUDGET == 384u, "bindless descriptor budget mismatch" );
	++g_passed;
}

void TestMatrixInversionAndPlaneTransform( void ) {
	g_case = "matrix_inverse_rigid_and_mirror";
	// Column-major rigid rotation (90 deg around Z) + translation (10, -20, 30)
	const float rigid[ 16 ] = {
		 0.0f,  1.0f, 0.0f, 0.0f,
		-1.0f,  0.0f, 0.0f, 0.0f,
		 0.0f,  0.0f, 1.0f, 0.0f,
		10.0f, -20.0f, 30.0f, 1.0f
	};
	float inv[ 16 ];
	Require( VK_Clustered_InvertMatrix4x4( rigid, inv ), "rigid matrix must invert" );

	// Verify rigid * inv == I
	for ( int col = 0; col < 4; ++col ) {
		for ( int row = 0; row < 4; ++row ) {
			float sum = 0.0f;
			for ( int k = 0; k < 4; ++k ) {
				sum += rigid[ k * 4 + row ] * inv[ col * 4 + k ];
			}
			Require( Near( sum, ( col == row ) ? 1.0f : 0.0f, 1.0e-4f ), "M * inv(M) != I" );
		}
	}

	// Verify plane dot invariance across mirrored view (det = -1)
	const float mirrorMV[ 16 ] = {
		-1.0f,  0.0f,  0.0f, 0.0f,
		 0.0f,  0.0f, -1.0f, 0.0f,
		 0.0f,  1.0f,  0.0f, 0.0f,
		 5.0f, -12.0f, 40.0f, 1.0f
	};
	float invMirror[ 16 ];
	Require( VK_Clustered_InvertMatrix4x4( mirrorMV, invMirror ), "mirror matrix must invert" );
	const float worldPlane[ 4 ] = { 0.6f, -0.8f, 0.0f, -25.0f };
	float eyePlane[ 4 ];
	VK_Clustered_TransformWorldPlaneToEye( invMirror, worldPlane, eyePlane );

	const float xw[ 3 ] = { 17.5f, -3.25f, 44.0f };
	const float xe[ 3 ] = {
		mirrorMV[ 0 ] * xw[ 0 ] + mirrorMV[ 4 ] * xw[ 1 ] + mirrorMV[ 8 ] * xw[ 2 ] + mirrorMV[ 12 ],
		mirrorMV[ 1 ] * xw[ 0 ] + mirrorMV[ 5 ] * xw[ 1 ] + mirrorMV[ 9 ] * xw[ 2 ] + mirrorMV[ 13 ],
		mirrorMV[ 2 ] * xw[ 0 ] + mirrorMV[ 6 ] * xw[ 1 ] + mirrorMV[ 10 ] * xw[ 2 ] + mirrorMV[ 14 ]
	};
	const float dWorld = worldPlane[ 0 ] * xw[ 0 ] + worldPlane[ 1 ] * xw[ 1 ]
			+ worldPlane[ 2 ] * xw[ 2 ] + worldPlane[ 3 ];
	const float dEye = eyePlane[ 0 ] * xe[ 0 ] + eyePlane[ 1 ] * xe[ 1 ]
			+ eyePlane[ 2 ] * xe[ 2 ] + eyePlane[ 3 ];
	Require( Near( dWorld, dEye, 1.0e-3f ), "world/eye plane distance mismatch under mirror" );

	// Singular matrix must fail cleanly
	float singular[ 16 ];
	std::memset( singular, 0, sizeof( singular ) );
	Require( !VK_Clustered_InvertMatrix4x4( singular, inv ), "zero matrix must fail inversion" );

	// Non-uniform scale normal rows preserve orthogonality dot(N', M*t) == 0
	const float scaled[ 16 ] = {
		2.0f, 0.0f, 0.0f, 0.0f,
		0.0f, 0.5f, 0.0f, 0.0f,
		0.0f, 0.0f, 4.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f
	};
	float nRow0[ 4 ], nRow1[ 4 ], nRow2[ 4 ];
	VK_Clustered_ComputeNormalRows( scaled, nRow0, nRow1, nRow2 );
	const float nLocal[ 3 ] = { 1.0f, 1.0f, 1.0f };
	const float tLocal[ 3 ] = { 1.0f, -1.0f, 0.0f }; // orthogonal to nLocal
	const float tWorld[ 3 ] = { tLocal[ 0 ] * 2.0f, tLocal[ 1 ] * 0.5f, tLocal[ 2 ] * 4.0f };
	const float nWorld[ 3 ] = {
		nRow0[ 0 ] * nLocal[ 0 ] + nRow0[ 1 ] * nLocal[ 1 ] + nRow0[ 2 ] * nLocal[ 2 ],
		nRow1[ 0 ] * nLocal[ 0 ] + nRow1[ 1 ] * nLocal[ 1 ] + nRow1[ 2 ] * nLocal[ 2 ],
		nRow2[ 0 ] * nLocal[ 0 ] + nRow2[ 1 ] * nLocal[ 1 ] + nRow2[ 2 ] * nLocal[ 2 ]
	};
	const float ortho = nWorld[ 0 ] * tWorld[ 0 ] + nWorld[ 1 ] * tWorld[ 1 ] + nWorld[ 2 ] * tWorld[ 2 ];
	Require( Near( ortho, 0.0f, 1.0e-5f ), "normal rows broke tangent orthogonality under non-uniform scale" );
	++g_passed;
}

void TestNonOrthonormalModelMatrixDetection( void ) {
	g_case = "non_orthonormal_model_matrix_detection";
	// Identity + translation -> orthonormal
	const float identity[ 16 ] = {
		1.0f, 0.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		100.0f, -200.0f, 300.0f, 1.0f
	};
	Require( !VK_Clustered_IsNonOrthonormalModelMatrix( identity ), "identity with translation must be orthonormal" );

	// 90-degree rigid rotation + reflection (det = -1, still orthonormal)
	const float reflected[ 16 ] = {
		 0.0f,  1.0f, 0.0f, 0.0f,
		 1.0f,  0.0f, 0.0f, 0.0f,
		 0.0f,  0.0f, 1.0f, 0.0f,
		-5.0f, 12.0f, 0.0f, 1.0f
	};
	Require( !VK_Clustered_IsNonOrthonormalModelMatrix( reflected ), "reflected orthogonal basis must be orthonormal" );

	// Quake 4 cl_gunfov_adjust weapon viewmodel matrix (column 0 scaled by 0.65)
	const float gunFov[ 16 ] = {
		0.65f, 0.0f, 0.0f, 0.0f,
		0.0f,  1.0f, 0.0f, 0.0f,
		0.0f,  0.0f, 1.0f, 0.0f,
		10.0f, 20.0f, 30.0f, 1.0f
	};
	Require( VK_Clustered_IsNonOrthonormalModelMatrix( gunFov ), "0.65x weapon matrix must be flagged non-orthonormal" );

	// Unit-length columns with shear (non-orthogonal)
	const float invSqrt2 = 0.70710678f;
	const float sheared[ 16 ] = {
		1.0f, 0.0f, 0.0f, 0.0f,
		invSqrt2, invSqrt2, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f
	};
	Require( VK_Clustered_IsNonOrthonormalModelMatrix( sheared ), "sheared matrix must be flagged non-orthonormal" );

	// Uniform scale != 1.0
	const float uniformScaled[ 16 ] = {
		1.5f, 0.0f, 0.0f, 0.0f,
		0.0f, 1.5f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.5f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f
	};
	Require( VK_Clustered_IsNonOrthonormalModelMatrix( uniformScaled ), "uniform scale != 1 must be flagged non-orthonormal" );

	// Verify VK_Clustered_GlobalPointToLocal matches R_GlobalPointToLocal (A^T * (p - origin))
	const float worldPt[ 3 ] = { 20.0f, 25.0f, 40.0f };
	float localPt[ 3 ] = { 0.0f, 0.0f, 0.0f };
	VK_Clustered_GlobalPointToLocal( gunFov, worldPt, localPt );
	Require( Near( localPt[ 0 ], 6.5f, 1.0e-4f )
			&& Near( localPt[ 1 ], 5.0f, 1.0e-4f )
			&& Near( localPt[ 2 ], 10.0f, 1.0e-4f ),
			"non-orthonormal GlobalPointToLocal must multiply by A^T" );
	++g_passed;
}

void TestLogarithmicDepthSlicing( void ) {
	g_case = "log_depth_slicing";
	const float nearZ = 2.0f;
	const float farZ = 8192.0f;
	// Weapon viewmodel close to eye (0.5 < nearZ) must map safely to slice 0
	Require( VK_Clustered_DepthSliceForZ( 0.5f, nearZ, farZ, VK_CLUSTERED_SLICES_Z ) == 0u,
			"near viewmodel depth should clamp to slice 0" );
	Require( VK_Clustered_DepthSliceForZ( -10.0f, nearZ, farZ, VK_CLUSTERED_SLICES_Z ) == 0u,
			"behind-eye depth should clamp to slice 0" );
	Require( VK_Clustered_DepthSliceForZ( 50000.0f, nearZ, farZ, VK_CLUSTERED_SLICES_Z ) == VK_CLUSTERED_SLICES_Z - 1u,
			"beyond-far depth should clamp to last slice" );

	float prevFar = 0.0f;
	for ( uint32_t sz = 0u; sz < VK_CLUSTERED_SLICES_Z; ++sz ) {
		float dNear = 0.0f, dFar = 0.0f;
		VK_Clustered_SliceDepthRange( sz, VK_CLUSTERED_SLICES_Z, nearZ, farZ, dNear, dFar );
		Require( dFar > dNear, "slice depth range must be strictly increasing" );
		if ( sz == 0u ) {
			Require( Near( dNear, 0.0f ), "slice 0 must extend to 0.0 for near weapon safety" );
		} else {
			Require( Near( dNear, prevFar, 1.0e-3f ), "adjacent slices must share boundary" );
		}
		const float mid = ( sz == 0u ) ? ( 0.5f * ( nearZ + dFar ) ) : ( 0.5f * ( dNear + dFar ) );
		Require( VK_Clustered_DepthSliceForZ( mid, nearZ, farZ, VK_CLUSTERED_SLICES_Z ) == sz,
				"slice midpoint failed round-trip lookup" );
		prevFar = dFar;
	}
	Require( Near( prevFar, farZ, 1.0e-2f ), "final slice must reach farZ" );
	++g_passed;
}

void TestScissorTileBounds( void ) {
	g_case = "scissor_tile_bounds";
	uint32_t tmm[ 4 ];

	// Empty rect falls back to full screen
	VK_Clustered_ComputeScissorTileBounds( 100, 100, 50, 50, 1280, 720, 32u, 18u, tmm );
	Require( tmm[ 0 ] == 0u && tmm[ 1 ] == 0u && tmm[ 2 ] == 31u && tmm[ 3 ] == 17u,
			"empty scissor must cover all tiles" );

	// Exact single tile [40..79] x [80..119] at 1280x720 (40x40 tiles)
	VK_Clustered_ComputeScissorTileBounds( 40, 80, 79, 119, 1280, 720, 32u, 18u, tmm );
	Require( tmm[ 0 ] == 1u && tmm[ 1 ] == 2u && tmm[ 2 ] == 1u && tmm[ 3 ] == 2u,
			"exact 720p tile scissor mismatch" );

	// Exact single tile [80..159] x [160..239] at 2560x1440 (80x80 tiles)
	VK_Clustered_ComputeScissorTileBounds( 80, 160, 159, 239, 2560, 1440, 32u, 18u, tmm );
	Require( tmm[ 0 ] == 1u && tmm[ 1 ] == 2u && tmm[ 2 ] == 1u && tmm[ 3 ] == 2u,
			"exact 1440p tile scissor mismatch" );

	// 1-pixel rect at top-right corner
	VK_Clustered_ComputeScissorTileBounds( 2559, 1439, 2559, 1439, 2560, 1440, 32u, 18u, tmm );
	Require( tmm[ 0 ] == 31u && tmm[ 1 ] == 17u && tmm[ 2 ] == 31u && tmm[ 3 ] == 17u,
			"corner 1px scissor mismatch" );

	// Out-of-range negative/oversized clamping
	VK_Clustered_ComputeScissorTileBounds( -50, -50, 5000, 5000, 1280, 720, 32u, 18u, tmm );
	Require( tmm[ 0 ] == 0u && tmm[ 1 ] == 0u && tmm[ 2 ] == 31u && tmm[ 3 ] == 17u,
			"clamped oversized scissor mismatch" );
	++g_passed;
}

// Build a 6-plane eye-space axis-aligned box light in [minX..maxX, minY..maxY, minZ..maxZ].
vkClusteredBinLight_t MakeEyeBoxLight( float minX, float maxX, float minY, float maxY,
		float minZ, float maxZ ) {
	vkClusteredBinLight_t bl;
	std::memset( &bl, 0, sizeof( bl ) );
	bl.tileMinMax[ 0 ] = 0u;
	bl.tileMinMax[ 1 ] = 0u;
	bl.tileMinMax[ 2 ] = VK_CLUSTERED_TILES_X - 1u;
	bl.tileMinMax[ 3 ] = VK_CLUSTERED_TILES_Y - 1u;
	// Positive eye depth is -ez, so eyeDepthMin = -maxZ, eyeDepthMax = -minZ
	bl.eyeDepthAndFlags[ 0 ] = -maxZ;
	bl.eyeDepthAndFlags[ 1 ] = -minZ;
	bl.eyeDepthAndFlags[ 2 ] = 0.0f;

	// Outward-pointing planes: dot(n, x) + d <= 0 is inside
	const float planes[ 6 ][ 4 ] = {
		{  1.0f,  0.0f,  0.0f, -maxX }, // x <= maxX
		{ -1.0f,  0.0f,  0.0f,  minX }, // x >= minX
		{  0.0f,  1.0f,  0.0f, -maxY }, // y <= maxY
		{  0.0f, -1.0f,  0.0f,  minY }, // y >= minY
		{  0.0f,  0.0f,  1.0f, -maxZ }, // z <= maxZ
		{  0.0f,  0.0f, -1.0f,  minZ }, // z >= minZ
	};
	std::memcpy( bl.frustumPlanesEye, planes, sizeof( planes ) );
	return bl;
}

void TestConservativeBinningZeroFalseNegatives( void ) {
	g_case = "conservative_binning_zero_false_negatives";
	// Standard 90-deg horizontal FOV 16:9 perspective projection
	const float proj[ 4 ] = { 1.0f, 16.0f / 9.0f, 0.0f, 0.0f };
	const float nearZ = 2.0f;
	const float farZ = 4096.0f;

	// Light box centered at eye (40, -15, -180) with half-extents (60, 50, 70)
	const vkClusteredBinLight_t boxLight = MakeEyeBoxLight( -20.0f, 100.0f, -65.0f, 35.0f, -250.0f, -110.0f );

	const uint32_t sliceStride = VK_CLUSTERED_TILES_X * VK_CLUSTERED_TILES_Y;
	uint32_t accepted = 0u;
	std::vector<uint8_t> grid( VK_CLUSTERED_NUM_CLUSTERS, 0u );
	for ( uint32_t sz = 0u; sz < VK_CLUSTERED_SLICES_Z; ++sz ) {
		float zNear = 0.0f, zFar = 0.0f;
		VK_Clustered_SliceDepthRange( sz, VK_CLUSTERED_SLICES_Z, nearZ, farZ, zNear, zFar );
		for ( uint32_t ty = 0u; ty < VK_CLUSTERED_TILES_Y; ++ty ) {
			for ( uint32_t tx = 0u; tx < VK_CLUSTERED_TILES_X; ++tx ) {
				float aabbMin[ 3 ], aabbMax[ 3 ];
				VK_Clustered_ComputeClusterEyeAABB( tx, ty, sz,
						VK_CLUSTERED_TILES_X, VK_CLUSTERED_TILES_Y, VK_CLUSTERED_SLICES_Z,
						nearZ, farZ, proj, aabbMin, aabbMax );
				if ( VK_Clustered_TestLightAgainstCluster( boxLight, tx, ty, sz,
						VK_CLUSTERED_SLICES_Z, zNear, zFar, aabbMin, aabbMax ) ) {
					grid[ sz * sliceStride + ty * VK_CLUSTERED_TILES_X + tx ] = 1u;
					++accepted;
				}
			}
		}
	}
	Require( accepted > 0u && accepted < VK_CLUSTERED_NUM_CLUSTERS / 4u,
			"localized box light should cull >75% of clusters" );

	// Exhaustively sample points inside the box light; EVERY in-frustum sample
	// MUST map to an accepted cluster (zero false negatives!).
	int testedInFrustum = 0;
	for ( int ix = 0; ix <= 10; ++ix ) {
		for ( int iy = 0; iy <= 10; ++iy ) {
			for ( int iz = 0; iz <= 10; ++iz ) {
				const float ex = -20.0f + 12.0f * ix;
				const float ey = -65.0f + 10.0f * iy;
				const float ez = -250.0f + 14.0f * iz;
				const float d = -ez;
				const float nx = ( ex * proj[ 0 ] ) / d - proj[ 2 ];
				const float ny = ( ey * proj[ 1 ] ) / d - proj[ 3 ];
				if ( nx < -0.999f || nx > 0.999f || ny < -0.999f || ny > 0.999f ) {
					continue;
				}
				const uint32_t tx = static_cast<uint32_t>( ( nx * 0.5f + 0.5f ) * VK_CLUSTERED_TILES_X );
				const uint32_t ty = static_cast<uint32_t>( ( ny * 0.5f + 0.5f ) * VK_CLUSTERED_TILES_Y );
				const uint32_t sz = VK_Clustered_DepthSliceForZ( d, nearZ, farZ, VK_CLUSTERED_SLICES_Z );
				Require( grid[ sz * sliceStride + ty * VK_CLUSTERED_TILES_X + tx ] == 1u,
						"false negative: point inside light was not binned into its cluster" );
				++testedInFrustum;
			}
		}
	}
	Require( testedInFrustum > 200, "insufficient in-frustum sample coverage" );

	// Camera INSIDE light volume (straddles eye z = 0) must accept slice 0 clusters
	g_case = "camera_inside_light";
	const vkClusteredBinLight_t insideLight = MakeEyeBoxLight( -128.0f, 128.0f, -128.0f, 128.0f, -128.0f, 128.0f );
	float zNear0 = 0.0f, zFar0 = 0.0f;
	VK_Clustered_SliceDepthRange( 0u, VK_CLUSTERED_SLICES_Z, nearZ, farZ, zNear0, zFar0 );
	float min0[ 3 ], max0[ 3 ];
	VK_Clustered_ComputeClusterEyeAABB( 16u, 9u, 0u,
			VK_CLUSTERED_TILES_X, VK_CLUSTERED_TILES_Y, VK_CLUSTERED_SLICES_Z, nearZ, farZ, proj, min0, max0 );
	Require( VK_Clustered_TestLightAgainstCluster( insideLight, 16u, 9u, 0u, VK_CLUSTERED_SLICES_Z, zNear0, zFar0, min0, max0 ),
			"camera-inside light must populate slice 0" );

	// Far light beyond farZ must be accepted on the catch-all last slice
	g_case = "far_catchall_slice";
	const vkClusteredBinLight_t farLight = MakeEyeBoxLight( -500.0f, 500.0f, -500.0f, 500.0f, -12000.0f, -6000.0f );
	float zNearLast = 0.0f, zFarLast = 0.0f;
	VK_Clustered_SliceDepthRange( VK_CLUSTERED_SLICES_Z - 1u, VK_CLUSTERED_SLICES_Z, nearZ, farZ, zNearLast, zFarLast );
	float minL[ 3 ], maxL[ 3 ];
	VK_Clustered_ComputeClusterEyeAABB( 16u, 9u, VK_CLUSTERED_SLICES_Z - 1u,
			VK_CLUSTERED_TILES_X, VK_CLUSTERED_TILES_Y, VK_CLUSTERED_SLICES_Z, nearZ, farZ, proj, minL, maxL );
	Require( VK_Clustered_TestLightAgainstCluster( farLight, 16u, 9u, VK_CLUSTERED_SLICES_Z - 1u,
			VK_CLUSTERED_SLICES_Z, zNearLast, zFarLast, minL, maxL ),
			"far light beyond farZ must be accepted in last slice" );

	// Mirrored negative P[0] projection still yields ordered AABBs
	g_case = "mirrored_projection_aabb";
	const float mirrorProj[ 4 ] = { -1.0f, 16.0f / 9.0f, 0.1f, -0.05f };
	float mMin[ 3 ], mMax[ 3 ];
	VK_Clustered_ComputeClusterEyeAABB( 6u, 10u, 10u,
			VK_CLUSTERED_TILES_X, VK_CLUSTERED_TILES_Y, VK_CLUSTERED_SLICES_Z, nearZ, farZ, mirrorProj, mMin, mMax );
	Require( mMin[ 0 ] < mMax[ 0 ] && mMin[ 1 ] < mMax[ 1 ] && mMin[ 2 ] < mMax[ 2 ],
			"mirrored projection produced inverted cluster AABB" );
	++g_passed;
}

void TestConcurrentDeterministicBinning( void ) {
	g_case = "concurrent_deterministic_binning";
	const float proj[ 4 ] = { 1.0f, 16.0f / 9.0f, 0.0f, 0.0f };
	const float nearZ = 2.0f, farZ = 4096.0f;
	std::vector<vkClusteredBinLight_t> lights;
	for ( int i = 0; i < 64; ++i ) {
		const float cx = static_cast<float>( ( i % 8 ) - 4 ) * 60.0f;
		const float cy = static_cast<float>( ( ( i / 8 ) % 4 ) - 2 ) * 50.0f;
		const float cz = -60.0f - static_cast<float>( i ) * 35.0f;
		lights.push_back( MakeEyeBoxLight( cx - 45.0f, cx + 45.0f, cy - 40.0f, cy + 40.0f, cz - 55.0f, cz + 55.0f ) );
	}

	constexpr int kThreads = 8;
	std::vector<std::vector<uint32_t>> outputs( kThreads,
			std::vector<uint32_t>( VK_CLUSTERED_NUM_CLUSTERS * VK_CLUSTERED_MASK_WORDS, 0u ) );
	std::vector<std::thread> threads;
	for ( int t = 0; t < kThreads; ++t ) {
		threads.emplace_back( [ &, t ]() {
			auto &out = outputs[ t ];
			const uint32_t sliceStride = VK_CLUSTERED_TILES_X * VK_CLUSTERED_TILES_Y;
			for ( uint32_t sz = 0u; sz < VK_CLUSTERED_SLICES_Z; ++sz ) {
				float zNear = 0.0f, zFar = 0.0f;
				VK_Clustered_SliceDepthRange( sz, VK_CLUSTERED_SLICES_Z, nearZ, farZ, zNear, zFar );
				for ( uint32_t ty = 0u; ty < VK_CLUSTERED_TILES_Y; ++ty ) {
					for ( uint32_t tx = 0u; tx < VK_CLUSTERED_TILES_X; ++tx ) {
						float aabbMin[ 3 ], aabbMax[ 3 ];
						VK_Clustered_ComputeClusterEyeAABB( tx, ty, sz,
								VK_CLUSTERED_TILES_X, VK_CLUSTERED_TILES_Y, VK_CLUSTERED_SLICES_Z,
								nearZ, farZ, proj, aabbMin, aabbMax );
						const uint32_t cBase = ( sz * sliceStride + ty * VK_CLUSTERED_TILES_X + tx ) * VK_CLUSTERED_MASK_WORDS;
						for ( uint32_t l = 0u; l < static_cast<uint32_t>( lights.size() ); ++l ) {
							if ( VK_Clustered_TestLightAgainstCluster( lights[ l ], tx, ty, sz,
									VK_CLUSTERED_SLICES_Z, zNear, zFar, aabbMin, aabbMax ) ) {
								out[ cBase + ( l >> 5u ) ] |= ( 1u << ( l & 31u ) );
							}
						}
					}
				}
			}
		} );
	}
	for ( auto &th : threads ) {
		th.join();
	}
	for ( int t = 1; t < kThreads; ++t ) {
		Require( outputs[ t ] == outputs[ 0 ], "concurrent binning produced non-deterministic bitmask" );
	}
	++g_passed;
}

} // namespace

int main( void ) {
	TestABIGuarantees();
	TestMatrixInversionAndPlaneTransform();
	TestNonOrthonormalModelMatrixDetection();
	TestLogarithmicDepthSlicing();
	TestScissorTileBounds();
	TestConservativeBinningZeroFalseNegatives();
	TestConcurrentDeterministicBinning();
	std::printf( "VulkanClusteredLightingTest: %d/7 passed\n", g_passed );
	return 0;
}
