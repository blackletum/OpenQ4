// Copyright (C) 2026 DarkMatter Productions
//
// The surface buffer (REN-23) and the occlusion drawn from it, OpenGL backend.
//
// RB_STD_DrawView hands the view here right after its depth fill. The opaque
// surfaces draw again into an RGBA16F target over the scene's own depth,
// writing where they are the visible surface; GTAO and its bent normals then
// come out as the occlusion field RB_PrepareSSAOIndirectField would have
// drawn, so everything after it (the classic factor, native PBR's indirect
// light) stays as it is. Once the opaque scene is lit, its reflections are
// traced through the same buffer and laid over it. A view this owner declines
// is drawn exactly as without it.

#include "tr_local.h"
#include "RendererCaps.h"
#include "GLStateCache.h"
#include "draw_pbr.h"
#include "SurfaceBuffer.h"

#include <cstring>
#include <string>

using namespace openq4::surface_buffer;

// draw_common.cpp
bool	RB_SurfaceBufferHost_LinkProgram( const char *name, const char *defines, GLhandleARB &program, GLhandleARB &vertexShader, GLhandleARB &fragmentShader );
bool	RB_SurfaceBufferHost_DrawCaches( const drawSurf_t *surf );
void	RB_SurfaceBufferHost_BeginFullscreen( int width, int height );
void	RB_SurfaceBufferHost_DrawFullscreen( void );
void	RB_SurfaceBufferHost_EndFullscreen( void );
void	RB_SurfaceBufferHost_RestoreView( idRenderTexture *sceneTarget );
bool	RB_SurfaceBufferHost_Depths( int viewWidth, int viewHeight, idImage *&world, idImage *&finished, idImage *&classic );
idRenderTexture *RB_SurfaceBufferHost_FieldTarget( int width, int height );
void	RB_SurfaceBufferHost_PublishField( int width, int height, bool bent );
idImage *RB_SurfaceBufferHost_FieldImage( void );
void	RB_SurfaceBufferHost_ReleaseField( void );
idImage *RB_SurfaceBufferHost_CopyScene( int viewWidth, int viewHeight );
idImage *RB_ActiveDecalSurfaceMaskImage( const viewDef_t *viewDef );

enum rbSurfaceProgramIndex_t {
	RB_SURFACE_PROGRAM_FILL,
	RB_SURFACE_PROGRAM_LINEAR,
	RB_SURFACE_PROGRAM_MIP,
	RB_SURFACE_PROGRAM_OCCLUSION,
	RB_SURFACE_PROGRAM_TEMPORAL,
	RB_SURFACE_PROGRAM_FILTER,
	RB_SURFACE_PROGRAM_FIELD,
	RB_SURFACE_PROGRAM_DEBUG,
	RB_SURFACE_PROGRAM_TRACE,
	RB_SURFACE_PROGRAM_REFLECTION_TEMPORAL,
	RB_SURFACE_PROGRAM_REFLECTION_FILTER,
	RB_SURFACE_PROGRAM_REFLECTION_COMPOSITE,
	RB_SURFACE_PROGRAM_COUNT
};

static const int RB_SURFACE_MAX_UNIFORMS = 16;

typedef struct rbSurfaceProgram_s {
	GLhandleARB		program;
	GLhandleARB		vertexShader;
	GLhandleARB		fragmentShader;
	int				generation;
	bool			failed;
	GLint			uniforms[RB_SURFACE_MAX_UNIFORMS];
} rbSurfaceProgram_t;

// One per vec4 of the shared blocks, in their order.
static const char *const rbSurfaceUniformNames[] = {
	"bumpMatrixS", "bumpMatrixT", "blendBumpMatrixS", "blendBumpMatrixT", "specularMatrixS", "specularMatrixT",
	"alphaMatrixS", "alphaMatrixT", "normalInfo", "response", "specularColor", "layerInfo", "alphaInfo"
};
static const char *const rbOcclusionUniformNames[] = {
	"projection", "depthInfo", "params", "viewInfo", "sourceInfo", "bentInfo", "frameInfo", "filterInfo",
	"viewToWorld0", "viewToWorld1", "viewToWorld2", "reproject0", "reproject1", "reproject2", "previousProjection"
};
static const char *const rbReflectionUniformNames[] = {
	"projection", "viewInfo", "sourceInfo", "sceneInfo", "march", "material", "frameInfo", "passInfo",
	"viewToWorld0", "viewToWorld1", "viewToWorld2", "reproject0", "reproject1", "reproject2", "previousProjection"
};
static_assert( sizeof( rbSurfaceUniformNames ) / sizeof( rbSurfaceUniformNames[0] ) * 16 == sizeof( surfaceBlock_t ), "one name per row of the surface block" );
static_assert( sizeof( rbOcclusionUniformNames ) / sizeof( rbOcclusionUniformNames[0] ) * 16 == sizeof( occlusionBlock_t ), "one name per row of the occlusion block" );
static_assert( sizeof( rbReflectionUniformNames ) / sizeof( rbReflectionUniformNames[0] ) * 16 == sizeof( reflectionBlock_t ), "one name per row of the reflection block" );

// Texture units of surface_ao.fs, by sampler.
enum rbOcclusionUnit_t {
	RB_UNIT_LINEAR_DEPTH,
	RB_UNIT_SURFACE,
	RB_UNIT_FINAL_DEPTH,
	RB_UNIT_OCCLUSION,
	RB_UNIT_HISTORY,
	RB_UNIT_HISTORY_INFO,
	RB_UNIT_WORLD_DEPTH,
	RB_UNIT_CLASSIC_DEPTH,
	RB_UNIT_COUNT
};
static const char *const rbOcclusionSamplers[RB_UNIT_COUNT] = {
	"LinearDepth", "SurfaceMap", "FinalDepth", "Occlusion", "History", "HistoryInfo", "WorldDepth", "ClassicDepth"
};
static const char *const rbSurfaceSamplers[] = {
	"BumpMap", "SpecularMap", "AlphaMap", "BlendBumpMap", "BlendSpecularMap", "MetallicMap"
};

// Texture units of surface_ssr.fs. No pass reads two samplers of one unit.
enum rbReflectionUnit_t {
	RB_REFLECTION_UNIT_SCENE = 2,		// or the history
	RB_REFLECTION_UNIT_COLOR,			// or the room cube
	RB_REFLECTION_UNIT_INFO,
	RB_REFLECTION_UNIT_DECALS,			// or the history's info
	RB_REFLECTION_UNIT_COUNT
};
static const struct {
	const char *	name;
	int				unit;
} rbReflectionSamplers[] = {
	{ "LinearDepth", RB_UNIT_LINEAR_DEPTH }, { "SurfaceMap", RB_UNIT_SURFACE }, { "SceneColor", RB_REFLECTION_UNIT_SCENE },
	{ "History", RB_REFLECTION_UNIT_SCENE }, { "RoomCube", RB_REFLECTION_UNIT_COLOR }, { "Reflection", RB_REFLECTION_UNIT_COLOR },
	{ "ReflectionInfo", RB_REFLECTION_UNIT_INFO }, { "DecalMask", RB_REFLECTION_UNIT_DECALS }, { "HistoryInfo", RB_REFLECTION_UNIT_DECALS }
};

typedef struct rbSurfaceState_s {
	rbSurfaceProgram_t	programs[RB_SURFACE_PROGRAM_COUNT];
	surfaceBufferImages_t images;
	GLuint				depthTexture;		// R32F, SURFACE_DEPTH_MIPS + 1 levels
	GLuint				depthTarget;		// draws one level at a time
	int					depthWidth;
	int					depthHeight;
	int					generation;			// tr.glContextGeneration of the objects above

	// The view the buffer was last drawn for.
	const viewDef_t *	view;
	int					frame;
	int					depthLevels;
	bool				linearDepth;
	surfaceBufferView_t	current;
	occlusionBlock_t	block;
	reflectionBlock_t	reflection;
	const viewDef_t *	reflectionView;		// whose reflections were drawn, in reflectionFrame
	int					reflectionFrame;
	surfaceBufferStatus_t status;
} rbSurfaceState_t;

static rbSurfaceState_t	rbSurface;

// The compute program that builds every depth level at once.
typedef struct rbDepthLevelsProgram_s {
	GLuint				program;
	int					generation;
	bool				tried;
	GLint				view;
	GLint				depthInfo;
} rbDepthLevelsProgram_t;

static rbDepthLevelsProgram_t rbDepthLevelsProgram;

/*
===============================================================================

Resources

===============================================================================
*/

static void RB_SurfaceBuffer_FreeDepthPyramid( bool contextLive ) {
	if ( contextLive ) {
		if ( rbSurface.depthTarget != 0 ) {
			glDeleteFramebuffers( 1, &rbSurface.depthTarget );
		}
		if ( rbSurface.depthTexture != 0 ) {
			glDeleteTextures( 1, &rbSurface.depthTexture );
		}
		// The deleted name can come back for another image.
		R_GLStateCache().InvalidateAll( "surface buffer depth pyramid freed" );
	}
	rbSurface.depthTarget = 0;
	rbSurface.depthTexture = 0;
	rbSurface.depthWidth = rbSurface.depthHeight = 0;
}

// Every image, so the buffer costs nothing while no effect uses it.
static void RB_SurfaceBuffer_FreeImages( void ) {
	if ( rbSurface.images.allocated || rbSurface.depthTexture != 0 ) {
		R_SurfaceBuffer_FreeImages( rbSurface.images );
		RB_SurfaceBuffer_FreeDepthPyramid( glConfig.isInitialized && rbSurface.generation == tr.glContextGeneration );
		R_SurfaceBuffer_ResetHistory();
	}
	rbSurface.view = NULL;
}

void RB_SurfaceBuffer_Shutdown( void ) {
	RB_SurfaceBuffer_FreeImages();
	R_SurfaceBuffer_ForgetRoomCubes();
	const bool contextLive = glConfig.isInitialized;
	for ( int i = 0; i < RB_SURFACE_PROGRAM_COUNT; i++ ) {
		rbSurfaceProgram_t &program = rbSurface.programs[i];
		if ( program.program != 0 && contextLive && program.generation == tr.glContextGeneration ) {
			glDetachObjectARB( program.program, program.vertexShader );
			glDetachObjectARB( program.program, program.fragmentShader );
			glDeleteObjectARB( program.vertexShader );
			glDeleteObjectARB( program.fragmentShader );
			glDeleteObjectARB( program.program );
		}
		memset( &program, 0, sizeof( program ) );
	}
	if ( rbDepthLevelsProgram.program != 0 && contextLive && rbDepthLevelsProgram.generation == tr.glContextGeneration ) {
		glDeleteProgram( rbDepthLevelsProgram.program );
	}
	memset( &rbDepthLevelsProgram, 0, sizeof( rbDepthLevelsProgram ) );
}

static const rbSurfaceProgram_t *RB_SurfaceBuffer_Program( int index ) {
	rbSurfaceProgram_t &program = rbSurface.programs[index];
	if ( program.generation == tr.glContextGeneration && ( program.program != 0 || program.failed ) ) {
		return program.failed ? NULL : &program;
	}
	memset( &program, 0, sizeof( program ) );
	program.generation = tr.glContextGeneration;
	const bool fill = index == RB_SURFACE_PROGRAM_FILL;
	const bool reflection = index >= RB_SURFACE_PROGRAM_TRACE;
	const char *defines = fill ? NULL : reflection ? va( "#define SURFACE_SSR_MODE %d\n", index - RB_SURFACE_PROGRAM_TRACE )
		: va( "#define SURFACE_AO_MODE %d\n", index - RB_SURFACE_PROGRAM_LINEAR );
	if ( !RB_SurfaceBufferHost_LinkProgram( fill ? "surface_buffer" : reflection ? "surface_ssr" : "surface_ao", defines,
			program.program, program.vertexShader, program.fragmentShader ) ) {
		program.failed = true;
		return NULL;
	}
	glUseProgramObjectARB( program.program );
	const int samplerCount = static_cast<int>( fill ? sizeof( rbSurfaceSamplers ) / sizeof( rbSurfaceSamplers[0] )
		: reflection ? sizeof( rbReflectionSamplers ) / sizeof( rbReflectionSamplers[0] ) : RB_UNIT_COUNT );
	for ( int i = 0; i < samplerCount; i++ ) {
		const char *sampler = fill ? rbSurfaceSamplers[i] : reflection ? rbReflectionSamplers[i].name : rbOcclusionSamplers[i];
		const GLint location = glGetUniformLocationARB( program.program, sampler );
		if ( location >= 0 ) {
			glUniform1iARB( location, reflection ? rbReflectionSamplers[i].unit : i );
		}
	}
	const char *const *names = fill ? rbSurfaceUniformNames : reflection ? rbReflectionUniformNames : rbOcclusionUniformNames;
	const int count = static_cast<int>( fill ? sizeof( rbSurfaceUniformNames ) / sizeof( rbSurfaceUniformNames[0] )
		: reflection ? sizeof( rbReflectionUniformNames ) / sizeof( rbReflectionUniformNames[0] )
		: sizeof( rbOcclusionUniformNames ) / sizeof( rbOcclusionUniformNames[0] ) );
	for ( int i = 0; i < count; i++ ) {
		program.uniforms[i] = glGetUniformLocationARB( program.program, names[i] );
	}
	glUseProgramObjectARB( 0 );
	return &program;
}

static void RB_SurfaceBuffer_Upload( const rbSurfaceProgram_t *program, const float *rows, size_t bytes ) {
	const int count = static_cast<int>( bytes / ( 4 * sizeof( float ) ) );
	for ( int i = 0; i < count; i++ ) {
		if ( program->uniforms[i] >= 0 ) {
			glUniform4fvARB( program->uniforms[i], 1, rows + i * 4 );
		}
	}
}

static void RB_SurfaceBuffer_DepthLevels( int base, int last ) {
	GL_SelectTexture( RB_UNIT_LINEAR_DEPTH );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, last );
}

// The coarser levels need immutable storage: a level of a mutable texture can
// only be drawn while the sampled range holds it, which would be a feedback
// loop. Without it every sample reads the full-size depth.
static int RB_SurfaceBuffer_AllocatedLevels( void ) {
	return glConfig.backendCaps.hasTextureStorage && glTexStorage2D != NULL ? SURFACE_DEPTH_MIPS : 0;
}

// The levels of SURFACE_AO_LINEAR and SURFACE_AO_MIP in one dispatch, the
// counterpart of Vulkan/shaders/surface_depth.comp: each 8x8 group reduces a
// 16x16 block of view pixels to one texel of the coarsest level.
static_assert( RB_UNIT_WORLD_DEPTH == 6 && SURFACE_DEPTH_MIPS == 4, "the program below reads the world depth from unit 6 and writes five levels" );
static const char *const rbDepthLevelsSource = R"(#version 430
layout( local_size_x = 8, local_size_y = 8 ) in;

layout( binding = 6 ) uniform sampler2D WorldDepth;
layout( binding = 0, r32f ) uniform writeonly image2D Levels[5];

uniform ivec4 view;		// view size, levels above 0
uniform vec4 depthInfo;	// as occlusionBlock_t::depthInfo; z: occlusion radius

const float kMaxDepth = 60000.0;

shared float groupDepth[64];

float LinearizeDepth( float depth ) {
	if ( depth >= 0.99999 ) {
		return -1.0;
	}
	float denom = depth + depthInfo.x;
	if ( abs( denom ) < 0.000005 ) {
		denom = denom < 0.0 ? -0.000005 : 0.000005;
	}
	float viewDepth = -depthInfo.y / denom;
	return viewDepth > 0.0 ? min( viewDepth, kMaxDepth ) : -1.0;
}

float FilterDepthBlock( vec4 depths, float radius ) {
	bvec4 drawn = greaterThanEqual( depths, vec4( 0.0 ) );
	vec4 present = vec4( drawn );
	// Selected, not computed: arithmetic beside 1.0e30, which a compiler may
	// reorder, loses the depth.
	vec4 candidates = mix( vec4( 1.0e30 ), depths, drawn );
	float nearest = min( min( candidates.x, candidates.y ), min( candidates.z, candidates.w ) );
	if ( nearest > 1.0e29 ) {
		return -1.0;
	}
	vec4 weights = present * clamp( vec4( 1.0 ) - ( depths - nearest ) / max( radius, 1.0e-3 ), 0.0, 1.0 );
	return dot( weights, vec4( 1.0 ) ) / dot( weights, vec4( 1.0 ) / max( depths, vec4( 1.0e-6 ) ) );
}

float ViewDepth( ivec2 pixel ) {
	return LinearizeDepth( texelFetch( WorldDepth, min( pixel, view.xy - 1 ), 0 ).x );
}

// The 2x2 block of a finer level that starts at this thread, `stride` threads
// apart. A level of an odd size repeats its last texel.
float Reduce( uint index, uint stride, ivec2 texel, int finer ) {
	ivec2 last = ( ( view.xy + ( 1 << finer ) - 1 ) >> finer ) - 1;
	uint right = texel.x < last.x ? stride : 0u;
	uint up = texel.y < last.y ? 8u * stride : 0u;
	return FilterDepthBlock( vec4( groupDepth[index], groupDepth[index + right],
		groupDepth[index + up], groupDepth[index + right + up] ), depthInfo.z );
}

void main() {
	ivec2 cell = ivec2( gl_GlobalInvocationID.xy );
	ivec2 base = cell * 2;
	vec4 depths = vec4( ViewDepth( base ), ViewDepth( base + ivec2( 1, 0 ) ),
		ViewDepth( base + ivec2( 0, 1 ) ), ViewDepth( base + ivec2( 1, 1 ) ) );
	imageStore( Levels[0], base, vec4( depths.x ) );
	imageStore( Levels[0], base + ivec2( 1, 0 ), vec4( depths.y ) );
	imageStore( Levels[0], base + ivec2( 0, 1 ), vec4( depths.z ) );
	imageStore( Levels[0], base + ivec2( 1, 1 ), vec4( depths.w ) );
	if ( view.z == 0 ) {
		return;
	}
	uvec2 local = gl_LocalInvocationID.xy;
	uint index = gl_LocalInvocationIndex;
	float reduced = FilterDepthBlock( depths, depthInfo.z );
	imageStore( Levels[1], cell, vec4( reduced ) );
	groupDepth[index] = reduced;
	memoryBarrierShared();
	barrier();
	if ( ( ( local.x | local.y ) & 1u ) == 0u ) {
		reduced = Reduce( index, 1u, cell, 1 );
		imageStore( Levels[2], cell >> 1, vec4( reduced ) );
		groupDepth[index] = reduced;
	}
	memoryBarrierShared();
	barrier();
	if ( ( ( local.x | local.y ) & 3u ) == 0u ) {
		reduced = Reduce( index, 2u, cell >> 1, 2 );
		imageStore( Levels[3], cell >> 2, vec4( reduced ) );
		groupDepth[index] = reduced;
	}
	memoryBarrierShared();
	barrier();
	if ( index == 0u ) {
		imageStore( Levels[4], cell >> 3, vec4( Reduce( 0u, 4u, cell >> 2, 3 ) ) );
	}
}
)";

// NULL where the levels have to be drawn one by one.
static const rbDepthLevelsProgram_t *RB_SurfaceBuffer_DepthLevelsProgram( void ) {
	rbDepthLevelsProgram_t &levels = rbDepthLevelsProgram;
	if ( levels.tried && levels.generation == tr.glContextGeneration ) {
		return levels.program != 0 ? &levels : NULL;
	}
	memset( &levels, 0, sizeof( levels ) );
	levels.tried = true;
	levels.generation = tr.glContextGeneration;
	if ( glConfig.backendCaps.glVersion < 4.3f || RB_SurfaceBuffer_AllocatedLevels() != SURFACE_DEPTH_MIPS
			|| glDispatchCompute == NULL || glBindImageTexture == NULL || glMemoryBarrier == NULL ) {
		return NULL;
	}
	const GLuint shader = glCreateShader( GL_COMPUTE_SHADER );
	glShaderSource( shader, 1, &rbDepthLevelsSource, NULL );
	glCompileShader( shader );
	const GLuint program = glCreateProgram();
	glAttachShader( program, shader );
	glLinkProgram( program );
	GLint compiled = GL_FALSE;
	GLint linked = GL_FALSE;
	glGetShaderiv( shader, GL_COMPILE_STATUS, &compiled );
	glGetProgramiv( program, GL_LINK_STATUS, &linked );
	char log[1024] = {};
	if ( compiled != GL_TRUE ) {
		glGetShaderInfoLog( shader, sizeof( log ) - 1, NULL, log );
	} else if ( linked != GL_TRUE ) {
		glGetProgramInfoLog( program, sizeof( log ) - 1, NULL, log );
	}
	glDeleteShader( shader );
	if ( linked != GL_TRUE ) {
		common->Warning( "surface buffer: no compute depth levels, drawing them instead: %s", log );
		glDeleteProgram( program );
		return NULL;
	}
	levels.program = program;
	levels.view = glGetUniformLocation( program, "view" );
	levels.depthInfo = glGetUniformLocation( program, "depthInfo" );
	return &levels;
}

// Draw into a level of the bound pyramid while only the finer one is sampled.
static void RB_SurfaceBuffer_BeginDepthLevel( int level ) {
	const int sampled = level > 0 ? level - 1 : RB_SurfaceBuffer_AllocatedLevels();
	RB_SurfaceBuffer_DepthLevels( sampled, sampled );
	R_GLStateCache().BindFramebuffer( GL_FRAMEBUFFER, rbSurface.depthTarget );
	glFramebufferTexture2D( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rbSurface.depthTexture, level );
}

static bool RB_SurfaceBuffer_EnsureDepthPyramid( int targetWidth, int targetHeight ) {
	const int width = PyramidExtent( targetWidth );
	const int height = PyramidExtent( targetHeight );
	if ( rbSurface.depthTexture != 0 && rbSurface.depthWidth == width && rbSurface.depthHeight == height ) {
		return true;
	}
	RB_SurfaceBuffer_FreeDepthPyramid( true );
	GL_SelectTexture( RB_UNIT_LINEAR_DEPTH );
	glGenTextures( 1, &rbSurface.depthTexture );
	glBindTexture( GL_TEXTURE_2D, rbSurface.depthTexture );
	const int levels = RB_SurfaceBuffer_AllocatedLevels();
	if ( levels > 0 ) {
		glTexStorage2D( GL_TEXTURE_2D, levels + 1, GL_R32F, width, height );
	} else {
		glTexImage2D( GL_TEXTURE_2D, 0, GL_R32F, width, height, 0, GL_RED, GL_FLOAT, NULL );
	}
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
	glGenFramebuffers( 1, &rbSurface.depthTarget );
	bool complete = true;
	for ( int level = 0; level <= levels; level++ ) {
		RB_SurfaceBuffer_BeginDepthLevel( level );
		glDrawBuffer( GL_COLOR_ATTACHMENT0 );
		glReadBuffer( GL_COLOR_ATTACHMENT0 );
		complete = glCheckFramebufferStatus( GL_FRAMEBUFFER ) == GL_FRAMEBUFFER_COMPLETE && complete;
	}
	RB_SurfaceBuffer_DepthLevels( 0, RB_SurfaceBuffer_AllocatedLevels() );
	backEnd.glState.tmu[RB_UNIT_LINEAR_DEPTH].current2DMap = -1;
	globalImages->BindNull();
	rbSurface.depthWidth = width;
	rbSurface.depthHeight = height;
	if ( !complete ) {
		RB_SurfaceBuffer_FreeDepthPyramid( true );
	}
	return complete;
}

/*
===============================================================================

The surface pass

===============================================================================
*/

static void RB_SurfaceBuffer_BindMaterial( const surfaceBufferDraw_t &draw ) {
	idImage *const images[] = { draw.bump, draw.specular, draw.alpha, draw.blendBump, draw.blendSpecular, draw.metallic };
	for ( int unit = 5; unit >= 0; unit-- ) {
		GL_SelectTexture( unit );
		images[unit]->Bind();
	}
}

static void RB_SurfaceBuffer_DrawSurface( const rbSurfaceProgram_t *program, const drawSurf_t *surf, bool ownDepth ) {
	const idMaterial *material = surf->material;
	const srfTriangles_t *tri = surf->geo;
	const bool native = material->HasPBR() && RB_GLPBR_SurfaceOwned( surf );
	surfaceBufferDraw_t draw;
	R_SurfaceBuffer_Material( surf, native, draw );

	const void *vertexes = vertexCache.Position( tri->ambientCache );
	const GLsizei stride = sizeof( idDrawVert );
	glVertexPointer( 3, GL_FLOAT, stride, RB_DrawVertAttributePointer( vertexes, offsetof( idDrawVert, xyz ) ) );
	glTexCoordPointer( 2, GL_FLOAT, stride, RB_DrawVertAttributePointer( vertexes, offsetof( idDrawVert, st ) ) );
	glColorPointer( 4, GL_UNSIGNED_BYTE, stride, RB_DrawVertAttributePointer( vertexes, offsetof( idDrawVert, color ) ) );
	glVertexAttribPointerARB( 9, 3, GL_FLOAT, false, stride, RB_DrawVertAttributePointer( vertexes, DRAWVERT_TANGENT0_OFFSET ) );
	glVertexAttribPointerARB( 10, 3, GL_FLOAT, false, stride, RB_DrawVertAttributePointer( vertexes, DRAWVERT_TANGENT1_OFFSET ) );
	glVertexAttribPointerARB( 11, 3, GL_FLOAT, false, stride, RB_DrawVertAttributePointer( vertexes, offsetof( idDrawVert, normal ) ) );

	rbSurface.status.surfaces++;
	rbSurface.status.nativePBR += native ? 1 : 0;
	rbSurface.status.authoredPBR += native && material->HasAuthoredPBR() ? 1 : 0;
	rbSurface.status.moving += draw.block.layerInfo[2] == static_cast<float>( SURFACE_KIND_MOVING ) ? 1 : 0;

	idImage *albedo = NULL;
	for ( int i = 0; ownDepth && native && albedo == NULL && i < material->GetNumStages(); i++ ) {
		albedo = RB_GLPBR_DepthCoverageImage( surf, material->GetStage( i ) );
	}
	int stage = R_SurfaceBuffer_AlphaStage( surf, 0, albedo, false, draw );
	if ( stage == SURFACE_ALPHA_EMPTY ) {
		return;
	}
	if ( !ownDepth ) {
		// The scene's depth already holds covered texels alone.
		draw.block.alphaInfo[0] = 0.0f;
	}
	do {
		float units;
		const bool offset = R_SurfaceBuffer_PolygonOffset( surf, stage, units );
		if ( offset ) {
			glEnable( GL_POLYGON_OFFSET_FILL );
			glPolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * units );
		}
		RB_SurfaceBuffer_BindMaterial( draw );
		RB_SurfaceBuffer_Upload( program, &draw.block.bumpMatrix[0][0], sizeof( draw.block ) );
		RB_DrawElementsWithCounters( tri );
		if ( offset ) {
			glDisable( GL_POLYGON_OFFSET_FILL );
		}
		// A depth of its own takes one draw per tested stage, as the prepass did.
		stage = ownDepth && stage >= 0 ? R_SurfaceBuffer_AlphaStage( surf, stage + 1, albedo, false, draw ) : SURFACE_ALPHA_SOLID;
	} while ( stage >= 0 );
}

static bool RB_SurfaceBuffer_FillSurface( const rbSurfaceProgram_t *program, drawSurf_t **drawSurfs, int numDrawSurfs, bool ownDepth ) {
	const viewDef_t *viewDef = backEnd.viewDef;
	backEnd.renderTexture = rbSurface.images.surface.target;
	if ( !rbSurface.images.surface.target->MakeCurrent() ) {
		return false;
	}
	GL_State( ownDepth ? GLS_DEPTHFUNC_LESS : ( GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL ) );
	glDisable( GL_SCISSOR_TEST );
	glDisable( GL_STENCIL_TEST );
	glEnable( GL_DEPTH_TEST );
	glClearColor( 0.0f, 0.0f, 0.0f, 0.0f );
	glClear( ownDepth ? GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT );
	glEnable( GL_SCISSOR_TEST );
	glDisable( GL_VERTEX_PROGRAM_ARB );
	glDisable( GL_FRAGMENT_PROGRAM_ARB );
	glUseProgramObjectARB( program->program );
	GL_SelectTexture( 0 );
	glEnableClientState( GL_TEXTURE_COORD_ARRAY );
	glEnableClientState( GL_COLOR_ARRAY );
	glEnableVertexAttribArrayARB( 9 );
	glEnableVertexAttribArrayARB( 10 );
	glEnableVertexAttribArrayARB( 11 );
	backEnd.currentSpace = NULL;
	backEnd.currentScissor.Clear();
	// The prepass culls every material alike; two-sided ones carry both sides.
	GL_Cull( CT_FRONT_SIDED );

	for ( int i = 0; i < numDrawSurfs; i++ ) {
		const drawSurf_t *surf = drawSurfs[i];
		// Over the scene's depth only what the buffer holds draws; over its own,
		// everything that can stand in front.
		if ( !( ownDepth ? R_SurfaceBuffer_InPrepass( surf ) : R_SurfaceBuffer_Draws( surf ) )
				|| !RB_SurfaceBufferHost_DrawCaches( surf ) || surf->geo->ambientCache == NULL ) {
			continue;
		}
		if ( surf->space != backEnd.currentSpace ) {
			glLoadMatrixf( surf->space->modelViewMatrix );
			backEnd.currentSpace = surf->space;
			RB_SetSurfaceWinding( surf->space );
		}
		const bool depthHack = surf->space->weaponDepthHack || surf->space->modelDepthHack != 0.0f;
		if ( surf->space->weaponDepthHack ) {
			RB_EnterWeaponDepthHack();
		}
		if ( surf->space->modelDepthHack != 0.0f ) {
			RB_EnterModelDepthHack( surf->space->modelDepthHack );
		}
		if ( r_useScissor.GetBool() && !backEnd.currentScissor.Equals( surf->scissorRect ) ) {
			backEnd.currentScissor = surf->scissorRect;
			glScissor( viewDef->viewport.x1 + surf->scissorRect.x1, viewDef->viewport.y1 + surf->scissorRect.y1,
				surf->scissorRect.x2 + 1 - surf->scissorRect.x1, surf->scissorRect.y2 + 1 - surf->scissorRect.y1 );
		}
		RB_SurfaceBuffer_DrawSurface( program, surf, ownDepth );
		if ( depthHack ) {
			RB_LeaveDepthHack();
		}
	}

	glDisableVertexAttribArrayARB( 9 );
	glDisableVertexAttribArrayARB( 10 );
	glDisableVertexAttribArrayARB( 11 );
	GL_SelectTexture( 0 );
	glDisableClientState( GL_COLOR_ARRAY );
	glUseProgramObjectARB( 0 );
	return true;
}

/*
===============================================================================

Occlusion

===============================================================================
*/

static void RB_SurfaceBuffer_BindDepthTexture( idImage *image, int unit ) {
	GL_SelectTexture( unit );
	image->Bind();
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE );
	glTexParameteri( GL_TEXTURE_2D, GL_DEPTH_TEXTURE_MODE, GL_LUMINANCE );
}

static void RB_SurfaceBuffer_BindImage( idImage *image, int unit ) {
	GL_SelectTexture( unit );
	image->Bind();
}

static void RB_SurfaceBuffer_BindPyramid( void ) {
	GL_SelectTexture( RB_UNIT_LINEAR_DEPTH );
	glBindTexture( GL_TEXTURE_2D, rbSurface.depthTexture );
	backEnd.glState.tmu[RB_UNIT_LINEAR_DEPTH].current2DMap = -1;
}

static bool RB_SurfaceBuffer_DrawPass( int index, idRenderTexture *target, int x, int y, int width, int height ) {
	const rbSurfaceProgram_t *program = RB_SurfaceBuffer_Program( index );
	if ( program == NULL ) {
		return false;
	}
	if ( target != NULL ) {
		backEnd.renderTexture = target;
		if ( !target->MakeCurrent() ) {
			return false;
		}
	}
	glViewport( x, y, width, height );
	glScissor( x, y, width, height );
	glUseProgramObjectARB( program->program );
	if ( index >= RB_SURFACE_PROGRAM_TRACE ) {
		RB_SurfaceBuffer_Upload( program, rbSurface.reflection.projection, sizeof( rbSurface.reflection ) );
	} else {
		RB_SurfaceBuffer_Upload( program, rbSurface.block.projection, sizeof( rbSurface.block ) );
	}
	GL_SelectTexture( 0 );
	RB_SurfaceBufferHost_DrawFullscreen();
	return true;
}

static void RB_SurfaceBuffer_DispatchPyramid( const rbDepthLevelsProgram_t &levels, int viewWidth, int viewHeight ) {
	glUseProgram( levels.program );
	glUniform4i( levels.view, viewWidth, viewHeight, rbSurface.depthLevels, 0 );
	glUniform4f( levels.depthInfo, rbSurface.block.depthInfo[0], rbSurface.block.depthInfo[1], rbSurface.block.params[0], 0.0f );
	for ( int level = 0; level <= SURFACE_DEPTH_MIPS; level++ ) {
		glBindImageTexture( level, rbSurface.depthTexture, level, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F );
	}
	// Image stores wait for nothing on their own: the passes of the last eye or
	// frame may still read the levels.
	glMemoryBarrier( GL_SHADER_IMAGE_ACCESS_BARRIER_BIT );
	// One group per 16x16 block of view pixels.
	glDispatchCompute( ( viewWidth + 15 ) / 16, ( viewHeight + 15 ) / 16, 1 );
	// Read by the passes below, or drawn over once r_surfaceBufferMerge is 0.
	glMemoryBarrier( GL_TEXTURE_FETCH_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT );
	for ( int level = 0; level <= SURFACE_DEPTH_MIPS; level++ ) {
		glBindImageTexture( level, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F );
	}
	glUseProgram( 0 );
}

static bool RB_SurfaceBuffer_BuildPyramid( idImage *worldDepth, int viewWidth, int viewHeight ) {
	RB_SurfaceBuffer_BindDepthTexture( worldDepth, RB_UNIT_WORLD_DEPTH );
	RB_SurfaceBuffer_BindPyramid();
	const rbDepthLevelsProgram_t *levels = r_surfaceBufferMerge.GetBool() ? RB_SurfaceBuffer_DepthLevelsProgram() : NULL;
	rbSurface.status.levelsDispatched = levels != NULL;
	if ( levels != NULL ) {
		RB_SurfaceBuffer_DispatchPyramid( *levels, viewWidth, viewHeight );
		return true;
	}
	RB_SurfaceBuffer_BeginDepthLevel( 0 );
	bool drawn = RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_LINEAR, NULL, 0, 0, viewWidth, viewHeight );
	for ( int level = 1; level <= rbSurface.depthLevels && drawn; level++ ) {
		RB_SurfaceBuffer_BeginDepthLevel( level );
		rbSurface.block.filterInfo[0] = static_cast<float>( LevelExtent( viewWidth, level - 1 ) );
		rbSurface.block.filterInfo[1] = static_cast<float>( LevelExtent( viewHeight, level - 1 ) );
		drawn = RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_MIP, NULL, 0, 0,
			LevelExtent( viewWidth, level ), LevelExtent( viewHeight, level ) );
	}
	RB_SurfaceBuffer_DepthLevels( 0, RB_SurfaceBuffer_AllocatedLevels() );
	return drawn;
}

static bool RB_SurfaceBuffer_DrawOcclusion( const viewDef_t *viewDef, idImage *finishedDepth, idImage *classicDepth ) {
	int width, height, targetWidth, targetHeight;
	R_SurfaceBuffer_OcclusionExtent( rbSurface.current.viewWidth, rbSurface.current.viewHeight, width, height );
	R_SurfaceBuffer_OcclusionExtent( rbSurface.current.targetWidth, rbSurface.current.targetHeight, targetWidth, targetHeight );
	idRenderTexture *fieldTarget = RB_SurfaceBufferHost_FieldTarget( rbSurface.current.targetWidth, rbSurface.current.targetHeight );
	const bool filtered = R_SSAOFiltered();
	if ( fieldTarget == NULL
			|| !R_SurfaceBuffer_EnsureTarget( rbSurface.images, rbSurface.images.occlusion, "_surfaceOcclusion", targetWidth, targetHeight )
			|| ( filtered && !R_SurfaceBuffer_EnsureTarget( rbSurface.images, rbSurface.images.filter, "_surfaceOcclusionFilter", targetWidth, targetHeight ) ) ) {
		return false;
	}
	occlusionBlock_t &block = rbSurface.block;
	surfaceBufferStatus_t &status = rbSurface.status;
	status.occlusionWidth = width;
	status.occlusionHeight = height;

	RB_SurfaceBuffer_BindImage( rbSurface.images.surface.image, RB_UNIT_SURFACE );
	RB_SurfaceBuffer_BindDepthTexture( finishedDepth, RB_UNIT_FINAL_DEPTH );

	// History before the raw pass: it chooses this frame's sample patterns.
	const int slot = idMath::ClampInt( 0, SURFACE_HISTORY_SLOTS - 1, viewDef->temporalHistorySlot );
	const int frame = backEnd.frameCount;
	const char *historyDecline = R_SurfaceBuffer_HistoryDecline( viewDef, SURFACE_HISTORY_OCCLUSION );
	surfaceHistoryImages_t &histories = rbSurface.images.history[SURFACE_HISTORY_OCCLUSION];
	bool history = historyDecline == NULL;
	if ( !history ) {
		R_SurfaceBuffer_FreeHistory( rbSurface.images, SURFACE_HISTORY_OCCLUSION );
	} else if ( !R_SurfaceBuffer_EnsureHistory( rbSurface.images, SURFACE_HISTORY_OCCLUSION, slot, targetWidth, targetHeight ) ) {
		history = false;
		historyDecline = "allocation";
	}
	status.history = historyDecline;
	if ( history ) {
		status.history = R_SurfaceBuffer_BeginHistory( viewDef, frame, histories.generation, block ) ? "on" : "started";
	}

	if ( !RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_OCCLUSION, rbSurface.images.occlusion.target, 0, 0, width, height ) ) {
		return false;
	}
	idImage *source = rbSurface.images.occlusion.image;
	if ( history ) {
		const int write = histories.write[slot];
		const surfaceBufferPair_t &last = histories.frames[slot][write ^ 1];
		RB_SurfaceBuffer_BindImage( source, RB_UNIT_OCCLUSION );
		RB_SurfaceBuffer_BindImage( last.images[0], RB_UNIT_HISTORY );
		RB_SurfaceBuffer_BindImage( last.images[1], RB_UNIT_HISTORY_INFO );
		if ( !RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_TEMPORAL, histories.frames[slot][write].target, 0, 0, width, height ) ) {
			return false;
		}
		source = histories.frames[slot][write].images[0];
		histories.write[slot] = write ^ 1;
		R_SurfaceBuffer_EndHistory( viewDef, frame, histories.generation, block );
	}
	if ( filtered ) {
		for ( int axis = 0; axis < 2; axis++ ) {
			block.filterInfo[0] = axis == 0 ? 1.0f : 0.0f;
			block.filterInfo[1] = axis == 0 ? 0.0f : 1.0f;
			RB_SurfaceBuffer_BindImage( source, RB_UNIT_OCCLUSION );
			const surfaceBufferTarget_t &target = axis == 0 ? rbSurface.images.filter : rbSurface.images.occlusion;
			if ( !RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_FILTER, target.target, 0, 0, width, height ) ) {
				return false;
			}
			source = target.image;
		}
	}

	RB_SurfaceBuffer_BindImage( source, RB_UNIT_OCCLUSION );
	if ( classicDepth != NULL ) {
		RB_SurfaceBuffer_BindDepthTexture( classicDepth, RB_UNIT_CLASSIC_DEPTH );
		block.bentInfo[2] = 1.0f;
	} else if ( status.authoredPBR > 0 ) {
		// The whole finished frame takes one factor (cel shading's world ink).
		block.bentInfo[2] = -1.0f;
	}
	if ( !RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_FIELD, fieldTarget, 0, 0,
			rbSurface.current.targetWidth, rbSurface.current.targetHeight ) ) {
		return false;
	}
	RB_SurfaceBufferHost_PublishField( rbSurface.current.targetWidth, rbSurface.current.targetHeight, block.bentInfo[0] > 0.0f );
	status.occlusion = true;
	status.bent = block.bentInfo[0] > 0.0f;
	return true;
}

/*
===============================================================================

Reflections

===============================================================================
*/

// One ray per texel, its history and its blur: the finished reflections, or
// NULL when a pass could not draw.
static idImage *RB_SurfaceBuffer_TraceReflections( const viewDef_t *viewDef, idImage *scene, idImage *decals, int width, int height ) {
	surfaceBufferImages_t &images = rbSurface.images;
	reflectionBlock_t &block = rbSurface.reflection;
	surfaceBufferStatus_t &status = rbSurface.status;

	// History before the rays: it chooses this frame's step offsets.
	const int slot = idMath::ClampInt( 0, SURFACE_HISTORY_SLOTS - 1, viewDef->temporalHistorySlot );
	const int frame = backEnd.frameCount;
	const char *historyDecline = R_SurfaceBuffer_HistoryDecline( viewDef, SURFACE_HISTORY_REFLECTION );
	surfaceHistoryImages_t &histories = images.history[SURFACE_HISTORY_REFLECTION];
	bool history = historyDecline == NULL;
	if ( !history ) {
		R_SurfaceBuffer_FreeHistory( images, SURFACE_HISTORY_REFLECTION );
	} else if ( !R_SurfaceBuffer_EnsureHistory( images, SURFACE_HISTORY_REFLECTION, slot,
			images.reflection.images[0]->GetUploadWidth(), images.reflection.images[0]->GetUploadHeight() ) ) {
		history = false;
		historyDecline = "allocation";
	}
	status.reflectionHistory = historyDecline;
	if ( history ) {
		status.reflectionHistory = R_SurfaceBuffer_BeginHistory( viewDef, frame, histories.generation, block ) ? "on" : "started";
	}

	RB_SurfaceBuffer_BindPyramid();
	RB_SurfaceBuffer_BindImage( images.surface.image, RB_UNIT_SURFACE );
	RB_SurfaceBuffer_BindImage( scene, RB_REFLECTION_UNIT_SCENE );
	RB_SurfaceBuffer_BindImage( viewDef->roomCube != NULL ? viewDef->roomCube : globalImages->normalCubeMapImage, RB_REFLECTION_UNIT_COLOR );
	RB_SurfaceBuffer_BindImage( decals != NULL ? decals : globalImages->blackImage, RB_REFLECTION_UNIT_DECALS );
	// A texel that reflects nothing is discarded and keeps the cleared value.
	backEnd.renderTexture = images.reflection.target;
	if ( !images.reflection.target->MakeCurrent() ) {
		return NULL;
	}
	glScissor( 0, 0, width, height );
	glClearColor( 0.0f, 0.0f, 0.0f, 0.0f );
	glClear( GL_COLOR_BUFFER_BIT );
	if ( !RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_TRACE, images.reflection.target, 0, 0, width, height ) ) {
		return NULL;
	}
	GL_SelectTexture( RB_REFLECTION_UNIT_COLOR );
	globalImages->BindNull();

	idImage *source = images.reflection.images[0];
	RB_SurfaceBuffer_BindImage( images.reflection.images[1], RB_REFLECTION_UNIT_INFO );
	if ( history ) {
		const int write = histories.write[slot];
		const surfaceBufferPair_t &last = histories.frames[slot][write ^ 1];
		RB_SurfaceBuffer_BindImage( source, RB_REFLECTION_UNIT_COLOR );
		RB_SurfaceBuffer_BindImage( last.images[0], RB_REFLECTION_UNIT_SCENE );
		RB_SurfaceBuffer_BindImage( last.images[1], RB_REFLECTION_UNIT_DECALS );
		if ( !RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_REFLECTION_TEMPORAL, histories.frames[slot][write].target, 0, 0, width, height ) ) {
			return NULL;
		}
		source = histories.frames[slot][write].images[0];
		histories.write[slot] = write ^ 1;
		R_SurfaceBuffer_EndHistory( viewDef, frame, histories.generation, block );
	}
	for ( int axis = 0; axis < 2; axis++ ) {
		block.passInfo[0] = axis == 0 ? 1.0f : 0.0f;
		block.passInfo[1] = axis == 0 ? 0.0f : 1.0f;
		RB_SurfaceBuffer_BindImage( source, RB_REFLECTION_UNIT_COLOR );
		if ( !RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_REFLECTION_FILTER, images.reflectionFilter[axis].target, 0, 0, width, height ) ) {
			return NULL;
		}
		source = images.reflectionFilter[axis].image;
	}
	return source;
}

/*
====================
RB_SurfaceBuffer_DrawReflections

Over the lit opaque scene, before fog, scattered light and translucent
surfaces.
====================
*/
bool RB_SurfaceBuffer_DrawReflections( void ) {
	const viewDef_t *viewDef = backEnd.viewDef;
	surfaceBufferStatus_t &status = rbSurface.status;
	if ( viewDef == NULL || rbSurface.view != viewDef || rbSurface.frame != backEnd.frameCount || !rbSurface.linearDepth
			|| ( status.consumers & SURFACE_CONSUMER_REFLECTION ) == 0 || rbSurface.images.surface.image == NULL ) {
		return false;
	}
	RB_LogComment( "---------- RB_SurfaceBuffer_DrawReflections ----------\n" );

	const surfaceBufferView_t &current = rbSurface.current;
	idRenderTexture *sceneTarget = backEnd.renderTexture;
	int width, height, targetWidth, targetHeight;
	R_SurfaceBuffer_ReflectionExtent( current.viewWidth, current.viewHeight, width, height );
	R_SurfaceBuffer_ReflectionExtent( current.targetWidth, current.targetHeight, targetWidth, targetHeight );
	idImage *scene = RB_SurfaceBufferHost_CopyScene( current.viewWidth, current.viewHeight );
	GLfloat clearColor[4];
	glGetFloatv( GL_COLOR_CLEAR_VALUE, clearColor );
	bool drawn = false;
	if ( scene != NULL && R_SurfaceBuffer_EnsureReflection( rbSurface.images, targetWidth, targetHeight ) ) {
		idImage *decals = RB_ActiveDecalSurfaceMaskImage( viewDef );
		reflectionBlock_t &block = rbSurface.reflection;
		R_SurfaceBuffer_ReflectionBlock( viewDef, current.viewWidth, current.viewHeight, block );
		block.sourceInfo[0] = static_cast<float>( current.originX );
		block.sourceInfo[1] = static_cast<float>( current.originY );
		block.sceneInfo[0] = 1.0f / static_cast<float>( Max( 1, scene->GetUploadWidth() ) );
		block.sceneInfo[1] = 1.0f / static_cast<float>( Max( 1, scene->GetUploadHeight() ) );
		block.sceneInfo[2] = decals != NULL ? 1.0f : 0.0f;
		block.march[2] = static_cast<float>( rbSurface.depthLevels );
		block.frameInfo[3] = status.ownDepth ? 1.0f : 0.0f;

		RB_SurfaceBufferHost_BeginFullscreen( current.viewWidth, current.viewHeight );
		idImage *reflections = RB_SurfaceBuffer_TraceReflections( viewDef, scene, decals, width, height );
		if ( reflections != NULL ) {
			backEnd.renderTexture = sceneTarget;
			if ( sceneTarget->MakeCurrent() ) {
				RB_SurfaceBuffer_BindImage( scene, RB_REFLECTION_UNIT_SCENE );
				RB_SurfaceBuffer_BindImage( reflections, RB_REFLECTION_UNIT_COLOR );
				RB_SurfaceBuffer_BindImage( decals != NULL ? decals : globalImages->blackImage, RB_REFLECTION_UNIT_DECALS );
				block.passInfo[0] = static_cast<float>( RB_TileOffsetX() + current.originX );
				block.passInfo[1] = static_cast<float>( RB_TileOffsetY() + current.originY );
				block.passInfo[3] = r_surfaceBufferDebug.GetInteger() == SURFACE_DEBUG_REFLECTION ? 1.0f : 0.0f;
				GL_State( GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK | GLS_ALPHAMASK | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA );
				drawn = RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_REFLECTION_COMPOSITE, NULL,
					RB_TileOffsetX() + current.originX, RB_TileOffsetY() + current.originY, current.viewWidth, current.viewHeight );
			}
		}
		glUseProgramObjectARB( 0 );
		for ( int unit = RB_REFLECTION_UNIT_COUNT - 1; unit >= 0; unit-- ) {
			GL_SelectTexture( unit );
			globalImages->BindNull();
		}
		RB_SurfaceBufferHost_EndFullscreen();
	}
	glClearColor( clearColor[0], clearColor[1], clearColor[2], clearColor[3] );
	RB_SurfaceBufferHost_RestoreView( sceneTarget );
	if ( drawn ) {
		backEnd.currentRenderCopied = false;
		rbSurface.reflectionView = viewDef;
		rbSurface.reflectionFrame = backEnd.frameCount;
		status.reflection = true;
		status.reflectionWidth = width;
		status.reflectionHeight = height;
		status.roomCube = viewDef->roomCube != NULL;
	}
	R_SurfaceBuffer_CountBytes( rbSurface.images, status );
	R_SurfaceBuffer_Report( status );
	return drawn;
}

bool RB_SurfaceBuffer_DrewReflections( const viewDef_t *viewDef ) {
	return viewDef != NULL && rbSurface.reflectionView == viewDef && rbSurface.reflectionFrame == backEnd.frameCount;
}

/*
===============================================================================

The view

===============================================================================
*/

static int RB_SurfaceBuffer_BackendDecline( bool depthOwnedElsewhere ) {
	if ( !glConfig.GLSLProgramAvailable || !glConfig.GLSL130Available ) {
		// Apple's GL 2.1 context and other GLSL 1.20 drivers.
		return SURFACE_DECLINE_GLSL;
	}
	if ( !glConfig.backendCaps.hasFixedFunctionCompatibility || glConfig.maxTextureImageUnits < RB_UNIT_COUNT
			|| glConfig.maxTextureUnits < RB_UNIT_COUNT || glGenFramebuffers == NULL ) {
		return SURFACE_DECLINE_CONTEXT;
	}
	if ( glConfig.disableARB2Interactions
			|| ( RendererDriverQuirks_LastReport().flags & RENDERER_DRIVER_QUIRK_DISABLE_ARB2_INTERACTIONS ) != 0 ) {
		return SURFACE_DECLINE_LEGACY_CORRIDOR;
	}
	if ( depthOwnedElsewhere ) {
		return SURFACE_DECLINE_MODERN_OWNER;
	}
	if ( backEnd.renderTexture == NULL || backEnd.renderTexture->GetNumColorImages() == 0 ) {
		return SURFACE_DECLINE_TARGET_FORMAT;
	}
	return SURFACE_DECLINE_NONE;
}

/*
====================
RB_SurfaceBuffer_DrawView

Between a view's depth fill and its first light. True when the occlusion field
came from the surface buffer; false leaves the field to
RB_PrepareSSAOIndirectField.
====================
*/
bool RB_SurfaceBuffer_DrawView( drawSurf_t **drawSurfs, int numDrawSurfs, bool depthOwnedElsewhere ) {
	const viewDef_t *viewDef = backEnd.viewDef;
	int decline = R_SurfaceBuffer_Decline( viewDef );
	if ( decline == SURFACE_DECLINE_OFF || decline == SURFACE_DECLINE_METHOD || decline == SURFACE_DECLINE_NO_CONSUMER ) {
		if ( rbSurface.images.allocated ) {
			RB_SurfaceBuffer_FreeImages();
			RB_SurfaceBufferHost_ReleaseField();
			surfaceBufferStatus_t &off = rbSurface.status;
			memset( &off, 0, sizeof( off ) );
			off.backend = "OpenGL";
			off.decline = decline;
			R_SurfaceBuffer_Report( off );
		}
		return false;
	}
	if ( decline == SURFACE_DECLINE_NO_VIEW ) {
		// 2D views do not speak for the frame.
		return false;
	}
	if ( rbSurface.images.allocated && rbSurface.generation != tr.glContextGeneration ) {
		RB_SurfaceBuffer_FreeImages();
	}
	rbSurface.generation = tr.glContextGeneration;
	rbSurface.view = NULL;
	rbSurface.linearDepth = false;
	if ( decline == SURFACE_DECLINE_NONE ) {
		decline = RB_SurfaceBuffer_BackendDecline( depthOwnedElsewhere );
	}
	surfaceBufferStatus_t &status = rbSurface.status;
	const bool rootView = decline != SURFACE_DECLINE_SUBVIEW && decline != SURFACE_DECLINE_PORTAL_SKY && decline != SURFACE_DECLINE_XRAY;
	if ( rootView ) {
		memset( &status, 0, sizeof( status ) );
		status.backend = "OpenGL";
	}
	if ( decline != SURFACE_DECLINE_NONE ) {
		if ( rootView ) {
			status.decline = decline;
			R_SurfaceBuffer_Report( status );
		}
		return false;
	}

	RB_LogComment( "---------- RB_SurfaceBuffer_DrawView ----------\n" );

	idRenderTexture *sceneTarget = backEnd.renderTexture;
	surfaceBufferView_t &current = rbSurface.current;
	current.originX = viewDef->viewport.x1;
	current.originY = viewDef->viewport.y1;
	current.viewWidth = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	current.viewHeight = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	current.targetWidth = sceneTarget->GetWidth();
	current.targetHeight = sceneTarget->GetHeight();
	status.consumers = R_SurfaceBuffer_Consumers( viewDef );
	R_SurfaceBuffer_FreeUnused( rbSurface.images, status.consumers );
	status.targetWidth = current.targetWidth;
	status.targetHeight = current.targetHeight;
	status.viewWidth = current.viewWidth;
	status.viewHeight = current.viewHeight;

	GLfloat clearColor[4];
	glGetFloatv( GL_COLOR_CLEAR_VALUE, clearColor );

	// The scene's own depth where the surface image can stand over it, so the
	// buffer holds exactly the surface the scene shows; else a depth of its own.
	idImage *sceneDepth = sceneTarget->GetDepthImage();
	const bool ownDepth = sceneDepth == NULL || sceneDepth->GetOpts().numMSAASamples > 1 || sceneDepth->GetOpts().textureType != TT_2D
		|| sceneDepth->GetUploadWidth() != current.targetWidth || sceneDepth->GetUploadHeight() != current.targetHeight;
	const rbSurfaceProgram_t *fill = RB_SurfaceBuffer_Program( RB_SURFACE_PROGRAM_FILL );
	idImage *worldDepth = NULL;
	idImage *finishedDepth = NULL;
	idImage *classicDepth = NULL;
	bool field = false;
	if ( fill == NULL ) {
		status.decline = SURFACE_DECLINE_PROGRAM;
	} else if ( !RB_SurfaceBufferHost_Depths( current.viewWidth, current.viewHeight, worldDepth, finishedDepth, classicDepth )
			|| !R_SurfaceBuffer_EnsureSurface( rbSurface.images, ownDepth ? NULL : sceneDepth, current.targetWidth, current.targetHeight )
			|| !RB_SurfaceBuffer_EnsureDepthPyramid( current.targetWidth, current.targetHeight ) ) {
		status.decline = SURFACE_DECLINE_ALLOCATION;
	} else {
		current.surface = rbSurface.images.surface.image;
		status.ownDepth = ownDepth;
		R_SurfaceBuffer_BeginView( viewDef, backEnd.frameCount );
		if ( RB_SurfaceBuffer_FillSurface( fill, drawSurfs, numDrawSurfs, ownDepth ) ) {
			rbSurface.view = viewDef;
			rbSurface.frame = backEnd.frameCount;

			R_SurfaceBuffer_OcclusionBlock( viewDef, current.viewWidth, current.viewHeight, rbSurface.block );
			rbSurface.block.sourceInfo[0] = static_cast<float>( current.originX );
			rbSurface.block.sourceInfo[1] = static_cast<float>( current.originY );
			rbSurface.block.frameInfo[3] = ownDepth ? 1.0f : 0.0f;
			rbSurface.block.params[3] = Min( rbSurface.block.params[3], static_cast<float>( RB_SurfaceBuffer_AllocatedLevels() ) );
			rbSurface.depthLevels = R_SurfaceBuffer_DepthLevels( status.consumers, rbSurface.block, RB_SurfaceBuffer_AllocatedLevels() );
			status.depthLevels = rbSurface.depthLevels;

			RB_SurfaceBufferHost_BeginFullscreen( current.viewWidth, current.viewHeight );
			rbSurface.linearDepth = RB_SurfaceBuffer_BuildPyramid( worldDepth, current.viewWidth, current.viewHeight );
			if ( rbSurface.linearDepth && ( status.consumers & SURFACE_CONSUMER_OCCLUSION ) != 0 ) {
				field = RB_SurfaceBuffer_DrawOcclusion( viewDef, finishedDepth, classicDepth );
			}
			glUseProgramObjectARB( 0 );
			for ( int unit = RB_UNIT_COUNT - 1; unit >= 0; unit-- ) {
				GL_SelectTexture( unit );
				globalImages->BindNull();
			}
			RB_SurfaceBufferHost_EndFullscreen();
		} else {
			status.decline = SURFACE_DECLINE_ALLOCATION;
		}
	}
	glClearColor( clearColor[0], clearColor[1], clearColor[2], clearColor[3] );
	RB_SurfaceBufferHost_RestoreView( sceneTarget );
	R_SurfaceBuffer_CountBytes( rbSurface.images, status );
	R_SurfaceBuffer_Report( status );
	return field;
}

/*
====================
RB_SurfaceBuffer_DrawDebug

r_surfaceBufferDebug over the lit view.
====================
*/
void RB_SurfaceBuffer_DrawDebug( void ) {
	const int view = r_surfaceBufferDebug.GetInteger();
	if ( view == 0 || view == SURFACE_DEBUG_REFLECTION || rbSurface.view != backEnd.viewDef || rbSurface.frame != backEnd.frameCount || !rbSurface.linearDepth ) {
		return;
	}
	idRenderTexture *sceneTarget = backEnd.renderTexture;
	const int x = RB_TileOffsetX() + rbSurface.current.originX;
	const int y = RB_TileOffsetY() + rbSurface.current.originY;
	RB_SurfaceBufferHost_BeginFullscreen( rbSurface.current.viewWidth, rbSurface.current.viewHeight );
	idImage *fieldImage = RB_SurfaceBufferHost_FieldImage();
	rbSurface.block.filterInfo[0] = static_cast<float>( x );
	rbSurface.block.filterInfo[1] = static_cast<float>( y );
	rbSurface.block.filterInfo[2] = static_cast<float>( view );
	rbSurface.block.filterInfo[3] = 0.0f;
	RB_SurfaceBuffer_BindPyramid();
	RB_SurfaceBuffer_BindImage( rbSurface.images.surface.image, RB_UNIT_SURFACE );
	RB_SurfaceBuffer_BindImage( fieldImage != NULL ? fieldImage : globalImages->whiteImage, RB_UNIT_OCCLUSION );
	RB_SurfaceBuffer_DrawPass( RB_SURFACE_PROGRAM_DEBUG, NULL, x, y, rbSurface.current.viewWidth, rbSurface.current.viewHeight );
	glUseProgramObjectARB( 0 );
	for ( int unit = RB_UNIT_OCCLUSION; unit >= 0; unit-- ) {
		GL_SelectTexture( unit );
		globalImages->BindNull();
	}
	RB_SurfaceBufferHost_EndFullscreen();
	RB_SurfaceBufferHost_RestoreView( sceneTarget );
}

bool RB_SurfaceBuffer_Get( const viewDef_t *viewDef, surfaceBufferView_t &out ) {
	if ( viewDef == NULL || rbSurface.view != viewDef || rbSurface.frame != backEnd.frameCount ) {
		return false;
	}
	out = rbSurface.current;
	return true;
}

unsigned int RB_SurfaceBuffer_LinearDepth( const viewDef_t *viewDef, int &levels ) {
	if ( viewDef == NULL || rbSurface.view != viewDef || rbSurface.frame != backEnd.frameCount || !rbSurface.linearDepth ) {
		return 0;
	}
	levels = rbSurface.depthLevels;
	return rbSurface.depthTexture;
}
