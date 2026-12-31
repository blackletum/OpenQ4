// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VK_VOLUMETRIC_COMPUTE_H__
#define __VK_VOLUMETRIC_COMPUTE_H__

/*
===============================================================================

	Volumetric lighting (REN-09): the march as one compute dispatch per view.

	vk_PostProcess.cpp decides which lights scatter and packs the same blocks
	for either path. The raster path draws one triangle per light stage into
	the scattering targets; this one takes the blocks as records and marches
	them all in volumetric_march.comp, on the graphics queue between two
	rendering scopes or on the async compute queue (VK-09) while the graphics
	queue shades the view.

	For the compute queue every image the dispatch reads must be shared
	between the queue families: the depth copy and the shadow maps are created
	that way, and so are images loaded for lights.

===============================================================================
*/

// Shared 128-byte push constant block of the interaction/shadow layouts.
typedef struct vkVolumetricPush_s {
	float	fogProjS[ 4 ];
	float	fogProjT[ 4 ];
	float	fogProjQ[ 4 ];
	float	fogFalloffS[ 4 ];
	float	fogPlane[ 4 ];
	float	fogEdgeFade[ 4 ];
	float	flags[ 4 ];			// x: fogExtinction, y: stageHasMatrix
	float	pad0[ 4 ];
} vkVolumetricPush_t;

// shaders/volumetric_inject.glsl VolumetricBlock (set 6).
typedef struct vkVolumetricBlock_s {
	float	clipToWorld[ 16 ];
	float	eye[ 4 ];			// w: light limit
	float	forward[ 4 ];		// w: steps + march offset
	float	targetInfo[ 4 ];	// xy: 1 / scene size, z: divisor, w: 0
	float	params0[ 4 ];		// extinction, scattering (or fog extinction), anisotropy, max distance
	float	lightOrigin[ 4 ];	// xyz origin (or unit dir if parallel), w: 1 local / 0 parallel
	float	projS[ 4 ];
	float	projT[ 4 ];
	float	projQ[ 4 ];
	float	falloffS[ 4 ];
	float	lightColor[ 4 ];
	float	boundsMin[ 4 ];
	float	boundsMax[ 4 ];
} vkVolumetricBlock_t;

// VolumetricShadowBlock (set 7, binding 1)
typedef struct vkVolumetricShadowBlock_s {
	float	row0[ 4 ][ 4 ];
	float	row1[ 4 ][ 4 ];
	float	row2[ 4 ][ 4 ];
	float	row3[ 4 ][ 4 ];
	float	atlasRects[ 4 ][ 4 ];
	float	splitDepths[ 4 ];
	float	depthBias[ 4 ];
	float	info[ 4 ];			// cascade count, union flag, union uv offset
	float	point[ 4 ];			// far, bias, bias against the movers cube
	float	pointOrigin[ 4 ];
} vkVolumetricShadowBlock_t;

static_assert( sizeof( vkVolumetricPush_t ) == 128, "volumetric push block must match the 128-byte push range" );
static_assert( sizeof( vkVolumetricBlock_t ) <= 256, "the volumetric block must fit the set-6 slice" );
static_assert( sizeof( vkVolumetricShadowBlock_t ) <= 512, "the volumetric shadow block must fit the set-7 slice" );

// What volumetric_march.comp declares: marches a view may have, which is what
// its group mask holds, and the maps they may read.
static const uint32_t VK_VOLUMETRIC_MAX_MARCHES = 128u;
static const uint32_t VK_VOLUMETRIC_MAX_SHADOWS = 64u;
static const uint32_t VK_VOLUMETRIC_MAX_MAPS = 160u;
static const uint32_t VK_VOLUMETRIC_MAX_CUBES = 96u;

// volumetric_inject.glsl VolumetricMarchRecord and VolumetricShadowRecord
typedef struct vkVolumetricMarchGpu_s {
	vkVolumetricBlock_t	block;
	vkVolumetricPush_t	fog;
	int32_t				rect[ 4 ];		// first and last target texel
	uint32_t			refs[ 4 ];		// light image, falloff image, shadow record, shadow kind
} vkVolumetricMarchGpu_t;

typedef struct vkVolumetricShadowGpu_s {
	vkVolumetricShadowBlock_t block;
	uint32_t			maps[ 4 ];		// projected map or static cube, movers cube
} vkVolumetricShadowGpu_t;

static_assert( sizeof( vkVolumetricMarchGpu_t ) == 416 && sizeof( vkVolumetricShadowGpu_t ) == 416,
	"the volumetric records must match their std430 structures" );

enum {
	VK_VOLUMETRIC_TARGET_HAZE = 1,
	VK_VOLUMETRIC_TARGET_FOG = 2
};

struct vkShadowPassSampleResources_s;

// r_vkVolumetricCompute, and a device that can index the maps' arrays
bool			VK_VolumetricCompute_Available( void );
void			VK_VolumetricCompute_BeginFrame( int slot );
void			VK_VolumetricCompute_Shutdown( void );

// One view: Begin, its shadow records and marches, then Dispatch. A false from
// any of them means that the raster path has to draw the view.
bool			VK_VolumetricCompute_BeginView( void );
// movers is the second cube of a split point light, else NULL. Returns the
// record's number or -1.
int				VK_VolumetricCompute_AddShadow( const vkVolumetricShadowBlock_t &block,
					const struct vkShadowPassSampleResources_s &map, const struct vkShadowPassSampleResources_s *movers );
bool			VK_VolumetricCompute_AddMarch( const vkVolumetricBlock_t &block, const vkVolumetricPush_t &fog,
					const int rect[ 4 ], idImage *light, idImage *falloff, uint32_t shadowKind, int shadow );
// pool: the target pool slot (volumetricTargetPool_t) whose images to write.
// asyncValue gets the ssaoTimeline value to wait for, or 0 when the graphics
// queue did the work; async only asks for the compute queue.
bool			VK_VolumetricCompute_Dispatch( idImage *depth, const float depthRow[ 4 ], int targetWidth, int targetHeight,
					int pool, int targets, bool async, uint64_t &asyncValue );
// A target of the last dispatch as the composite binds it.
VkDescriptorSet	VK_VolumetricCompute_TargetSet( int target );
void			VK_VolumetricCompute_PrintInfo( bool reset );

#endif /* !__VK_VOLUMETRIC_COMPUTE_H__ */
