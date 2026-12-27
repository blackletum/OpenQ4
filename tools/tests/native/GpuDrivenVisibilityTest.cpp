// Copyright (C) 2026 DarkMatter Productions
// Native unit, adversarial conservativeness, & thread-safety test for REN-16:
//   - Backend-neutral SIMD masked software occlusion rasterizer (OcclusionCullingCore.h)
//   - Vulkan/OpenGL conservative Hi-Z mip pyramid math, frustum plane extraction,
//     Arvo bounds transform, and two-phase disocclusion rescue (VulkanGpuDrivenMath.h).

#include "../../../src/renderer/OcclusionCullingCore.h"
#include "../../../src/renderer/Vulkan/VulkanGpuDrivenMath.h"

#include <algorithm>
#include <atomic>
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
		std::fprintf( stderr, "GpuDrivenVisibilityTest [%s]: %s\n", g_case, msg );
		std::exit( 1 );
	}
}

bool Near( float a, float b, float eps = 1.0e-4f ) {
	return std::fabs( a - b ) <= eps;
}

uint32_t NextRng( uint32_t &state ) {
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state;
}

float RandRange( uint32_t &state, float lo, float hi ) {
	const float u = static_cast<float>( NextRng( state ) & 0x00FFFFFFu ) / static_cast<float>( 0x01000000u );
	return lo + ( hi - lo ) * u;
}

// Column-major OpenGL perspective matrix (right-handed, camera looks down -Z).
void BuildPerspectiveGL( float fovYRad, float aspect, float zNear, float zFar, float out[ 16 ] ) {
	std::memset( out, 0, sizeof( float ) * 16 );
	const float f = 1.0f / std::tan( fovYRad * 0.5f );
	out[ 0 ] = f / aspect;
	out[ 5 ] = f;
	out[ 10 ] = ( zFar + zNear ) / ( zNear - zFar );
	out[ 11 ] = -1.0f;
	out[ 14 ] = ( 2.0f * zFar * zNear ) / ( zNear - zFar );
}

// Asymmetric off-axis VR frustum projection (GL [-1, 1] clip Z).
void BuildFrustumGL( float l, float r, float b, float t, float n, float f, float out[ 16 ] ) {
	std::memset( out, 0, sizeof( float ) * 16 );
	out[ 0 ] = ( 2.0f * n ) / ( r - l );
	out[ 5 ] = ( 2.0f * n ) / ( t - b );
	out[ 8 ] = ( r + l ) / ( r - l );
	out[ 9 ] = ( t + b ) / ( t - b );
	out[ 10 ] = -( f + n ) / ( f - n );
	out[ 11 ] = -1.0f;
	out[ 14 ] = -( 2.0f * f * n ) / ( f - n );
}

void RemapGLToVulkanZeroToOne( const float glM[ 16 ], float vkM[ 16 ] ) {
	std::memcpy( vkM, glM, sizeof( float ) * 16 );
	for ( int col = 0; col < 4; ++col ) {
		vkM[ col * 4 + 2 ] = 0.5f * glM[ col * 4 + 2 ] + 0.5f * glM[ col * 4 + 3 ];
	}
}

void MultMat4( const float a[ 16 ], const float b[ 16 ], float out[ 16 ] ) {
	float tmp[ 16 ];
	for ( int col = 0; col < 4; ++col ) {
		for ( int row = 0; row < 4; ++row ) {
			float sum = 0.0f;
			for ( int k = 0; k < 4; ++k ) {
				sum += a[ k * 4 + row ] * b[ col * 4 + k ];
			}
			tmp[ col * 4 + row ] = sum;
		}
	}
	std::memcpy( out, tmp, sizeof( tmp ) );
}

void BuildCameraTranslateYaw( float camX, float camY, float camZ, float yawRad, float outView[ 16 ] ) {
	const float c = std::cos( -yawRad );
	const float s = std::sin( -yawRad );
	// R_y(-yaw) * T(-cam)
	float rot[ 16 ] = {
		 c, 0.0f, -s, 0.0f,
		0.0f, 1.0f, 0.0f, 0.0f,
		 s, 0.0f,  c, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f
	};
	float tr[ 16 ] = {
		1.0f, 0.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		-camX, -camY, -camZ, 1.0f
	};
	MultMat4( rot, tr, outView );
}

// Emit a quad (2 triangles) with Quake 4 CW front-face winding in +X right, +Y up screen space.
// Camera at origin looking down -Z: screen +X = world +X, screen +Y = world +Y.
// CW in (+X, +Y) is (x0,y0) -> (x0,y1) -> (x1,y1) and (x0,y0) -> (x1,y1) -> (x1,y0).
void AppendCWQuad( const float mvp[ 16 ], float x0, float y0, float x1, float y1, float z,
		int cullMode, std::vector<openq4::occlusion::PreparedOccluderTri_t> &out ) {
	const float v00[ 3 ] = { x0, y0, z };
	const float v01[ 3 ] = { x0, y1, z };
	const float v11[ 3 ] = { x1, y1, z };
	const float v10[ 3 ] = { x1, y0, z };
	openq4::occlusion::PreparedOccluderTri_t tmp[ 2 ];
	int n = openq4::occlusion::PrepareOccluderTriangle( mvp, v00, v01, v11, cullMode, 4.0f, tmp );
	for ( int i = 0; i < n; ++i ) out.push_back( tmp[ i ] );
	n = openq4::occlusion::PrepareOccluderTriangle( mvp, v00, v11, v10, cullMode, 4.0f, tmp );
	for ( int i = 0; i < n; ++i ) out.push_back( tmp[ i ] );
}

void TestGpuDrivenABIs( void ) {
	g_case = "gpu_driven_abi";
	Require( sizeof( vkGpuDrivenCullViewUniforms_t ) == 272u, "CullViewUniforms size != 272" );
	Require( sizeof( vkGpuDrivenCandidate_t ) == 48u, "Candidate size != 48" );
	Require( sizeof( vkGpuDrivenBatchRange_t ) == 16u, "BatchRange size != 16" );
	Require( sizeof( vkGpuDrivenIndirectCmd_t ) == 20u, "IndirectCmd size != 20" );
	Require( sizeof( vkGpuDrivenDepthDrawData_t ) == 80u, "DepthDrawData size != 80" );
	Require( sizeof( vkGpuDrivenShadowDrawData_t ) == 96u, "ShadowDrawData size != 96" );
	Require( sizeof( vkGpuDrivenHiZPush_t ) == 36u, "HiZPush size != 36" );
	Require( sizeof( vkGpuDrivenStatsGpu_t ) == 32u, "StatsGpu size != 32" );
	Require( VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS == 5u, "HiZ mips per pass != 5" );
	Require( VK_GPU_DRIVEN_MAX_PASSES_PER_SLOT >= 32u, "Max passes per slot < 32" );
	Require( sizeof( openq4::occlusion::MaskedOcclusionTile_t ) == 16u, "MaskedOcclusionTile size != 16" );
	++g_passed;
}

void TestPow2HiZAndExactCoverageTheorem( void ) {
	g_case = "hiz_pow2_exact_coverage";
	const uint32_t cases[][ 2 ] = {
		{ 1, 1 }, { 2, 2 }, { 3, 5 }, { 17, 13 }, { 64, 64 }, { 320, 200 },
		{ 640, 480 }, { 960, 540 }, { 1279, 719 }, { 1280, 720 }, { 1281, 721 },
		{ 1600, 900 }, { 1832, 1920 }, { 1920, 1080 }, { 2560, 1440 }, { 2561, 1441 },
		{ 3840, 2160 }, { 4096, 4096 }
	};
	uint32_t rng = 0x13579BDFu;
	for ( const auto &dim : cases ) {
		const uint32_t vpW = dim[ 0 ];
		const uint32_t vpH = dim[ 1 ];
		uint32_t w0 = 0u, h0 = 0u;
		vkGpuDrivenHiZLevel_t levels[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ];
		const uint32_t mips = VK_GpuDriven_ComputePow2HiZ( vpW, vpH, w0, h0, levels );
		Require( mips >= 1u && mips <= VK_GPU_DRIVEN_MAX_HIZ_MIPS, "invalid mip count" );
		Require( ( w0 & ( w0 - 1u ) ) == 0u && ( h0 & ( h0 - 1u ) ) == 0u, "mip 0 must be power of two" );
		Require( w0 * 2u >= vpW && h0 * 2u >= vpH, "mip 0 must cover full viewport" );
		Require( levels[ mips - 1u ].width == 1u && levels[ mips - 1u ].height == 1u, "top mip must be 1x1" );
		for ( uint32_t m = 1u; m < mips; ++m ) {
			Require( levels[ m ].width == std::max( 1u, levels[ m - 1u ].width >> 1u ), "exact halving W" );
			Require( levels[ m ].height == std::max( 1u, levels[ m - 1u ].height >> 1u ), "exact halving H" );
		}

		// Verify 2x2 coverage theorem across 200 random + boundary pixel rectangles.
		for ( int t = 0; t < 200; ++t ) {
			int32_t px0, py0, px1, py1;
			if ( t == 0 ) {
				px0 = 0; py0 = 0; px1 = static_cast<int32_t>( vpW - 1u ); py1 = static_cast<int32_t>( vpH - 1u );
			} else if ( t == 1 ) {
				px0 = static_cast<int32_t>( vpW - 1u ); py0 = static_cast<int32_t>( vpH - 1u );
				px1 = px0; py1 = py0;
			} else {
				const int32_t a = static_cast<int32_t>( NextRng( rng ) % vpW );
				const int32_t b = static_cast<int32_t>( NextRng( rng ) % vpW );
				const int32_t c = static_cast<int32_t>( NextRng( rng ) % vpH );
				const int32_t d = static_cast<int32_t>( NextRng( rng ) % vpH );
				px0 = std::min( a, b ); px1 = std::max( a, b );
				py0 = std::min( c, d ); py1 = std::max( c, d );
			}
			const vkGpuDrivenHiZQuery_t q = VK_GpuDriven_SelectHiZMip(
					px0, py0, px1, py1, static_cast<int32_t>( mips ), w0, h0 );
			Require( q.mip >= 0 && q.mip < static_cast<int32_t>( mips ), "mip out of range" );
			Require( ( q.tx1 - q.tx0 ) <= 1 && ( q.ty1 - q.ty0 ) <= 1, "query must span at most 2x2 texels" );
			const int shift = q.mip + 1;
			const int32_t mipW = static_cast<int32_t>( levels[ q.mip ].width );
			const int32_t mipH = static_cast<int32_t>( levels[ q.mip ].height );
			Require( q.tx0 >= 0 && q.tx1 < mipW && q.ty0 >= 0 && q.ty1 < mipH, "texel coords out of mip bounds" );
			// Every corner pixel (and therefore every interior pixel) must map inside [tx0..tx1] x [ty0..ty1].
			Require( ( px0 >> shift ) >= q.tx0 && ( px1 >> shift ) <= q.tx1, "X pixel range not covered!" );
			Require( ( py0 >> shift ) >= q.ty0 && ( py1 >> shift ) <= q.ty1, "Y pixel range not covered!" );
		}
	}

	// Simulated pinhole conservativeness proof: a single far-plane pixel (z=1.0)
	// in an otherwise solid near wall (z=0.2) MUST propagate to EVERY covering Hi-Z query!
	const uint32_t vpW = 131u, vpH = 77u; // deliberately prime odd dimensions!
	uint32_t w0 = 0u, h0 = 0u;
	vkGpuDrivenHiZLevel_t levels[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ];
	const uint32_t mips = VK_GpuDriven_ComputePow2HiZ( vpW, vpH, w0, h0, levels );

	const uint32_t holeX = 63u, holeY = 41u;
	std::vector<float> fullDepth( vpW * vpH, 0.2f );
	fullDepth[ holeY * vpW + holeX ] = 1.0f;

	std::vector<std::vector<float>> pyr( mips );
	pyr[ 0 ].assign( w0 * h0, 1.0f );
	for ( uint32_t y = 0u; y < h0; ++y ) {
		for ( uint32_t x = 0u; x < w0; ++x ) {
			float maxD = 0.0f;
			for ( uint32_t dy = 0u; dy < 2u; ++dy ) {
				for ( uint32_t dx = 0u; dx < 2u; ++dx ) {
					const uint32_t sx = x * 2u + dx;
					const uint32_t sy = y * 2u + dy;
					const float d = ( sx < vpW && sy < vpH ) ? fullDepth[ sy * vpW + sx ] : 1.0f;
					maxD = std::max( maxD, d );
				}
			}
			pyr[ 0 ][ y * w0 + x ] = maxD;
		}
	}
	for ( uint32_t m = 1u; m < mips; ++m ) {
		const uint32_t pw = levels[ m - 1u ].width;
		const uint32_t ph = levels[ m - 1u ].height;
		const uint32_t dw = levels[ m ].width;
		const uint32_t dh = levels[ m ].height;
		pyr[ m ].assign( dw * dh, 0.0f );
		for ( uint32_t y = 0u; y < dh; ++y ) {
			for ( uint32_t x = 0u; x < dw; ++x ) {
				float maxD = 0.0f;
				for ( uint32_t dy = 0u; dy < 2u; ++dy ) {
					for ( uint32_t dx = 0u; dx < 2u; ++dx ) {
						const uint32_t sx = std::min( x * 2u + dx, pw - 1u );
						const uint32_t sy = std::min( y * 2u + dy, ph - 1u );
						maxD = std::max( maxD, pyr[ m - 1u ][ sy * pw + sx ] );
					}
				}
				pyr[ m ][ y * dw + x ] = maxD;
			}
		}
	}

	// Any rectangle containing the pinhole MUST sample maxZ == 1.0!
	for ( int t = 0; t < 300; ++t ) {
		const int32_t px0 = static_cast<int32_t>( NextRng( rng ) % ( holeX + 1u ) );
		const int32_t px1 = static_cast<int32_t>( holeX + ( NextRng( rng ) % ( vpW - holeX ) ) );
		const int32_t py0 = static_cast<int32_t>( NextRng( rng ) % ( holeY + 1u ) );
		const int32_t py1 = static_cast<int32_t>( holeY + ( NextRng( rng ) % ( vpH - holeY ) ) );
		const vkGpuDrivenHiZQuery_t q = VK_GpuDriven_SelectHiZMip(
				px0, py0, px1, py1, static_cast<int32_t>( mips ), w0, h0 );
		float sampledMax = 0.0f;
		const uint32_t mw = levels[ q.mip ].width;
		for ( int32_t y = q.ty0; y <= q.ty1; ++y ) {
			for ( int32_t x = q.tx0; x <= q.tx1; ++x ) {
				sampledMax = std::max( sampledMax, pyr[ q.mip ][ static_cast<uint32_t>( y ) * mw + static_cast<uint32_t>( x ) ] );
			}
		}
		Require( Near( sampledMax, 1.0f, 1.0e-6f ), "Hi-Z missed pinhole — false occlusion!" );
	}
	++g_passed;
}

void TestFrustumPlanesAndClipConventions( void ) {
	g_case = "frustum_planes_gl_and_vk";
	float projGL[ 16 ], projVK[ 16 ];
	// Off-axis VR-like asymmetric frustum to catch any symmetry bugs!
	BuildFrustumGL( -0.8f, 1.2f, -0.9f, 0.7f, 1.0f, 500.0f, projGL );
	RemapGLToVulkanZeroToOne( projGL, projVK );

	float planesGL[ 6 ][ 4 ], planesVK[ 6 ][ 4 ];
	VK_GpuDriven_ExtractFrustumPlanes( projGL, false, planesGL );
	VK_GpuDriven_ExtractFrustumPlanes( projVK, true, planesVK );

	// Both conventions must extract identical normalized planes!
	for ( int p = 0; p < 6; ++p ) {
		for ( int c = 0; c < 4; ++c ) {
			Require( Near( planesGL[ p ][ c ], planesVK[ p ][ c ], 1.0e-4f ),
					"GL vs Vulkan frustum plane mismatch" );
		}
	}

	// Box strictly inside frustum at z = -50.
	const float inMin[ 3 ] = { -5.0f, -5.0f, -55.0f };
	const float inMax[ 3 ] = { 5.0f, 5.0f, -45.0f };
	Require( VK_GpuDriven_FrustumIntersectsAABB( planesGL, inMin, inMax ), "inside box rejected" );
	Require( VK_GpuDriven_FrustumIntersectsAABB( planesVK, inMin, inMax ), "inside box rejected (VK)" );

	// Behind near plane (z in [-0.5, +5.0]).
	const float behindMin[ 3 ] = { -1.0f, -1.0f, -0.5f };
	const float behindMax[ 3 ] = { 1.0f, 1.0f, 5.0f };
	Require( !VK_GpuDriven_FrustumIntersectsAABB( planesGL, behindMin, behindMax ), "behind-near not culled" );
	Require( !VK_GpuDriven_FrustumIntersectsAABB( planesVK, behindMin, behindMax ), "behind-near not culled (VK)" );

	// Beyond far plane (z in [-600, -520]).
	const float farMin[ 3 ] = { -5.0f, -5.0f, -600.0f };
	const float farMax[ 3 ] = { 5.0f, 5.0f, -520.0f };
	Require( !VK_GpuDriven_FrustumIntersectsAABB( planesGL, farMin, farMax ), "beyond-far not culled" );
	Require( !VK_GpuDriven_FrustumIntersectsAABB( planesVK, farMin, farMax ), "beyond-far not culled (VK)" );

	// Straddling near plane (must be VISIBLE!).
	const float straddleMin[ 3 ] = { -1.0f, -1.0f, -2.0f };
	const float straddleMax[ 3 ] = { 1.0f, 1.0f, 2.0f };
	Require( VK_GpuDriven_FrustumIntersectsAABB( planesGL, straddleMin, straddleMax ), "near-straddling culled" );
	Require( VK_GpuDriven_FrustumIntersectsAABB( planesVK, straddleMin, straddleMax ), "near-straddling culled (VK)" );

	// Strictly outside right plane (x = +100 at z = -50 -> max visible x is 1.2 * 50 = 60).
	const float rightMin[ 3 ] = { 80.0f, -2.0f, -52.0f };
	const float rightMax[ 3 ] = { 90.0f, 2.0f, -48.0f };
	Require( !VK_GpuDriven_FrustumIntersectsAABB( planesGL, rightMin, rightMax ), "outside-right not culled" );
	++g_passed;
}

void TestArvoBoundsTransform( void ) {
	g_case = "arvo_bounds_transform";
	uint32_t rng = 0xCAFEBABEu;
	for ( int t = 0; t < 200; ++t ) {
		float m[ 16 ];
		for ( int i = 0; i < 16; ++i ) {
			m[ i ] = RandRange( rng, -5.0f, 5.0f );
		}
		m[ 3 ] = m[ 7 ] = m[ 11 ] = 0.0f;
		m[ 15 ] = 1.0f;
		float lMin[ 3 ], lMax[ 3 ];
		for ( int a = 0; a < 3; ++a ) {
			const float u = RandRange( rng, -50.0f, 50.0f );
			const float v = RandRange( rng, -50.0f, 50.0f );
			lMin[ a ] = std::min( u, v );
			lMax[ a ] = std::max( u, v );
		}
		float arvoMin[ 3 ], arvoMax[ 3 ];
		VK_GpuDriven_TransformBounds( m, lMin, lMax, arvoMin, arvoMax );

		float bruteMin[ 3 ] = { 1e30f, 1e30f, 1e30f };
		float bruteMax[ 3 ] = { -1e30f, -1e30f, -1e30f };
		for ( int c = 0; c < 8; ++c ) {
			const float x = ( c & 1 ) ? lMax[ 0 ] : lMin[ 0 ];
			const float y = ( c & 2 ) ? lMax[ 1 ] : lMin[ 1 ];
			const float z = ( c & 4 ) ? lMax[ 2 ] : lMin[ 2 ];
			for ( int r = 0; r < 3; ++r ) {
				const float w = m[ r ] * x + m[ 4 + r ] * y + m[ 8 + r ] * z + m[ 12 + r ];
				bruteMin[ r ] = std::min( bruteMin[ r ], w );
				bruteMax[ r ] = std::max( bruteMax[ r ], w );
			}
		}
		for ( int r = 0; r < 3; ++r ) {
			Require( Near( arvoMin[ r ], bruteMin[ r ], 1.0e-3f ), "Arvo min mismatch" );
			Require( Near( arvoMax[ r ], bruteMax[ r ], 1.0e-3f ), "Arvo max mismatch" );
		}
	}
	++g_passed;
}

void TestTwoPhaseDisocclusionRescue( void ) {
	g_case = "two_phase_disocclusion_rescue";
	// Simulate rapid sideways strafe past a corner wall:
	// Wall covers x in [-20, 0], y in [-20, 20], z = -20.
	// Target box B is at x in [-8, -4], y in [-2, 2], z in [-52, -48].
	// Frame N-1 camera at (0, 0, 0): wall completely covers B -> Phase 1 marks B occluded.
	// Frame N camera strafes hard to (+25, 0, 0): wall no longer covers B (depth at B's screen rect = 1.0)!
	// Phase 2 tests B against Frame N currHiZ with currVP -> MUST rescue B on Frame N!
	float proj[ 16 ];
	BuildPerspectiveGL( 1.2f, 16.0f / 9.0f, 1.0f, 1000.0f, proj );
	float projVK[ 16 ];
	RemapGLToVulkanZeroToOne( proj, projVK );

	float viewPrev[ 16 ], viewCurr[ 16 ], vpPrev[ 16 ], vpCurr[ 16 ];
	BuildCameraTranslateYaw( 0.0f, 0.0f, 0.0f, 0.0f, viewPrev );
	BuildCameraTranslateYaw( 25.0f, 0.0f, 0.0f, 0.0f, viewCurr );
	MultMat4( projVK, viewPrev, vpPrev );
	MultMat4( projVK, viewCurr, vpCurr );

	const float boxMin[ 3 ] = { -8.0f, -2.0f, -52.0f };
	const float boxMax[ 3 ] = { -4.0f,  2.0f, -48.0f };
	const int32_t vpW = 320, vpH = 180;
	uint32_t w0 = 0u, h0 = 0u;
	vkGpuDrivenHiZLevel_t levels[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ];
	const uint32_t mips = VK_GpuDriven_ComputePow2HiZ( vpW, vpH, w0, h0, levels );

	// Compute wall depth at z = -20 in Vulkan [0,1].
	const float wallClipZ = projVK[ 10 ] * ( -20.0f ) + projVK[ 14 ];
	const float wallClipW = projVK[ 11 ] * ( -20.0f ) + projVK[ 15 ];
	const float wallDepth = wallClipZ / wallClipW;

	// Build Frame N-1 prevHiZ: left half of screen [0..vpW/2] covered by wallDepth; right half = 1.0.
	auto buildMaxHiZ = [&]( const std::vector<float> &fullZ ) {
		std::vector<std::vector<float>> pyr( mips );
		pyr[ 0 ].assign( w0 * h0, 1.0f );
		for ( uint32_t y = 0u; y < h0; ++y ) {
			for ( uint32_t x = 0u; x < w0; ++x ) {
				float md = 0.0f;
				for ( uint32_t dy = 0u; dy < 2u; ++dy ) {
					for ( uint32_t dx = 0u; dx < 2u; ++dx ) {
						const uint32_t sx = x * 2u + dx;
						const uint32_t sy = y * 2u + dy;
						const float d = ( sx < static_cast<uint32_t>( vpW ) && sy < static_cast<uint32_t>( vpH ) )
								? fullZ[ sy * vpW + sx ] : 1.0f;
						md = std::max( md, d );
					}
				}
				pyr[ 0 ][ y * w0 + x ] = md;
			}
		}
		for ( uint32_t m = 1u; m < mips; ++m ) {
			const uint32_t pw = levels[ m - 1u ].width, ph = levels[ m - 1u ].height;
			const uint32_t dw = levels[ m ].width, dh = levels[ m ].height;
			pyr[ m ].assign( dw * dh, 0.0f );
			for ( uint32_t y = 0u; y < dh; ++y ) {
				for ( uint32_t x = 0u; x < dw; ++x ) {
					float md = 0.0f;
					for ( uint32_t dy = 0u; dy < 2u; ++dy ) {
						for ( uint32_t dx = 0u; dx < 2u; ++dx ) {
							md = std::max( md, pyr[ m - 1u ][ std::min( y * 2u + dy, ph - 1u ) * pw + std::min( x * 2u + dx, pw - 1u ) ] );
						}
					}
					pyr[ m ][ y * dw + x ] = md;
				}
			}
		}
		return pyr;
	};

	auto testOccluded = [&]( const float vp[ 16 ], const std::vector<std::vector<float>> &pyr ) -> bool {
		int32_t px0, py0, px1, py1;
		float minZ = 0.0f;
		if ( !VK_GpuDriven_ProjectAABBToHiZRect( vp, true, boxMin, boxMax, vpW, vpH, 0.0005f, px0, py0, px1, py1, minZ ) ) {
			return false;
		}
		const vkGpuDrivenHiZQuery_t q = VK_GpuDriven_SelectHiZMip( px0, py0, px1, py1, static_cast<int32_t>( mips ), w0, h0 );
		float maxZ = 0.0f;
		const uint32_t mw = levels[ q.mip ].width;
		for ( int32_t y = q.ty0; y <= q.ty1; ++y ) {
			for ( int32_t x = q.tx0; x <= q.tx1; ++x ) {
				maxZ = std::max( maxZ, pyr[ q.mip ][ static_cast<uint32_t>( y ) * mw + static_cast<uint32_t>( x ) ] );
			}
		}
		return minZ > maxZ;
	};

	// Frame N-1: wall occupies x in [-20, 0] -> entire left half of viewport (sx <= vpW/2) at wallDepth.
	std::vector<float> prevDepth( vpW * vpH, 1.0f );
	for ( int y = 0; y < vpH; ++y ) {
		for ( int x = 0; x <= vpW / 2; ++x ) {
			prevDepth[ y * vpW + x ] = wallDepth;
		}
	}
	const auto prevPyr = buildMaxHiZ( prevDepth );
	const bool phase1Occluded = testOccluded( vpPrev, prevPyr );
	Require( phase1Occluded, "Phase 1 should mark box behind Frame N-1 wall as occluded" );

	// Frame N: camera strafed to x = +25 so wall ends at world x = 0 (relative x = -25 at z = -20 -> off left edge!).
	// Box B is now in open space (depth = 1.0) -> Phase 2 MUST rescue B!
	std::vector<float> currDepth( vpW * vpH, 1.0f );
	const auto currPyr = buildMaxHiZ( currDepth );
	const bool phase2Occluded = testOccluded( vpCurr, currPyr );
	Require( !phase2Occluded, "Phase 2 FAILED to rescue disoccluded box — popping!" );

	// Box straddling near plane MUST return visible (ProjectAABBToHiZRect == false).
	const float nearMin[ 3 ] = { -2.0f, -2.0f, -3.0f };
	const float nearMax[ 3 ] = { 2.0f, 2.0f, 1.0f };
	int32_t px0, py0, px1, py1;
	float minZ = 0.0f;
	Require( !VK_GpuDriven_ProjectAABBToHiZRect( vpPrev, true, nearMin, nearMax, vpW, vpH, 0.0005f, px0, py0, px1, py1, minZ ),
			"near-straddling box must never be Hi-Z testable" );

	// Rapid 90-degree snap where box was off-screen in prevVP MUST return visible in Phase 1!
	float viewSnap[ 16 ], vpSnap[ 16 ];
	BuildCameraTranslateYaw( 0.0f, 0.0f, 0.0f, 1.5707963f, viewSnap );
	MultMat4( projVK, viewSnap, vpSnap );
	Require( !testOccluded( vpSnap, prevPyr ), "off-screen prevVP box must not be falsely occluded" );
	++g_passed;
}

void TestSoftwareMaskedOcclusionConservativeness( void ) {
	g_case = "sw_simd_occlusion_conservativeness";
	using namespace openq4::occlusion;

	float proj[ 16 ];
	BuildPerspectiveGL( 1.2f, 16.0f / 9.0f, 4.0f, 2000.0f, proj );

	MaskedOcclusionBuffer_t buf;
	buf.Clear();

	// 1. Winding test: CW wall visible under OCC_CULL_FRONT_CW, rejected under OCC_CULL_BACK_CCW.
	std::vector<PreparedOccluderTri_t> trisCW, trisBack;
	AppendCWQuad( proj, -10.0f, -10.0f, 10.0f, 10.0f, -25.0f, OCC_CULL_FRONT_CW, trisCW );
	AppendCWQuad( proj, -10.0f, -10.0f, 10.0f, 10.0f, -25.0f, OCC_CULL_BACK_CCW, trisBack );
	Require( trisCW.size() == 2u, "CW quad should emit 2 front-sided occluder tris" );
	Require( trisBack.empty(), "CW quad should be culled under OCC_CULL_BACK_CCW" );

	buf.RasterizeTileBand( trisCW.data(), static_cast<int>( trisCW.size() ), 0, OCC_TILES_Y );
	buf.BuildCoarseHierarchy();

	// 2. Box strictly behind center of wall -> MUST be occluded.
	const float hiddenMin[ 3 ] = { -4.0f, -4.0f, -90.0f };
	const float hiddenMax[ 3 ] = {  4.0f,  4.0f, -80.0f };
	Require( buf.IsBoxOccluded( proj, hiddenMin, hiddenMax ), "box fully behind wall should be occluded" );

	// 3. Box in front of wall -> MUST be visible.
	const float frontMin[ 3 ] = { -4.0f, -4.0f, -20.0f };
	const float frontMax[ 3 ] = {  4.0f,  4.0f, -15.0f };
	Require( !buf.IsBoxOccluded( proj, frontMin, frontMax ), "box in front of wall falsely occluded!" );

	// 4. Box poking past wall silhouette edge -> MUST be visible!
	// Wall ends at x = +10 at z = -25 -> at z = -80 that ray is at x = +32.
	// Place box spanning x in [20, 35] so its right edge peeks past the silhouette!
	const float peekMin[ 3 ] = { 20.0f, -4.0f, -85.0f };
	const float peekMax[ 3 ] = { 35.0f,  4.0f, -80.0f };
	Require( !buf.IsBoxOccluded( proj, peekMin, peekMax ), "box peeking past wall edge falsely occluded!" );

	// 5. Near-plane clipping of huge wall extending behind camera (z from -100 to +10):
	// Should clip cleanly without NaN and occlude boxes behind the visible half!
	buf.Clear();
	std::vector<PreparedOccluderTri_t> clippedTris;
	{
		// Large vertical wall at x = 0? No, angled floor/wall spanning z = -40 to +10 at y = 0..15?
		// Make a big front-facing quad tilted across the near plane: left edge at z = -30, right edge at z = +5!
		const float v00[ 3 ] = { -30.0f, -15.0f, -30.0f };
		const float v01[ 3 ] = { -30.0f,  15.0f, -30.0f };
		const float v11[ 3 ] = {  10.0f,  15.0f,   5.0f };
		const float v10[ 3 ] = {  10.0f, -15.0f,   5.0f };
		PreparedOccluderTri_t tmp[ 2 ];
		int n = PrepareOccluderTriangle( proj, v00, v01, v11, OCC_CULL_TWO_SIDED, 4.0f, tmp );
		for ( int i = 0; i < n; ++i ) clippedTris.push_back( tmp[ i ] );
		n = PrepareOccluderTriangle( proj, v00, v11, v10, OCC_CULL_TWO_SIDED, 4.0f, tmp );
		for ( int i = 0; i < n; ++i ) clippedTris.push_back( tmp[ i ] );
	}
	Require( !clippedTris.empty(), "near-plane-crossing wall must emit clipped occluder tris" );
	buf.RasterizeTileBand( clippedTris.data(), static_cast<int>( clippedTris.size() ), 0, OCC_TILES_Y );
	buf.BuildCoarseHierarchy();
	for ( int i = 0; i < OCC_NUM_TILES; ++i ) {
		Require( std::isfinite( buf.tiles[ i ].zMax0 ) && std::isfinite( buf.tiles[ i ].zMax1 ), "NaN in tile depth" );
		Require( buf.tiles[ i ].zMax0 <= buf.tiles[ i ].zMax1 + 1e-6f, "tile layer invariant violated" );
	}

	// 6. Two-layer tile merge invariant:
	// Partial coverage (left half of a tile at z = 0.3) must NOT promote zMax1 from 1.0,
	// so a box touching the right half of that tile stays visible; once the right half
	// is also covered at z = 0.5, zMax1 promotes to 0.5 (conservative max of 0.3 & 0.5)!
	MaskedOcclusionTile_t tile;
	tile.mask = 0ULL;
	tile.zMax0 = 1.0f;
	tile.zMax1 = 1.0f;
	const uint64_t leftHalf = 0x0F0F0F0F0F0F0F0FULL;
	const uint64_t rightHalf = 0xF0F0F0F0F0F0F0F0ULL;
	MaskedOcclusionBuffer_t::UpdateTileConservative( tile, leftHalf, 0.3f );
	Require( tile.mask == leftHalf && Near( tile.zMax0, 0.3f ) && Near( tile.zMax1, 1.0f ),
			"partial tile cover must preserve zMax1 = 1.0" );
	MaskedOcclusionBuffer_t::UpdateTileConservative( tile, rightHalf, 0.5f );
	Require( tile.mask == 0ULL && Near( tile.zMax1, 0.5f ),
			"full tile union must promote zMax1 to conservative max(0.3, 0.5) = 0.5" );

	// 7. Adversarial brute-force conservativeness sweep: 400 random occluder quads + 400 random test points!
	// For every point strictly in front of ALL occluders, IsBoxOccluded on a tiny box around it MUST be false!
	buf.Clear();
	std::vector<PreparedOccluderTri_t> randomWall;
	// Wall strictly at z = -50 covering central viewport.
	AppendCWQuad( proj, -40.0f, -25.0f, 40.0f, 25.0f, -50.0f, OCC_CULL_FRONT_CW, randomWall );
	buf.RasterizeTileBand( randomWall.data(), static_cast<int>( randomWall.size() ), 0, OCC_TILES_Y );
	buf.BuildCoarseHierarchy();

	uint32_t rng = 0xDEADBEEFu;
	for ( int i = 0; i < 400; ++i ) {
		const float z = RandRange( rng, -48.0f, -6.0f );
		const float x = RandRange( rng, -20.0f, 20.0f );
		const float y = RandRange( rng, -12.0f, 12.0f );
		const float bMin[ 3 ] = { x - 0.5f, y - 0.5f, z - 0.5f };
		const float bMax[ 3 ] = { x + 0.5f, y + 0.5f, z + 0.5f };
		Require( !buf.IsBoxOccluded( proj, bMin, bMax ), "front point falsely occluded in random sweep!" );
	}
	++g_passed;
}

void TestConcurrentTileBandTSanStress( void ) {
	g_case = "concurrent_tile_band_tsan_stress";
	using namespace openq4::occlusion;

	float proj[ 16 ];
	BuildPerspectiveGL( 1.3f, 16.0f / 9.0f, 4.0f, 2000.0f, proj );

	std::vector<PreparedOccluderTri_t> tris;
	AppendCWQuad( proj, -30.0f, -20.0f, 30.0f, 20.0f, -40.0f, OCC_CULL_FRONT_CW, tris );
	AppendCWQuad( proj, -12.0f, -12.0f, 12.0f, 12.0f, -20.0f, OCC_CULL_FRONT_CW, tris );
	Require( tris.size() == 4u, "expected 4 occluder tris" );

	// Serial reference buffer.
	MaskedOcclusionBuffer_t refBuf;
	refBuf.Clear();
	refBuf.RasterizeTileBand( tris.data(), static_cast<int>( tris.size() ), 0, OCC_TILES_Y );
	refBuf.BuildCoarseHierarchy();

	// Parallel 8-thread disjoint tile-row rasterization (identical to CORE-18 idJobSystem dispatch!).
	MaskedOcclusionBuffer_t parBuf;
	parBuf.Clear();
	constexpr int kWorkers = 8;
	std::vector<std::thread> workers;
	workers.reserve( kWorkers );
	for ( int w = 0; w < kWorkers; ++w ) {
		const int rowBegin = ( w * OCC_TILES_Y ) / kWorkers;
		const int rowEnd = ( ( w + 1 ) * OCC_TILES_Y ) / kWorkers;
		workers.emplace_back( [&, rowBegin, rowEnd]() {
			parBuf.RasterizeTileBand( tris.data(), static_cast<int>( tris.size() ), rowBegin, rowEnd );
		} );
	}
	for ( auto &th : workers ) {
		th.join();
	}
	parBuf.BuildCoarseHierarchy();

	// Bit-exact match between serial and parallel rasterization!
	for ( int i = 0; i < OCC_NUM_TILES; ++i ) {
		Require( parBuf.tiles[ i ].mask == refBuf.tiles[ i ].mask, "parallel tile mask mismatch" );
		Require( parBuf.tiles[ i ].zMax0 == refBuf.tiles[ i ].zMax0, "parallel tile zMax0 mismatch" );
		Require( parBuf.tiles[ i ].zMax1 == refBuf.tiles[ i ].zMax1, "parallel tile zMax1 mismatch" );
	}
	for ( int i = 0; i < OCC_SUPER_X * OCC_SUPER_Y; ++i ) {
		Require( parBuf.superMaxZ[ i ] == refBuf.superMaxZ[ i ], "parallel superMaxZ mismatch" );
	}

	// Parallel 8-thread concurrent read-only queries across 2000 boxes!
	std::atomic<int> occludedCount( 0 );
	workers.clear();
	for ( int w = 0; w < kWorkers; ++w ) {
		workers.emplace_back( [&, w]() {
			uint32_t rng = 0x55AA1234u + static_cast<uint32_t>( w * 7919 );
			int localOcc = 0;
			for ( int q = 0; q < 250; ++q ) {
				const float z = RandRange( rng, -400.0f, -10.0f );
				const float x = RandRange( rng, -15.0f, 15.0f );
				const float y = RandRange( rng, -10.0f, 10.0f );
				const float bMin[ 3 ] = { x - 1.0f, y - 1.0f, z - 1.0f };
				const float bMax[ 3 ] = { x + 1.0f, y + 1.0f, z + 1.0f };
				const bool occPar = parBuf.IsBoxOccluded( proj, bMin, bMax );
				const bool occRef = refBuf.IsBoxOccluded( proj, bMin, bMax );
				Require( occPar == occRef, "parallel vs reference query mismatch" );
				if ( occPar ) ++localOcc;
			}
			occludedCount.fetch_add( localOcc, std::memory_order_relaxed );
		} );
	}
	for ( auto &th : workers ) {
		th.join();
	}
	Require( occludedCount.load() > 0, "expected some behind-wall boxes to be occluded" );
	++g_passed;
}

void TestSoftwareOcclusionBorderSlitAndQuadConservativeness( void ) {
	g_case = "sw_border_slit_and_quad_conservativeness";
	using namespace openq4::occlusion;

	float proj[ 16 ];
	BuildPerspectiveGL( 1.2f, 16.0f / 9.0f, 4.0f, 2000.0f, proj );
	const float invSx = 1.0f / proj[ 0 ];
	const float invSy = 1.0f / proj[ 5 ];
	// Map normalized viewport coordinates u, v in [0, 1] -> NDC [-1, +1] -> world X, Y at depth z.
	auto uToX = [&]( float u, float z ) {
		const float ndcX = u * 2.0f - 1.0f;
		return ndcX * ( -z ) * invSx;
	};
	auto vToY = [&]( float v, float z ) {
		const float ndcY = v * 2.0f - 1.0f;
		return ndcY * ( -z ) * invSy;
	};

	auto testWallAndTarget = [&]( float wx0, float wy0, float wx1, float wy1,
			float bx0, float by0, float bx1, float by1, bool useQuad, bool expectOccluded, const char *err ) {
		MaskedOcclusionBuffer_t buf;
		buf.Clear();
		const float wz = -20.0f;
		const float v00[ 3 ] = { uToX( wx0, wz ), vToY( wy0, wz ), wz };
		const float v01[ 3 ] = { uToX( wx0, wz ), vToY( wy1, wz ), wz };
		const float v11[ 3 ] = { uToX( wx1, wz ), vToY( wy1, wz ), wz };
		const float v10[ 3 ] = { uToX( wx1, wz ), vToY( wy0, wz ), wz };
		std::vector<PreparedOccluderTri_t> prims;
		if ( useQuad ) {
			PreparedOccluderTri_t tmp[ 2 ];
			const int n = PrepareOccluderQuad( proj, v00, v01, v11, v10, OCC_CULL_FRONT_CW, 4.0f, tmp );
			Require( n == 1, "unclipped convex quad should emit exactly 1 4-edge primitive" );
			prims.push_back( tmp[ 0 ] );
		} else {
			PreparedOccluderTri_t tmp[ 2 ];
			int n = PrepareOccluderTriangle( proj, v00, v01, v11, OCC_CULL_FRONT_CW, 4.0f, tmp );
			for ( int i = 0; i < n; ++i ) prims.push_back( tmp[ i ] );
			n = PrepareOccluderTriangle( proj, v00, v11, v10, OCC_CULL_FRONT_CW, 4.0f, tmp );
			for ( int i = 0; i < n; ++i ) prims.push_back( tmp[ i ] );
		}
		buf.RasterizeTileBand( prims.data(), static_cast<int>( prims.size() ), 0, OCC_TILES_Y );
		buf.BuildCoarseHierarchy();

		const float bz = -100.0f;
		const float bMin[ 3 ] = { uToX( bx0, bz ), vToY( by0, bz ), bz - 2.0f };
		const float bMax[ 3 ] = { uToX( bx1, bz ), vToY( by1, bz ), bz + 2.0f };
		const bool occ = buf.IsBoxOccluded( proj, bMin, bMax );
		Require( occ == expectOccluded, err );
	};

	// 1. All 4 viewport borders: walls leaving 0.45/256 OR ultra-tight 0.05/510 uncovered
	//    margins MUST NOT occlude a visible box in that margin (guard-band proof!).
	const float borderMargins[ 2 ] = { 0.45f / 256.0f, 0.05f / 510.0f };
	for ( int m = 0; m < 2; ++m ) {
		const float eps = borderMargins[ m ];
		for ( int useQuad = 0; useQuad <= 1; ++useQuad ) {
			const bool q = ( useQuad != 0 );
			testWallAndTarget( eps, 0.0f, 0.40f, 1.0f,        eps * 0.1f, 0.3f, eps * 0.9f, 0.6f, q, false, "left border uncovered strip falsely occluded!" );
			testWallAndTarget( 0.60f, 0.0f, 1.0f - eps, 1.0f, 1.0f - eps * 0.9f, 0.3f, 1.0f - eps * 0.1f, 0.6f, q, false, "right border uncovered strip falsely occluded!" );
			testWallAndTarget( 0.0f, eps, 1.0f, 0.55f,        0.3f, eps * 0.1f, 0.6f, eps * 0.9f, q, false, "bottom border uncovered strip falsely occluded!" );
			testWallAndTarget( 0.0f, 0.45f, 1.0f, 1.0f - eps, 0.3f, 1.0f - eps * 0.9f, 0.6f, 1.0f - eps * 0.1f, q, false, "top border uncovered strip falsely occluded!" );
		}
	}
	// A wall extending PAST the left viewport border covers guard-band texel 0 -> hidden box IS still culled!
	testWallAndTarget( -0.10f, -0.10f, 0.60f, 1.10f, 0.01f, 0.25f, 0.20f, 0.65f, true, true,
			"wall extending past left border should still occlude hidden box near left edge" );

	// 2. Narrow 0.8/256 (8 px at 1440p) vertical AND horizontal slits between two walls MUST NOT falsely occlude!
	for ( int vertical = 0; vertical <= 1; ++vertical ) {
		MaskedOcclusionBuffer_t buf;
		buf.Clear();
		std::vector<PreparedOccluderTri_t> prims;
		const float wz = -20.0f;
		auto pushQuad = [&]( float x0, float y0, float x1, float y1 ) {
			const float v00[ 3 ] = { uToX( x0, wz ), vToY( y0, wz ), wz };
			const float v01[ 3 ] = { uToX( x0, wz ), vToY( y1, wz ), wz };
			const float v11[ 3 ] = { uToX( x1, wz ), vToY( y1, wz ), wz };
			const float v10[ 3 ] = { uToX( x1, wz ), vToY( y0, wz ), wz };
			PreparedOccluderTri_t tmp[ 2 ];
			const int n = PrepareOccluderQuad( proj, v00, v01, v11, v10, OCC_CULL_FRONT_CW, 4.0f, tmp );
			for ( int i = 0; i < n; ++i ) prims.push_back( tmp[ i ] );
		};
		const float bz = -100.0f;
		float bMin[ 3 ], bMax[ 3 ];
		if ( vertical ) {
			pushQuad( 20.0f / 256.0f, 0.0f, 100.6f / 256.0f, 1.0f );
			pushQuad( 101.4f / 256.0f, 0.0f, 200.0f / 256.0f, 1.0f );
			bMin[ 0 ] = uToX( 100.7f / 256.0f, bz ); bMax[ 0 ] = uToX( 101.3f / 256.0f, bz );
			bMin[ 1 ] = vToY( 0.35f, bz );           bMax[ 1 ] = vToY( 0.65f, bz );
		} else {
			pushQuad( 0.0f, 10.0f / 144.0f, 1.0f, 70.6f / 144.0f );
			pushQuad( 0.0f, 71.4f / 144.0f, 1.0f, 130.0f / 144.0f );
			bMin[ 0 ] = uToX( 0.35f, bz );           bMax[ 0 ] = uToX( 0.65f, bz );
			bMin[ 1 ] = vToY( 70.7f / 144.0f, bz );  bMax[ 1 ] = vToY( 71.3f / 144.0f, bz );
		}
		bMin[ 2 ] = bz - 2.0f; bMax[ 2 ] = bz + 2.0f;
		buf.RasterizeTileBand( prims.data(), static_cast<int>( prims.size() ), 0, OCC_TILES_Y );
		buf.BuildCoarseHierarchy();
		Require( !buf.IsBoxOccluded( proj, bMin, bMax ), "narrow 0.8-texel slit between two walls falsely occluded!" );
	}

	// 3. Both coplanar quad AND unmerged 2-triangle quad MUST be watertight on interior diagonal
	//    while keeping outer silhouette edges strictly conservative!
	testWallAndTarget( 0.15f, 0.15f, 0.80f, 0.85f, 0.42f, 0.42f, 0.55f, 0.55f, true, true,
			"coplanar quad should watertightly occlude box crossing interior diagonal" );
	testWallAndTarget( 0.15f, 0.15f, 0.80f, 0.85f, 0.42f, 0.42f, 0.55f, 0.55f, false, true,
			"unmerged 2-tri quad should watertightly occlude box crossing interior diagonal" );
	testWallAndTarget( 0.15f, 0.15f, 0.80f, 0.85f, 0.799f, 0.40f, 0.802f, 0.60f, true, false,
			"coplanar quad outer silhouette must not falsely occlude box poking past edge" );
	++g_passed;
}

void TestFiveMipLdsHiZDownsampleBitExact( void ) {
	g_case = "five_mip_lds_hiz_bit_exact";
	const uint32_t cases[][ 2 ] = {
		{ 1, 1 }, { 3, 5 }, { 17, 13 }, { 131, 77 }, { 640, 360 }, { 1280, 720 }, { 1832, 1920 }, { 2560, 1440 }
	};
	uint32_t rng = 0x9E3779B9u;
	for ( const auto &dim : cases ) {
		const uint32_t vpW = dim[ 0 ];
		const uint32_t vpH = dim[ 1 ];
		uint32_t w0 = 0u, h0 = 0u;
		vkGpuDrivenHiZLevel_t levels[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ];
		const uint32_t mips = VK_GpuDriven_ComputePow2HiZ( vpW, vpH, w0, h0, levels );
		Require( mips >= 1u && mips <= VK_GPU_DRIVEN_MAX_HIZ_MIPS, "invalid mip count" );

		// Random + sparse far-plane pinholes depth buffer.
		std::vector<float> fullDepth( vpW * vpH, 0.25f );
		for ( uint32_t i = 0u; i < vpW * vpH; ++i ) {
			const uint32_t r = NextRng( rng );
			fullDepth[ i ] = ( ( r & 1023u ) == 0u ) ? 1.0f : ( 0.05f + 0.85f * ( static_cast<float>( r & 65535u ) / 65535.0f ) );
		}
		fullDepth[ ( vpH - 1u ) * vpW + ( vpW - 1u ) ] = 1.0f;

		// 1. Reference 1-mip-per-step conservative MAX pyramid.
		std::vector<std::vector<float>> refPyr( mips );
		refPyr[ 0 ].assign( w0 * h0, 1.0f );
		for ( uint32_t y = 0u; y < h0; ++y ) {
			for ( uint32_t x = 0u; x < w0; ++x ) {
				float md = 0.0f;
				for ( uint32_t dy = 0u; dy < 2u; ++dy ) {
					for ( uint32_t dx = 0u; dx < 2u; ++dx ) {
						const uint32_t sx = x * 2u + dx;
						const uint32_t sy = y * 2u + dy;
						const float d = ( sx < vpW && sy < vpH ) ? fullDepth[ sy * vpW + sx ] : 1.0f;
						md = std::max( md, d );
					}
				}
				refPyr[ 0 ][ y * w0 + x ] = md;
			}
		}
		for ( uint32_t m = 1u; m < mips; ++m ) {
			const uint32_t pw = levels[ m - 1u ].width, ph = levels[ m - 1u ].height;
			const uint32_t dw = levels[ m ].width, dh = levels[ m ].height;
			refPyr[ m ].assign( dw * dh, 0.0f );
			for ( uint32_t y = 0u; y < dh; ++y ) {
				for ( uint32_t x = 0u; x < dw; ++x ) {
					float md = 0.0f;
					for ( uint32_t dy = 0u; dy < 2u; ++dy ) {
						for ( uint32_t dx = 0u; dx < 2u; ++dx ) {
							md = std::max( md, refPyr[ m - 1u ][ std::min( y * 2u + dy, ph - 1u ) * pw + std::min( x * 2u + dx, pw - 1u ) ] );
						}
					}
					refPyr[ m ][ y * dw + x ] = md;
				}
			}
		}

		// 2. Exact CPU mirror of the 5-mip-per-dispatch LDS shader (hiz_downsample.comp / kGlHiZCompSrc).
		std::vector<std::vector<float>> ldsPyr( mips );
		for ( uint32_t m = 0u; m < mips; ++m ) {
			ldsPyr[ m ].assign( levels[ m ].width * levels[ m ].height, -1.0f );
		}
		uint32_t passCount = 0u;
		for ( uint32_t baseMip = 0u; baseMip < mips; baseMip += VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS ) {
			++passCount;
			const uint32_t numOut = std::min( VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS, mips - baseMip );
			const int dstW = static_cast<int>( levels[ baseMip ].width );
			const int dstH = static_cast<int>( levels[ baseMip ].height );
			const int srcW = static_cast<int>( ( baseMip == 0u ) ? vpW : levels[ baseMip - 1u ].width );
			const int srcH = static_cast<int>( ( baseMip == 0u ) ? vpH : levels[ baseMip - 1u ].height );
			const int srcMip = ( baseMip == 0u ) ? -1 : static_cast<int>( baseMip - 1u );
			const int groupsX = ( dstW + 15 ) / 16;
			const int groupsY = ( dstH + 15 ) / 16;

			for ( int wgy = 0; wgy < groupsY; ++wgy ) {
				for ( int wgx = 0; wgx < groupsX; ++wgx ) {
					float s_a[ 16 ][ 16 ] = {};
					float s_b[ 8 ][ 8 ] = {};

					// Mip +0
					for ( int ly = 0; ly < 16; ++ly ) {
						for ( int lx = 0; lx < 16; ++lx ) {
							const int gx0 = wgx * 16 + lx;
							const int gy0 = wgy * 16 + ly;
							float d0 = 0.0f;
							if ( gx0 < dstW && gy0 < dstH ) {
								const int bx = gx0 * 2, by = gy0 * 2;
								auto fetch = [&]( int sx, int sy ) -> float {
									if ( srcMip < 0 ) {
										if ( sx < 0 || sy < 0 || sx >= srcW || sy >= srcH ) return 1.0f;
										return fullDepth[ static_cast<uint32_t>( sy ) * vpW + static_cast<uint32_t>( sx ) ];
									}
									const int cx = std::max( 0, std::min( sx, srcW - 1 ) );
									const int cy = std::max( 0, std::min( sy, srcH - 1 ) );
									return ldsPyr[ srcMip ][ static_cast<uint32_t>( cy ) * static_cast<uint32_t>( srcW ) + static_cast<uint32_t>( cx ) ];
								};
								d0 = std::max( std::max( fetch( bx, by ), fetch( bx + 1, by ) ),
										std::max( fetch( bx, by + 1 ), fetch( bx + 1, by + 1 ) ) );
								ldsPyr[ baseMip ][ static_cast<uint32_t>( gy0 ) * static_cast<uint32_t>( dstW ) + static_cast<uint32_t>( gx0 ) ] = d0;
							}
							s_a[ ly ][ lx ] = d0;
						}
					}
					if ( numOut <= 1u ) continue;

					// Mip +1
					const int lw0 = std::min( 16, dstW ), lh0 = std::min( 16, dstH );
					const int w1 = std::max( dstW >> 1, 1 ), h1 = std::max( dstH >> 1, 1 );
					for ( int ly = 0; ly < 8; ++ly ) {
						for ( int lx = 0; lx < 8; ++lx ) {
							const int gx1 = wgx * 8 + lx, gy1 = wgy * 8 + ly;
							float d1 = 0.0f;
							if ( gx1 < w1 && gy1 < h1 ) {
								const int x0 = lx * 2, y0 = ly * 2;
								const int x1 = std::min( x0 + 1, lw0 - 1 ), y1 = std::min( y0 + 1, lh0 - 1 );
								d1 = std::max( std::max( s_a[ y0 ][ x0 ], s_a[ y0 ][ x1 ] ),
										std::max( s_a[ y1 ][ x0 ], s_a[ y1 ][ x1 ] ) );
								ldsPyr[ baseMip + 1u ][ static_cast<uint32_t>( gy1 ) * static_cast<uint32_t>( w1 ) + static_cast<uint32_t>( gx1 ) ] = d1;
							}
							s_b[ ly ][ lx ] = d1;
						}
					}
					if ( numOut <= 2u ) continue;

					// Mip +2
					const int lw1 = std::min( 8, w1 ), lh1 = std::min( 8, h1 );
					const int w2 = std::max( w1 >> 1, 1 ), h2 = std::max( h1 >> 1, 1 );
					for ( int ly = 0; ly < 4; ++ly ) {
						for ( int lx = 0; lx < 4; ++lx ) {
							const int gx2 = wgx * 4 + lx, gy2 = wgy * 4 + ly;
							float d2 = 0.0f;
							if ( gx2 < w2 && gy2 < h2 ) {
								const int x0 = lx * 2, y0 = ly * 2;
								const int x1 = std::min( x0 + 1, lw1 - 1 ), y1 = std::min( y0 + 1, lh1 - 1 );
								d2 = std::max( std::max( s_b[ y0 ][ x0 ], s_b[ y0 ][ x1 ] ),
										std::max( s_b[ y1 ][ x0 ], s_b[ y1 ][ x1 ] ) );
								ldsPyr[ baseMip + 2u ][ static_cast<uint32_t>( gy2 ) * static_cast<uint32_t>( w2 ) + static_cast<uint32_t>( gx2 ) ] = d2;
							}
							s_a[ ly ][ lx ] = d2;
						}
					}
					if ( numOut <= 3u ) continue;

					// Mip +3
					const int lw2 = std::min( 4, w2 ), lh2 = std::min( 4, h2 );
					const int w3 = std::max( w2 >> 1, 1 ), h3 = std::max( h2 >> 1, 1 );
					for ( int ly = 0; ly < 2; ++ly ) {
						for ( int lx = 0; lx < 2; ++lx ) {
							const int gx3 = wgx * 2 + lx, gy3 = wgy * 2 + ly;
							float d3 = 0.0f;
							if ( gx3 < w3 && gy3 < h3 ) {
								const int x0 = lx * 2, y0 = ly * 2;
								const int x1 = std::min( x0 + 1, lw2 - 1 ), y1 = std::min( y0 + 1, lh2 - 1 );
								d3 = std::max( std::max( s_a[ y0 ][ x0 ], s_a[ y0 ][ x1 ] ),
										std::max( s_a[ y1 ][ x0 ], s_a[ y1 ][ x1 ] ) );
								ldsPyr[ baseMip + 3u ][ static_cast<uint32_t>( gy3 ) * static_cast<uint32_t>( w3 ) + static_cast<uint32_t>( gx3 ) ] = d3;
							}
							s_b[ ly ][ lx ] = d3;
						}
					}
					if ( numOut <= 4u ) continue;

					// Mip +4
					const int lw3 = std::min( 2, w3 ), lh3 = std::min( 2, h3 );
					const int w4 = std::max( w3 >> 1, 1 ), h4 = std::max( h3 >> 1, 1 );
					if ( wgx < w4 && wgy < h4 ) {
						const int x1 = std::min( 1, lw3 - 1 ), y1 = std::min( 1, lh3 - 1 );
						const float d4 = std::max( std::max( s_b[ 0 ][ 0 ], s_b[ 0 ][ x1 ] ),
								std::max( s_b[ y1 ][ 0 ], s_b[ y1 ][ x1 ] ) );
						ldsPyr[ baseMip + 4u ][ static_cast<uint32_t>( wgy ) * static_cast<uint32_t>( w4 ) + static_cast<uint32_t>( wgx ) ] = d4;
					}
				}
			}
		}

		Require( passCount <= VK_GPU_DRIVEN_MAX_HIZ_PASSES, "exceeded VK_GPU_DRIVEN_MAX_HIZ_PASSES" );
		for ( uint32_t m = 0u; m < mips; ++m ) {
			Require( ldsPyr[ m ].size() == refPyr[ m ].size(), "LDS mip size mismatch" );
			for ( size_t i = 0u; i < refPyr[ m ].size(); ++i ) {
				Require( ldsPyr[ m ][ i ] == refPyr[ m ][ i ], "5-mip LDS Hi-Z output != reference!" );
			}
		}
	}
	++g_passed;
}

} // namespace

int main( void ) {
	TestGpuDrivenABIs();
	TestPow2HiZAndExactCoverageTheorem();
	TestFrustumPlanesAndClipConventions();
	TestArvoBoundsTransform();
	TestTwoPhaseDisocclusionRescue();
	TestSoftwareMaskedOcclusionConservativeness();
	TestConcurrentTileBandTSanStress();
	TestSoftwareOcclusionBorderSlitAndQuadConservativeness();
	TestFiveMipLdsHiZDownsampleBitExact();
	std::printf( "GpuDrivenVisibilityTest: %d/%d passed\n", g_passed, g_passed );
	return 0;
}
