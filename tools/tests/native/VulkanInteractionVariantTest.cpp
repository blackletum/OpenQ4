// Copyright (C) 2026 DarkMatter Productions

#include "src/renderer/Vulkan/VulkanInteractionVariant.h"

#include <cstdio>
#include <set>

static int failures = 0;

static void Expect( bool condition, const char *name ) {
	if ( !condition ) {
		std::fprintf( stderr, "FAIL: %s\n", name );
		++failures;
	}
}

int main() {
	// interaction_shadow.frag unpacks mode, taps and compare with these shifts
	std::set<int> filters;
	bool unpacks = true;
	for ( int mode = 0; mode <= 3; ++mode ) {
		for ( int taps = 1; taps <= 13; ++taps ) {
			for ( int compare = 0; compare <= 2; ++compare ) {
				const int filter = VK_InterVariant_ProjectedFilter( mode, taps, compare );
				unpacks = unpacks && ( filter & 1 ) == 1 && ( ( filter >> 1 ) & 3 ) == mode
					&& ( ( filter >> 3 ) & 15 ) == taps && ( ( filter >> 7 ) & 3 ) == compare && filter < 512;
				filters.insert( filter );
			}
		}
	}
	Expect( unpacks && filters.size() == 4 * 13 * 3, "every projected filter packs and unpacks" );
	Expect( VK_InterVariant_ProjectedFilter( 4, 9, 1 ) == 0 && VK_InterVariant_ProjectedFilter( 0, 0, 1 ) == 0
		&& VK_InterVariant_ProjectedFilter( 0, 16, 1 ) == 0 && VK_InterVariant_ProjectedFilter( 0, 9, 3 ) == 0,
		"a filter that does not fit stays with the uniforms" );

	Expect( VK_InterVariant_PointFilter( true, 0, 9, 1.0f ) == POINT_SHADOW_KERNEL_GRID, "the shipped point filter is the grid" );
	Expect( VK_InterVariant_PointFilter( true, 1, 9, 1.0f ) == 9 && VK_InterVariant_PointFilter( true, 0, 5, 1.0f ) == 5
		&& VK_InterVariant_PointFilter( true, 0, 13, 1.0f ) == 13, "disc kernels go by their taps" );
	Expect( VK_InterVariant_PointFilter( true, 2, 9, 1.0f ) == POINT_SHADOW_KERNEL_VOGEL
		&& VK_InterVariant_PointFilter( true, 0, 9, 0.0f ) == POINT_SHADOW_KERNEL_SINGLE, "Vogel and single kernels" );
	Expect( VK_InterVariant_PointFilter( false, 0, 9, 1.0f ) == 0, "a raw-depth receiver keeps the uniforms" );

	std::set<uint32_t> keys;
	bool roundTrip = true;
	int variants = 0;
	const int pointFilters[] = { 0, 1, 2, 5, 9, 13, 100, 511 };
	for ( int receiver = 0; receiver < VK_INTER_RECEIVER_COUNT; ++receiver ) {
		for ( int flags = 0; flags < 4; ++flags ) {
			for ( int bit = -1; bit < VK_INTER_FEATURE_BITS; ++bit ) {
				for ( int filter : pointFilters ) {
					vkInterVariant_t variant;
					variant.receiver = receiver;
					variant.nativePBR = ( flags & 1 ) != 0;
					variant.blendLayer = ( flags & 2 ) != 0;
					variant.features = bit < 0 ? 0 : 1 << bit;
					variant.shadowFilter = filter;
					const uint32_t key = VK_InterVariant_Key( variant );
					const vkInterVariant_t back = VK_InterVariant_FromKey( key );
					roundTrip = roundTrip && key != 0u && ( key >> VK_INTER_VARIANT_KEY_BITS ) == 0u
						&& back.receiver == variant.receiver && back.nativePBR == variant.nativePBR
						&& back.blendLayer == variant.blendLayer && back.features == variant.features
						&& back.shadowFilter == variant.shadowFilter;
					keys.insert( key );
					++variants;
				}
			}
		}
	}
	Expect( roundTrip, "a key names its variant and leaves the target bits free" );
	Expect( static_cast<int>( keys.size() ) == variants, "variants never share a key" );

	if ( failures == 0 ) {
		std::printf( "Vulkan interaction variant test: ok\n" );
	}
	return failures == 0 ? 0 : 1;
}
