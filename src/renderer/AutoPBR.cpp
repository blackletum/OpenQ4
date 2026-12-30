// Copyright (C) 2026 DarkMatter Productions
#include "../idlib/precompiled.h"
#pragma hdrstop

#include "tr_local.h"
#include "RendererResourceSettings.h"
#include "AutoPBR.h"
#include "AutoPBRDefaults.h"
#if !defined( OPENQ4_RENDERER_VK_MODULE ) && !defined( OPENQ4_RENDERER_GLES_MODULE )
#include "draw_pbr.h"
#endif

#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace openq4;

static const char * const	AUTO_PBR_RULES_FILE = "materials/autopbr.rules";
// A map has a few thousand diffuse maps. Past this many remembered names the
// cache starts over instead of growing.
static const size_t			AUTO_PBR_MAX_CACHED_STEMS = 16384;

enum {
	AUTO_PBR_LAYER_LIVE,
	AUTO_PBR_LAYER_FILE,
	AUTO_PBR_LAYER_BUILTIN,
	AUTO_PBR_NUM_LAYERS
};
static const char * const	autoPBRLayerNames[AUTO_PBR_NUM_LAYERS] = { "live", "file", "built-in" };

typedef struct autoPBRState_s {
	bool	active;
	bool	classify;
	bool	sidecars;
	bool	locked;		// a pure server or fs_restrict decides which files may be read
} autoPBRState_t;

static_assert( autopbr::MAX_IMAGE_PROGRAM_LENGTH == MAX_IMAGE_NAME - 1, "a sidecar image program must fit an image name" );

static bool operator!=( const autoPBRState_t &a, const autoPBRState_t &b ) {
	return a.active != b.active || a.classify != b.classify || a.sidecars != b.sidecars || a.locked != b.locked;
}

// Everything but the sidecar cache changes on the main thread only.
//
// Nothing under the mutex reads a file or prints. Either can redraw the
// loading screen, whose frame comes back to R_CheckAutoPBR and parses the
// materials that screen uses, on the thread that would already hold it.
struct autoPBRRuntime_t {
	std::mutex				mutex;			// materials may be parsed off the main thread
	autopbr::Table			layers[AUTO_PBR_NUM_LAYERS];
	bool					builtinParsed = false;
	autoPBRState_t			state = {};
	std::unordered_map<std::string, unsigned char> sidecars;	// stem -> SidecarBit, 0 = none
	bool					refresh = false;		// parsed materials may no longer match
	bool					freeInteractions = false;
	bool					rereadMaps = false;		// loaded maps may come from files that are no longer allowed
	bool					warnedUnsupported = false;
	// since the cache was last cleared
	int						probedStems = 0;
	int						cacheHits = 0;
	int						filesFound = 0;
	double					probeMsec = 0.0;
};

// Never destroyed: a material parsed or freed during shutdown may still ask.
static autoPBRRuntime_t &R_AutoPBR_Runtime( void ) {
	static autoPBRRuntime_t *runtime = new autoPBRRuntime_t;
	return *runtime;
}

/*
===============================================================================

State

===============================================================================
*/

static const char *R_AutoPBR_UnsupportedReason( void ) {
#if !defined( OPENQ4_RENDERER_VK_MODULE ) && !defined( OPENQ4_RENDERER_GLES_MODULE )
	return RB_GLPBR_Supported() ? NULL : "native PBR lighting needs GLSL 1.30 beside the fixed-function pipeline";
#elif defined( OPENQ4_RENDERER_GLES_MODULE )
	return "the OpenGL ES renderer has no native PBR lighting";
#else
	return NULL;
#endif
}

// The list of paks a pure session may read from is empty outside one.
static bool R_AutoPBR_FilesLocked( void ) {
	int checksums[ MAX_PURE_PAKS + 1 ];
	fileSystem->GetPureServerChecksums( checksums, -1, NULL );
	return checksums[ 0 ] != 0 || cvarSystem->GetCVarBool( "fs_restrict" );
}

static autoPBRState_t R_AutoPBR_WantedState( void ) {
	autoPBRState_t state = {};
	if ( ( !r_pbrInferFromLegacyMaterials.GetBool() && !r_pbrSidecarMaps.GetBool() )
			|| !r_pbrMaterials.GetBool() || !r_rendererModernQuality.GetBool() || !glConfig.isInitialized ) {
		return state;
	}
	const char *unsupported = R_AutoPBR_UnsupportedReason();
	if ( unsupported != NULL ) {
		autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
		if ( !runtime.warnedUnsupported ) {
			runtime.warnedUnsupported = true;
			common->Printf( "Automatic PBR materials stay classic: %s\n", unsupported );
		}
		return state;
	}
	state.active = true;
	state.classify = r_pbrInferFromLegacyMaterials.GetBool();
	state.sidecars = r_pbrSidecarMaps.GetBool();
	state.locked = R_AutoPBR_FilesLocked();
	return state;
}

static void R_AutoPBR_ClearSidecarsLocked( autoPBRRuntime_t &runtime ) {
	runtime.sidecars.clear();
	runtime.probedStems = 0;
	runtime.cacheHits = 0;
	runtime.filesFound = 0;
	runtime.probeMsec = 0.0;
	runtime.refresh = true;
}

/*
================
R_AutoPBR_LoadRulesFile

The file's rules come before the built-in ones, or replace them. A file with
an error is refused as a whole. On the console's request what was in force
before stays, so an author can correct a slip; otherwise nothing does, since it
may come from a search path that is no longer allowed. The file system answers
for a pure server: a loose file is then not there to be read.
================
*/
static void R_AutoPBR_LoadRulesFile( autoPBRRuntime_t &runtime, bool console ) {
	autopbr::ParseError error;
	if ( !runtime.builtinParsed ) {
		autopbr::Table builtin;
		const bool parsed = autopbr::ParseTable( OPENQ4_AUTO_PBR_DEFAULT_TABLE, sizeof( OPENQ4_AUTO_PBR_DEFAULT_TABLE ) - 1, builtin, error );
		{
			const std::lock_guard<std::mutex> lock( runtime.mutex );
			runtime.builtinParsed = true;
			runtime.layers[AUTO_PBR_LAYER_BUILTIN] = builtin;
		}
		if ( !parsed ) {
			common->Warning( "built-in PBR rules, line %d: %s", error.line, error.message );
		}
	}

	autopbr::Table rules;
	bool accepted = false;
	const int length = fileSystem->ReadFile( AUTO_PBR_RULES_FILE, NULL, NULL );
	if ( length > static_cast<int>( autopbr::MAX_TABLE_BYTES ) ) {
		error.line = 1;
		idStr::snPrintf( error.message, sizeof( error.message ), "file is larger than %d KiB", static_cast<int>( autopbr::MAX_TABLE_BYTES / 1024 ) );
	} else if ( length >= 0 ) {
		void *buffer = NULL;
		const int bytes = fileSystem->ReadFile( AUTO_PBR_RULES_FILE, &buffer, NULL );
		accepted = bytes >= 0 && buffer != NULL
			&& autopbr::ParseTable( static_cast<const char *>( buffer ), static_cast<size_t>( bytes ), rules, error );
		if ( buffer != NULL ) {
			fileSystem->FreeFile( buffer );
		}
	}
	const int count = static_cast<int>( rules.rules.size() );
	const bool replace = rules.replaceDefaults;
	{
		const std::lock_guard<std::mutex> lock( runtime.mutex );
		if ( accepted || length < 0 || !console ) {
			runtime.layers[AUTO_PBR_LAYER_FILE] = accepted ? rules : autopbr::Table();
		}
		runtime.refresh = true;
	}
	if ( accepted ) {
		common->Printf( "%s: %d rules%s\n", AUTO_PBR_RULES_FILE, count, replace ? " in place of the built-in ones" : "" );
	} else if ( length >= 0 ) {
		common->Warning( "%s, line %d: %s; the file is ignored", AUTO_PBR_RULES_FILE, error.line, error.message );
	} else if ( console ) {
		common->Printf( "no %s; %d built-in rules apply\n", AUTO_PBR_RULES_FILE,
			static_cast<int>( runtime.layers[AUTO_PBR_LAYER_BUILTIN].rules.size() ) );
	}
}

static void R_AutoPBR_ApplyState( const autoPBRState_t &wanted, bool readFiles ) {
	autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
	{
		const std::lock_guard<std::mutex> lock( runtime.mutex );
		readFiles = readFiles || ( wanted.active && !runtime.state.active ) || wanted.locked != runtime.state.locked;
		// a map placed while the sidecars were off counts once they are on
		const bool lookAgain = readFiles || ( wanted.sidecars && !runtime.state.sidecars );
		runtime.rereadMaps = runtime.rereadMaps || ( wanted.locked && !runtime.state.locked );
		if ( wanted != runtime.state ) {
			runtime.state = wanted;
			runtime.refresh = true;
		}
		if ( lookAgain ) {
			R_AutoPBR_ClearSidecarsLocked( runtime );
		}
	}
	if ( readFiles && wanted.active ) {
		R_AutoPBR_LoadRulesFile( runtime, false );
	}
}

bool R_AutoPBR_Active( void ) {
	return R_AutoPBR_Runtime().state.active;
}

/*
================
R_AutoPBR_BeginLevelLoad

The search paths may have changed with the server, so the rules and every
sidecar are looked for again, and the materials this level parses already see
the current settings.
================
*/
void R_AutoPBR_BeginLevelLoad( void ) {
	const autoPBRState_t wanted = R_AutoPBR_WantedState();
	if ( wanted.active || R_AutoPBR_Runtime().state.active ) {
		R_AutoPBR_ApplyState( wanted, true );
	}
}

/*
===============================================================================

Decisions

===============================================================================
*/

static const char *R_AutoPBR_SurfaceTypeName( const idMaterial &material ) {
	switch ( material.GetSurfaceType() ) {
		case SURFTYPE_METAL:		return "metal";
		case SURFTYPE_STONE:		return "stone";
		case SURFTYPE_FLESH:		return "flesh";
		case SURFTYPE_WOOD:			return "wood";
		case SURFTYPE_CARDBOARD:	return "cardboard";
		case SURFTYPE_LIQUID:		return "liquid";
		case SURFTYPE_GLASS:		return "glass";
		case SURFTYPE_PLASTIC:		return "plastic";
		case SURFTYPE_RICOCHET:		return "ricochet";
		default:					return "";
	}
}

static const char *R_AutoPBR_MaterialTypeName( const idMaterial &material ) {
	const rvDeclMatType *type = material.GetMaterialType();
	return type != NULL ? type->GetName() : "";
}

static autopbr::Resolution R_AutoPBR_ResolveLocked( const autoPBRRuntime_t &runtime, const idMaterial &material, unsigned int stageProperties ) {
	const autopbr::Table *layers[AUTO_PBR_NUM_LAYERS] = {
		&runtime.layers[AUTO_PBR_LAYER_LIVE],
		&runtime.layers[AUTO_PBR_LAYER_FILE],
		runtime.layers[AUTO_PBR_LAYER_FILE].replaceDefaults ? NULL : &runtime.layers[AUTO_PBR_LAYER_BUILTIN]
	};
	autopbr::Query query;
	query.name = material.GetName();
	query.type = R_AutoPBR_MaterialTypeName( material );
	query.surface = R_AutoPBR_SurfaceTypeName( material );
	query.stages = stageProperties;
	return autopbr::Resolve( layers, AUTO_PBR_NUM_LAYERS, query );
}

/*
================
R_AutoPBR_FindSidecars

Asks the image loader itself whether it would find each file, so a dds/
replacement, every image format and the rules of a pure server count exactly as
they do when the image loads. The answer is kept, found or not.
================
*/
static unsigned int R_AutoPBR_FindSidecars( autoPBRRuntime_t &runtime, const char *stem ) {
	{
		const std::lock_guard<std::mutex> lock( runtime.mutex );
		const auto known = runtime.sidecars.find( stem );
		if ( known != runtime.sidecars.end() ) {
			runtime.cacheHits++;
			return known->second;
		}
	}
	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	unsigned int found = 0;
	int files = 0;
	for ( int i = 0; i < autopbr::NUM_SIDECARS; i++ ) {
		idStr name = stem;
		name += autopbr::SidecarSuffix( i );
		ID_TIME_T timestamp = FILE_NOT_FOUND_TIMESTAMP;
		if ( R_LoadImageProgram( name.c_str(), NULL, NULL, NULL, &timestamp ) && timestamp != FILE_NOT_FOUND_TIMESTAMP ) {
			found |= 1u << i;
			files++;
		}
	}
	const std::lock_guard<std::mutex> lock( runtime.mutex );
	if ( runtime.sidecars.size() >= AUTO_PBR_MAX_CACHED_STEMS ) {
		runtime.sidecars.clear();
	}
	runtime.sidecars[stem] = static_cast<unsigned char>( found );
	runtime.filesFound += files;
	runtime.probedStems++;
	runtime.probeMsec += std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
	return found;
}

void R_AutoPBR_Decide( const idMaterial &material, autopbr::Decline eligible, unsigned int stageProperties,
		const char *diffuseName, autoPBRResult_t &out ) {
	out.decision = autopbr::Decision();
	out.decision.reason = eligible;
	out.sidecars = 0;
	out.sidecarNamesTooLong = false;
	out.signature = 0;
	out.ormProgram[0] = '\0';
	autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
	if ( !runtime.state.active || eligible != autopbr::DECLINE_NONE ) {
		return;
	}
	autopbr::Resolution resolution;
	{
		const std::lock_guard<std::mutex> lock( runtime.mutex );
		resolution = R_AutoPBR_ResolveLocked( runtime, material, stageProperties );
	}
	char stem[autopbr::MAX_STEM_LENGTH + 1];
	if ( runtime.state.sidecars && !resolution.off && autopbr::SidecarStem( diffuseName, stem, sizeof( stem ) ) ) {
		out.sidecars = R_AutoPBR_FindSidecars( runtime, stem );
		if ( out.sidecars != 0 && !autopbr::SidecarProgram( stem, out.sidecars, out.ormProgram, sizeof( out.ormProgram ) ) ) {
			out.sidecars = 0;
			out.sidecarNamesTooLong = true;
		}
	}
	out.decision = autopbr::Decide( eligible, resolution, runtime.state.classify, out.sidecars );
	if ( !out.decision.enabled ) {
		out.ormProgram[0] = '\0';
	}
	out.signature = autopbr::Signature( out.decision, out.sidecars );
}

void R_AutoPBR_ForgetSidecars( const char *diffuseName ) {
	autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
	if ( !runtime.state.active ) {
		return;
	}
	const std::lock_guard<std::mutex> lock( runtime.mutex );
	if ( diffuseName == NULL ) {
		R_AutoPBR_ClearSidecarsLocked( runtime );
		return;
	}
	char stem[autopbr::MAX_STEM_LENGTH + 1];
	if ( autopbr::SidecarStem( diffuseName, stem, sizeof( stem ) ) && runtime.sidecars.erase( stem ) != 0 ) {
		// another material with the same diffuse map keeps the old answer
		runtime.refresh = true;
	}
}

void R_AutoPBR_LiveReload( const char *diffuseName ) {
	R_AutoPBR_ForgetSidecars( diffuseName );
	R_AutoPBR_Runtime().freeInteractions = true;
}

/*
===============================================================================

Refresh

===============================================================================
*/

static bool R_AutoPBR_IsStale( const idMaterial &material ) {
	autoPBRResult_t result;
	R_AutoPBR_Decide( material, static_cast<autopbr::Decline>( material.AutoPBRDecline() ),
		material.AutoPBRStageProperties(), material.AutoPBRDiffuseName(), result );
	return result.signature != material.AutoPBRSignature();
}

static void R_AutoPBR_CollectMap( const idMaterial &material, void *context ) {
	const pbrMaterialInfo_t &info = material.GetPBRInfo();
	if ( info.enabled && info.autoClassified && info.orm.present && info.orm.image->IsLoaded() ) {
		static_cast<std::unordered_set<idImage *> *>( context )->insert( info.orm.image );
	}
}

/*
================
R_AutoPBR_RereadMaps

A host settles its pure list of paks only after its own level has loaded, and
until then a loose file hides the map of the same name in a pak. The new
look-up finds the map in the pak, but its image still has the loose file's
pixels. The list is in force by now, so an image whose file is no longer the one
it was read from takes the pak's. All others stay: the host of a large pack
would otherwise load every map twice, the second time on the first frame.
================
*/
static void R_AutoPBR_RereadMaps( void ) {
	std::unordered_set<idImage *> maps;
	R_ForEachParsedMaterial( R_AutoPBR_CollectMap, &maps );
	if ( maps.empty() ) {
		return;
	}
	R_RenderThread_Sync( "automatic PBR maps" );
	for ( idImage *map : maps ) {
		// tells a pak's file from a loose one by its content stamp
		map->Reload( false );
	}
}

/*
================
R_CheckAutoPBR

Only materials whose decision changed are parsed again. This runs beside
R_CheckMaterialQualityInputs, where no draw surface of the new frame references
a material stage yet, and waits for the end of a level load, which is parsing
materials of its own.
================
*/
void R_CheckAutoPBR( void ) {
	autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
	const autoPBRState_t wanted = R_AutoPBR_WantedState();
	if ( !( wanted != runtime.state ) && !runtime.refresh && !runtime.freeInteractions && !runtime.rereadMaps ) {
		return;
	}
	if ( globalImages->insideLevelLoad || R_ImagePolicyActive() ) {
		return;
	}
	R_AutoPBR_ApplyState( wanted, false );

	int reparsed = 0;
	const int startMsec = Sys_Milliseconds();
	if ( runtime.refresh ) {
		runtime.refresh = false;
		reparsed = R_ReparseMaterialsWhere( R_AutoPBR_IsStale, "automatic PBR" );
	}
	if ( runtime.rereadMaps ) {
		runtime.rereadMaps = false;
		R_AutoPBR_RereadMaps();
	}
	// interactions keep light triangles chosen for the material they were built with
	if ( ( reparsed > 0 || runtime.freeInteractions ) && tr.primaryWorld != NULL ) {
		tr.primaryWorld->FreeInteractions();
	}
	runtime.freeInteractions = false;
	if ( reparsed > 0 ) {
		common->Printf( "Automatic PBR %s: %d materials changed (%d msec)\n",
			runtime.state.active ? "on" : "off", reparsed, Sys_Milliseconds() - startMsec );
	}
}

/*
===============================================================================

Reports and the pbrAuto command

===============================================================================
*/

typedef struct autoPBRCounts_s {
	int		materials;
	int		classified;		// by rule alone
	int		packed;			// with an _orm or _rmao map
	int		aoOnly;
	int		stale;
	int		declined[autopbr::DECLINE_COUNT];
} autoPBRCounts_t;

static void R_AutoPBR_CountMaterial( const idMaterial &material, void *context ) {
	autoPBRCounts_t &counts = *static_cast<autoPBRCounts_t *>( context );
	counts.materials++;
	const unsigned long long signature = material.AutoPBRSignature();
	if ( signature != 0 ) {
		const unsigned int sidecars = static_cast<unsigned int>( signature >> 1 ) & 7u;
		if ( sidecars & ( autopbr::SIDECAR_ORM | autopbr::SIDECAR_RMAO ) ) {
			counts.packed++;
		} else if ( sidecars != 0 ) {
			counts.aoOnly++;
		} else {
			counts.classified++;
		}
		return;
	}
	autoPBRResult_t result;
	R_AutoPBR_Decide( material, static_cast<autopbr::Decline>( material.AutoPBRDecline() ),
		material.AutoPBRStageProperties(), material.AutoPBRDiffuseName(), result );
	counts.declined[idMath::ClampInt( 0, autopbr::DECLINE_COUNT - 1, result.decision.reason )]++;
}

static void R_AutoPBR_PrintStatus( bool verbose ) {
	autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
	const char *unsupported = R_AutoPBR_UnsupportedReason();
	autoPBRCounts_t counts;
	memset( &counts, 0, sizeof( counts ) );
	if ( runtime.state.active ) {
		R_ForEachParsedMaterial( R_AutoPBR_CountMaterial, &counts );
	}
	common->Printf( "Automatic PBR: classify=%d sidecars=%d effective=%d materials=%d classified=%d packedMaps=%d aoMaps=%d rules=%d/%d/%d locked=%d%s%s\n",
		r_pbrInferFromLegacyMaterials.GetBool() ? 1 : 0, r_pbrSidecarMaps.GetBool() ? 1 : 0, runtime.state.active ? 1 : 0,
		counts.materials, counts.classified, counts.packed, counts.aoOnly,
		static_cast<int>( runtime.layers[AUTO_PBR_LAYER_LIVE].rules.size() ),
		static_cast<int>( runtime.layers[AUTO_PBR_LAYER_FILE].rules.size() ),
		static_cast<int>( runtime.layers[AUTO_PBR_LAYER_BUILTIN].rules.size() ),
		runtime.state.locked ? 1 : 0, unsupported != NULL ? " reason=" : "", unsupported != NULL ? unsupported : "" );
	if ( !verbose || !runtime.state.active ) {
		return;
	}
	common->Printf( "  sidecar files: %d diffuse maps looked up in %.1f msec, %d files found, %d answers from the cache\n",
		runtime.probedStems, runtime.probeMsec, runtime.filesFound, runtime.cacheHits );
	for ( int i = 1; i < autopbr::DECLINE_COUNT; i++ ) {
		if ( counts.declined[i] > 0 ) {
			common->Printf( "  classic: %5d %s\n", counts.declined[i], autopbr::DeclineName( i ) );
		}
	}
}

void R_AutoPBR_PrintGfxInfo( void ) {
	R_AutoPBR_PrintStatus( false );
}

// The material at the centre of the view, as reloadSurface finds it.
static const idMaterial *R_AutoPBR_ViewedMaterial( void ) {
	if ( tr.primaryView == NULL || tr.primaryWorld == NULL ) {
		common->Printf( "no view to look at\n" );
		return NULL;
	}
	const renderView_t &view = tr.primaryView->renderView;
	modelTrace_t trace;
	const idVec3 start = view.vieworg + view.viewaxis[0] * 16.0f;	// clear of the player's own model
	if ( !tr.primaryWorld->Trace( trace, start, start + view.viewaxis[0] * 4096.0f, 0.0f, false ) || trace.material == NULL ) {
		common->Printf( "no surface at the centre of the view\n" );
		return NULL;
	}
	return trace.material;
}

static void R_AutoPBR_Show( const char *name ) {
	const idMaterial *material = name != NULL && idStr::Cmp( name, "." ) != 0
		? declManager->FindMaterial( name, false ) : R_AutoPBR_ViewedMaterial();
	if ( material == NULL ) {
		if ( name != NULL && idStr::Cmp( name, "." ) != 0 ) {
			common->Printf( "no material '%s'\n", name );
		}
		return;
	}
	autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
	idStr stages;
	for ( int i = 0; i < autopbr::NUM_STAGE_PROPERTIES; i++ ) {
		if ( material->AutoPBRStageProperties() & autopbr::STAGE_PROPERTY_NAMES[i].bit ) {
			stages += stages.Length() > 0 ? " " : "";
			stages += autopbr::STAGE_PROPERTY_NAMES[i].name;
		}
	}
	const char *type = R_AutoPBR_MaterialTypeName( *material );
	const char *surface = R_AutoPBR_SurfaceTypeName( *material );
	common->Printf( "%s\n  type %s, surface %s, stage %s\n  diffuse map %s\n", material->GetName(),
		type[0] != '\0' ? type : "-", surface[0] != '\0' ? surface : "-", stages.c_str(),
		material->AutoPBRDiffuseName()[0] != '\0' ? material->AutoPBRDiffuseName() : "-" );
	if ( !runtime.state.active ) {
		common->Printf( "  automatic PBR is off (r_pbrInferFromLegacyMaterials, r_pbrSidecarMaps)\n" );
		return;
	}
	autoPBRResult_t result;
	R_AutoPBR_Decide( *material, static_cast<autopbr::Decline>( material->AutoPBRDecline() ),
		material->AutoPBRStageProperties(), material->AutoPBRDiffuseName(), result );
	const autopbr::Decision &decision = result.decision;
	if ( decision.layer >= 0 ) {
		const std::vector<autopbr::Rule> &rules = runtime.layers[decision.layer].rules;
		if ( decision.rule >= 0 && decision.rule < static_cast<int>( rules.size() ) ) {
			common->Printf( "  first rule: %s, line %d: %s\n", autoPBRLayerNames[decision.layer],
				rules[decision.rule].line, autopbr::FormatRule( rules[decision.rule] ).c_str() );
		}
	}
	if ( result.sidecarNamesTooLong ) {
		common->Printf( "  sidecar maps ignored: their names do not fit the %d characters of an image name\n", autopbr::MAX_IMAGE_PROGRAM_LENGTH );
	}
	if ( !decision.enabled ) {
		common->Printf( "  stays classic: %s\n", autopbr::DeclineName( decision.reason ) );
		return;
	}
	common->Printf( "  roughness %.3f metalness %.3f reflect %.3f%s\n",
		decision.values.roughness, decision.values.metalness, decision.values.reflection,
		decision.packedSidecar ? " (factors on the packed map)" : "" );
	if ( result.sidecars != 0 ) {
		common->Printf( "  sidecar image %s%s\n", result.ormProgram, decision.microShadow ? ", with micro-shadows" : "" );
	}
}

static std::vector<std::string> R_AutoPBR_Words( const idCmdArgs &args, int first ) {
	std::vector<std::string> words;
	for ( int i = first; i < args.Argc(); i++ ) {
		if ( i == first && idStr::Cmp( args.Argv( i ), "." ) == 0 ) {
			const idMaterial *material = R_AutoPBR_ViewedMaterial();
			if ( material == NULL ) {
				words.clear();
				return words;
			}
			words.push_back( material->GetName() );
		} else {
			words.push_back( args.Argv( i ) );
		}
	}
	return words;
}

static bool R_AutoPBR_ParseWords( std::vector<std::string> words, bool selectorOnly, autopbr::Rule &rule ) {
	if ( words.empty() ) {
		return false;
	}
	if ( autopbr::WordsLookSplit( words ) ) {
		common->Printf( "put a pattern that contains * or ? in double quotes\n" );
		return false;
	}
	if ( selectorOnly ) {
		words.push_back( "off" );
	}
	const std::string text = autopbr::RuleTextFromWords( words );
	autopbr::ParseError error;
	if ( !autopbr::ParseRule( text.c_str(), text.size(), rule, error ) ) {
		common->Printf( "%s\n", error.message );
		return false;
	}
	return true;
}

static void R_AutoPBR_Set( const idCmdArgs &args ) {
	autopbr::Rule rule;
	if ( !R_AutoPBR_ParseWords( R_AutoPBR_Words( args, 2 ), false, rule ) ) {
		return;
	}
	autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
	bool full;
	{
		const std::lock_guard<std::mutex> lock( runtime.mutex );
		std::vector<autopbr::Rule> &live = runtime.layers[AUTO_PBR_LAYER_LIVE].rules;
		for ( size_t i = 0; i < live.size(); i++ ) {
			if ( autopbr::SameSelector( live[i], rule ) ) {
				live.erase( live.begin() + i );
				break;
			}
		}
		full = live.size() >= static_cast<size_t>( autopbr::MAX_LIVE_RULES );
		if ( !full ) {
			live.insert( live.begin(), rule );
			runtime.refresh = true;
		}
	}
	if ( full ) {
		common->Printf( "%d live rules are the most; reset some, or write them to %s\n", autopbr::MAX_LIVE_RULES, AUTO_PBR_RULES_FILE );
		return;
	}
	common->Printf( "live rule: %s\n", autopbr::FormatRule( rule ).c_str() );
	if ( !runtime.state.active ) {
		common->Printf( "it applies once r_pbrInferFromLegacyMaterials or r_pbrSidecarMaps is set\n" );
	}
}

static void R_AutoPBR_Reset( const idCmdArgs &args ) {
	autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
	autopbr::Rule selector;
	if ( args.Argc() > 2 && !R_AutoPBR_ParseWords( R_AutoPBR_Words( args, 2 ), true, selector ) ) {
		return;
	}
	int removed = 0;
	{
		const std::lock_guard<std::mutex> lock( runtime.mutex );
		std::vector<autopbr::Rule> &live = runtime.layers[AUTO_PBR_LAYER_LIVE].rules;
		for ( size_t i = 0; i < live.size(); ) {
			if ( args.Argc() == 2 || autopbr::SameSelector( live[i], selector ) ) {
				live.erase( live.begin() + i );
				removed++;
			} else {
				i++;
			}
		}
		runtime.refresh = runtime.refresh || removed > 0;
	}
	common->Printf( "%d live rule%s removed\n", removed, removed == 1 ? "" : "s" );
}

static void R_AutoPBR_List( const char *filter ) {
	autoPBRRuntime_t &runtime = R_AutoPBR_Runtime();
	if ( !runtime.builtinParsed ) {
		R_AutoPBR_LoadRulesFile( runtime, false );
	}
	int shown = 0;
	for ( int layer = 0; layer < AUTO_PBR_NUM_LAYERS; layer++ ) {
		if ( layer == AUTO_PBR_LAYER_BUILTIN && runtime.layers[AUTO_PBR_LAYER_FILE].replaceDefaults ) {
			common->Printf( "built-in rules are replaced by %s\n", AUTO_PBR_RULES_FILE );
			break;
		}
		for ( const autopbr::Rule &rule : runtime.layers[layer].rules ) {
			const std::string text = autopbr::FormatRule( rule );
			if ( filter == NULL || idStr::FindText( text.c_str(), filter, false ) >= 0 ) {
				common->Printf( "%-8s %3d  %s\n", autoPBRLayerNames[layer], rule.line, text.c_str() );
				shown++;
			}
		}
	}
	common->Printf( "%d rules, tried from the top\n", shown );
}

/*
================
R_AutoPBR_f
================
*/
void R_AutoPBR_f( const idCmdArgs &args ) {
	const char *verb = args.Argc() > 1 ? args.Argv( 1 ) : "";
	if ( idStr::Icmp( verb, "status" ) == 0 ) {
		R_AutoPBR_PrintStatus( true );
	} else if ( idStr::Icmp( verb, "list" ) == 0 ) {
		R_AutoPBR_List( args.Argc() > 2 ? args.Argv( 2 ) : NULL );
	} else if ( idStr::Icmp( verb, "show" ) == 0 ) {
		R_AutoPBR_Show( args.Argc() > 2 ? args.Argv( 2 ) : NULL );
	} else if ( idStr::Icmp( verb, "set" ) == 0 && args.Argc() > 2 ) {
		R_AutoPBR_Set( args );
	} else if ( idStr::Icmp( verb, "reset" ) == 0 ) {
		R_AutoPBR_Reset( args );
	} else if ( idStr::Icmp( verb, "reload" ) == 0 ) {
		R_AutoPBR_LoadRulesFile( R_AutoPBR_Runtime(), true );
		R_AutoPBR_ForgetSidecars( NULL );
	} else {
		common->Printf(
			"usage: pbrAuto status\n"
			"       pbrAuto show [material]        what was decided and why; no name = the surface in view\n"
			"       pbrAuto list [text]            the rules in order\n"
			"       pbrAuto set <selector> [roughness r] [metalness m] [reflect e] | off\n"
			"       pbrAuto reset [selector]       remove one live rule, or all\n"
			"       pbrAuto reload                 read %s and look for sidecar maps again\n"
			"selector: \"name pattern\", type T, surface S, stage opaque|perforated|specular|nospecular|glow|twosided,\n"
			"          or . for the surface in view; values run from 0 to 1\n", AUTO_PBR_RULES_FILE );
	}
}
