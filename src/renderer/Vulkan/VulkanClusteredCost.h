// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VULKAN_CLUSTERED_COST_H__
#define __VULKAN_CLUSTERED_COST_H__

// What clustered lighting costs against the classic pass, for r_vkClusteredForwardPlus 1.
// Pure arithmetic on numbers it is given, so one history always leads to the
// same decisions; tools/tests/native/VulkanClusteredLightingTest.cpp covers it.

/*
===============================================================================

	Costs are counted in pixels: one unit is what the classic pass spends on
	one pixel of one light on one surface.

	The classic pass shades a surface once per light, each time inside that
	light's rectangle and only on the triangles the light reaches. The clustered
	pass shades it once, inside the union of those rectangles, and adds every
	light in a loop. One draw therefore saves where lights overlap, and loses
	where they do not.

===============================================================================
*/

struct vkClusteredCostModel_t {
	float	surfacePixel;	// clustered: a pixel of the surface, before any light
	float	lightPixel;		// clustered: one light on one pixel
	float	draw;			// either pass: one draw call
	float	view;			// clustered: binning, uploads and set-up of a view
};

// Starting values, not measured: they have to be fitted before mode 1 is used.
static const vkClusteredCostModel_t VK_CLUSTERED_COST_MODEL = { 0.75f, 0.5f, 400.0f, 60000.0f };

struct vkClusteredSurfaceCost_t {
	float	litPixels = 0.0f;	// the surface's rectangle where any light reaches it
	float	linkPixels = 0.0f;	// the sum over its lights of rectangle times share of triangles
	float	loopPixels = 0.0f;	// the sum over its lights of rectangle alone
	int		links = 0;
};

// Pixels saved by drawing the surface once for all its lights; negative when
// one draw per light is cheaper.
static inline float VK_Clustered_SurfaceSaving( const vkClusteredCostModel_t &model,
		const vkClusteredSurfaceCost_t &s ) {
	const float classic = s.linkPixels + model.draw * static_cast<float>( s.links );
	const float clustered = s.litPixels * model.surfacePixel + s.loopPixels * model.lightPixel + model.draw;
	return classic - clustered;
}

/*
====================
vkClusteredGovernor_t

Decides for a view that comes back every frame. Changing over asks for a clear
profit and going back for a loss, each held for a while, so that a camera at
the border between two rooms does not switch back and forth.
====================
*/
class vkClusteredGovernor_t {
public:
	static constexpr int	HOLD_FRAMES = 24;
	static constexpr float	START_PROFIT = 1.5f;

	void	Reset( void ) { *this = vkClusteredGovernor_t(); }
	bool	Running( void ) const { return running; }

	// Once per frame with the estimate for it; returns whether to cluster it.
	bool	Frame( float cost, float saving ) {
		const bool wanted = running ? saving >= cost : saving >= cost * START_PROFIT;
		if ( !started ) {
			// Nothing to go back and forth between yet.
			started = true;
			running = wanted;
			return running;
		}
		held = wanted == running ? 0 : held + 1;
		if ( held >= HOLD_FRAMES ) {
			running = wanted;
			held = 0;
		}
		return running;
	}

private:
	bool	started = false;
	bool	running = false;
	int		held = 0;
};

#endif /* !__VULKAN_CLUSTERED_COST_H__ */
