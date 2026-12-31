// Copyright (C) 2026 DarkMatter Productions
//
// The surface buffer (REN-23): what both backends decide alike. Which views
// have it, which surfaces it holds, what their materials put into it, the
// camera histories of the occlusion and the reflections it feeds, and the baked
// room cubes behind the reflections.

#include "tr_local.h"
#include "PBRNativeContract.h"
#include "SurfaceBuffer.h"

#include <cmath>
#include <cstring>

using namespace openq4::surface_buffer;

// TemporalPresentation.cpp: they set the presentation tail's reflections too.
extern idCVar r_screenReflectionIntensity;
extern idCVar r_screenReflectionMaxDistance;
extern idCVar r_screenReflectionSteps;

idCVar r_surfaceBuffer( "r_surfaceBuffer", "0", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"draw the bump normals, roughness and metalness of the main view into a surface buffer while an effect uses it: with r_ssao, r_ssaoMethod 2 (GTAO) and 3 (its reference) then follow real surface detail instead of normals rebuilt from depth" );
idCVar r_surfaceBufferMerge( "r_surfaceBufferMerge", "1", CVAR_RENDERER | CVAR_BOOL,
	"join passes where the view and the driver allow it: Vulkan fills the surface buffer inside the depth prepass, OpenGL builds the depth levels in one compute dispatch; 0 keeps every pass on its own" );
idCVar r_surfaceBufferDebug( "r_surfaceBufferDebug", "0", CVAR_RENDERER | CVAR_INTEGER,
	"show the surface buffer: 1 normals, 2 roughness, 3 metalness, 4 surface kind (green still, blue moving, red view weapon), 5 bent normals, 6 occlusion, 7 to 11 the depth levels GTAO marches, 12 the reflections alone",
	0, 12, idCmdSystem::ArgCompletion_Integer<0,12> );
idCVar r_gtaoDepthMips( "r_gtaoDepthMips", "1", CVAR_RENDERER | CVAR_BOOL,
	"with r_surfaceBuffer: distant GTAO samples read prefiltered depth levels; 0 reads full-size depth for every sample" );
idCVar r_gtaoBentNormals( "r_gtaoBentNormals", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
	"with r_surfaceBuffer: how far baked and environment ambient light is looked up along the unoccluded direction GTAO finds instead of the surface normal; 0 leaves ambient lookups alone", 0.0f, 1.0f );
idCVar r_gtaoTemporal( "r_gtaoTemporal", "0", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"with r_surfaceBuffer: accumulate GTAO over the last frames, which steadies it and averages more sample directions" );

idCVar r_screenReflectionResolution( "r_screenReflectionResolution", "2", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_INTEGER,
	"with r_surfaceBuffer and r_rendererSSR: 1 traces one reflection ray per pixel, 2 one per 2x2 pixels",
	1, 2, idCmdSystem::ArgCompletion_Integer<1,2> );
idCVar r_screenReflectionMaxRoughness( "r_screenReflectionMaxRoughness", "0.6", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
	"with r_surfaceBuffer and r_rendererSSR: surfaces this rough or rougher reflect nothing; reflections fade out from three fifths of it", 0.1f, 1.0f );
idCVar r_screenReflectionTemporal( "r_screenReflectionTemporal", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"with r_surfaceBuffer and r_rendererSSR: accumulate reflections over the last frames" );
idCVar r_screenReflectionRoomCubes( "r_screenReflectionRoomCubes", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"with r_surfaceBuffer and r_rendererSSR: where a map has cube maps from bakeRoomCubes, reflections show the room's cube wherever the screen does not hold what they need, and so does glass; authored reflection probes come first" );

idCVar r_glassRoomCubes( "r_glassRoomCubes", "0", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_INTEGER,
	"where a map has cube maps from bakeRoomCubes, glass and other surfaces with a reflection map show the room the view is in, with or without r_rendererSSR: 0 = off, 1 = on, 2 = also line the reflection up with the room's walls; authored reflection probes come first",
	0, 2, idCmdSystem::ArgCompletion_Integer<0,2> );

static const float SURFACE_HISTORY_FRAMES = 8.0f;
// A sample reads level floor( log2( its distance in pixels ) - this ): texels a
// sixth to an eleventh of the distance wide. Twice as wide darkens silhouettes
// more than GTAO over full-size depth does.
static const float SURFACE_LEVEL_BIAS = 2.5f;

/*
====================
R_SurfaceBuffer_Consumers
====================
*/
int R_SurfaceBuffer_Consumers( const viewDef_t *viewDef ) {
	if ( viewDef == NULL || r_skipPostProcess.GetBool() ) {
		return 0;
	}
	int consumers = 0;
	const int method = R_SSAOMethod();
	if ( r_ssao.GetBool() && ( method == SSAO_METHOD_GTAO || method == SSAO_METHOD_REFERENCE )
			&& r_ssaoRadius.GetFloat() > 0.0f && r_ssaoIntensity.GetFloat() > 0.0f ) {
		consumers |= SURFACE_CONSUMER_OCCLUSION;
	}
	if ( r_rendererModernQuality.GetBool() && r_rendererSSR.GetBool() && r_screenReflectionIntensity.GetFloat() > 0.0f ) {
		consumers |= SURFACE_CONSUMER_REFLECTION;
	}
	if ( r_surfaceBufferDebug.GetInteger() != 0 ) {
		consumers |= SURFACE_CONSUMER_DEBUG;
	}
	return consumers;
}

/*
====================
R_SurfaceBuffer_DeclineView

Why a view is not the main view of a map, whatever the settings are.
====================
*/
static int R_SurfaceBuffer_DeclineView( const viewDef_t *viewDef ) {
	if ( viewDef == NULL || viewDef->viewEntitys == NULL
			|| ( viewDef->renderWorld != NULL && viewDef->renderWorld->mapName.Length() == 0 ) ) {
		return SURFACE_DECLINE_NO_VIEW;
	}
	if ( ( viewDef->renderFlags & RF_PORTAL_SKY ) != 0 ) {
		return SURFACE_DECLINE_PORTAL_SKY;
	}
	if ( viewDef->isXraySubview ) {
		return SURFACE_DECLINE_XRAY;
	}
	if ( viewDef->isSubview || viewDef->isMirror || viewDef->superView != NULL
			|| viewDef->subviewSurface != NULL || viewDef->renderView.viewID < 0 ) {
		return SURFACE_DECLINE_SUBVIEW;
	}
	if ( viewDef->obliqueNearPlane ) {
		return SURFACE_DECLINE_OBLIQUE_PLANE;
	}
	if ( idMath::Fabs( viewDef->projectionMatrix[0] ) <= 0.00001f || idMath::Fabs( viewDef->projectionMatrix[5] ) <= 0.00001f
			|| idMath::Fabs( viewDef->projectionMatrix[14] ) <= 0.00001f || viewDef->projectionMatrix[11] == 0.0f
			|| viewDef->viewport.x2 < viewDef->viewport.x1 || viewDef->viewport.y2 < viewDef->viewport.y1 ) {
		return SURFACE_DECLINE_PROJECTION;
	}
	return SURFACE_DECLINE_NONE;
}

/*
====================
R_SurfaceBuffer_Decline
====================
*/
int R_SurfaceBuffer_Decline( const viewDef_t *viewDef ) {
	if ( !r_surfaceBuffer.GetBool() ) {
		return SURFACE_DECLINE_OFF;
	}
	const int view = R_SurfaceBuffer_DeclineView( viewDef );
	if ( view != SURFACE_DECLINE_NONE ) {
		return view;
	}
	if ( R_SurfaceBuffer_Consumers( viewDef ) == 0 ) {
		return r_ssao.GetBool() ? SURFACE_DECLINE_METHOD : SURFACE_DECLINE_NO_CONSUMER;
	}
	return SURFACE_DECLINE_NONE;
}

/*
====================
R_SurfaceBuffer_InPrepass
====================
*/
bool R_SurfaceBuffer_InPrepass( const drawSurf_t *surf ) {
	if ( surf == NULL || surf->space == NULL || surf->geo == NULL || surf->material == NULL
			|| surf->shaderRegisters == NULL || surf->geo->numIndexes <= 0 ) {
		return false;
	}
	const idMaterial *material = surf->material;
	if ( !material->IsDrawn() || material->Coverage() == MC_TRANSLUCENT ) {
		return false;
	}
	// The prepass skips a material whose every stage is switched off.
	for ( int i = 0; i < material->GetNumStages(); i++ ) {
		if ( surf->shaderRegisters[material->GetStage( i )->conditionRegister] != 0.0f ) {
			return true;
		}
	}
	return false;
}

bool R_SurfaceBuffer_Draws( const drawSurf_t *surf ) {
	if ( !R_SurfaceBuffer_InPrepass( surf ) || ( surf->dsFlags & DSF_BSE_EFFECT ) != 0 || surf->space->surfaceGuiSpace ) {
		return false;
	}
	const idMaterial *material = surf->material;
	const texgen_t texgen = material->Texgen();
	return material->GetSort() < SS_POST_PROCESS && material->GetSort() != SS_SUBVIEW && material->GetSort() != SS_PORTAL_SKY
		&& !material->IsPortalSky() && texgen != TG_SKYBOX_CUBE && texgen != TG_WOBBLESKY_CUBE;
}

/*
===============================================================================

Which surfaces stood still

===============================================================================
*/

typedef struct surfaceEntityPose_s {
	int		entity;
	int		stamp;				// the frame it last moved in
	float	modelMatrix[16];
} surfaceEntityPose_t;

typedef struct surfaceViewPoses_s {
	int							frame;
	const idRenderWorldLocal *	world;
	idList<surfaceEntityPose_t>	poses;	// sorted by entity
	idList<surfaceEntityPose_t>	next;
} surfaceViewPoses_t;

static surfaceViewPoses_t	surfacePoses[SURFACE_HISTORY_SLOTS];
static int					surfacePoseSlot = 0;

static int R_SurfaceBuffer_ComparePoses( const void *a, const void *b ) {
	const int first = static_cast<const surfaceEntityPose_t *>( a )->entity;
	const int second = static_cast<const surfaceEntityPose_t *>( b )->entity;
	return first < second ? -1 : ( first > second ? 1 : 0 );
}

static const surfaceEntityPose_t *R_SurfaceBuffer_FindPose( const idList<surfaceEntityPose_t> &poses, int entity ) {
	int low = 0;
	int high = poses.Num() - 1;
	while ( low <= high ) {
		const int middle = ( low + high ) >> 1;
		if ( poses[middle].entity == entity ) {
			return &poses[middle];
		}
		if ( poses[middle].entity < entity ) {
			low = middle + 1;
		} else {
			high = middle - 1;
		}
	}
	return NULL;
}

static int R_SurfaceBuffer_Slot( const viewDef_t *viewDef ) {
	return idMath::ClampInt( 0, SURFACE_HISTORY_SLOTS - 1, viewDef->temporalHistorySlot );
}

// The view that has a buffer and a room cube, in surfaceRoomFrame.
static const viewDef_t *surfaceRoomView;
static int surfaceRoomFrame;

void R_SurfaceBuffer_BeginView( const viewDef_t *viewDef, int frame ) {
	surfaceRoomView = viewDef->roomCube != NULL ? viewDef : NULL;
	surfaceRoomFrame = frame;
	surfacePoseSlot = R_SurfaceBuffer_Slot( viewDef );
	surfaceViewPoses_t &view = surfacePoses[surfacePoseSlot];
	const bool continues = view.world == viewDef->renderWorld && ( view.frame == frame - 1 || view.frame == frame );
	view.next.SetNum( 0, false );
	for ( const viewEntity_t *space = viewDef->viewEntitys; space != NULL; space = space->next ) {
		const idRenderEntityLocal *entity = space->entityDef;
		if ( entity == NULL || entity->index < 0
				|| ( entity->parms.hModel != NULL && entity->parms.hModel->IsStaticWorldModel() ) ) {
			continue;
		}
		surfaceEntityPose_t &pose = view.next.Alloc();
		pose.entity = entity->index;
		memcpy( pose.modelMatrix, space->modelMatrix, sizeof( pose.modelMatrix ) );
		const surfaceEntityPose_t *previous = continues ? R_SurfaceBuffer_FindPose( view.poses, pose.entity ) : NULL;
		pose.stamp = previous != NULL && memcmp( previous->modelMatrix, pose.modelMatrix, sizeof( pose.modelMatrix ) ) == 0
			? previous->stamp : frame;
	}
	if ( view.next.Num() > 1 ) {
		qsort( view.next.Ptr(), view.next.Num(), sizeof( surfaceEntityPose_t ), R_SurfaceBuffer_ComparePoses );
	}
	view.poses.Swap( view.next );
	view.frame = frame;
	view.world = viewDef->renderWorld;
}

static int R_SurfaceBuffer_Kind( const drawSurf_t *surf ) {
	if ( surf->space->weaponDepthHack || surf->space->modelDepthHack != 0.0f ) {
		return SURFACE_KIND_WEAPON;
	}
	if ( surf->material->Deform() != DFRM_NONE ) {
		return SURFACE_KIND_MOVING;
	}
	const idRenderEntityLocal *entity = surf->space->entityDef;
	if ( entity == NULL || ( entity->parms.hModel != NULL && entity->parms.hModel->IsStaticWorldModel() ) ) {
		return SURFACE_KIND_STATIC;
	}
	if ( entity->parms.hModel == NULL || entity->parms.hModel->IsDynamicModel() != DM_STATIC || entity->parms.callback != NULL ) {
		return SURFACE_KIND_MOVING;
	}
	const surfaceViewPoses_t &view = surfacePoses[surfacePoseSlot];
	const surfaceEntityPose_t *pose = R_SurfaceBuffer_FindPose( view.poses, entity->index );
	return pose != NULL && pose->stamp < view.frame ? SURFACE_KIND_STATIC : SURFACE_KIND_MOVING;
}

/*
===============================================================================

Materials

===============================================================================
*/

static void R_SurfaceBuffer_StageMatrix( const textureStage_t &texture, const float *registers, float matrix[2][4] ) {
	memset( matrix, 0, sizeof( float ) * 8 );
	matrix[0][0] = 1.0f;
	matrix[1][1] = 1.0f;
	if ( texture.hasMatrix ) {
		float full[16];
		RB_GetShaderTextureMatrix( registers, &texture, full );
		matrix[0][0] = full[0];
		matrix[0][1] = full[4];
		matrix[0][3] = full[12];
		matrix[1][0] = full[1];
		matrix[1][1] = full[5];
		matrix[1][3] = full[13];
	}
}

static bool R_SurfaceBuffer_IsMetal( const idMaterial *material ) {
	const char *name = material->GetName();
	return material->GetSurfaceType() == SURFTYPE_METAL
		|| idStr::FindText( name, "metal", false ) >= 0
		|| idStr::FindText( name, "steel", false ) >= 0
		|| idStr::FindText( name, "chrome", false ) >= 0;
}

static idImage *R_SurfaceBuffer_Image( idImage *image, idImage *fallback ) {
	return image != NULL && image->GetOpts().textureType == TT_2D ? image : fallback;
}

/*
====================
R_SurfaceBuffer_ClassicMaterial

The first bump, diffuse and specular stages in effect. Two groups weighted by
the vertex color and its inverse are one blended surface: both normal maps
count, each by its group's weight.
====================
*/
static void R_SurfaceBuffer_ClassicMaterial( const drawSurf_t *surf, surfaceBufferDraw_t &draw ) {
	const idMaterial *material = surf->material;
	const float *registers = surf->shaderRegisters;
	const shaderStage_t *bump[2] = { NULL, NULL };
	const shaderStage_t *group = NULL;
	const shaderStage_t *specular = NULL;
	int color[2] = { SVC_IGNORE, SVC_IGNORE };
	int groups = 0;
	bool mirror = false;
	for ( int i = 0; i < material->GetNumStages(); i++ ) {
		const shaderStage_t *stage = material->GetStage( i );
		if ( stage->texture.dynamic == DI_MIRROR_RENDER || stage->texture.dynamic == DI_REFLECTION_RENDER ) {
			mirror = true;
		}
		if ( registers[stage->conditionRegister] == 0.0f ) {
			continue;
		}
		if ( stage->lighting == SL_BUMP ) {
			group = stage;
		} else if ( stage->lighting == SL_DIFFUSE ) {
			if ( groups < 2 ) {
				bump[groups] = group;
				color[groups] = stage->vertexColor;
			}
			groups++;
		} else if ( stage->lighting == SL_SPECULAR && specular == NULL ) {
			specular = stage;
		}
	}
	if ( groups == 0 ) {
		bump[0] = group;
	}

	surfaceBlock_t &block = draw.block;
	const bool drawBump = !r_skipBump.GetBool();
	if ( bump[0] != NULL && drawBump ) {
		draw.bump = R_SurfaceBuffer_Image( bump[0]->texture.image, draw.bump );
		block.normalInfo[0] = 1.0f;
		R_SurfaceBuffer_StageMatrix( bump[0]->texture, registers, block.bumpMatrix );
	}
	const bool blended = groups == 2 && ( ( color[0] == SVC_MODULATE && color[1] == SVC_INVERSE_MODULATE )
		|| ( color[0] == SVC_INVERSE_MODULATE && color[1] == SVC_MODULATE ) );
	if ( blended ) {
		block.layerInfo[0] = color[0] == SVC_MODULATE ? 1.0f : 2.0f;
		if ( bump[1] != NULL && drawBump ) {
			draw.blendBump = R_SurfaceBuffer_Image( bump[1]->texture.image, draw.blendBump );
			block.normalInfo[2] = 1.0f;
			R_SurfaceBuffer_StageMatrix( bump[1]->texture, registers, block.blendBumpMatrix );
		}
	}

	classicMaterial_t response;
	memset( &response, 0, sizeof( response ) );
	response.mirror = mirror;
	response.metal = R_SurfaceBuffer_IsMetal( material );
	response.specularStage = specular != NULL;
	if ( specular != NULL ) {
		float tint[3];
		for ( int c = 0; c < 3; c++ ) {
			tint[c] = Max( 0.0f, registers[specular->color.registers[c]] );
			block.specularColor[c] = tint[c];
		}
		response.specularLuminance = 0.2126f * tint[0] + 0.7152f * tint[1] + 0.0722f * tint[2];
		draw.specular = R_SurfaceBuffer_Image( specular->texture.image, draw.specular );
		block.specularColor[3] = mirror ? 0.0f : 0.25f;
		R_SurfaceBuffer_StageMatrix( specular->texture, registers, block.specularMatrix );
	}
	ClassicResponse( response, block.response[0], block.response[1] );
	block.response[2] = block.response[0];
	block.response[3] = block.response[1];
}

static void R_SurfaceBuffer_PBRMaterial( const pbrNativeMaterial_t &material, surfaceBufferDraw_t &draw ) {
	surfaceBlock_t &block = draw.block;
	int flags = 0;
	draw.bump = R_SurfaceBuffer_Image( material.normalImage, draw.bump );
	block.normalInfo[0] = static_cast<float>( material.normalFormat );
	block.normalInfo[1] = material.normalScale;
	draw.specular = R_SurfaceBuffer_Image( material.dataImage, globalImages->whiteImage );
	if ( ( material.dataFlags & 1 ) != 0 ) {
		flags |= SURFACE_DATA_PACKED;
	} else {
		if ( ( material.dataFlags & 2 ) != 0 ) {
			flags |= SURFACE_DATA_METALLIC;
			draw.metallic = R_SurfaceBuffer_Image( material.metallicImage, globalImages->whiteImage );
		}
		if ( ( material.dataFlags & 4 ) != 0 ) {
			flags |= SURFACE_DATA_ROUGHNESS;
		}
	}
	block.response[0] = material.roughness;
	block.response[1] = material.metallic;
	if ( material.blend.enabled ) {
		block.layerInfo[0] = material.blend.inverted ? 2.0f : 1.0f;
		draw.blendBump = R_SurfaceBuffer_Image( material.blend.normalImage, draw.blendBump );
		block.normalInfo[2] = static_cast<float>( material.blend.normalFormat );
		block.normalInfo[3] = material.blend.normalScale;
		draw.blendSpecular = R_SurfaceBuffer_Image( material.blend.dataImage, globalImages->whiteImage );
		if ( ( material.blend.dataFlags & 1 ) != 0 ) {
			flags |= SURFACE_DATA_LAYER_PACKED;
		}
		block.response[2] = material.blend.roughness;
		block.response[3] = material.blend.metallic;
	}
	block.layerInfo[1] = static_cast<float>( flags );
}

void R_SurfaceBuffer_Material( const drawSurf_t *surf, bool nativePBR, surfaceBufferDraw_t &draw ) {
	memset( &draw, 0, sizeof( draw ) );
	draw.bump = globalImages->flatNormalMap;
	draw.blendBump = globalImages->flatNormalMap;
	draw.specular = globalImages->blackImage;
	draw.blendSpecular = globalImages->whiteImage;
	draw.metallic = globalImages->whiteImage;
	draw.alpha = globalImages->whiteImage;
	surfaceBlock_t &block = draw.block;
	block.bumpMatrix[0][0] = block.bumpMatrix[1][1] = 1.0f;
	block.blendBumpMatrix[0][0] = block.blendBumpMatrix[1][1] = 1.0f;
	block.specularMatrix[0][0] = block.specularMatrix[1][1] = 1.0f;
	block.alphaMatrix[0][0] = block.alphaMatrix[1][1] = 1.0f;
	block.normalInfo[1] = block.normalInfo[3] = 1.0f;

	if ( !R_SurfaceBuffer_Draws( surf ) ) {
		return;
	}
	pbrNativeMaterial_t material;
	if ( nativePBR && R_PBRNative_Material( surf, false, material ) ) {
		R_SurfaceBuffer_PBRMaterial( material, draw );
	} else {
		R_SurfaceBuffer_ClassicMaterial( surf, draw );
	}
	block.layerInfo[2] = static_cast<float>( R_SurfaceBuffer_Kind( surf ) );
}

int R_SurfaceBuffer_AlphaStage( const drawSurf_t *surf, int stage, idImage *pbrAlbedo, bool inclusive, surfaceBufferDraw_t &draw ) {
	const idMaterial *material = surf->material;
	const float *registers = surf->shaderRegisters;
	memset( draw.block.alphaInfo, 0, sizeof( draw.block.alphaInfo ) );
	if ( material->Coverage() != MC_PERFORATED ) {
		return SURFACE_ALPHA_SOLID;
	}
	bool tests = false;
	for ( ; stage < material->GetNumStages(); stage++ ) {
		const shaderStage_t *tested = material->GetStage( stage );
		if ( !tested->hasAlphaTest || registers[tested->conditionRegister] == 0.0f ) {
			continue;
		}
		idImage *image = pbrAlbedo != NULL ? pbrAlbedo : tested->texture.image;
		if ( image == NULL || ( pbrAlbedo == NULL && tested->texture.texgen != TG_EXPLICIT ) ) {
			continue;
		}
		tests = true;
		const float scale = registers[tested->color.registers[3]];
		if ( scale <= 0.0f ) {
			continue;
		}
		draw.alpha = image;
		R_SurfaceBuffer_StageMatrix( tested->texture, registers, draw.block.alphaMatrix );
		draw.block.alphaInfo[0] = tested->alphaTestMode == GL_LESS ? -1.0f
			: ( tested->alphaTestMode == GL_EQUAL ? 2.0f : ( pbrAlbedo != NULL && inclusive ? 3.0f : 1.0f ) );
		draw.block.alphaInfo[1] = registers[tested->alphaTestRegister];
		draw.block.alphaInfo[2] = pbrAlbedo != NULL ? scale : Min( scale, 1.0f );
		return stage;
	}
	return tests ? SURFACE_ALPHA_EMPTY : SURFACE_ALPHA_SOLID;
}

bool R_SurfaceBuffer_PolygonOffset( const drawSurf_t *surf, int stage, float &units ) {
	const idMaterial *material = surf->material;
	if ( stage >= 0 && material->GetStage( stage )->privatePolygonOffset != 0.0f ) {
		units = material->GetStage( stage )->privatePolygonOffset;
		return true;
	}
	units = material->GetPolygonOffset();
	return material->TestMaterialFlag( MF_POLYGONOFFSET );
}

/*
===============================================================================

Uniforms and histories

===============================================================================
*/

void R_SurfaceBuffer_OcclusionExtent( int viewWidth, int viewHeight, int &width, int &height ) {
	width = ScaledExtent( viewWidth, R_SSAOHalfResolution() );
	height = ScaledExtent( viewHeight, R_SSAOHalfResolution() );
}

static bool R_SurfaceBuffer_HalfReflection( void ) {
	return r_screenReflectionResolution.GetInteger() != 1;
}

void R_SurfaceBuffer_ReflectionExtent( int viewWidth, int viewHeight, int &width, int &height ) {
	width = ScaledExtent( viewWidth, R_SurfaceBuffer_HalfReflection() );
	height = ScaledExtent( viewHeight, R_SurfaceBuffer_HalfReflection() );
}

static void R_SurfaceBuffer_ProjectionBlock( const viewDef_t *viewDef, float projection[4] ) {
	projection[0] = 1.0f / viewDef->projectionMatrix[0];
	projection[1] = 1.0f / viewDef->projectionMatrix[5];
	projection[2] = viewDef->projectionMatrix[8];
	projection[3] = viewDef->projectionMatrix[9];
}

// The world space's model-view matrix is a rotation and a translation, so its
// rows are the columns of the way back.
static void R_SurfaceBuffer_ViewToWorld( const viewDef_t *viewDef, float viewToWorld[3][4] ) {
	const float *modelView = viewDef->worldSpace.modelViewMatrix;
	for ( int row = 0; row < 3; row++ ) {
		viewToWorld[row][0] = modelView[row * 4 + 0];
		viewToWorld[row][1] = modelView[row * 4 + 1];
		viewToWorld[row][2] = modelView[row * 4 + 2];
		viewToWorld[row][3] = viewDef->renderView.vieworg[row];
	}
}

void R_SurfaceBuffer_OcclusionBlock( const viewDef_t *viewDef, int viewWidth, int viewHeight, occlusionBlock_t &block ) {
	memset( &block, 0, sizeof( block ) );
	const float *projection = viewDef->projectionMatrix;
	R_SurfaceBuffer_ProjectionBlock( viewDef, block.projection );
	block.depthInfo[0] = 0.5f * ( projection[10] - 1.0f );
	block.depthInfo[1] = -0.5f * projection[14];
	block.depthInfo[2] = r_ssaoMaxDistance.GetFloat();
	block.depthInfo[3] = 0.5f * static_cast<float>( viewHeight ) * idMath::Fabs( projection[5] );

	float method[4];
	R_SSAOMethodInfo( viewDef, method );
	const bool reference = R_SSAOMethod() == SSAO_METHOD_REFERENCE;
	block.params[0] = r_ssaoRadius.GetFloat();
	block.params[1] = static_cast<float>( idMath::ClampInt( 4, 32, r_ssaoSamples.GetInteger() ) );
	block.params[2] = reference ? 3.0f : 2.0f;
	block.params[3] = r_gtaoDepthMips.GetBool() && !reference ? static_cast<float>( SURFACE_DEPTH_MIPS ) : 0.0f;

	int width, height;
	R_SurfaceBuffer_OcclusionExtent( viewWidth, viewHeight, width, height );
	block.viewInfo[0] = static_cast<float>( viewWidth );
	block.viewInfo[1] = static_cast<float>( viewHeight );
	block.viewInfo[2] = static_cast<float>( width );
	block.viewInfo[3] = static_cast<float>( height );
	block.sourceInfo[3] = R_SSAOHalfResolution() ? 2.0f : 1.0f;
	block.bentInfo[0] = idMath::ClampFloat( 0.0f, 1.0f, r_gtaoBentNormals.GetFloat() );
	block.bentInfo[1] = method[2];
	block.bentInfo[3] = SURFACE_LEVEL_BIAS;
	block.frameInfo[0] = method[1];
	block.frameInfo[2] = SURFACE_HISTORY_FRAMES;
	R_SurfaceBuffer_ViewToWorld( viewDef, block.viewToWorld );
}

int R_SurfaceBuffer_DepthLevels( int consumers, const occlusionBlock_t &block, int available ) {
	const int occlusion = static_cast<int>( block.params[3] );
	const int levels = ( consumers & SURFACE_CONSUMER_REFLECTION ) != 0 ? SURFACE_DEPTH_MIPS : occlusion;
	return Min( levels, available );
}

void R_SurfaceBuffer_ReflectionBlock( const viewDef_t *viewDef, int viewWidth, int viewHeight, reflectionBlock_t &block ) {
	memset( &block, 0, sizeof( block ) );
	R_SurfaceBuffer_ProjectionBlock( viewDef, block.projection );
	int width, height;
	R_SurfaceBuffer_ReflectionExtent( viewWidth, viewHeight, width, height );
	block.viewInfo[0] = static_cast<float>( viewWidth );
	block.viewInfo[1] = static_cast<float>( viewHeight );
	block.viewInfo[2] = static_cast<float>( width );
	block.viewInfo[3] = static_cast<float>( height );
	block.sourceInfo[3] = R_SurfaceBuffer_HalfReflection() ? 2.0f : 1.0f;
	block.march[0] = r_screenReflectionMaxDistance.GetFloat();
	block.march[1] = static_cast<float>( SURFACE_REFLECTION_STEP_SCALE * r_screenReflectionSteps.GetInteger() );
	block.march[3] = 0.5f * static_cast<float>( viewHeight ) * idMath::Fabs( viewDef->projectionMatrix[5] );
	block.material[0] = r_screenReflectionIntensity.GetFloat() / SURFACE_REFLECTION_UNIT_INTENSITY;
	block.material[1] = r_screenReflectionMaxRoughness.GetFloat();
	block.material[2] = viewDef->roomCube != NULL ? static_cast<float>( Max( 1, viewDef->roomCube->GetOpts().numLevels ) - 1 ) : -1.0f;
	block.frameInfo[2] = SURFACE_HISTORY_FRAMES;
	R_SurfaceBuffer_ViewToWorld( viewDef, block.viewToWorld );
}

typedef struct surfaceCameraHistory_s {
	bool						valid;
	int							frame;
	int							generation;
	unsigned int				cutGeneration;
	const idRenderWorldLocal *	world;
	float						modelView[16];
	float						projection[4];
	float						viewInfo[4];
} surfaceCameraHistory_t;

static surfaceCameraHistory_t surfaceCameras[SURFACE_HISTORY_COUNT][SURFACE_HISTORY_SLOTS];

const char *R_SurfaceBuffer_HistoryDecline( const viewDef_t *viewDef, int history ) {
	if ( !( history == SURFACE_HISTORY_REFLECTION ? r_screenReflectionTemporal : r_gtaoTemporal ).GetBool() ) {
		return "off";
	}
	if ( history == SURFACE_HISTORY_OCCLUSION && R_SSAOMethod() == SSAO_METHOD_REFERENCE ) {
		return "reference";
	}
	if ( viewDef->splitscreenActive ) {
		// Splitscreen players share slot 0 and one set of textures.
		return "splitscreen";
	}
	if ( tr.tiledViewport[0] != 0
			&& ( tr.tiledViewport[0] != tr.tiledWindow[0] || tr.tiledViewport[1] != tr.tiledWindow[1] ) ) {
		// The tiles of one oversized capture are not consecutive frames.
		return "tiled capture";
	}
	return NULL;
}

template<typename block_t>
static bool R_SurfaceBuffer_BeginCamera( int which, const viewDef_t *viewDef, int frame, int generation, block_t &block ) {
	const surfaceCameraHistory_t &history = surfaceCameras[which][R_SurfaceBuffer_Slot( viewDef )];
	// The filter averages the sixteen patterns of one frame. A golden fraction
	// of all sixteen per frame gives each texel slices far apart over the
	// frames it keeps.
	const float turn = static_cast<float>( frame & 7 ) * 0.61803399f;
	block.frameInfo[0] = 16.0f * ( turn - idMath::Floor( turn ) );
	block.frameInfo[1] = 0.0f;
	if ( !history.valid || history.frame != frame - 1 || history.generation != generation
			|| history.world != viewDef->renderWorld || history.cutGeneration != viewDef->temporalHistoryGeneration
			|| ( viewDef->renderView.forceUpdate && !viewDef->temporalCaptureFrame )
			|| memcmp( history.viewInfo, block.viewInfo, sizeof( history.viewInfo ) ) != 0 ) {
		return false;
	}
	// A field of view that jumps is a cut; one that glides reprojects.
	if ( idMath::Fabs( history.projection[0] / block.projection[0] - 1.0f ) > 0.1f ) {
		return false;
	}
	const float *current = viewDef->worldSpace.modelViewMatrix;
	const float *previous = history.modelView;
	for ( int row = 0; row < 3; row++ ) {
		// previous * inverse( current ), both rigid
		float offset = previous[12 + row];
		for ( int column = 0; column < 3; column++ ) {
			block.reproject[row][column] = previous[row] * current[column]
				+ previous[4 + row] * current[4 + column] + previous[8 + row] * current[8 + column];
			offset -= block.reproject[row][column] * current[12 + column];
		}
		block.reproject[row][3] = offset;
	}
	// A turn past 30 degrees or a jump past 128 units in one frame is a cut.
	if ( block.reproject[2][2] < 0.866f
			|| Square( block.reproject[0][3] ) + Square( block.reproject[1][3] ) + Square( block.reproject[2][3] ) > Square( 128.0f ) ) {
		return false;
	}
	memcpy( block.previousProjection, history.projection, sizeof( block.previousProjection ) );
	block.frameInfo[1] = 1.0f;
	return true;
}

template<typename block_t>
static void R_SurfaceBuffer_EndCamera( int which, const viewDef_t *viewDef, int frame, int generation, const block_t &block ) {
	surfaceCameraHistory_t &history = surfaceCameras[which][R_SurfaceBuffer_Slot( viewDef )];
	history.valid = true;
	history.frame = frame;
	history.generation = generation;
	history.cutGeneration = viewDef->temporalHistoryGeneration;
	history.world = viewDef->renderWorld;
	memcpy( history.modelView, viewDef->worldSpace.modelViewMatrix, sizeof( history.modelView ) );
	memcpy( history.projection, block.projection, sizeof( history.projection ) );
	memcpy( history.viewInfo, block.viewInfo, sizeof( history.viewInfo ) );
}

bool R_SurfaceBuffer_BeginHistory( const viewDef_t *viewDef, int frame, int generation, occlusionBlock_t &block ) {
	return R_SurfaceBuffer_BeginCamera( SURFACE_HISTORY_OCCLUSION, viewDef, frame, generation, block );
}

bool R_SurfaceBuffer_BeginHistory( const viewDef_t *viewDef, int frame, int generation, reflectionBlock_t &block ) {
	const bool usable = R_SurfaceBuffer_BeginCamera( SURFACE_HISTORY_REFLECTION, viewDef, frame, generation, block );
	// The reflection pass turns its step offsets by a fraction of one step.
	block.frameInfo[0] /= 16.0f;
	return usable;
}

void R_SurfaceBuffer_EndHistory( const viewDef_t *viewDef, int frame, int generation, const occlusionBlock_t &block ) {
	R_SurfaceBuffer_EndCamera( SURFACE_HISTORY_OCCLUSION, viewDef, frame, generation, block );
}

void R_SurfaceBuffer_EndHistory( const viewDef_t *viewDef, int frame, int generation, const reflectionBlock_t &block ) {
	R_SurfaceBuffer_EndCamera( SURFACE_HISTORY_REFLECTION, viewDef, frame, generation, block );
}

void R_SurfaceBuffer_ResetHistory( void ) {
	for ( int i = 0; i < SURFACE_HISTORY_SLOTS; i++ ) {
		for ( int which = 0; which < SURFACE_HISTORY_COUNT; which++ ) {
			surfaceCameras[which][i].valid = false;
		}
		surfacePoses[i].frame = -1;
		surfacePoses[i].world = NULL;
	}
}

/*
===============================================================================

Room cubes

===============================================================================
*/

enum surfaceRoomState_t {
	SURFACE_ROOM_UNKNOWN,
	SURFACE_ROOM_BARE,
	SURFACE_ROOM_BAKED
};

typedef struct surfaceRooms_s {
	const idRenderWorldLocal *	world;
	idStr						map;
	idList<byte>				states;		// surfaceRoomState_t per portal area
	int							area;		// of the image
	idImage *					image;
	idList<idVec3>				points;		// where each cube was captured, once pointKnown
	idList<byte>				pointKnown;
} surfaceRooms_t;

static surfaceRooms_t surfaceRooms;

void R_SurfaceBuffer_ForgetRoomCubes( void ) {
	surfaceRooms.world = NULL;
	surfaceRooms.map.Clear();
	surfaceRooms.states.Clear();
	surfaceRooms.area = -1;
	surfaceRooms.image = NULL;
	surfaceRooms.points.Clear();
	surfaceRooms.pointKnown.Clear();
}

/*
==================
R_SurfaceBuffer_RoomCubePoint

Where an area's cube is captured from: the point of a grid over its bounds that
stands farthest from everything outside the area, solid included. False when no
point of the grid lies in the area.
==================
*/
bool R_SurfaceBuffer_RoomCubePoint( const idRenderWorldLocal *world, int area, idVec3 &point ) {
	const int width = 12;
	const int height = 6;
	const idBounds &bounds = world->portalAreas[area].globalBounds;
	if ( bounds.IsCleared() ) {
		return false;
	}
	const idVec3 size = bounds[1] - bounds[0];
	idVec3 inside[width * width * height];
	idVec3 outside[width * width * height];
	int numInside = 0;
	int numOutside = 0;
	for ( int z = 0; z < height; ++z ) {
		for ( int y = 0; y < width; ++y ) {
			for ( int x = 0; x < width; ++x ) {
				const idVec3 at( bounds[0].x + size.x * ( x + 0.5f ) / width, bounds[0].y + size.y * ( y + 0.5f ) / width,
					bounds[0].z + size.z * ( z + 0.5f ) / height );
				if ( world->PointInArea( at ) == area ) {
					inside[numInside++] = at;
				} else {
					outside[numOutside++] = at;
				}
			}
		}
	}
	const idVec3 middle = bounds.GetCenter();
	float bestRoom = -1.0f;
	float bestOffset = 0.0f;
	for ( int i = 0; i < numInside; ++i ) {
		// Nothing outside the bounds belongs to the area either.
		float room = idMath::INFINITY;
		for ( int axis = 0; axis < 3; ++axis ) {
			room = Min( room, Min( inside[i][axis] - bounds[0][axis], bounds[1][axis] - inside[i][axis] ) );
		}
		room *= room;
		for ( int j = 0; j < numOutside && room > bestRoom; ++j ) {
			room = Min( room, ( inside[i] - outside[j] ).LengthSqr() );
		}
		const float offset = ( inside[i] - middle ).LengthSqr();
		if ( room > bestRoom || ( room == bestRoom && offset < bestOffset ) ) {
			bestRoom = room;
			bestOffset = offset;
			point = inside[i];
		}
	}
	return numInside > 0;
}

void R_SurfaceBuffer_RoomCubeName( const idRenderWorldLocal *world, int area, idStr &name ) {
	idStr map = world->mapName;
	map.BackSlashesToSlashes();
	map.StripFileExtension();
	map.StripLeadingOnce( "maps/" );
	name = va( "env/rooms/%s/area%i", map.c_str(), area );
}

static bool R_SurfaceBuffer_ViewHasProbe( const viewDef_t *viewDef ) {
	if ( !r_rendererReflectionProbes.GetBool() ) {
		return false;
	}
	for ( const viewLight_t *light = viewDef->viewLights; light != NULL; light = light->next ) {
		if ( light->lightShader != NULL && light->lightShader->HasSpecularProbe() ) {
			return true;
		}
	}
	return false;
}

void R_SurfaceBuffer_SelectRoomCube( viewDef_t *viewDef ) {
	viewDef->roomCube = NULL;
	viewDef->glassCube = NULL;
	viewDef->glassCubeParallax = false;
#if !defined( OPENQ4_RENDERER_GLES_MODULE )	// no pass there draws the buffer
	const bool reflections = r_screenReflectionRoomCubes.GetBool()
		&& ( R_SurfaceBuffer_Consumers( viewDef ) & SURFACE_CONSUMER_REFLECTION ) != 0
		&& R_SurfaceBuffer_Decline( viewDef ) == SURFACE_DECLINE_NONE;
	const bool glass = r_glassRoomCubes.GetInteger() > 0 && r_rendererModernQuality.GetBool()
		&& R_SurfaceBuffer_DeclineView( viewDef ) == SURFACE_DECLINE_NONE;
	if ( !reflections && !glass ) {
		return;
	}
	const idRenderWorldLocal *world = viewDef->renderWorld;
	const int area = viewDef->areaNum;
	if ( world == NULL || area < 0 || area >= world->numPortalAreas || R_SurfaceBuffer_ViewHasProbe( viewDef ) ) {
		return;
	}
	if ( surfaceRooms.world != world || surfaceRooms.map != world->mapName || surfaceRooms.states.Num() != world->numPortalAreas ) {
		R_SurfaceBuffer_ForgetRoomCubes();
		surfaceRooms.world = world;
		surfaceRooms.map = world->mapName;
		surfaceRooms.states.SetNum( world->numPortalAreas );
		memset( surfaceRooms.states.Ptr(), SURFACE_ROOM_UNKNOWN, surfaceRooms.states.Num() );
		surfaceRooms.points.SetNum( world->numPortalAreas );
		surfaceRooms.pointKnown.SetNum( world->numPortalAreas );
		memset( surfaceRooms.pointKnown.Ptr(), 0, surfaceRooms.pointKnown.Num() );
	}
	byte &state = surfaceRooms.states[area];
	if ( state == SURFACE_ROOM_BARE ) {
		return;
	}
	if ( surfaceRooms.area != area || surfaceRooms.image == NULL || !surfaceRooms.image->IsLoaded() ) {
		idStr name;
		R_SurfaceBuffer_RoomCubeName( world, area, name );
		if ( state == SURFACE_ROOM_UNKNOWN ) {
			state = fileSystem->ReadFile( va( "%s_px.tga", name.c_str() ), NULL, NULL ) > 0 ? SURFACE_ROOM_BAKED : SURFACE_ROOM_BARE;
		}
		if ( state == SURFACE_ROOM_BARE ) {
			return;
		}
		// Its smaller levels are what a rough surface reads.
		surfaceRooms.image = globalImages->ImageFromFile( name.c_str(), TF_DEFAULT, TR_CLAMP, TD_HIGH_QUALITY, CF_NATIVE, false );
		surfaceRooms.area = area;
	}
	if ( surfaceRooms.image == NULL || !surfaceRooms.image->IsLoaded() || surfaceRooms.image->IsDefaulted()
			|| surfaceRooms.image->GetOpts().textureType != TT_CUBIC ) {
		state = SURFACE_ROOM_BARE;
		surfaceRooms.image = NULL;
		return;
	}
	if ( reflections ) {
		viewDef->roomCube = surfaceRooms.image;
	}
	if ( !glass ) {
		return;
	}
	viewDef->glassCube = surfaceRooms.image;
	if ( r_glassRoomCubes.GetInteger() < 2 ) {
		return;
	}
	// The bake captured the cube from this same point.
	if ( !surfaceRooms.pointKnown[area] ) {
		if ( !R_SurfaceBuffer_RoomCubePoint( world, area, surfaceRooms.points[area] ) ) {
			return;
		}
		surfaceRooms.pointKnown[area] = 1;
	}
	viewDef->glassCubeParallax = true;
	viewDef->glassCubeBounds = world->portalAreas[area].globalBounds;
	viewDef->glassCubeOrigin = surfaceRooms.points[area];
#endif
}

static bool R_SurfaceBuffer_StageReflects( const textureStage_t *texture ) {
	return texture->texgen == TG_REFLECT_CUBE && texture->cinematic == NULL && texture->dynamic == DI_STATIC;
}

bool R_SurfaceBuffer_StageParallax( const viewDef_t *viewDef, const textureStage_t *texture ) {
	return viewDef != NULL && viewDef->glassCube != NULL && viewDef->glassCubeParallax && R_SurfaceBuffer_StageReflects( texture );
}

idImage *R_SurfaceBuffer_StageCube( const viewDef_t *viewDef, const textureStage_t *texture, idImage *image ) {
	if ( viewDef != NULL && viewDef->glassCube != NULL && R_SurfaceBuffer_StageReflects( texture ) ) {
		return viewDef->glassCube;
	}
	return viewDef != NULL && viewDef->roomCube != NULL && viewDef == surfaceRoomView && surfaceRoomFrame == backEnd.frameCount
		&& R_SurfaceBuffer_StageReflects( texture ) ? viewDef->roomCube : image;
}

/*
===============================================================================

Images

===============================================================================
*/

static idImage *R_SurfaceBuffer_ScratchImage( surfaceBufferImages_t &images, const char *name, textureFormat_t format, int width, int height ) {
	idImageOpts opts;
	opts.textureType = TT_2D;
	opts.format = format;
	opts.width = width;
	opts.height = height;
	opts.numLevels = 1;
	opts.numMSAASamples = 0;
	opts.isPersistant = true;
	idImage *image = globalImages->ScratchImage( name, &opts, TF_NEAREST, TR_CLAMP, format == FMT_DEPTH ? TD_DEPTH : TD_DEFAULT );
	images.allocated |= image != NULL;
	return image;
}

static void R_SurfaceBuffer_FreeRenderTexture( idRenderTexture *&target ) {
	if ( target != NULL ) {
		tr.DestroyRenderTexture( target );
		target = NULL;
	}
}

static void R_SurfaceBuffer_FreeImage( idImage *&image ) {
	if ( image != NULL ) {
		image->PurgeImage();
		image = NULL;
	}
}

bool R_SurfaceBuffer_EnsureTarget( surfaceBufferImages_t &images, surfaceBufferTarget_t &target, const char *name, int width, int height ) {
	idImage *image = R_SurfaceBuffer_ScratchImage( images, name, FMT_RGBA16F, width, height );
	if ( image == NULL ) {
		return false;
	}
	if ( target.image != image ) {
		R_SurfaceBuffer_FreeRenderTexture( target.target );
	}
	target.image = image;
	if ( target.target == NULL ) {
		target.target = tr.CreateRenderTexture( image, NULL );
	}
	return target.target != NULL && target.target->EnsureDeviceHandle();
}

static bool R_SurfaceBuffer_EnsureSurfaceColor( surfaceBufferImages_t &images, int width, int height ) {
	idImage *image = R_SurfaceBuffer_ScratchImage( images, "_surfaceBuffer", FMT_RGBA16F, width, height );
	if ( image == NULL ) {
		return false;
	}
	if ( images.surface.image != image ) {
		R_SurfaceBuffer_FreeRenderTexture( images.surface.target );
	}
	images.surface.image = image;
	return image->IsLoaded();
}

static void R_SurfaceBuffer_FreeOwnDepth( surfaceBufferImages_t &images ) {
	if ( images.ownDepth != NULL ) {
		R_SurfaceBuffer_FreeRenderTexture( images.surface.target );
		R_SurfaceBuffer_FreeImage( images.ownDepth );
		images.boundDepth = NULL;
	}
}

bool R_SurfaceBuffer_EnsureSurfaceImage( surfaceBufferImages_t &images, int width, int height ) {
	R_SurfaceBuffer_FreeOwnDepth( images );
	return R_SurfaceBuffer_EnsureSurfaceColor( images, width, height );
}

bool R_SurfaceBuffer_EnsureSurface( surfaceBufferImages_t &images, idImage *sceneDepth, int width, int height ) {
	if ( !R_SurfaceBuffer_EnsureSurfaceColor( images, width, height ) ) {
		return false;
	}
	idImage *depth = sceneDepth;
	if ( depth == NULL ) {
		depth = images.ownDepth = R_SurfaceBuffer_ScratchImage( images, "_surfaceBufferDepth", FMT_DEPTH, width, height );
		if ( depth == NULL ) {
			return false;
		}
	} else {
		R_SurfaceBuffer_FreeOwnDepth( images );
	}
	if ( images.boundDepth != depth ) {
		R_SurfaceBuffer_FreeRenderTexture( images.surface.target );
		images.boundDepth = depth;
	}
	if ( images.surface.target == NULL ) {
		images.surface.target = tr.CreateRenderTexture( images.surface.image, depth );
	}
	return images.surface.target != NULL && images.surface.target->EnsureDeviceHandle();
}

// Two RGBA16F images under one target; true through remade when either is new.
static bool R_SurfaceBuffer_EnsurePair( surfaceBufferImages_t &images, surfaceBufferPair_t &pair, const char *const names[2],
		int width, int height, bool &remade ) {
	for ( int i = 0; i < 2; i++ ) {
		const uint64_t storage = pair.images[i] != NULL ? pair.images[i]->GetStorageGeneration() : 0;
		idImage *image = R_SurfaceBuffer_ScratchImage( images, names[i], FMT_RGBA16F, width, height );
		if ( image == NULL ) {
			return false;
		}
		if ( pair.images[i] != image || image->GetStorageGeneration() != storage ) {
			remade = true;
			pair.images[i] = image;
			R_SurfaceBuffer_FreeRenderTexture( pair.target );
		}
	}
	if ( pair.target == NULL ) {
		pair.target = tr.CreateRenderTexture( pair.images[0], NULL, pair.images[1] );
	}
	return pair.target != NULL && pair.target->EnsureDeviceHandle();
}

static void R_SurfaceBuffer_FreePair( surfaceBufferPair_t &pair ) {
	R_SurfaceBuffer_FreeRenderTexture( pair.target );
	R_SurfaceBuffer_FreeImage( pair.images[0] );
	R_SurfaceBuffer_FreeImage( pair.images[1] );
}

bool R_SurfaceBuffer_EnsureHistory( surfaceBufferImages_t &images, int history, int slot, int width, int height ) {
	static const char *const names[SURFACE_HISTORY_COUNT][SURFACE_HISTORY_SLOTS][2][2] = {
		{ { { "_surfaceHistoryA", "_surfaceHistoryInfoA" }, { "_surfaceHistoryB", "_surfaceHistoryInfoB" } },
			{ { "_surfaceHistoryA1", "_surfaceHistoryInfoA1" }, { "_surfaceHistoryB1", "_surfaceHistoryInfoB1" } } },
		{ { { "_surfaceReflectionHistoryA", "_surfaceReflectionHistoryInfoA" }, { "_surfaceReflectionHistoryB", "_surfaceReflectionHistoryInfoB" } },
			{ { "_surfaceReflectionHistoryA1", "_surfaceReflectionHistoryInfoA1" }, { "_surfaceReflectionHistoryB1", "_surfaceReflectionHistoryInfoB1" } } }
	};
	surfaceHistoryImages_t &held = images.history[history];
	bool remade = false;
	const bool ready = R_SurfaceBuffer_EnsurePair( images, held.frames[slot][0], names[history][slot][0], width, height, remade )
		&& R_SurfaceBuffer_EnsurePair( images, held.frames[slot][1], names[history][slot][1], width, height, remade );
	held.generation += remade ? 1 : 0;
	return ready;
}

void R_SurfaceBuffer_FreeHistory( surfaceBufferImages_t &images, int history ) {
	for ( int slot = 0; slot < SURFACE_HISTORY_SLOTS; slot++ ) {
		R_SurfaceBuffer_FreePair( images.history[history].frames[slot][0] );
		R_SurfaceBuffer_FreePair( images.history[history].frames[slot][1] );
	}
}

bool R_SurfaceBuffer_EnsureReflection( surfaceBufferImages_t &images, int width, int height ) {
	static const char *const names[2] = { "_surfaceReflection", "_surfaceReflectionInfo" };
	bool remade = false;
	return R_SurfaceBuffer_EnsurePair( images, images.reflection, names, width, height, remade )
		&& R_SurfaceBuffer_EnsureTarget( images, images.reflectionFilter[0], "_surfaceReflectionFilterA", width, height )
		&& R_SurfaceBuffer_EnsureTarget( images, images.reflectionFilter[1], "_surfaceReflectionFilterB", width, height );
}

void R_SurfaceBuffer_FreeReflection( surfaceBufferImages_t &images ) {
	R_SurfaceBuffer_FreePair( images.reflection );
	for ( int i = 0; i < 2; i++ ) {
		R_SurfaceBuffer_FreeRenderTexture( images.reflectionFilter[i].target );
		R_SurfaceBuffer_FreeImage( images.reflectionFilter[i].image );
	}
	R_SurfaceBuffer_FreeHistory( images, SURFACE_HISTORY_REFLECTION );
}

void R_SurfaceBuffer_FreeUnused( surfaceBufferImages_t &images, int consumers ) {
	if ( ( consumers & SURFACE_CONSUMER_OCCLUSION ) == 0 ) {
		R_SurfaceBuffer_FreeRenderTexture( images.occlusion.target );
		R_SurfaceBuffer_FreeImage( images.occlusion.image );
		R_SurfaceBuffer_FreeRenderTexture( images.filter.target );
		R_SurfaceBuffer_FreeImage( images.filter.image );
		R_SurfaceBuffer_FreeHistory( images, SURFACE_HISTORY_OCCLUSION );
	}
	if ( ( consumers & SURFACE_CONSUMER_REFLECTION ) == 0 ) {
		R_SurfaceBuffer_FreeReflection( images );
	}
}

void R_SurfaceBuffer_FreeImages( surfaceBufferImages_t &images ) {
	R_SurfaceBuffer_FreeRenderTexture( images.surface.target );
	R_SurfaceBuffer_FreeImage( images.surface.image );
	R_SurfaceBuffer_FreeImage( images.ownDepth );
	images.boundDepth = NULL;
	R_SurfaceBuffer_FreeUnused( images, 0 );
	images.allocated = false;
}

void R_SurfaceBuffer_ForgetImages( surfaceBufferImages_t &images ) {
	delete images.surface.target;
	delete images.occlusion.target;
	delete images.filter.target;
	delete images.reflection.target;
	delete images.reflectionFilter[0].target;
	delete images.reflectionFilter[1].target;
	for ( int history = 0; history < SURFACE_HISTORY_COUNT; history++ ) {
		for ( int slot = 0; slot < SURFACE_HISTORY_SLOTS; slot++ ) {
			delete images.history[history].frames[slot][0].target;
			delete images.history[history].frames[slot][1].target;
		}
	}
	memset( &images, 0, sizeof( images ) );
}

/*
===============================================================================

Report

===============================================================================
*/

static surfaceBufferStatus_t surfaceStatus;
static bool surfaceStatusSet = false;

void R_SurfaceBuffer_Report( const surfaceBufferStatus_t &status ) {
	surfaceStatus = status;
	surfaceStatusSet = true;
}

static int R_SurfaceBuffer_CountHistories( const surfaceBufferImages_t &images, int history ) {
	int count = 0;
	for ( int slot = 0; slot < SURFACE_HISTORY_SLOTS; slot++ ) {
		count += images.history[history].frames[slot][0].images[0] != NULL ? 1 : 0;
	}
	return count;
}

void R_SurfaceBuffer_CountBytes( const surfaceBufferImages_t &images, surfaceBufferStatus_t &status ) {
	surfaceUse_t use;
	use.ownDepth = images.ownDepth != NULL;
	use.occlusion = images.occlusion.image != NULL;
	use.halfOcclusion = R_SSAOHalfResolution();
	use.occlusionHistories = R_SurfaceBuffer_CountHistories( images, SURFACE_HISTORY_OCCLUSION );
	use.reflection = images.reflection.images[0] != NULL;
	use.halfReflection = R_SurfaceBuffer_HalfReflection();
	use.reflectionHistories = R_SurfaceBuffer_CountHistories( images, SURFACE_HISTORY_REFLECTION );
	status.bytes = MemoryEstimate( status.targetWidth, status.targetHeight, use );
}

void R_SurfaceBuffer_Info_f( const idCmdArgs &args ) {
	(void)args;
#if defined( OPENQ4_RENDERER_GLES_MODULE )
	common->Printf( "surface buffer: opengl-es-module, 0 bytes\n" );
#else
	R_RenderThread_Sync( "surface buffer status" );
	if ( !surfaceStatusSet ) {
		common->Printf( "surface buffer: %s, no view has asked for it; 0 bytes\n", r_surfaceBuffer.GetBool() ? "on" : "off" );
		return;
	}
	const surfaceBufferStatus_t &s = surfaceStatus;
	common->Printf( "surface buffer: %s: %s, %u bytes\n", s.backend,
		s.decline == SURFACE_DECLINE_NONE ? "drawn" : DeclineName( s.decline ), static_cast<unsigned int>( s.bytes ) );
	if ( s.decline != SURFACE_DECLINE_NONE ) {
		return;
	}
	common->Printf( "  target %dx%d, view %dx%d, %s, %s depth\n", s.targetWidth, s.targetHeight, s.viewWidth, s.viewHeight,
		s.merged ? "in the depth prepass" : "own pass", s.ownDepth ? "own" : "scene" );
	common->Printf( "  surfaces %d (moving %d, native PBR %d), consumers%s%s%s\n", s.surfaces, s.moving, s.nativePBR,
		( s.consumers & SURFACE_CONSUMER_OCCLUSION ) != 0 ? " occlusion" : "",
		( s.consumers & SURFACE_CONSUMER_REFLECTION ) != 0 ? " reflection" : "",
		( s.consumers & SURFACE_CONSUMER_DEBUG ) != 0 ? " debug" : "" );
	common->Printf( "  occlusion %s %dx%d, depth levels %d %s, bent normals %s, history %s\n", s.occlusion ? "drawn" : "not drawn",
		s.occlusionWidth, s.occlusionHeight, s.depthLevels, s.levelsDispatched ? "in one dispatch" : "one by one", s.bent ? "on" : "off", s.history != NULL ? s.history : "off" );
	common->Printf( "  reflection %s %dx%d, history %s, room cube %s\n", s.reflection ? "drawn" : "not drawn",
		s.reflectionWidth, s.reflectionHeight, s.reflectionHistory != NULL ? s.reflectionHistory : "off", s.roomCube ? "yes" : "none" );
#endif
}
