// Copyright (C) 2026 DarkMatter Productions
//

#include "tr_local.h"
#include "TransparencyBatch.h"
#include "TransparencyBatchCore.h"
#include "TransparencyBatchCapture.h"
#include "RasterSmoke.h"
#include "RendererMetrics.h"

#include <cmath>
#include <cstring>
#include <type_traits>
#include <vector>

namespace {

static constexpr int TRANSPARENCY_MAX_DIAG_MATERIALS = 16;

// Below this count waking the workers takes longer than they save.
static constexpr int TRANSPARENCY_PARALLEL_PRIMS = 1536;

// Views that keep a cap governor: splitscreen seats plus a few spare ids.
static constexpr int TRANSPARENCY_MAX_GOVERNED_VIEWS = 8;
// A governor whose view was not drawn for this long starts over.
static constexpr int TRANSPARENCY_GOVERNOR_STALE_FRAMES = 30;
// A view that is left to the classic path is looked at this often.
static constexpr int TRANSPARENCY_PROBE_FRAMES = 8;

struct batchStateKey_t {
	const idMaterial *							material;
	int											stageIndex;
	bool										hasShaderRegisters;
	uint32_t									stageColorBits[4];
	bool										hasTexMatrix;
	uint32_t									texMatrixBits[6];
	short										scissorX1;
	short										scissorY1;
	short										scissorX2;
	short										scissorY2;
	int											dsFlags;
	int											surfaceFlags;
	int											unbatchedSourceSurf;
	openq4::transparency::TransparencyStream_t	stream;

	bool operator==( const batchStateKey_t &o ) const {
		return material == o.material
			&& stageIndex == o.stageIndex
			&& hasShaderRegisters == o.hasShaderRegisters
			&& std::memcmp( stageColorBits, o.stageColorBits, sizeof( stageColorBits ) ) == 0
			&& hasTexMatrix == o.hasTexMatrix
			&& ( !hasTexMatrix || std::memcmp( texMatrixBits, o.texMatrixBits, sizeof( texMatrixBits ) ) == 0 )
			&& scissorX1 == o.scissorX1
			&& scissorY1 == o.scissorY1
			&& scissorX2 == o.scissorX2
			&& scissorY2 == o.scissorY2
			&& dsFlags == o.dsFlags
			&& surfaceFlags == o.surfaceFlags
			&& unbatchedSourceSurf == o.unbatchedSourceSurf
			&& stream == o.stream;
	}
};

struct batchStateRecord_t {
	batchStateKey_t			key;
	uint64_t				hash;
	const float *			shaderRegisters;
	idScreenRect			scissorRect;
	const portalArea_t *	area;
	int						sourceSurfCount;
	idBounds				lightBounds;		// cleared unless the state is lit as smoke
};

// How a stage turns vertex colour into opacity.
enum opacitySource_t : uint8_t {
	OPACITY_CONSTANT,
	OPACITY_VERTEX_ALPHA,
	OPACITY_VERTEX_RGB
};

// One source surface that takes part in batching.
struct candidateSurfInfo_t {
	const drawSurf_t *							surf;
	int											drawSurfIndex;
	int											stageIndex;
	uint32_t									stateIndex;
	uint64_t									stateHash;
	uint32_t									firstPrim;
	const float *								modelMatrix;
	bool										identityMatrix;
	bool										foldStageColor;
	bool										inverseVertexColor;
	bool										smokeLit;
	opacitySource_t								opacitySource;
	float										opacityScale;
	openq4::transparency::TransparencyStream_t	stream;
	openq4::transparency::TransparencyFadeMode_t fadeMode;
	float										stageColor[4];
};

// Where a primitive's corners are. The vertices themselves are only read for
// their positions until a primitive is known to be drawn.
struct primSource_t {
	const idDrawVert *	verts;
	int					corner[4];
	uint32_t			candidate;
};

// Surfaces [surfBegin, surfEnd) share one integer sort value and are capped and
// sorted on their own.
struct sortBand_t {
	int		surfBegin;
	int		surfEnd;
	int		firstCandidate;
	int		endCandidate;
	int		firstPrim;
	int		endPrim;
	bool	process;
};

struct viewGovernor_t {
	bool											inUse;
	int												viewID;
	int												lastFrame;
	double											savedNs;	// the last estimates
	double											costNs;
	openq4::transparency::TransparencyCapGovernor_t	governor;
};

struct transparencyDiagEntry_t {
	const idMaterial *	material;		// only compared, it may be gone when the entry is printed
	char	materialName[96];
	int		stream;
	int		sourceSurfs;
	int		emittedRuns;
	int		emittedTris;
};

struct transparencyFrameStats_t {
	int						frameCount;
	const viewDef_t *		viewDef;
	bool					batchingEnabled;
	bool					overdrawCapEnabled;
	bool					capRan;
	bool					exactTileStats;
	int						capFade;
	int						estimatedPeakLayers;
	double					estimatedSavedNs;
	double					estimatedCostNs;
	int						maxLayersPerTile;
	int						tileSize;
	int						tilesX;
	int						tilesY;
	int						totalTranslucentSurfs;
	int						eligibleSurfs;
	int						passthroughSurfs;
	int						emittedSurfs;
	int						absorbingRuns;
	int						emissiveRuns;
	int						inputPrims;
	int						culledOffscreenPrims;
	int						survivingPrims;
	int						droppedPrims;
	int						clippedPrims;
	int						exemptSmallPrims;
	int						emittedVerts;
	int						emittedAbsorbingTris;
	int						emittedEmissiveTris;
	int						cappedTiles;
	int						peakTileLayers;
	int						droppedTileLayerSlots;
	double					uncappedScreenPixels;
	double					emittedScreenPixels;
	double					cpuUsec;
	int						diagCount;
	transparencyDiagEntry_t	diag[TRANSPARENCY_MAX_DIAG_MATERIALS];
};

static openq4::transparency::TransparencyBatchWorkspace_t g_batchWorkspace;
static std::vector<candidateSurfInfo_t> g_viewCandidates;
static std::vector<batchStateRecord_t> g_viewStates;
static std::vector<sortBand_t> g_viewBands;
static std::vector<primSource_t> g_primSources;
static std::vector<openq4::transparency::PrimAttributes_t> g_primAttributes;
static std::vector<openq4::transparency::PrimPositions_t> g_primPositions;
static std::vector<drawSurf_t *> g_rebuiltSurfs;
static std::vector<uint32_t> g_bandBreaks;				// for PrimitiveSet_t::breaks
static std::vector<drawSurf_t *> g_bandBreakSurfs;		// the surfaces at those places
static viewGovernor_t g_viewGovernors[TRANSPARENCY_MAX_GOVERNED_VIEWS];
static viewGovernor_t *g_mainGovernor = NULL;	// of the main view drawn last
static transparencyFrameStats_t g_lastStats = {};
static bool g_captureRequested = false;

static uint32_t FloatBits( float f ) {
	uint32_t bits = 0;
	// Canonicalize -0.0f to +0.0f so equivalent floats hash/compare identically.
	if ( f == 0.0f ) {
		f = 0.0f;
	}
	std::memcpy( &bits, &f, sizeof( bits ) );
	return bits;
}

static uint64_t HashStateKey( const batchStateKey_t &k ) {
	uint64_t h = 14695981039346656037ULL;
	auto mix = [&h]( uint64_t v ) {
		h ^= v;
		h *= 1099511628211ULL;
	};
	mix( reinterpret_cast<uintptr_t>( k.material ) );
	mix( static_cast<uint64_t>( k.stageIndex ) );
	mix( static_cast<uint64_t>( k.hasShaderRegisters ? 1u : 0u ) );
	mix( ( static_cast<uint64_t>( k.stageColorBits[0] ) << 32 ) | k.stageColorBits[1] );
	mix( ( static_cast<uint64_t>( k.stageColorBits[2] ) << 32 ) | k.stageColorBits[3] );
	mix( static_cast<uint64_t>( k.hasTexMatrix ? 1u : 0u ) );
	if ( k.hasTexMatrix ) {
		mix( ( static_cast<uint64_t>( k.texMatrixBits[0] ) << 32 ) | k.texMatrixBits[1] );
		mix( ( static_cast<uint64_t>( k.texMatrixBits[2] ) << 32 ) | k.texMatrixBits[3] );
		mix( ( static_cast<uint64_t>( k.texMatrixBits[4] ) << 32 ) | k.texMatrixBits[5] );
	}
	mix( ( static_cast<uint64_t>( static_cast<uint16_t>( k.scissorX1 ) ) << 48 )
		| ( static_cast<uint64_t>( static_cast<uint16_t>( k.scissorY1 ) ) << 32 )
		| ( static_cast<uint64_t>( static_cast<uint16_t>( k.scissorX2 ) ) << 16 )
		| static_cast<uint64_t>( static_cast<uint16_t>( k.scissorY2 ) ) );
	mix( static_cast<uint64_t>( k.dsFlags ) );
	mix( static_cast<uint64_t>( k.surfaceFlags ) );
	mix( static_cast<uint64_t>( static_cast<uint32_t>( k.unbatchedSourceSurf ) ) );
	mix( static_cast<uint64_t>( k.stream ) );
	return h;
}

static bool R_TransparencyBatch_ParallelAllowed( void ) {
	if ( common == NULL || common->GetParallelWorkerCountForLane( JOB_LANE_FOREGROUND ) <= 0 ) {
		return false;
	}
	if ( !R_ParallelFrontEndEnabled() ) {
		return false;
	}
	static idCVar *bseParallelEmitCvar = NULL;
	if ( bseParallelEmitCvar == NULL && cvarSystem != NULL ) {
		bseParallelEmitCvar = cvarSystem->Find( "bse_parallelEmit" );
	}
	if ( bseParallelEmitCvar != NULL && !bseParallelEmitCvar->GetBool() ) {
		return false;
	}
	return true;
}

struct engineParallelFor_t {
	bool enabled;

	template <typename Fn>
	void operator()( int count, Fn &&fn ) const {
		if ( count <= 0 ) {
			return;
		}
		if ( !enabled || common == NULL ) {
			fn( 0, count );
			return;
		}
		using RawFn = typename std::remove_reference<Fn>::type;
		struct jobPayload_t {
			RawFn *fnPtr;
		};
		jobPayload_t payload = { &fn };
		auto trampoline = []( const idFrameJobContext &ctx ) {
			const jobPayload_t *p = static_cast<const jobPayload_t *>( ctx.data );
			( *p->fnPtr )( ctx.rangeStart, ctx.rangeEnd );
		};
		common->RunFrameParallelForNamed( count, trampoline, &payload, 64,
			JOB_LANE_FOREGROUND, "TransparencyBatch", JOB_TRACE_CAT_RENDER );
	}
};

static bool CanFoldStageColorToVerts( const idMaterial *shader, const shaderStage_t *pStage,
		const float *regs, const float stageColor[4] ) {
	if ( shader == NULL || pStage == NULL || regs == NULL ) {
		return false;
	}
	if ( pStage->vertexColor != SVC_MODULATE ) {
		return false;
	}
	if ( stageColor[0] == 1.0f && stageColor[1] == 1.0f
			&& stageColor[2] == 1.0f && stageColor[3] == 1.0f ) {
		return false;
	}
	for ( int c = 0; c < 4; ++c ) {
		if ( !std::isfinite( stageColor[c] ) || stageColor[c] < 0.0f || stageColor[c] > 1.0f ) {
			return false;
		}
	}
	const int numRegs = shader->GetNumRegisters();
	if ( numRegs <= 0 ) {
		return false;
	}
	for ( int c = 0; c < 4; ++c ) {
		const int regIdx = pStage->color.registers[c];
		if ( regIdx < 0 || regIdx >= numRegs ) {
			return false;
		}
		if ( regIdx == pStage->conditionRegister ) {
			return false;
		}
		if ( pStage->texture.hasMatrix ) {
			for ( int r = 0; r < 2; ++r ) {
				for ( int col = 0; col < 3; ++col ) {
					if ( regIdx == pStage->texture.matrix[r][col] ) {
						return false;
					}
				}
			}
		}
	}
	return true;
}

static bool EvaluateSurfaceEligibility( const viewDef_t *viewDef,
		const drawSurf_t *surf,
		int &outStageIndex,
		openq4::transparency::TransparencyStream_t &outStream,
		float outStageColor[4] ) {
	if ( surf == NULL || surf->geo == NULL || surf->material == NULL || surf->space == NULL ) {
		return false;
	}
	const srfTriangles_t *tri = surf->geo;
	if ( tri->verts == NULL || tri->indexes == NULL
			|| tri->numVerts <= 0 || tri->numIndexes < 3 || ( tri->numIndexes % 3 ) != 0 ) {
		return false;
	}
	if ( surf->space->weaponDepthHack || surf->space->modelDepthHack != 0.0f
			|| R_SpaceWindsReflected( surf->space ) ) {
		return false;
	}
	if ( R_TriHasPrimBatchMesh( tri )
			|| surf->decalColorCache != NULL
			|| surf->dynamicTexCoords != NULL ) {
		return false;
	}
	if ( ( surf->dsFlags & DSF_BSE_EFFECT ) == 0 ) {
		return false;
	}
	if ( ( surf->dsFlags & ( DSF_IN_WORLD_GUI | DSF_OUTLINE_ONLY ) ) != 0 ) {
		return false;
	}

	const idMaterial *shader = surf->material;
	const float sortVal = shader->GetSort();
	if ( sortVal < SS_FAR || sortVal >= SS_POST_PROCESS ) {
		return false;
	}
	if ( !shader->HasAmbient() || shader->ReceivesLighting()
			|| shader->HasGui() || shader->HasSubview()
			|| shader->IsPortalSky() || shader->SuppressInSubview()
			|| shader->HasPBR()
			|| shader->Deform() != DFRM_NONE
			|| shader->TestMaterialFlag( MF_NEED_CURRENT_RENDER )
			|| shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) {
		return false;
	}

	const float *regs = surf->shaderRegisters;
	const int numStages = shader->GetNumStages();
	int visibleStage = -1;

	for ( int s = 0; s < numStages; ++s ) {
		const shaderStage_t *pStage = shader->GetStage( s );
		if ( pStage == NULL ) {
			continue;
		}
		if ( regs != NULL && regs[pStage->conditionRegister] == 0.0f ) {
			continue;
		}
		if ( pStage->lighting != SL_AMBIENT ) {
			return false;
		}
		if ( pStage->texture.dynamic == DI_REFLECTION_RENDER
				|| pStage->texture.dynamic == DI_REFRACTION_RENDER ) {
			return false;
		}
		const int blendBits = pStage->drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS );
		if ( blendBits == ( GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE ) ) {
			return false; // destination-alpha mask stage
		}
		if ( visibleStage >= 0 ) {
			return false; // conservative: only single-stage transparents
		}
		visibleStage = s;
	}

	if ( visibleStage < 0 ) {
		return false;
	}

	const shaderStage_t *pStage = shader->GetStage( visibleStage );
	if ( pStage->newStage != NULL
			|| pStage->hasAlphaTest
			|| pStage->privatePolygonOffset != 0.0f
			|| pStage->texture.cinematic != NULL
			|| pStage->texture.image == NULL
			|| pStage->texture.dynamic != DI_STATIC ) {
		return false;
	}
	if ( pStage->texture.texgen != TG_EXPLICIT && pStage->texture.texgen != TG_POT_CORRECTION ) {
		return false;
	}
	// Must be non-depth-writing translucent (GLS_DEPTHMASK disables depth writes in id Tech 4).
	if ( ( pStage->drawStateBits & GLS_DEPTHMASK ) == 0 ) {
		return false;
	}

	const int blendBits = pStage->drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS );
	const bool isAdditive =
		blendBits == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE )
		|| blendBits == ( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE );
	const bool isAlphaBlend =
		blendBits == ( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA )
		|| blendBits == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE_MINUS_SRC_COLOR );
	if ( !isAdditive && !isAlphaBlend ) {
		return false;
	}

	float color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	if ( regs != NULL ) {
		color[0] = regs[pStage->color.registers[0]];
		color[1] = regs[pStage->color.registers[1]];
		color[2] = regs[pStage->color.registers[2]];
		color[3] = regs[pStage->color.registers[3]];
	}
	if ( ( blendBits == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE )
			|| blendBits == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE_MINUS_SRC_COLOR ) )
			&& color[0] <= 0.0f && color[1] <= 0.0f && color[2] <= 0.0f ) {
		return false;
	}
	if ( blendBits == ( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA )
			&& color[3] <= 0.0f ) {
		return false;
	}

	const openq4::ParticleOpticalClass_t opticalClass =
		( ( surf->dsFlags & DSF_BSE_EFFECT ) != 0 )
			? R_RasterSmoke_ClassifyMaterial( shader )
			: openq4::PARTICLE_CLASS_EMISSIVE;
	outStream = openq4::transparency::ClassifyTransparencyStream( isAdditive, opticalClass );
	outStageIndex = visibleStage;
	outStageColor[0] = color[0];
	outStageColor[1] = color[1];
	outStageColor[2] = color[2];
	outStageColor[3] = color[3];
	(void)viewDef;
	return true;
}

static uint32_t FindOrAddBatchState( const batchStateKey_t &key,
		uint64_t hash,
		const drawSurf_t *surf,
		const shaderStage_t *pStage,
		bool foldStageColor,
		size_t firstBandState ) {
	if ( key.unbatchedSourceSurf < 0 ) {
		for ( size_t i = firstBandState; i < g_viewStates.size(); ++i ) {
			if ( g_viewStates[i].hash == hash && g_viewStates[i].key == key ) {
				g_viewStates[i].sourceSurfCount++;
				return static_cast<uint32_t>( i );
			}
		}
	}

	batchStateRecord_t rec;
	rec.key = key;
	rec.hash = hash;
	rec.scissorRect = surf->scissorRect;
	rec.area = surf->area;
	rec.sourceSurfCount = 1;
	rec.lightBounds.Clear();

	if ( foldStageColor && surf->shaderRegisters != NULL && surf->material != NULL ) {
		const int numRegs = surf->material->GetNumRegisters();
		float *cloned = static_cast<float *>( R_FrameAlloc( numRegs * static_cast<int>( sizeof( float ) ) ) );
		std::memcpy( cloned, surf->shaderRegisters, static_cast<size_t>( numRegs ) * sizeof( float ) );
		for ( int c = 0; c < 4; ++c ) {
			cloned[pStage->color.registers[c]] = 1.0f;
		}
		rec.shaderRegisters = cloned;
	} else {
		rec.shaderRegisters = surf->shaderRegisters;
	}

	const uint32_t idx = static_cast<uint32_t>( g_viewStates.size() );
	g_viewStates.push_back( rec );
	return idx;
}

static inline bool IsIdentityModelMatrix( const float m[16] ) {
	return m[0] == 1.0f && m[5] == 1.0f && m[10] == 1.0f && m[15] == 1.0f
		&& m[1] == 0.0f && m[2] == 0.0f && m[3] == 0.0f
		&& m[4] == 0.0f && m[6] == 0.0f && m[7] == 0.0f
		&& m[8] == 0.0f && m[9] == 0.0f && m[11] == 0.0f
		&& m[12] == 0.0f && m[13] == 0.0f && m[14] == 0.0f;
}

static inline void TransformPosition( const float m[16], bool isIdentity, const idVec3 &src, float dst[3] ) {
	if ( isIdentity ) {
		dst[0] = src.x;
		dst[1] = src.y;
		dst[2] = src.z;
	} else {
		dst[0] = src.x * m[0] + src.y * m[4] + src.z * m[8] + m[12];
		dst[1] = src.x * m[1] + src.y * m[5] + src.z * m[9] + m[13];
		dst[2] = src.x * m[2] + src.y * m[6] + src.z * m[10] + m[14];
	}
}

static inline void TransformDirection( const float m[16], const idVec3 &src, idVec3 &dst ) {
	const float x = src.x, y = src.y, z = src.z;
	dst.Set( x * m[0] + y * m[4] + z * m[8],
		x * m[1] + y * m[5] + z * m[9],
		x * m[2] + y * m[6] + z * m[10] );
}

static inline byte FoldedColor( const candidateSurfInfo_t &info, const idDrawVert &src, int channel ) {
	return info.foldStageColor
		? openq4::transparency::detail::FloatToByteClamped( static_cast<float>( src.color[channel] ) * info.stageColor[channel] )
		: src.color[channel];
}

// Writes the world-space vertex a batched surface draws.
static inline void WriteBatchVertex( const candidateSurfInfo_t &info, const idDrawVert &src, idDrawVert &dst ) {
	dst = src;
	if ( !info.identityMatrix ) {
		TransformPosition( info.modelMatrix, false, src.xyz, dst.xyz.ToFloatPtr() );
		TransformDirection( info.modelMatrix, src.normal, dst.normal );
		TransformDirection( info.modelMatrix, src.tangents[0], dst.tangents[0] );
		TransformDirection( info.modelMatrix, src.tangents[1], dst.tangents[1] );
	}
	for ( int c = 0; c < 4; ++c ) {
		dst.color[c] = FoldedColor( info, src, c );
		dst.color2[c] = 0;
	}
}

static void ToCoreVertex( const idDrawVert &src, openq4::transparency::BatchVertex_t &dst ) {
	for ( int c = 0; c < 3; ++c ) {
		dst.xyz[c] = src.xyz[c];
		dst.normal[c] = src.normal[c];
		dst.tangent0[c] = src.tangents[0][c];
		dst.tangent1[c] = src.tangents[1][c];
	}
	dst.st[0] = src.st[0];
	dst.st[1] = src.st[1];
	for ( int c = 0; c < 4; ++c ) {
		dst.color[c] = src.color[c];
	}
}

static void FromCoreVertex( const openq4::transparency::BatchVertex_t &src, idDrawVert &dst ) {
	dst.xyz.Set( src.xyz[0], src.xyz[1], src.xyz[2] );
	dst.st.Set( src.st[0], src.st[1] );
	dst.normal.Set( src.normal[0], src.normal[1], src.normal[2] );
	dst.tangents[0].Set( src.tangent0[0], src.tangent0[1], src.tangent0[2] );
	dst.tangents[1].Set( src.tangent1[0], src.tangent1[1], src.tangent1[2] );
	for ( int c = 0; c < 4; ++c ) {
		dst.color[c] = src.color[c];
		dst.color2[c] = 0;
	}
}

static void FillCandidateShading( const shaderStage_t *pStage, candidateSurfInfo_t &info ) {
	using namespace openq4::transparency;
	const int blendBits = pStage->drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS );
	const bool usesSrcAlpha = ( blendBits & GLS_SRCBLEND_BITS ) == GLS_SRCBLEND_SRC_ALPHA;
	info.fadeMode = ( pStage->vertexColor != SVC_MODULATE )
		? FADE_NONE : ( usesSrcAlpha ? FADE_ALPHA : FADE_RGB );
	info.inverseVertexColor = ( pStage->vertexColor == SVC_INVERSE_MODULATE );

	// Conservative per-primitive opacity estimate matching the stage's actual blend source.
	const float alphaScale = info.foldStageColor ? 1.0f : detail::ClampF( info.stageColor[3], 0.0f, 1.0f );
	const float rgbScale = info.foldStageColor ? 1.0f : detail::ClampF(
		detail::MaxF( info.stageColor[0], detail::MaxF( info.stageColor[1], info.stageColor[2] ) ), 0.0f, 1.0f );
	info.opacityScale = usesSrcAlpha ? alphaScale : rgbScale;
	info.opacitySource = ( pStage->vertexColor == SVC_IGNORE )
		? OPACITY_CONSTANT : ( usesSrcAlpha ? OPACITY_VERTEX_ALPHA : OPACITY_VERTEX_RGB );
}

static inline float VertexOpacity( const candidateSurfInfo_t &info, const idDrawVert &v ) {
	if ( info.opacitySource == OPACITY_CONSTANT ) {
		return info.opacityScale;
	}
	float opacity;
	if ( info.opacitySource == OPACITY_VERTEX_ALPHA ) {
		opacity = static_cast<float>( FoldedColor( info, v, 3 ) ) * ( 1.0f / 255.0f );
		if ( info.inverseVertexColor ) {
			opacity = 1.0f - opacity;
		}
	} else {
		float rgb[3];
		for ( int c = 0; c < 3; ++c ) {
			rgb[c] = static_cast<float>( FoldedColor( info, v, c ) ) * ( 1.0f / 255.0f );
			if ( info.inverseVertexColor ) {
				rgb[c] = 1.0f - rgb[c];
			}
		}
		opacity = openq4::transparency::detail::MaxF( rgb[0], openq4::transparency::detail::MaxF( rgb[1], rgb[2] ) );
	}
	return opacity * info.opacityScale;
}

// Splits a surface into quads and triangles. Only its indexes are read here.
static void AppendSurfacePrimitives( uint32_t candidateIndex ) {
	const candidateSurfInfo_t &info = g_viewCandidates[candidateIndex];
	const srfTriangles_t *tri = info.surf->geo;
	const glIndex_t *indexes = tri->indexes;
	const int numVerts = tri->numVerts;
	const int numIndexes = tri->numIndexes;

	uint32_t primOrdinal = 0;
	for ( int k = 0; k + 2 < numIndexes; ) {
		const glIndex_t i0 = indexes[k + 0];
		const glIndex_t i1 = indexes[k + 1];
		const glIndex_t i2 = indexes[k + 2];
		if ( i0 >= static_cast<glIndex_t>( numVerts )
				|| i1 >= static_cast<glIndex_t>( numVerts )
				|| i2 >= static_cast<glIndex_t>( numVerts ) ) {
			k += 3;
			continue;
		}

		bool isQuad = false;
		glIndex_t q0 = i0, q1 = i1, q2 = i2, q3 = i2;
		if ( k + 5 < numIndexes && i0 != i1 && i1 != i2 && i0 != i2 ) {
			const glIndex_t j0 = indexes[k + 3];
			const glIndex_t j1 = indexes[k + 4];
			const glIndex_t j2 = indexes[k + 5];
			if ( j0 < static_cast<glIndex_t>( numVerts )
					&& j1 < static_cast<glIndex_t>( numVerts )
					&& j2 < static_cast<glIndex_t>( numVerts ) ) {
				auto isDistinct4 = [&]( glIndex_t cand ) -> bool {
					return cand != i0 && cand != i1 && cand != i2;
				};
				// Match all 3 consistent-winding shared-diagonal quad layouts:
				// 1) Shared diagonal (i0, i2): standard BSE sprites (0,1,2)+(0,2,3) / (2,3,0) / (3,0,2)
				if ( j0 == i0 && j1 == i2 && isDistinct4( j2 ) ) {
					isQuad = true; q3 = j2;
				} else if ( j0 == i2 && j2 == i0 && isDistinct4( j1 ) ) {
					isQuad = true; q3 = j1;
				} else if ( j1 == i0 && j2 == i2 && isDistinct4( j0 ) ) {
					isQuad = true; q3 = j0;
				// 2) Shared diagonal (i1, i2): BSE trails/ribbons (b-2,b-1,b)+(b-1,b+1,b)
				} else if ( j0 == i1 && j2 == i2 && isDistinct4( j1 ) ) {
					isQuad = true; q0 = i1; q1 = j1; q2 = i2; q3 = i0;
				} else if ( j1 == i2 && j2 == i1 && isDistinct4( j0 ) ) {
					isQuad = true; q0 = i1; q1 = j0; q2 = i2; q3 = i0;
				} else if ( j0 == i2 && j1 == i1 && isDistinct4( j2 ) ) {
					isQuad = true; q0 = i1; q1 = j2; q2 = i2; q3 = i0;
				// 3) Shared diagonal (i0, i1): (i0,i1,i2)+(i0,q3,i1)
				} else if ( j0 == i0 && j2 == i1 && isDistinct4( j1 ) ) {
					isQuad = true; q0 = i0; q1 = j1; q2 = i1; q3 = i2;
				} else if ( j1 == i1 && j2 == i0 && isDistinct4( j0 ) ) {
					isQuad = true; q0 = i0; q1 = j0; q2 = i1; q3 = i2;
				} else if ( j0 == i1 && j1 == i0 && isDistinct4( j2 ) ) {
					isQuad = true; q0 = i0; q1 = j2; q2 = i1; q3 = i2;
				}
			}
		}
		k += isQuad ? 6 : 3;

		g_primSources.push_back( { tri->verts,
			{ static_cast<int>( q0 ), static_cast<int>( q1 ), static_cast<int>( q2 ), static_cast<int>( q3 ) },
			candidateIndex } );
		openq4::transparency::PrimAttributes_t a;
		a.stateKey = info.stateHash;
		a.stateIndex = info.stateIndex;
		a.sourceSurfIndex = static_cast<uint32_t>( info.drawSurfIndex );
		a.sourcePrimIndex = primOrdinal++;
		a.avgAlpha = 1.0f;		// GatherPrims reads the real one
		a.stream = info.stream;
		a.vertCount = isQuad ? 4u : 3u;
		a.fadeMode = info.fadeMode;
		a.readsBackground = info.smokeLit;
		g_primAttributes.push_back( a );
	}
}

// Reads the corners of primitives [begin, end) into world space.
static void GatherPrims( int begin, int end ) {
	for ( int i = begin; i < end; ++i ) {
		const primSource_t &source = g_primSources[static_cast<size_t>( i )];
		const candidateSurfInfo_t &info = g_viewCandidates[source.candidate];
		openq4::transparency::PrimAttributes_t &a = g_primAttributes[static_cast<size_t>( i )];
		openq4::transparency::PrimPositions_t &pos = g_primPositions[static_cast<size_t>( i )];
		float opacitySum = 0.0f;
		for ( int v = 0; v < 4; ++v ) {
			const idDrawVert &src = source.verts[source.corner[v]];
			TransformPosition( info.modelMatrix, info.identityMatrix, src.xyz, pos.xyz[v] );
			pos.xyz[v][3] = 0.0f;
			if ( v < a.vertCount ) {
				opacitySum += VertexOpacity( info, src );
			}
		}
		a.avgAlpha = openq4::transparency::detail::ClampF( opacitySum / static_cast<float>( a.vertCount ), 0.0f, 1.0f );
	}
}

/*
====================
GpuNanosecondsPerPixel

What a blended pixel of particle fill roughly costs. Only the decision whether
capping is worth its CPU time depends on it. The discrete and integrated values
were measured on a GeForce RTX 4060 Laptop and an Iris Xe.
====================
*/
static double GpuNanosecondsPerPixel( void ) {
	switch ( glConfig.gpuClass ) {
		case RendererGpuClass::Discrete:
			return 0.011;
		case RendererGpuClass::Virtual:
		case RendererGpuClass::Software:
			return 1.0;
		case RendererGpuClass::Integrated:
		default:
			return 0.028;
	}
}

/*
====================
FindViewGovernor

The cap state of a main view, which persists between frames. Splitscreen seats
have their own view ids.
====================
*/
static viewGovernor_t &FindViewGovernor( const viewDef_t *viewDef ) {
	const int viewID = viewDef->renderView.viewID;
	viewGovernor_t *slot = NULL;
	for ( int i = 0; i < TRANSPARENCY_MAX_GOVERNED_VIEWS; ++i ) {
		viewGovernor_t &g = g_viewGovernors[i];
		if ( g.inUse && g.viewID == viewID ) {
			slot = &g;
			break;
		}
		if ( slot == NULL || ( slot->inUse && ( !g.inUse || g.lastFrame < slot->lastFrame ) ) ) {
			slot = &g;
		}
	}
	if ( !slot->inUse || slot->viewID != viewID
			|| tr.frameCount < slot->lastFrame
			|| tr.frameCount - slot->lastFrame > TRANSPARENCY_GOVERNOR_STALE_FRAMES ) {
		slot->inUse = true;
		slot->viewID = viewID;
		slot->lastFrame = tr.frameCount - 1;
		slot->savedNs = 0.0;
		slot->costNs = 0.0;
		slot->governor.Clear();
	}
	return *slot;
}

/*
====================
StepEmptyViewGovernor

A main view without particles has nothing to cap, but its subviews may have. They
follow its cap, so it must let go step by step here too.
====================
*/
static void StepEmptyViewGovernor( viewGovernor_t &slot ) {
	openq4::transparency::CapEstimate_t nothing;
	nothing.Clear();
	slot.savedNs = 0.0;
	slot.costNs = openq4::transparency::EstimateCapCostNs( nothing );
	openq4::transparency::StepTransparencyCapGovernor( slot.governor, slot.savedNs, slot.costNs );
}

/*
====================
WriteCapture

Writes this view's primitives for tools/tests/native/TransparencyBatchBenchmark.cpp.
====================
*/
static void WriteCapture( const viewDef_t *viewDef, const float worldViewProj[16], const openq4::transparency::BatchConfig_t &cfg ) {
	using namespace openq4::transparency;
	const int count = static_cast<int>( g_primSources.size() );
	CaptureHeader_t header = {};
	std::memcpy( header.magic, CAPTURE_MAGIC, sizeof( header.magic ) );
	header.primCount = count;
	header.viewportWidth = cfg.viewportWidth;
	header.viewportHeight = cfg.viewportHeight;
	std::memcpy( header.worldView, viewDef->worldSpace.modelViewMatrix, sizeof( header.worldView ) );
	std::memcpy( header.worldViewProj, worldViewProj, sizeof( header.worldViewProj ) );

	const idStr name = va( "transparency/quads_%d.tbq", tr.frameCount );
	idFile *file = fileSystem->OpenFileWrite( name.c_str() );
	if ( file == NULL ) {
		common->Warning( "transparencyBatch: could not write %s", name.c_str() );
		return;
	}
	file->Write( &header, sizeof( header ) );
	for ( size_t b = 0; b < g_viewBands.size(); ++b ) {
		for ( int i = g_viewBands[b].firstPrim; i < g_viewBands[b].endPrim; ++i ) {
			const primSource_t &source = g_primSources[static_cast<size_t>( i )];
			const PrimAttributes_t &a = g_primAttributes[static_cast<size_t>( i )];
			CapturePrim_t record = {};
			for ( int v = 0; v < 4; ++v ) {
				const idDrawVert &src = source.verts[source.corner[v]];
				std::memcpy( record.xyz[v], g_primPositions[static_cast<size_t>( i )].xyz[v], sizeof( record.xyz[v] ) );
				for ( int c = 0; c < 4; ++c ) {
					record.color[v][c] = FoldedColor( g_viewCandidates[source.candidate], src, c );
				}
			}
			record.band = static_cast<uint32_t>( b );
			record.stateIndex = a.stateIndex;
			record.sourceSurfIndex = a.sourceSurfIndex;
			record.sourcePrimIndex = a.sourcePrimIndex;
			record.avgAlpha = a.avgAlpha;
			record.stream = a.stream;
			record.vertCount = a.vertCount;
			record.fadeMode = a.fadeMode;
			file->Write( &record, sizeof( record ) );
		}
	}
	fileSystem->CloseFile( file );
	common->Printf( "transparencyBatch: captured %d primitives to %s\n", count, name.c_str() );
}

static void RecordDiagMaterial( transparencyFrameStats_t &st,
		const idMaterial *mat,
		int stream,
		int sourceSurfs,
		int emittedTris ) {
	if ( mat == NULL ) {
		return;
	}
	for ( int i = 0; i < st.diagCount; ++i ) {
		if ( st.diag[i].stream == stream && st.diag[i].material == mat ) {
			st.diag[i].emittedRuns++;
			st.diag[i].emittedTris += emittedTris;
			return;
		}
	}
	if ( st.diagCount < TRANSPARENCY_MAX_DIAG_MATERIALS ) {
		transparencyDiagEntry_t &d = st.diag[st.diagCount++];
		d.material = mat;
		idStr::Copynz( d.materialName, mat->GetName(), sizeof( d.materialName ) );
		d.stream = stream;
		d.sourceSurfs = sourceSurfs;
		d.emittedRuns = 1;
		d.emittedTris = emittedTris;
	}
}

// Collects the surfaces of one band that can be batched.
static void GatherBandCandidates( const viewDef_t *viewDef, sortBand_t &band ) {
	band.firstCandidate = static_cast<int>( g_viewCandidates.size() );
	for ( int i = band.surfBegin; i < band.surfEnd; ++i ) {
		candidateSurfInfo_t cand = {};
		const drawSurf_t *ds = viewDef->drawSurfs[i];
		if ( !EvaluateSurfaceEligibility( viewDef, ds, cand.stageIndex, cand.stream, cand.stageColor ) ) {
			continue;
		}
		cand.surf = ds;
		cand.drawSurfIndex = i;
		cand.modelMatrix = ds->space->modelMatrix;
		cand.identityMatrix = IsIdentityModelMatrix( cand.modelMatrix );
		g_viewCandidates.push_back( cand );
	}
	band.endCandidate = static_cast<int>( g_viewCandidates.size() );
}

// Whether the back ends light this surface as smoke. What
// RB_SoftParticleStageContractSupported asks beyond that,
// EvaluateSurfaceEligibility has checked.
static bool IsSmokeLit( const drawSurf_t *ds, const shaderStage_t *pStage ) {
	const int blendBits = pStage->drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS );
	return ( ds->geo->surfaceFlags & STF_SOFT_PARTICLE_CANDIDATE ) != 0
		&& ( blendBits == ( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA )
			|| blendBits == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE ) )
		&& R_RasterSmoke_ClassifyMaterial( ds->material ) != openq4::PARTICLE_CLASS_EMISSIVE;
}

// Gives every surface of a band the state it is drawn with, shared between
// surfaces that can be drawn together.
static void AssignBandStates( bool batchingEnabled, bool smokeActive, const sortBand_t &band ) {
	const size_t firstBandState = g_viewStates.size();
	for ( int c = band.firstCandidate; c < band.endCandidate; ++c ) {
		candidateSurfInfo_t &cand = g_viewCandidates[static_cast<size_t>( c )];
		const drawSurf_t *ds = cand.surf;
		const shaderStage_t *pStage = ds->material->GetStage( cand.stageIndex );

		// Smoke lighting lights a draw from the centre and radius of its bounds. So
		// lit smoke keeps those of its source surface and is not merged with others:
		// its light would jump as draws merge and split.
		cand.smokeLit = smokeActive && IsSmokeLit( ds, pStage );
		const bool shareState = batchingEnabled && !cand.smokeLit;
		cand.foldStageColor = shareState
			&& CanFoldStageColorToVerts( ds->material, pStage, ds->shaderRegisters, cand.stageColor );

		batchStateKey_t key;
		std::memset( &key, 0, sizeof( key ) );
		key.material = ds->material;
		key.stageIndex = cand.stageIndex;
		key.hasShaderRegisters = ( ds->shaderRegisters != NULL );
		for ( int i = 0; i < 4; ++i ) {
			key.stageColorBits[i] = FloatBits( cand.foldStageColor ? 1.0f : cand.stageColor[i] );
		}
		key.hasTexMatrix = pStage->texture.hasMatrix;
		if ( key.hasTexMatrix && ds->shaderRegisters != NULL ) {
			key.texMatrixBits[0] = FloatBits( ds->shaderRegisters[pStage->texture.matrix[0][0]] );
			key.texMatrixBits[1] = FloatBits( ds->shaderRegisters[pStage->texture.matrix[0][1]] );
			key.texMatrixBits[2] = FloatBits( ds->shaderRegisters[pStage->texture.matrix[0][2]] );
			key.texMatrixBits[3] = FloatBits( ds->shaderRegisters[pStage->texture.matrix[1][0]] );
			key.texMatrixBits[4] = FloatBits( ds->shaderRegisters[pStage->texture.matrix[1][1]] );
			key.texMatrixBits[5] = FloatBits( ds->shaderRegisters[pStage->texture.matrix[1][2]] );
		}
		key.scissorX1 = ds->scissorRect.x1;
		key.scissorY1 = ds->scissorRect.y1;
		key.scissorX2 = ds->scissorRect.x2;
		key.scissorY2 = ds->scissorRect.y2;
		key.dsFlags = ds->dsFlags & DSF_BSE_EFFECT;
		key.surfaceFlags = ds->geo->surfaceFlags & STF_SOFT_PARTICLE_CANDIDATE;

		key.unbatchedSourceSurf = shareState ? -1 : cand.drawSurfIndex;
		key.stream = cand.stream;

		cand.stateHash = HashStateKey( key );
		cand.stateIndex = FindOrAddBatchState( key, cand.stateHash, ds, pStage, cand.foldStageColor, firstBandState );
		if ( cand.smokeLit && !ds->geo->bounds.IsCleared() ) {
			idVec3 corners[8];
			ds->geo->bounds.ToPoints( corners );
			for ( int i = 0; i < 8; ++i ) {
				idVec3 world;
				TransformPosition( cand.modelMatrix, cand.identityMatrix, corners[i], world.ToFloatPtr() );
				g_viewStates[cand.stateIndex].lightBounds.AddPoint( world );
			}
		}
		FillCandidateShading( pStage, cand );
	}
}

// Lists the states and primitives of every band that is processed. GatherPrims
// reads the corners.
static void ListViewPrims( bool batchingEnabled, bool smokeActive ) {
	g_viewStates.clear();
	g_primSources.clear();
	g_primAttributes.clear();
	for ( size_t b = 0; b < g_viewBands.size(); ++b ) {
		sortBand_t &band = g_viewBands[b];
		band.firstPrim = static_cast<int>( g_primSources.size() );
		if ( band.process ) {
			AssignBandStates( batchingEnabled, smokeActive, band );
			for ( int c = band.firstCandidate; c < band.endCandidate; ++c ) {
				g_viewCandidates[static_cast<size_t>( c )].firstPrim = static_cast<uint32_t>( g_primSources.size() );
				AppendSurfacePrimitives( static_cast<uint32_t>( c ) );
			}
		}
		band.endPrim = static_cast<int>( g_primSources.size() );
	}
	openq4::transparency::detail::EnsureSize( g_primPositions, g_primSources.size() );
}

static void AccumulateBandStats( const openq4::transparency::BatchStats_t &bs, transparencyFrameStats_t &st ) {
	st.inputPrims += bs.inputPrims;
	st.culledOffscreenPrims += bs.culledOffscreenPrims;
	st.survivingPrims += bs.survivingPrims;
	st.droppedPrims += bs.droppedPrims;
	st.clippedPrims += bs.clippedPrims;
	st.exemptSmallPrims += bs.exemptSmallPrims;
	st.emittedVerts += bs.emittedVerts;
	st.emittedAbsorbingTris += bs.emittedAbsorbingTris;
	st.emittedEmissiveTris += bs.emittedEmissiveTris;
	st.absorbingRuns += bs.absorbingRuns;
	st.emissiveRuns += bs.emissiveRuns;
	st.cappedTiles += bs.cappedTiles;
	st.peakTileLayers = Max( st.peakTileLayers, bs.peakTileLayers );
	st.droppedTileLayerSlots += bs.droppedTileLayerSlots;
	st.uncappedScreenPixels += bs.uncappedScreenPixels;
	st.emittedScreenPixels += bs.emittedScreenPixels;
}

struct bandGeometry_t {
	idDrawVert *	verts;
	vertCache_t *	vertCache;
	glIndex_t *		indexes[2];		// by TransparencyStream_t
	int				numVerts;
};

// Writes the planned band into frame memory. Returns false when it does not
// fit, and the caller then draws the original surfaces.
static bool EmitBandGeometry( const engineParallelFor_t &parallelExec, bandGeometry_t &geo ) {
	using namespace openq4::transparency;
	const TransparencyBatchWorkspace_t &ws = g_batchWorkspace;
	std::memset( &geo, 0, sizeof( geo ) );
	const size_t maxSafeVerts = static_cast<size_t>( idMath::INT_MAX - 16 ) / sizeof( idDrawVert );
	const size_t maxSafeIndexes = static_cast<size_t>( idMath::INT_MAX - 16 ) / sizeof( glIndex_t );
	if ( ws.emittedVerts > maxSafeVerts || ws.emittedIndexes[0] > maxSafeIndexes || ws.emittedIndexes[1] > maxSafeIndexes ) {
		return false;
	}
	if ( ws.emittedVerts == 0u || ws.outRuns.empty() ) {
		return true;
	}

	const int vertBytes = static_cast<int>( ws.emittedVerts * sizeof( idDrawVert ) );
	idDrawVert *verts = static_cast<idDrawVert *>( R_FrameAlloc( vertBytes ) );
	EmitTransparencyVertices( ws,
		[verts]( uint32_t primIndex, uint32_t vertCount, uint32_t baseVert, uint32_t strength ) {
			const primSource_t &source = g_primSources[primIndex];
			const candidateSurfInfo_t &info = g_viewCandidates[source.candidate];
			for ( uint32_t v = 0; v < vertCount; ++v ) {
				WriteBatchVertex( info, source.verts[source.corner[v]], verts[baseVert + v] );
				ScaleVertexStrength( verts[baseVert + v].color, info.fadeMode, info.stream, strength );
			}
		},
		[verts]( const BatchVertex_t *src, uint32_t vertCount, uint32_t baseVert ) {
			for ( uint32_t v = 0; v < vertCount; ++v ) {
				FromCoreVertex( src[v], verts[baseVert + v] );
			}
		},
		parallelExec );
	geo.vertCache = vertexCache.AllocFrameTemp( verts, vertBytes );
	if ( geo.vertCache == NULL ) {
		return false;
	}
	R_TouchVertexCache( geo.vertCache );
	geo.verts = verts;
	geo.numVerts = static_cast<int>( ws.emittedVerts );
	for ( int s = 0; s < 2; ++s ) {
		if ( ws.emittedIndexes[s] > 0u ) {
			geo.indexes[s] = static_cast<glIndex_t *>( R_FrameAlloc( static_cast<int>( ws.emittedIndexes[s] * sizeof( glIndex_t ) ) ) );
			EmitTransparencyIndexes( ws, static_cast<TransparencyStream_t>( s ), geo.indexes[s] );
		}
	}
	return true;
}

// Lists the surfaces of a band that are drawn between its candidates but not
// batched. The classic order has them there, the depth order draws them last.
static void ListBandBreaks( const viewDef_t *viewDef, const sortBand_t &band ) {
	g_bandBreaks.clear();
	g_bandBreakSurfs.clear();
	int candidate = band.firstCandidate;
	for ( int i = band.surfBegin; i < band.surfEnd && candidate < band.endCandidate; ++i ) {
		const candidateSurfInfo_t &next = g_viewCandidates[static_cast<size_t>( candidate )];
		if ( next.drawSurfIndex == i ) {
			++candidate;
		} else if ( candidate > band.firstCandidate ) {
			g_bandBreaks.push_back( next.firstPrim );
			g_bandBreakSurfs.push_back( viewDef->drawSurfs[i] );
		}
	}
}

// Appends one draw surface per planned run, and the listed breaks at the places
// that the plan gives them. Returns the number of breaks it appended.
static size_t EmitBandSurfaces( viewDef_t *viewDef, const bandGeometry_t &geo, float baseSort, transparencyFrameStats_t &st ) {
	const std::vector<openq4::transparency::BatchRun_t> &runs = g_batchWorkspace.outRuns;
	size_t breaks = 0;
	for ( size_t r = 0; r < runs.size(); ++r ) {
		const openq4::transparency::BatchRun_t &run = runs[r];
		for ( ; breaks < run.breaksBefore && breaks < g_bandBreakSurfs.size(); ++breaks ) {
			g_rebuiltSurfs.push_back( g_bandBreakSurfs[breaks] );
			st.passthroughSurfs++;
		}
		glIndex_t *streamBase = geo.indexes[run.stream];
		if ( run.indexCount == 0 || run.stateIndex >= g_viewStates.size() || streamBase == NULL ) {
			continue;
		}
		const batchStateRecord_t &state = g_viewStates[run.stateIndex];

		srfTriangles_t *runTri = static_cast<srfTriangles_t *>( R_ClearedFrameAlloc( sizeof( *runTri ) ) );
		runTri->bounds[0].Set( run.boundsMin[0], run.boundsMin[1], run.boundsMin[2] );
		runTri->bounds[1].Set( run.boundsMax[0], run.boundsMax[1], run.boundsMax[2] );
		if ( !state.lightBounds.IsCleared() ) {
			runTri->bounds = state.lightBounds;
		}
		runTri->numVerts = geo.numVerts;
		runTri->verts = geo.verts;
		runTri->ambientCache = geo.vertCache;
		runTri->tempAmbientCache = true;
		runTri->tempAmbientCacheFrame = tr.frameCount;
		runTri->numIndexes = static_cast<int>( run.indexCount );
		runTri->indexes = streamBase + run.firstIndex;
		runTri->surfaceFlags = state.key.surfaceFlags;

#if !defined( OPENQ4_RENDERER_VK_MODULE )
		if ( r_useIndexBuffers.GetBool() ) {
			runTri->indexCache = vertexCache.AllocFrameTemp(
				runTri->indexes,
				runTri->numIndexes * static_cast<int>( sizeof( glIndex_t ) ),
				true );
			if ( runTri->indexCache != NULL ) {
				R_TouchVertexCache( runTri->indexCache );
			}
		}
#endif

		drawSurf_t *ds = static_cast<drawSurf_t *>( R_ClearedFrameAlloc( sizeof( *ds ) ) );
		ds->geo = runTri;
		ds->space = &viewDef->worldSpace;
		ds->material = state.key.material;
		ds->shaderRegisters = state.shaderRegisters;
		ds->scissorRect = state.scissorRect;
		ds->area = state.area;
		ds->dsFlags = state.key.dsFlags;
		ds->sort = baseSort + static_cast<float>( r ) * 1e-6f;
		R_ClassicDeformDomain_BeginDrawSurf( ds );
		R_ClassicDeformDomain_EndDrawSurf( ds );

		g_rebuiltSurfs.push_back( ds );
		st.emittedSurfs++;
		if ( !viewDef->isSubview ) {
			RecordDiagMaterial( st, state.key.material, static_cast<int>( run.stream ),
				state.sourceSurfCount, static_cast<int>( run.emittedTriCount ) );
		}
	}
	return breaks;
}

static void RecordViewStats( unsigned long long startUs, transparencyFrameStats_t &viewStats ) {
	const unsigned long long endUs = R_RendererMetrics_CpuClock();
	if ( endUs >= startUs ) {
		viewStats.cpuUsec = static_cast<double>( endUs - startUs );
	}
	g_lastStats = viewStats;

	if ( r_showTransparencyOverdraw.GetInteger() == 2 && ( tr.frameCount % 60 ) == 0 ) {
		const double fillSavedPct = ( viewStats.uncappedScreenPixels > 1.0 )
			? ( 100.0 * ( 1.0 - viewStats.emittedScreenPixels / viewStats.uncappedScreenPixels ) )
			: 0.0;
		common->Printf(
			"REN-29 transparency frame=%d: surfs %d->%d (abs=%d em=%d pass=%d) prims=%d cull=%d drop=%d clip=%d exempt=%d tris(abs=%d em=%d) cappedTiles=%d peakLayers=%d fillSaved=%.1f%% cpuUs=%.1f capRan=%d capFade=%d\n",
			viewStats.frameCount,
			viewStats.eligibleSurfs,
			viewStats.emittedSurfs,
			viewStats.absorbingRuns,
			viewStats.emissiveRuns,
			viewStats.passthroughSurfs,
			viewStats.inputPrims,
			viewStats.culledOffscreenPrims,
			viewStats.droppedPrims,
			viewStats.clippedPrims,
			viewStats.exemptSmallPrims,
			viewStats.emittedAbsorbingTris,
			viewStats.emittedEmissiveTris,
			viewStats.cappedTiles,
			viewStats.peakTileLayers,
			fillSavedPct,
			viewStats.cpuUsec,
			viewStats.capRan ? 1 : 0,
			viewStats.capFade );
	}
}

} // anonymous namespace

bool R_TransparencyBatch_Active( const viewDef_t *viewDef ) {
	if ( !r_transparencyBatching.GetBool() && !r_transparencyOverdrawCap.GetBool() ) {
		return false;
	}
	if ( viewDef == NULL || viewDef->viewEntitys == NULL || viewDef->drawSurfs == NULL || viewDef->numDrawSurfs <= 0 ) {
		return false;
	}
	if ( viewDef->isEditor || viewDef->isXraySubview || ( viewDef->renderFlags & RF_PORTAL_SKY ) != 0 ) {
		return false;
	}
	if ( r_showOverDraw.GetInteger() != 0 || r_singleTriangle.GetBool() ) {
		return false;
	}
	return true;
}

void R_TransparencyBatch_ProcessView( viewDef_t *viewDef ) {
	using namespace openq4::transparency;
	if ( !R_TransparencyBatch_Active( viewDef ) ) {
		return;
	}

	const int vpW = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int vpH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	if ( vpW <= 0 || vpH <= 0 ) {
		return;
	}

	const bool mainView = !viewDef->isSubview;
	const unsigned long long startUs = mainView ? R_RendererMetrics_CpuClock() : 0;

	const bool batchingEnabled = r_transparencyBatching.GetBool();
	const bool overdrawCapEnabled = r_transparencyOverdrawCap.GetBool();
	const bool smokeActive = R_RasterSmoke_ViewActive( viewDef );

	BatchConfig_t cfg;
	cfg.enableBatching = batchingEnabled;
	cfg.enableOverdrawCap = overdrawCapEnabled;
	cfg.viewportWidth = vpW;
	cfg.viewportHeight = vpH;
	const int reqTileSize = detail::ClampI( r_transparencyTileSize.GetInteger(), 16, 256 );
	int effectiveTileSize = reqTileSize;
	// At default 64px tile size, preserve constant angular tile resolution at 1440p/4K
	// (64px at 720p/1080p, 128px at 1440p, 192px at 2160p) so CPU cost stays O(1) with resolution.
	if ( reqTileSize == 64 && vpH >= 1200 ) {
		const int scale = ( vpH + 360 ) / 720;
		effectiveTileSize = detail::ClampI( 64 * scale, 64, 256 );
	}
	cfg.tileSize = effectiveTileSize;
	cfg.maxLayersPerTile = detail::ClampI( r_transparencyMaxLayers.GetInteger(), 1, MAX_LAYERS_CAP );
	cfg.minTileCoverage = detail::ClampF( r_transparencyMinTileCoverage.GetFloat(), 0.0f, 1.0f );
	cfg.opacityCutoff = detail::ClampF( r_transparencyOpacityCutoff.GetFloat(), 0.50f, 1.0f );
	cfg.parallelThreshold = TRANSPARENCY_PARALLEL_PRIMS;
	// Full per-tile counts are only for display: counting layers that are never
	// drawn costs more than capping them.
	cfg.exactTileStats = r_showTransparencyOverdraw.GetInteger() != 0;

	const bool showHeatmap = mainView && r_showTransparencyOverdraw.GetInteger() == 1;

	const int tilesX = detail::ClampI( ( vpW + cfg.tileSize - 1 ) / cfg.tileSize, 1, MAX_TILES_X );
	const int tilesY = detail::ClampI( ( vpH + cfg.tileSize - 1 ) / cfg.tileSize, 1, MAX_TILES_Y );
	const int numTiles = tilesX * tilesY;

	transparencyFrameStats_t viewStats = {};
	viewStats.frameCount = tr.frameCount;
	viewStats.viewDef = viewDef;
	viewStats.batchingEnabled = batchingEnabled;
	viewStats.overdrawCapEnabled = overdrawCapEnabled;
	viewStats.exactTileStats = cfg.exactTileStats;
	viewStats.maxLayersPerTile = cfg.maxLayersPerTile;
	viewStats.tileSize = cfg.tileSize;
	viewStats.tilesX = tilesX;
	viewStats.tilesY = tilesY;

	const int numDrawSurfs = viewDef->numDrawSurfs;
	drawSurf_t **drawSurfs = viewDef->drawSurfs;

	// Locate translucent slice [translucentBegin .. translucentEnd) in sorted drawSurfs.
	// It is near the end, so the opaque surfaces are never visited.
	auto surfSort = [drawSurfs]( int i ) -> float {
		return ( drawSurfs[i] != NULL && drawSurfs[i]->material != NULL )
			? drawSurfs[i]->material->GetSort() : static_cast<float>( SS_MEDIUM );
	};
	int translucentEnd = numDrawSurfs;
	while ( translucentEnd > 0 && surfSort( translucentEnd - 1 ) >= SS_POST_PROCESS ) {
		--translucentEnd;
	}
	int translucentBegin = translucentEnd;
	while ( translucentBegin > 0 && surfSort( translucentBegin - 1 ) >= SS_FAR ) {
		--translucentBegin;
	}

	// Who decides whether this view is worth the work. The second eye and all
	// subviews do what the first main view of the frame does: only a view that is
	// drawn every frame can fade the cap.
	const int capSkip = r_transparencyCapSkip.GetInteger();
	const bool governed = capSkip != 0 && !showHeatmap;
	viewGovernor_t *slot = NULL;
	bool decides = false;
	bool capping = false;
	if ( governed && overdrawCapEnabled ) {
		slot = mainView ? &FindViewGovernor( viewDef ) : g_mainGovernor;
		decides = mainView && slot->lastFrame != tr.frameCount;
		capping = slot != NULL && ( decides || slot->lastFrame == tr.frameCount ) && slot->governor.capping;
		if ( mainView ) {
			slot->lastFrame = tr.frameCount;
			g_mainGovernor = slot;
			if ( capSkip == 2 ) {
				slot->governor.Clear();
				slot->governor.onScreen = true;		// so that going to 1 fades the cap in
				decides = false;
				capping = false;
			}
			viewStats.estimatedSavedNs = slot->savedNs;
			viewStats.estimatedCostNs = slot->costNs;
		}
	}

	if ( translucentBegin >= translucentEnd ) {
		if ( decides ) {
			StepEmptyViewGovernor( *slot );
		}
		if ( mainView ) {
			g_lastStats = viewStats;
		}
		return;
	}
	viewStats.totalTranslucentSurfs = translucentEnd - translucentBegin;

	// Optional race-free frame-allocated tile heatmap overlay for r_showTransparencyOverdraw 1.
	transparencyOverdrawOverlay_t *overlay = NULL;
	if ( showHeatmap ) {
		overlay = static_cast<transparencyOverdrawOverlay_t *>( R_ClearedFrameAlloc( sizeof( *overlay ) ) );
		overlay->tilesX = tilesX;
		overlay->tilesY = tilesY;
		overlay->maxLayers = cfg.maxLayersPerTile;
		overlay->cappingActive = overdrawCapEnabled;
		overlay->rawLayers = static_cast<uint8_t *>( R_ClearedFrameAlloc( numTiles ) );
		overlay->cappedLayers = static_cast<uint8_t *>( R_ClearedFrameAlloc( numTiles ) );
		viewDef->transparencyOverdrawOverlay = overlay;
	}

	// A view that is not capped is left to the classic path: a draw costs less than
	// the primitives that have to be sorted and written to save it. It is still
	// looked at from time to time, and at once when no earlier frame showed it.
	if ( governed && !capping
			&& ( !decides || ( slot->governor.onScreen && ( tr.frameCount % TRANSPARENCY_PROBE_FRAMES ) != 0 ) ) ) {
		viewStats.passthroughSurfs = viewStats.totalTranslucentSurfs;
		if ( mainView ) {
			RecordViewStats( startUs, viewStats );
		}
		return;
	}

	g_viewCandidates.clear();
	g_viewBands.clear();

	// Process each exact integer sort band independently so pre-fog (< SS_MEDIUM),
	// post-fog (>= SS_MEDIUM), and material sort tiers (SS_FAR, SS_MEDIUM, SS_CLOSE,
	// SS_ALMOST_NEAREST, SS_NEAREST) never reorder across each other or world glass.
	bool anyBandToProcess = false;
	for ( int bandStart = translucentBegin; bandStart < translucentEnd; ) {
		sortBand_t band = {};
		band.surfBegin = bandStart;
		band.surfEnd = bandStart + 1;
		const int bandSortInt = static_cast<int>( std::floor( surfSort( bandStart ) ) );
		while ( band.surfEnd < translucentEnd && static_cast<int>( std::floor( surfSort( band.surfEnd ) ) ) == bandSortInt ) {
			++band.surfEnd;
		}
		GatherBandCandidates( viewDef, band );
		// When overdraw capping is OFF, a band with < 2 eligible surfaces cannot coalesce
		// across emitters, so pass it through untouched with zero copy cost.
		const int candidateCount = band.endCandidate - band.firstCandidate;
		band.process = overdrawCapEnabled ? ( candidateCount > 0 ) : ( candidateCount >= 2 );
		if ( band.process ) {
			viewStats.eligibleSurfs += candidateCount;
			anyBandToProcess = true;
		}
		g_viewBands.push_back( band );
		bandStart = band.surfEnd;
	}

	float worldViewProj[16];
	myGlMultMatrix( viewDef->worldSpace.modelViewMatrix, viewDef->projectionMatrix, worldViewProj );

	if ( !anyBandToProcess ) {
		if ( decides ) {
			StepEmptyViewGovernor( *slot );
		}
		viewStats.passthroughSurfs = viewStats.totalTranslucentSurfs;
		if ( mainView ) {
			RecordViewStats( startUs, viewStats );
		}
		return;
	}

	// Read and project the primitives.
	const engineParallelFor_t parallelExec = { R_TransparencyBatch_ParallelAllowed() };
	ListViewPrims( batchingEnabled, smokeActive );
	const PrimitiveSet_t prims = { g_primPositions.data(), g_primAttributes.data(), static_cast<int>( g_primSources.size() ) };
	if ( BeginTransparencyView( viewDef->worldSpace.modelViewMatrix, worldViewProj, cfg, prims.count, g_batchWorkspace ) ) {
		auto gatherAndProject = [&prims]( int begin, int end ) {
			GatherPrims( begin, end );
			ProjectTransparencyPrims( prims, begin, end, g_batchWorkspace );
		};
		if ( prims.count >= TRANSPARENCY_PARALLEL_PRIMS ) {
			parallelExec( prims.count, gatherAndProject );
		} else {
			gatherAndProject( 0, prims.count );
		}
	}
	if ( mainView && g_captureRequested ) {
		g_captureRequested = false;
		WriteCapture( viewDef, worldViewProj, cfg );
	}

	// Decide whether to cap.
	int capFade = overdrawCapEnabled ? 0 : -1;
	if ( governed ) {
		if ( decides ) {
			CapEstimate_t estimate;
			estimate.Clear();
			for ( size_t b = 0; b < g_viewBands.size(); ++b ) {
				if ( g_viewBands[b].endPrim > g_viewBands[b].firstPrim ) {
					EstimateTransparencyCap( g_viewBands[b].firstPrim, g_viewBands[b].endPrim, g_batchWorkspace, estimate );
				}
			}
			slot->savedNs = estimate.savedAreaPx * GpuNanosecondsPerPixel();
			slot->costNs = EstimateCapCostNs( estimate );
			viewStats.estimatedPeakLayers = estimate.peakLayers;
			viewStats.estimatedSavedNs = slot->savedNs;
			viewStats.estimatedCostNs = slot->costNs;
			capFade = StepTransparencyCapGovernor( slot->governor, slot->savedNs, slot->costNs );
		} else {
			capFade = capping ? slot->governor.capFade : -1;
		}
		if ( capFade < 0 ) {
			viewStats.eligibleSurfs = 0;
			viewStats.passthroughSurfs = viewStats.totalTranslucentSurfs;
			if ( mainView ) {
				RecordViewStats( startUs, viewStats );
			}
			return;
		}
	}
	viewStats.capRan = capFade >= 0;
	viewStats.capFade = Max( capFade, 0 );

	// From here on g_rebuiltSurfs holds everything from translucentBegin on.
	g_rebuiltSurfs.clear();
	bool anyBandModified = false;
	for ( size_t b = 0; b < g_viewBands.size(); ++b ) {
		const sortBand_t &band = g_viewBands[b];
		bandGeometry_t geo;
		bool replaceSurfs = false;
		if ( band.process ) {
			PrimitiveSet_t bandPrims = prims;
			g_bandBreakSurfs.clear();
			if ( capFade > 0 ) {
				ListBandBreaks( viewDef, band );
				bandPrims.breaks = g_bandBreaks.data();
				bandPrims.breakCount = static_cast<int>( g_bandBreaks.size() );
			}
			PlanTransparencyBatches( bandPrims, band.firstPrim, band.endPrim, capFade, g_batchWorkspace,
				[]( uint32_t primIndex, BatchVertex_t verts[4] ) {
					const primSource_t &source = g_primSources[primIndex];
					for ( int v = 0; v < 4; ++v ) {
						idDrawVert world;
						WriteBatchVertex( g_viewCandidates[source.candidate], source.verts[source.corner[v]], world );
						ToCoreVertex( world, verts[v] );
					}
				} );
			AccumulateBandStats( g_batchWorkspace.stats, viewStats );
			if ( overlay != NULL && static_cast<int>( g_batchWorkspace.tileRawHeat.size() ) == numTiles ) {
				for ( int t = 0; t < numTiles; ++t ) {
					overlay->rawLayers[t] = static_cast<uint8_t>( Min( 255,
						overlay->rawLayers[t] + g_batchWorkspace.tileRawHeat[static_cast<size_t>( t )] ) );
					overlay->cappedLayers[t] = static_cast<uint8_t>( Min( 255,
						overlay->cappedLayers[t] + g_batchWorkspace.tileCappedHeat[static_cast<size_t>( t )] ) );
				}
			}
			replaceSurfs = EmitBandGeometry( parallelExec, geo );
		}
		if ( !replaceSurfs ) {
			for ( int i = band.surfBegin; i < band.surfEnd; ++i ) {
				g_rebuiltSurfs.push_back( drawSurfs[i] );
				viewStats.passthroughSurfs++;
			}
			continue;
		}

		anyBandModified = true;
		int nextCandidate = band.firstCandidate;
		size_t drawnBreaks = 0;
		const int insertAt = g_viewCandidates[static_cast<size_t>( nextCandidate )].drawSurfIndex;
		for ( int i = band.surfBegin; i < band.surfEnd; ++i ) {
			if ( i == insertAt ) {
				drawnBreaks = EmitBandSurfaces( viewDef, geo, drawSurfs[insertAt]->sort, viewStats );
			}
			if ( nextCandidate < band.endCandidate && g_viewCandidates[static_cast<size_t>( nextCandidate )].drawSurfIndex == i ) {
				++nextCandidate;	// drawn as part of a run
				continue;
			}
			if ( i > insertAt && drawnBreaks > 0 ) {
				--drawnBreaks;		// drawn between the runs
				continue;
			}
			g_rebuiltSurfs.push_back( drawSurfs[i] );
			viewStats.passthroughSurfs++;
		}
	}

	if ( anyBandModified ) {
		for ( int i = translucentEnd; i < numDrawSurfs; ++i ) {
			g_rebuiltSurfs.push_back( drawSurfs[i] );
		}
		const int newCount = translucentBegin + static_cast<int>( g_rebuiltSurfs.size() );
		if ( newCount > viewDef->maxDrawSurfs ) {
			viewDef->drawSurfs = static_cast<drawSurf_t **>(
				R_FrameAlloc( newCount * static_cast<int>( sizeof( drawSurf_t * ) ) ) );
			viewDef->maxDrawSurfs = newCount;
			std::memcpy( viewDef->drawSurfs, drawSurfs, static_cast<size_t>( translucentBegin ) * sizeof( drawSurf_t * ) );
		}
		if ( !g_rebuiltSurfs.empty() ) {
			std::memcpy( viewDef->drawSurfs + translucentBegin, g_rebuiltSurfs.data(),
				g_rebuiltSurfs.size() * sizeof( drawSurf_t * ) );
		}
		viewDef->numDrawSurfs = newCount;
	}

	if ( mainView ) {
		RecordViewStats( startUs, viewStats );
	}
}

void R_TransparencyBatch_Status_f( const idCmdArgs &args ) {
	if ( args.Argc() > 1 && idStr::Icmp( args.Argv( 1 ), "capture" ) == 0 ) {
		g_captureRequested = true;
		return;
	}
	R_RenderThread_Sync( "rendererTransparencyStatus" );
	const bool verbose = ( args.Argc() > 1 && idStr::Icmp( args.Argv( 1 ), "verbose" ) == 0 );
	const bool batchOn = r_transparencyBatching.GetBool();
	const bool capOn = r_transparencyOverdrawCap.GetBool();
	const bool enabled = batchOn || capOn;
	const transparencyFrameStats_t emptyStats = {};
	const transparencyFrameStats_t &st = enabled ? g_lastStats : emptyStats;
	const double fillSavedPct = ( st.uncappedScreenPixels > 1.0 )
		? ( 100.0 * ( 1.0 - st.emittedScreenPixels / st.uncappedScreenPixels ) )
		: 0.0;
	const double drawReductionPct = ( st.eligibleSurfs > 0 )
		? ( 100.0 * ( 1.0 - static_cast<double>( st.emittedSurfs ) / static_cast<double>( st.eligibleSurfs ) ) )
		: 0.0;

	common->Printf(
		"transparencyBatch: enabled=%d batching=%d overdrawCap=%d maxLayers=%d tileSize=%d grid=%dx%d "
		"minTileCov=%.2f opacityCutoff=%.2f frame=%d translucentSurfs=%d eligibleSurfs=%d emittedSurfs=%d "
		"passthroughSurfs=%d drawReduction=%.1f%% absorbingRuns=%d emissiveRuns=%d "
		"inputPrims=%d culledOffscreen=%d surviving=%d dropped=%d clipped=%d exemptSmall=%d "
		"emittedVerts=%d absorbingTris=%d emissiveTris=%d cappedTiles=%d peakTileLayers=%d "
		"droppedLayerSlots=%d uncappedPx=%.0f emittedPx=%.0f fillSaved=%.1f%% cpuUs=%.1f "
		"capSkip=%d capRan=%d capFade=%d savedEstUs=%.1f costEstUs=%.1f tileStats=%s simd=%s\n",
		enabled ? 1 : 0,
		batchOn ? 1 : 0,
		capOn ? 1 : 0,
		r_transparencyMaxLayers.GetInteger(),
		st.tileSize > 0 ? st.tileSize : r_transparencyTileSize.GetInteger(),
		st.tilesX,
		st.tilesY,
		r_transparencyMinTileCoverage.GetFloat(),
		r_transparencyOpacityCutoff.GetFloat(),
		st.frameCount,
		st.totalTranslucentSurfs,
		st.eligibleSurfs,
		st.emittedSurfs,
		st.passthroughSurfs,
		drawReductionPct,
		st.absorbingRuns,
		st.emissiveRuns,
		st.inputPrims,
		st.culledOffscreenPrims,
		st.survivingPrims,
		st.droppedPrims,
		st.clippedPrims,
		st.exemptSmallPrims,
		st.emittedVerts,
		st.emittedAbsorbingTris,
		st.emittedEmissiveTris,
		st.cappedTiles,
		st.exactTileStats ? st.peakTileLayers : st.estimatedPeakLayers,
		st.droppedTileLayerSlots,
		st.uncappedScreenPixels,
		st.emittedScreenPixels,
		fillSavedPct,
		st.cpuUsec,
		r_transparencyCapSkip.GetInteger(),
		st.capRan ? 1 : 0,
		st.capFade,
		st.estimatedSavedNs * 0.001,
		st.estimatedCostNs * 0.001,
		st.exactTileStats ? "exact" : "estimated",
		openq4::transparency::detail::SimdLevelName( openq4::transparency::SIMD_LEVEL_AUTO ) );

	if ( verbose && enabled ) {
		for ( int i = 0; i < st.diagCount; ++i ) {
			const transparencyDiagEntry_t &d = st.diag[i];
			common->Printf(
				"  [%d] stream=%s surfs=%d runs=%d tris=%d mat=%s\n",
				i,
				d.stream == static_cast<int>( openq4::transparency::STREAM_EMISSIVE ) ? "emissive" : "absorbing",
				d.sourceSurfs,
				d.emittedRuns,
				d.emittedTris,
				d.materialName );
		}
	}
}
