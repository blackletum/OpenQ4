// Copyright (C) 2026 DarkMatter Productions
// Native unit test for the decisions the Vulkan renderer and the SDL3 window
// backend take from their surroundings: which validation checks a layer can be
// asked for, automatic HDR output, and SDR white by video driver.

#include "../../../src/renderer/Vulkan/VulkanPlatformPolicy.h"
#include "../../../src/sys/sdl3/SDL3WindowPolicy.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

const char *g_case = "init";

void Require( bool cond, const char *msg ) {
	if ( !cond ) {
		std::fprintf( stderr, "VulkanPlatformPolicyTest [%s]: %s\n", g_case, msg );
		std::exit( 1 );
	}
}

void RequirePlan( const vkValidationPlan_t &plan, vkValidationRoute_t route, vkValidationCheck_t sync,
		vkValidationCheck_t threads, const char *msg ) {
	Require( plan.route == route && plan.sync == sync && plan.threads == threads, msg );
}

void TestValidationPlan( void ) {
	g_case = "validation_plan";
	const vkValidationCheck_t left = VK_VALIDATION_CHECK_DEFAULT, on = VK_VALIDATION_CHECK_ON;
	Require( !VK_ValidationPlan( 0, true, true ).enabled, "level 0 enables nothing" );
	for ( int level = 1; level <= 3; level++ ) {
		Require( VK_ValidationPlan( level, false, false ).enabled, "every other level enables the layer" );
	}
	RequirePlan( VK_ValidationPlan( 0, true, true ), VK_VALIDATION_ROUTE_NONE, left, left, "level 0 asks for nothing" );
	RequirePlan( VK_ValidationPlan( 1, true, true ), VK_VALIDATION_ROUTE_NONE, left, left, "level 1 leaves the layer alone" );
	RequirePlan( VK_ValidationPlan( 2, true, true ), VK_VALIDATION_ROUTE_SETTINGS, on, left, "level 2 prefers the layer settings" );
	RequirePlan( VK_ValidationPlan( 2, false, true ), VK_VALIDATION_ROUTE_FEATURES, on, left, "level 2 on an older layer" );
	RequirePlan( VK_ValidationPlan( 3, true, false ), VK_VALIDATION_ROUTE_SETTINGS, on, on, "level 3 asks for both" );
	RequirePlan( VK_ValidationPlan( 3, false, true ), VK_VALIDATION_ROUTE_FEATURES, on, left, "the older extension cannot ask for thread checks" );
	// A layer that cannot be asked must never read as one that checked.
	RequirePlan( VK_ValidationPlan( 3, false, false ), VK_VALIDATION_ROUTE_NONE, VK_VALIDATION_CHECK_UNAVAILABLE, left, "no way to ask" );
	Require( std::strcmp( VK_ValidationCheckName( VK_VALIDATION_CHECK_UNAVAILABLE ), "unavailable" ) == 0
			&& std::strcmp( VK_ValidationCheckName( on ), "on" ) == 0 && std::strcmp( VK_ValidationCheckName( left ), "default" ) == 0,
			"the logged states" );
	// These names are also the instance extensions the device start enables.
	Require( std::strcmp( VK_ValidationRouteName( VK_VALIDATION_ROUTE_SETTINGS ), "VK_EXT_layer_settings" ) == 0
			&& std::strcmp( VK_ValidationRouteName( VK_VALIDATION_ROUTE_FEATURES ), "VK_EXT_validation_features" ) == 0,
			"the extension names" );
}

void TestAutomaticHDR( void ) {
	g_case = "automatic_hdr";
	const char *reason = nullptr;
	Require( VK_AutomaticHDROutput( true, true, false, reason ) && std::strcmp( reason, "active" ) == 0, "display on" );
	Require( !VK_AutomaticHDROutput( true, false, false, reason ), "display off" );
	Require( !VK_AutomaticHDROutput( true, false, true, reason ), "a known answer wins over the session" );
	Require( !VK_AutomaticHDROutput( false, false, false, reason )
			&& std::strcmp( reason, "the display's HDR state is unknown" ) == 0, "plain X11" );
	Require( VK_AutomaticHDROutput( false, false, true, reason ), "gamescope" );
}

void TestDisplayWhite( void ) {
	g_case = "display_white";
	using namespace openq4::sdl3;
	Require( std::fabs( DisplayWhiteLevel( VideoDriverKind::Wayland, true, 1.0f ) * 80.0f - 203.0f ) < 0.01f, "Wayland HDR" );
	Require( DisplayWhiteLevel( VideoDriverKind::Wayland, false, 1.0f ) == 1.0f, "Wayland SDR" );
	Require( DisplayWhiteLevel( VideoDriverKind::Wayland, true, 2.0f ) == 2.0f, "a level SDL did measure" );
	Require( DisplayWhiteLevel( VideoDriverKind::Windows, true, 1.0f ) == 1.0f, "Windows keeps the system level" );
	Require( ReportsDisplayHDR( VideoDriverKind::Wayland ) && ReportsDisplayHDR( VideoDriverKind::Windows )
			&& !ReportsDisplayHDR( VideoDriverKind::X11 ), "who reports HDR" );
}

} // namespace

int main() {
	TestValidationPlan();
	TestAutomaticHDR();
	TestDisplayWhite();
	std::printf( "VulkanPlatformPolicyTest: ok\n" );
	return 0;
}
