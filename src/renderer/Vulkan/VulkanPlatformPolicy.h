// Copyright (C) 2026 DarkMatter Productions
#ifndef __VULKAN_PLATFORM_POLICY_H__
#define __VULKAN_PLATFORM_POLICY_H__

/*
Decisions the Vulkan renderer takes from what the machine around it offers
(VulkanDevice.cpp). They use no Vulkan or engine type, so
tools/tests/native/VulkanPlatformPolicyTest.cpp covers cases this kind of
machine cannot show: an older validation layer, a gamescope session.
*/

/*
r_vkValidation: 0 off, 1 what the Khronos layer checks on its own, 2 also
synchronization, 3 also thread safety by request. The layer leaves
synchronization checks off, and only its settings say whether they ran, so the
device start reports what was asked for and what the layer could take.
*/
typedef enum {
	VK_VALIDATION_ROUTE_NONE = 0,		// nothing beyond enabling the layer
	VK_VALIDATION_ROUTE_SETTINGS,		// VK_EXT_layer_settings
	VK_VALIDATION_ROUTE_FEATURES		// VK_EXT_validation_features, before layer 1.4
} vkValidationRoute_t;

typedef enum {
	VK_VALIDATION_CHECK_DEFAULT = 0,	// left to the layer
	VK_VALIDATION_CHECK_ON,				// requested through the route
	VK_VALIDATION_CHECK_UNAVAILABLE		// wanted, but the layer has no way to ask
} vkValidationCheck_t;

typedef struct vkValidationPlan_s {
	bool				enabled;
	vkValidationRoute_t	route;
	vkValidationCheck_t	sync;
	vkValidationCheck_t	threads;
} vkValidationPlan_t;

inline vkValidationPlan_t VK_ValidationPlan( int level, bool layerSettings, bool validationFeatures ) {
	vkValidationPlan_t plan;
	plan.enabled = level > 0;
	plan.route = VK_VALIDATION_ROUTE_NONE;
	plan.sync = VK_VALIDATION_CHECK_DEFAULT;
	plan.threads = VK_VALIDATION_CHECK_DEFAULT;
	if ( level < 2 ) {
		return plan;
	}
	if ( layerSettings ) {
		plan.route = VK_VALIDATION_ROUTE_SETTINGS;
	} else if ( validationFeatures ) {
		plan.route = VK_VALIDATION_ROUTE_FEATURES;
	}
	plan.sync = plan.route != VK_VALIDATION_ROUTE_NONE ? VK_VALIDATION_CHECK_ON : VK_VALIDATION_CHECK_UNAVAILABLE;
	if ( level >= 3 && plan.route == VK_VALIDATION_ROUTE_SETTINGS ) {
		// The older extension can only turn thread checks off; the layer has them on.
		plan.threads = VK_VALIDATION_CHECK_ON;
	}
	return plan;
}

inline const char *VK_ValidationCheckName( vkValidationCheck_t check ) {
	switch ( check ) {
		case VK_VALIDATION_CHECK_ON: return "on";
		case VK_VALIDATION_CHECK_UNAVAILABLE: return "unavailable";
		case VK_VALIDATION_CHECK_DEFAULT:
		default: return "default";
	}
}

inline const char *VK_ValidationRouteName( vkValidationRoute_t route ) {
	switch ( route ) {
		case VK_VALIDATION_ROUTE_SETTINGS: return "VK_EXT_layer_settings";
		case VK_VALIDATION_ROUTE_FEATURES: return "VK_EXT_validation_features";
		case VK_VALIDATION_ROUTE_NONE:
		default: return "none";
	}
}

/*
Automatic HDR output (r_hdrOutput 1) once the surface lists an HDR format: it
follows the display. Where the window system cannot say what the display does
(X11), a listed format proves nothing, except in a gamescope session: its layer
adds HDR formats to X11 surfaces only while gamescope itself outputs HDR.
*/
inline bool VK_AutomaticHDROutput( bool displayKnown, bool displayOn, bool gamescopeSession, const char *&reason ) {
	if ( displayKnown ) {
		reason = displayOn ? "active" : "the display is not in HDR mode";
		return displayOn;
	}
	reason = gamescopeSession ? "active (gamescope surface; display levels unknown)" : "the display's HDR state is unknown";
	return gamescopeSession;
}

#endif /* !__VULKAN_PLATFORM_POLICY_H__ */
