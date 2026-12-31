// Copyright (C) 2026 DarkMatter Productions
#ifndef OPENQ4_SURFACE_BUFFER_H
#define OPENQ4_SURFACE_BUFFER_H

// The opt-in surface buffer (REN-23): view-space bump normal, roughness and
// metalness of every opaque surface, drawn right after a main view's depth
// prepass. SurfaceBufferCore.h describes the texel; docs/dev/surface-buffer.md
// the passes and how to add a consumer. Include after tr_local.h.

#include "SurfaceBufferCore.h"

extern idCVar r_surfaceBuffer;			// allow the buffer; it exists only while a consumer asks
extern idCVar r_surfaceBufferMerge;		// Vulkan: fill it inside the depth prepass; OpenGL: build the depth levels in one dispatch
extern idCVar r_surfaceBufferDebug;		// show one of its inputs
extern idCVar r_gtaoDepthMips;			// march the prefiltered depth levels
extern idCVar r_gtaoBentNormals;		// how far ambient lookups follow the bent normal, 0 off
extern idCVar r_gtaoTemporal;			// accumulate GTAO over frames
extern idCVar r_screenReflectionResolution;		// 1 full, 2 half size rays
extern idCVar r_screenReflectionMaxRoughness;	// from here on nothing reflects
extern idCVar r_screenReflectionTemporal;		// accumulate reflections over frames
extern idCVar r_glassRoomCubes;				// the room's baked cube on glass, also without reflections
extern idCVar r_screenReflectionRoomCubes;		// rays that find nothing read the room's baked cube

// The surfaceConsumer_t bits that ask for the buffer in this view. A new
// consumer adds its test here and nowhere else.
int			R_SurfaceBuffer_Consumers( const viewDef_t *viewDef );
// surfaceDecline_t: why this view draws without the buffer, before any
// backend limit. Everything falls back to what the renderer does without it.
int			R_SurfaceBuffer_Decline( const viewDef_t *viewDef );

// One draw of a surface into the buffer.
typedef struct surfaceBufferDraw_s {
	idImage *	bump;
	idImage *	specular;			// or the packed / roughness map
	idImage *	alpha;
	idImage *	blendBump;
	idImage *	blendSpecular;
	idImage *	metallic;
	openq4::surface_buffer::surfaceBlock_t block;
} surfaceBufferDraw_t;

// Whether the depth prepass draws this surface.
bool		R_SurfaceBuffer_InPrepass( const drawSurf_t *surf );
// Whether the buffer also holds it: not sky, a GUI, a subview or an effect.
bool		R_SurfaceBuffer_Draws( const drawSurf_t *surf );
// The material of a draw. nativePBR: the backend lights the surface with its
// PBR owner, so its PBR maps apply. A surface the buffer does not hold gets
// kind SURFACE_KIND_NONE, which only hides what is behind it.
void		R_SurfaceBuffer_Material( const drawSurf_t *surf, bool nativePBR, surfaceBufferDraw_t &draw );
// The next alpha-tested stage from `stage` on whose coverage the prepass drew,
// written into the draw. SURFACE_ALPHA_SOLID when no stage in effect tests
// alpha: the prepass drew the surface whole. SURFACE_ALPHA_EMPTY when those
// that do are invisible: it drew nothing. pbrAlbedo replaces the stage's image
// where the prepass masked with it; inclusive: that mask keeps the reference
// value itself.
static const int SURFACE_ALPHA_SOLID = -1;
static const int SURFACE_ALPHA_EMPTY = -2;
int			R_SurfaceBuffer_AlphaStage( const drawSurf_t *surf, int stage, idImage *pbrAlbedo, bool inclusive,
				surfaceBufferDraw_t &draw );
// The polygon offset the prepass drew the surface with, or its alpha-tested
// stage (-1 for none); false when it had none.
bool		R_SurfaceBuffer_PolygonOffset( const drawSurf_t *surf, int stage, float &units );

// Call once per view that has the buffer, before its first
// R_SurfaceBuffer_Material: finds which entities moved since the last one.
void		R_SurfaceBuffer_BeginView( const viewDef_t *viewDef, int frame );

// The uniforms of every occlusion pass except the two each owner fills for its
// own images (sourceInfo.xyz) and per pass (filterInfo).
void		R_SurfaceBuffer_OcclusionBlock( const viewDef_t *viewDef, int viewWidth, int viewHeight,
				openq4::surface_buffer::occlusionBlock_t &block );
// Levels of the depth pyramid the view's consumers march, at most available.
int			R_SurfaceBuffer_DepthLevels( int consumers, const openq4::surface_buffer::occlusionBlock_t &block, int available );
// Size of the occlusion target.
void		R_SurfaceBuffer_OcclusionExtent( int viewWidth, int viewHeight, int &width, int &height );

// The same for the reflection passes: an owner fills sourceInfo.xyz, sceneInfo,
// march[2], frameInfo[3] and passInfo.
void		R_SurfaceBuffer_ReflectionBlock( const viewDef_t *viewDef, int viewWidth, int viewHeight,
				openq4::surface_buffer::reflectionBlock_t &block );
void		R_SurfaceBuffer_ReflectionExtent( int viewWidth, int viewHeight, int &width, int &height );

// The baked cube of the room a main view stands in, for rays that leave the
// screen and for glass. The front end selects it (viewDef_t::roomCube): it can
// load an image. bakeRoomCubes writes them.
void		R_SurfaceBuffer_SelectRoomCube( viewDef_t *viewDef );
// Where an area's cube is captured from. False when the area holds no point.
bool		R_SurfaceBuffer_RoomCubePoint( const idRenderWorldLocal *world, int area, idVec3 &point );
void		R_SurfaceBuffer_RoomCubeName( const idRenderWorldLocal *world, int area, idStr &name );
// Forgets which rooms have a cube: after a bake, and at a map change.
void		R_SurfaceBuffer_ForgetRoomCubes( void );
// The cube a reflecting stage of the view draws with: its own, or the room's.
idImage *	R_SurfaceBuffer_StageCube( const viewDef_t *viewDef, const textureStage_t *texture, idImage *image );
// True when that cube is to be looked up where the reflection leaves the room
// (viewDef_t::glassCubeBounds) rather than by its direction alone.
bool		R_SurfaceBuffer_StageParallax( const viewDef_t *viewDef, const textureStage_t *texture );

// The histories a view keeps, one of each per viewDef_t::temporalHistorySlot.
// Begin fills frameInfo.yz, reproject and previousProjection of the block and
// tells whether last frame's textures (generation: a number the owner changes
// when it creates them) may be read; End records this frame.
static const int SURFACE_HISTORY_SLOTS = 2;
enum surfaceHistory_t {
	SURFACE_HISTORY_OCCLUSION,
	SURFACE_HISTORY_REFLECTION,
	SURFACE_HISTORY_COUNT
};
const char *R_SurfaceBuffer_HistoryDecline( const viewDef_t *viewDef, int history );	// NULL when the view keeps one
bool		R_SurfaceBuffer_BeginHistory( const viewDef_t *viewDef, int frame, int generation,
				openq4::surface_buffer::occlusionBlock_t &block );
bool		R_SurfaceBuffer_BeginHistory( const viewDef_t *viewDef, int frame, int generation,
				openq4::surface_buffer::reflectionBlock_t &block );
void		R_SurfaceBuffer_EndHistory( const viewDef_t *viewDef, int frame, int generation,
				const openq4::surface_buffer::occlusionBlock_t &block );
void		R_SurfaceBuffer_EndHistory( const viewDef_t *viewDef, int frame, int generation,
				const openq4::surface_buffer::reflectionBlock_t &block );
void		R_SurfaceBuffer_ResetHistory( void );

// The images both owners draw into. They exist only while the buffer is used.
typedef struct surfaceBufferTarget_s {
	idImage *			image;
	idRenderTexture *	target;
} surfaceBufferTarget_t;

// A target of two images: what a pass found, and what the next one needs to
// know about it.
typedef struct surfaceBufferPair_s {
	idImage *			images[2];
	idRenderTexture *	target;
} surfaceBufferPair_t;

typedef struct surfaceHistoryImages_s {
	surfaceBufferPair_t	frames[SURFACE_HISTORY_SLOTS][2];	// ping-pong
	int					write[SURFACE_HISTORY_SLOTS];
	int					generation;			// changes whenever an image is made anew
} surfaceHistoryImages_t;

typedef struct surfaceBufferImages_s {
	surfaceBufferTarget_t surface;				// its target is made for one depth image
	idImage *			ownDepth;
	const idImage *		boundDepth;
	surfaceBufferTarget_t occlusion;
	surfaceBufferTarget_t filter;
	surfaceBufferPair_t	reflection;				// color, and hit distance with its surface
	surfaceBufferTarget_t reflectionFilter[2];
	surfaceHistoryImages_t history[SURFACE_HISTORY_COUNT];
	bool				allocated;
} surfaceBufferImages_t;

bool		R_SurfaceBuffer_EnsureTarget( surfaceBufferImages_t &images, surfaceBufferTarget_t &target, const char *name, int width, int height );
// The surface image over sceneDepth, or with NULL over a depth of its own.
bool		R_SurfaceBuffer_EnsureSurface( surfaceBufferImages_t &images, idImage *sceneDepth, int width, int height );
// The surface image alone, for an owner that binds it beside attachments no
// render texture describes; a depth of its own is no longer needed then.
bool		R_SurfaceBuffer_EnsureSurfaceImage( surfaceBufferImages_t &images, int width, int height );
bool		R_SurfaceBuffer_EnsureHistory( surfaceBufferImages_t &images, int history, int slot, int width, int height );
void		R_SurfaceBuffer_FreeHistory( surfaceBufferImages_t &images, int history );
bool		R_SurfaceBuffer_EnsureReflection( surfaceBufferImages_t &images, int width, int height );
void		R_SurfaceBuffer_FreeReflection( surfaceBufferImages_t &images );
// What none of these surfaceConsumer_t draws with.
void		R_SurfaceBuffer_FreeUnused( surfaceBufferImages_t &images, int consumers );
void		R_SurfaceBuffer_FreeImages( surfaceBufferImages_t &images );
// The same once the image manager may have deleted the images.
void		R_SurfaceBuffer_ForgetImages( surfaceBufferImages_t &images );

// What surfaceBufferInfo prints.
typedef struct surfaceBufferStatus_s {
	const char *backend;
	int			decline;			// surfaceDecline_t
	int			consumers;
	int			targetWidth, targetHeight;
	int			viewWidth, viewHeight;
	int			surfaces;			// drawn into the buffer
	int			moving;
	int			nativePBR;
	int			authoredPBR;		// of those, not automatic: they take occlusion while they are lit
	bool		merged;				// filled inside the depth prepass
	bool		ownDepth;			// tested against its own depth, not the scene's
	bool		occlusion;			// GTAO read it
	bool		bent;				// ambient lookups follow its bent normals
	int			occlusionWidth, occlusionHeight;
	int			depthLevels;
	bool		levelsDispatched;	// built in one compute dispatch, not drawn one by one
	const char *history;			// "on", "started", "off" or why not
	bool		reflection;			// drawn over the lit view
	int			reflectionWidth, reflectionHeight;
	const char *reflectionHistory;
	bool		roomCube;
	size_t		bytes;
} surfaceBufferStatus_t;

void		R_SurfaceBuffer_Report( const surfaceBufferStatus_t &status );
// Fills status.bytes for the images the view's passes keep.
void		R_SurfaceBuffer_CountBytes( const surfaceBufferImages_t &images, surfaceBufferStatus_t &status );
void		R_SurfaceBuffer_Info_f( const idCmdArgs &args );

// What a pass outside the owner reads. The view starts at originX, originY,
// counted from the bottom row, which is the image's last one with topDown.
typedef struct surfaceBufferView_s {
	idImage *	surface;			// SurfaceBufferCore.h texel
	bool		topDown;			// Vulkan, where the scene draws like the window
	int			originX, originY;
	int			viewWidth, viewHeight;
	int			targetWidth, targetHeight;
} surfaceBufferView_t;

// ---- the OpenGL owner, draw_surfacebuffer.cpp; Vulkan's is vk_SurfaceBuffer.h

bool		RB_SurfaceBuffer_Get( const viewDef_t *viewDef, surfaceBufferView_t &out );
unsigned int RB_SurfaceBuffer_LinearDepth( const viewDef_t *viewDef, int &levels );	// R32F view depth, -1 for none; 0 when not built
// The view's reflections over its lit opaque scene; false leaves them to the
// presentation tail (r_rendererSSR without the buffer).
bool		RB_SurfaceBuffer_DrawReflections( void );
bool		RB_SurfaceBuffer_DrewReflections( const viewDef_t *viewDef );
void		RB_SurfaceBuffer_Shutdown( void );

#endif
