// Copyright (C) 2026 DarkMatter Productions
//

#include "tr_local.h"
#include "TransparencyBatch.h"
#include "TransparencyBatchCore.h"
#include "RasterSmoke.h"
#include "RendererMetrics.h"

#include <cmath>
#include <cstring>
#include <type_traits>
#include <vector>

namespace {

static constexpr int TRANSPARENCY_MAX_DIAG_MATERIALS = 16;
static constexpr float TRANSPARENCY_SMOKE_CELL_SIZE = 256.0f;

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
	int											smokeCellX;
	int											smokeCellY;
	int											smokeCellZ;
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
			&& smokeCellX == o.smokeCellX
			&& smokeCellY == o.smokeCellY
			&& smokeCellZ == o.smokeCellZ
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
};

struct candidateSurfInfo_t {
	int											drawSurfIndex;
	int											sortBand;
	int											stageIndex;
	uint32_t									stateIndex;
	uint64_t									stateHash;
	openq4::transparency::TransparencyStream_t	stream;
	bool										foldStageColor;
	float										stageColor[4];
};

struct transparencyDiagEntry_t {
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
static std::vector<candidateSurfInfo_t> g_bandCandidates;
static std::vector<batchStateRecord_t> g_bandStates;
static std::vector<openq4::transparency::InputPrimitive_t> g_bandPrims;
static std::vector<drawSurf_t *> g_rebuiltSurfs;
static std::vector<uint8_t> g_surfConsumed;
static transparencyFrameStats_t g_lastStats = {};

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
	mix( static_cast<uint64_t>( static_cast<uint32_t>( k.smokeCellX ) ) );
	mix( static_cast<uint64_t>( static_cast<uint32_t>( k.smokeCellY ) ) );
	mix( static_cast<uint64_t>( static_cast<uint32_t>( k.smokeCellZ ) ) );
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
		bool foldStageColor ) {
	for ( size_t i = 0; i < g_bandStates.size(); ++i ) {
		if ( g_bandStates[i].hash == hash && g_bandStates[i].key == key ) {
			g_bandStates[i].sourceSurfCount++;
			return static_cast<uint32_t>( i );
		}
	}

	batchStateRecord_t rec;
	rec.key = key;
	rec.hash = hash;
	rec.scissorRect = surf->scissorRect;
	rec.area = surf->area;
	rec.sourceSurfCount = 1;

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

	const uint32_t idx = static_cast<uint32_t>( g_bandStates.size() );
	g_bandStates.push_back( rec );
	return idx;
}

static inline bool IsIdentityModelMatrix( const float m[16] ) {
	return m[0] == 1.0f && m[5] == 1.0f && m[10] == 1.0f && m[15] == 1.0f
		&& m[1] == 0.0f && m[2] == 0.0f && m[3] == 0.0f
		&& m[4] == 0.0f && m[6] == 0.0f && m[7] == 0.0f
		&& m[8] == 0.0f && m[9] == 0.0f && m[11] == 0.0f
		&& m[12] == 0.0f && m[13] == 0.0f && m[14] == 0.0f;
}

static inline void CopyTransformVertex( const float m[16],
		bool isIdentity,
		const idDrawVert &src,
		bool foldStageColor,
		const float stageColor[4],
		openq4::transparency::BatchVertex_t &dst ) {
	if ( isIdentity ) {
		dst.xyz[0] = src.xyz.x;
		dst.xyz[1] = src.xyz.y;
		dst.xyz[2] = src.xyz.z;
		dst.normal[0] = src.normal.x;
		dst.normal[1] = src.normal.y;
		dst.normal[2] = src.normal.z;
		dst.tangent0[0] = src.tangents[0].x;
		dst.tangent0[1] = src.tangents[0].y;
		dst.tangent0[2] = src.tangents[0].z;
		dst.tangent1[0] = src.tangents[1].x;
		dst.tangent1[1] = src.tangents[1].y;
		dst.tangent1[2] = src.tangents[1].z;
	} else {
		const float x = src.xyz.x, y = src.xyz.y, z = src.xyz.z;
		dst.xyz[0] = x * m[0] + y * m[4] + z * m[8] + m[12];
		dst.xyz[1] = x * m[1] + y * m[5] + z * m[9] + m[13];
		dst.xyz[2] = x * m[2] + y * m[6] + z * m[10] + m[14];

		const float nx = src.normal.x, ny = src.normal.y, nz = src.normal.z;
		dst.normal[0] = nx * m[0] + ny * m[4] + nz * m[8];
		dst.normal[1] = nx * m[1] + ny * m[5] + nz * m[9];
		dst.normal[2] = nx * m[2] + ny * m[6] + nz * m[10];

		const float t0x = src.tangents[0].x, t0y = src.tangents[0].y, t0z = src.tangents[0].z;
		dst.tangent0[0] = t0x * m[0] + t0y * m[4] + t0z * m[8];
		dst.tangent0[1] = t0x * m[1] + t0y * m[5] + t0z * m[9];
		dst.tangent0[2] = t0x * m[2] + t0y * m[6] + t0z * m[10];

		const float t1x = src.tangents[1].x, t1y = src.tangents[1].y, t1z = src.tangents[1].z;
		dst.tangent1[0] = t1x * m[0] + t1y * m[4] + t1z * m[8];
		dst.tangent1[1] = t1x * m[1] + t1y * m[5] + t1z * m[9];
		dst.tangent1[2] = t1x * m[2] + t1y * m[6] + t1z * m[10];
	}
	dst.st[0] = src.st[0];
	dst.st[1] = src.st[1];
	if ( foldStageColor ) {
		for ( int c = 0; c < 4; ++c ) {
			dst.color[c] = openq4::transparency::detail::FloatToByteClamped(
				static_cast<float>( src.color[c] ) * stageColor[c] );
		}
	} else {
		dst.color[0] = src.color[0];
		dst.color[1] = src.color[1];
		dst.color[2] = src.color[2];
		dst.color[3] = src.color[3];
	}
}

static void AppendBandPrimitives( const drawSurf_t *surf, const candidateSurfInfo_t &info ) {
	const srfTriangles_t *tri = surf->geo;
	const idDrawVert *verts = tri->verts;
	const glIndex_t *indexes = tri->indexes;
	const int numVerts = tri->numVerts;
	const int numIndexes = tri->numIndexes;
	const float *modelMatrix = surf->space->modelMatrix;
	const bool isIdentity = IsIdentityModelMatrix( modelMatrix );
	const shaderStage_t *pStage = surf->material->GetStage( info.stageIndex );
	const int blendBits = ( pStage != NULL )
		? ( pStage->drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) )
		: 0;
	const bool usesSrcAlpha = ( blendBits & GLS_SRCBLEND_BITS ) == GLS_SRCBLEND_SRC_ALPHA;
	const bool modulateVertColor = ( pStage != NULL && pStage->vertexColor == SVC_MODULATE );
	const openq4::transparency::TransparencyFadeMode_t fadeMode =
		!modulateVertColor
			? openq4::transparency::FADE_NONE
			: ( usesSrcAlpha ? openq4::transparency::FADE_ALPHA : openq4::transparency::FADE_RGB );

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
		glIndex_t q0 = i0, q1 = i1, q2 = i2, q3 = 0;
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

		openq4::transparency::InputPrimitive_t prim;
		prim.stateKey = info.stateHash;
		prim.stateIndex = info.stateIndex;
		prim.sourceSurfIndex = static_cast<uint32_t>( info.drawSurfIndex );
		prim.sourcePrimIndex = primOrdinal++;
		prim.stream = info.stream;
		prim.vertCount = isQuad ? 4u : 3u;
		prim.fadeMode = fadeMode;

		CopyTransformVertex( modelMatrix, isIdentity, verts[q0], info.foldStageColor, info.stageColor, prim.verts[0] );
		CopyTransformVertex( modelMatrix, isIdentity, verts[q1], info.foldStageColor, info.stageColor, prim.verts[1] );
		CopyTransformVertex( modelMatrix, isIdentity, verts[q2], info.foldStageColor, info.stageColor, prim.verts[2] );
		if ( isQuad ) {
			CopyTransformVertex( modelMatrix, isIdentity, verts[q3], info.foldStageColor, info.stageColor, prim.verts[3] );
			k += 6;
		} else {
			k += 3;
		}

		// Conservative per-primitive opacity estimate matching the stage's actual blend source.
		float alphaSum = 0.0f;
		const float stageAlphaScale = info.foldStageColor
			? 1.0f : openq4::transparency::detail::ClampF( info.stageColor[3], 0.0f, 1.0f );
		const float stageRgbScale = info.foldStageColor
			? 1.0f
			: openq4::transparency::detail::ClampF(
				openq4::transparency::detail::MaxF( info.stageColor[0],
					openq4::transparency::detail::MaxF( info.stageColor[1], info.stageColor[2] ) ),
				0.0f, 1.0f );
		const bool ignoreVertColor = ( pStage != NULL && pStage->vertexColor == SVC_IGNORE );
		const bool inverseVertColor = ( pStage != NULL && pStage->vertexColor == SVC_INVERSE_MODULATE );
		for ( int v = 0; v < static_cast<int>( prim.vertCount ); ++v ) {
			if ( ignoreVertColor ) {
				alphaSum += usesSrcAlpha ? stageAlphaScale : stageRgbScale;
			} else if ( usesSrcAlpha ) {
				float a = static_cast<float>( prim.verts[v].color[3] ) * ( 1.0f / 255.0f );
				if ( inverseVertColor ) {
					a = 1.0f - a;
				}
				alphaSum += a * stageAlphaScale;
			} else {
				float r = static_cast<float>( prim.verts[v].color[0] ) * ( 1.0f / 255.0f );
				float g = static_cast<float>( prim.verts[v].color[1] ) * ( 1.0f / 255.0f );
				float b = static_cast<float>( prim.verts[v].color[2] ) * ( 1.0f / 255.0f );
				if ( inverseVertColor ) {
					r = 1.0f - r; g = 1.0f - g; b = 1.0f - b;
				}
				alphaSum += openq4::transparency::detail::MaxF( r, openq4::transparency::detail::MaxF( g, b ) ) * stageRgbScale;
			}
		}
		prim.avgAlpha = openq4::transparency::detail::ClampF(
			alphaSum / static_cast<float>( prim.vertCount ), 0.0f, 1.0f );

		g_bandPrims.push_back( prim );
	}
}

static void RecordDiagMaterial( transparencyFrameStats_t &st,
		const idMaterial *mat,
		int stream,
		int sourceSurfs,
		int emittedTris ) {
	if ( mat == NULL ) {
		return;
	}
	const char *name = mat->GetName();
	for ( int i = 0; i < st.diagCount; ++i ) {
		if ( st.diag[i].stream == stream && idStr::Cmp( st.diag[i].materialName, name ) == 0 ) {
			st.diag[i].emittedRuns++;
			st.diag[i].emittedTris += emittedTris;
			return;
		}
	}
	if ( st.diagCount < TRANSPARENCY_MAX_DIAG_MATERIALS ) {
		transparencyDiagEntry_t &d = st.diag[st.diagCount++];
		idStr::Copynz( d.materialName, name, sizeof( d.materialName ) );
		d.stream = stream;
		d.sourceSurfs = sourceSurfs;
		d.emittedRuns = 1;
		d.emittedTris = emittedTris;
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

	openq4::transparency::BatchConfig_t cfg;
	cfg.enableBatching = batchingEnabled;
	cfg.enableOverdrawCap = overdrawCapEnabled;
	cfg.viewportWidth = vpW;
	cfg.viewportHeight = vpH;
	const int reqTileSize = openq4::transparency::detail::ClampI( r_transparencyTileSize.GetInteger(), 16, 256 );
	int effectiveTileSize = reqTileSize;
	// At default 64px tile size, preserve constant angular tile resolution at 1440p/4K
	// (64px at 720p/1080p, 128px at 1440p, 192px at 2160p) so CPU cost stays O(1) with resolution.
	if ( reqTileSize == 64 && vpH >= 1200 ) {
		const int scale = ( vpH + 360 ) / 720;
		effectiveTileSize = openq4::transparency::detail::ClampI( 64 * scale, 64, 256 );
	}
	cfg.tileSize = effectiveTileSize;
	cfg.maxLayersPerTile = openq4::transparency::detail::ClampI( r_transparencyMaxLayers.GetInteger(), 1, openq4::transparency::MAX_LAYERS_CAP );
	cfg.minTileCoverage = openq4::transparency::detail::ClampF( r_transparencyMinTileCoverage.GetFloat(), 0.0f, 1.0f );
	cfg.opacityCutoff = openq4::transparency::detail::ClampF( r_transparencyOpacityCutoff.GetFloat(), 0.50f, 1.0f );
	cfg.parallelThreshold = 128;

	const int tilesX = openq4::transparency::detail::ClampI( ( vpW + cfg.tileSize - 1 ) / cfg.tileSize, 1, openq4::transparency::MAX_TILES_X );
	const int tilesY = openq4::transparency::detail::ClampI( ( vpH + cfg.tileSize - 1 ) / cfg.tileSize, 1, openq4::transparency::MAX_TILES_Y );
	const int numTiles = tilesX * tilesY;

	transparencyFrameStats_t viewStats = {};
	viewStats.frameCount = tr.frameCount;
	viewStats.viewDef = viewDef;
	viewStats.batchingEnabled = batchingEnabled;
	viewStats.overdrawCapEnabled = overdrawCapEnabled;
	viewStats.maxLayersPerTile = cfg.maxLayersPerTile;
	viewStats.tileSize = cfg.tileSize;
	viewStats.tilesX = tilesX;
	viewStats.tilesY = tilesY;

	float worldViewProj[16];
	myGlMultMatrix( viewDef->worldSpace.modelViewMatrix, viewDef->projectionMatrix, worldViewProj );

	const int numDrawSurfs = viewDef->numDrawSurfs;
	drawSurf_t **drawSurfs = viewDef->drawSurfs;

	// Locate translucent slice [translucentBegin .. translucentEnd) in sorted drawSurfs.
	int translucentBegin = numDrawSurfs;
	int translucentEnd = numDrawSurfs;
	for ( int i = 0; i < numDrawSurfs; ++i ) {
		const drawSurf_t *ds = drawSurfs[i];
		if ( ds == NULL || ds->material == NULL ) {
			continue;
		}
		const float sortVal = ds->material->GetSort();
		if ( translucentBegin == numDrawSurfs && sortVal >= SS_FAR ) {
			translucentBegin = i;
		}
		if ( sortVal >= SS_POST_PROCESS ) {
			translucentEnd = i;
			break;
		}
	}

	if ( translucentBegin >= translucentEnd ) {
		if ( mainView ) {
			g_lastStats = viewStats;
		}
		return;
	}

	viewStats.totalTranslucentSurfs = translucentEnd - translucentBegin;

	// Optional race-free frame-allocated tile heatmap overlay for r_showTransparencyOverdraw 1.
	transparencyOverdrawOverlay_t *overlay = NULL;
	if ( mainView && r_showTransparencyOverdraw.GetInteger() == 1 ) {
		overlay = static_cast<transparencyOverdrawOverlay_t *>( R_ClearedFrameAlloc( sizeof( *overlay ) ) );
		overlay->tilesX = tilesX;
		overlay->tilesY = tilesY;
		overlay->maxLayers = cfg.maxLayersPerTile;
		overlay->cappingActive = overdrawCapEnabled;
		overlay->rawLayers = static_cast<uint8_t *>( R_ClearedFrameAlloc( numTiles ) );
		overlay->cappedLayers = static_cast<uint8_t *>( R_ClearedFrameAlloc( numTiles ) );
		viewDef->transparencyOverdrawOverlay = overlay;
	}

	g_rebuiltSurfs.clear();
	g_rebuiltSurfs.reserve( static_cast<size_t>( numDrawSurfs ) );
	for ( int i = 0; i < translucentBegin; ++i ) {
		g_rebuiltSurfs.push_back( drawSurfs[i] );
	}

	bool anyBandModified = false;
	const engineParallelFor_t parallelExec = { R_TransparencyBatch_ParallelAllowed() };

	// Process each exact integer sort band independently so pre-fog (< SS_MEDIUM),
	// post-fog (>= SS_MEDIUM), and material sort tiers (SS_FAR, SS_MEDIUM, SS_CLOSE,
	// SS_ALMOST_NEAREST, SS_NEAREST) never reorder across each other or world glass.
	int bandStart = translucentBegin;
	while ( bandStart < translucentEnd ) {
		const drawSurf_t *firstSurf = drawSurfs[bandStart];
		const int bandSortInt = ( firstSurf != NULL && firstSurf->material != NULL )
			? static_cast<int>( std::floor( firstSurf->material->GetSort() ) )
			: static_cast<int>( SS_MEDIUM );

		int bandEnd = bandStart + 1;
		while ( bandEnd < translucentEnd ) {
			const drawSurf_t *s = drawSurfs[bandEnd];
			const int sBand = ( s != NULL && s->material != NULL )
				? static_cast<int>( std::floor( s->material->GetSort() ) )
				: bandSortInt;
			if ( sBand != bandSortInt ) {
				break;
			}
			++bandEnd;
		}

		g_bandCandidates.clear();
		g_bandStates.clear();
		g_bandPrims.clear();

		const int bandLen = bandEnd - bandStart;
		g_surfConsumed.assign( static_cast<size_t>( bandLen ), 0u );

		for ( int i = bandStart; i < bandEnd; ++i ) {
			const drawSurf_t *ds = drawSurfs[i];
			int stageIdx = -1;
			openq4::transparency::TransparencyStream_t stream = openq4::transparency::STREAM_ABSORBING;
			float stageColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
			if ( !EvaluateSurfaceEligibility( viewDef, ds, stageIdx, stream, stageColor ) ) {
				continue;
			}

			const shaderStage_t *pStage = ds->material->GetStage( stageIdx );
			const bool foldColor = batchingEnabled
				&& CanFoldStageColorToVerts( ds->material, pStage, ds->shaderRegisters, stageColor );

			batchStateKey_t key;
			std::memset( &key, 0, sizeof( key ) );
			key.material = ds->material;
			key.stageIndex = stageIdx;
			key.hasShaderRegisters = ( ds->shaderRegisters != NULL );
			if ( foldColor ) {
				const uint32_t oneBits = FloatBits( 1.0f );
				key.stageColorBits[0] = oneBits;
				key.stageColorBits[1] = oneBits;
				key.stageColorBits[2] = oneBits;
				key.stageColorBits[3] = oneBits;
			} else {
				key.stageColorBits[0] = FloatBits( stageColor[0] );
				key.stageColorBits[1] = FloatBits( stageColor[1] );
				key.stageColorBits[2] = FloatBits( stageColor[2] );
				key.stageColorBits[3] = FloatBits( stageColor[3] );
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

			// Cooperate with REN-24 raster smoke lighting: preserve local lighting accuracy
			// across rooms by quantizing emitter world center into 256-unit cells when
			// r_smokeLighting is active on a classified smoke/soot material.
			if ( smokeActive && ( ds->dsFlags & DSF_BSE_EFFECT ) != 0
					&& R_RasterSmoke_ClassifyMaterial( ds->material ) != openq4::PARTICLE_CLASS_EMISSIVE ) {
				idVec3 localCenter = vec3_origin;
				if ( !ds->geo->bounds.IsCleared() ) {
					localCenter = ds->geo->bounds.GetCenter();
				}
				idVec3 worldCenter;
				R_LocalPointToGlobal( ds->space->modelMatrix, localCenter, worldCenter );
				key.smokeCellX = static_cast<int>( std::floor( worldCenter.x / TRANSPARENCY_SMOKE_CELL_SIZE ) );
				key.smokeCellY = static_cast<int>( std::floor( worldCenter.y / TRANSPARENCY_SMOKE_CELL_SIZE ) );
				key.smokeCellZ = static_cast<int>( std::floor( worldCenter.z / TRANSPARENCY_SMOKE_CELL_SIZE ) );
			}

			key.unbatchedSourceSurf = batchingEnabled ? -1 : i;
			key.stream = stream;

			const uint64_t hash = HashStateKey( key );
			const uint32_t stateIdx = FindOrAddBatchState( key, hash, ds, pStage, foldColor );

			candidateSurfInfo_t cand;
			cand.drawSurfIndex = i;
			cand.sortBand = bandSortInt;
			cand.stageIndex = stageIdx;
			cand.stateIndex = stateIdx;
			cand.stateHash = hash;
			cand.stream = stream;
			cand.foldStageColor = foldColor;
			cand.stageColor[0] = stageColor[0];
			cand.stageColor[1] = stageColor[1];
			cand.stageColor[2] = stageColor[2];
			cand.stageColor[3] = stageColor[3];
			g_bandCandidates.push_back( cand );
		}

		// When overdraw capping is OFF, a band with < 2 eligible surfaces cannot coalesce
		// across emitters, so pass it through untouched with zero copy cost.
		const bool processBand = overdrawCapEnabled
			? !g_bandCandidates.empty()
			: ( g_bandCandidates.size() >= 2u );

		if ( !processBand ) {
			for ( int i = bandStart; i < bandEnd; ++i ) {
				g_rebuiltSurfs.push_back( drawSurfs[i] );
				viewStats.passthroughSurfs++;
			}
			bandStart = bandEnd;
			continue;
		}

		size_t estPrims = 0;
		for ( size_t c = 0; c < g_bandCandidates.size(); ++c ) {
			const srfTriangles_t *tri = drawSurfs[g_bandCandidates[c].drawSurfIndex]->geo;
			if ( tri != NULL && tri->numIndexes >= 3 ) {
				estPrims += static_cast<size_t>( ( tri->numIndexes + 5 ) / 6 );
			}
		}
		if ( estPrims > g_bandPrims.capacity() ) {
			g_bandPrims.reserve( estPrims );
		}

		for ( size_t c = 0; c < g_bandCandidates.size(); ++c ) {
			const candidateSurfInfo_t &cand = g_bandCandidates[c];
			g_surfConsumed[static_cast<size_t>( cand.drawSurfIndex - bandStart )] = 1u;
			AppendBandPrimitives( drawSurfs[cand.drawSurfIndex], cand );
		}

		viewStats.eligibleSurfs += static_cast<int>( g_bandCandidates.size() );

		openq4::transparency::BuildTransparencyBatches(
			g_bandPrims.empty() ? NULL : g_bandPrims.data(),
			static_cast<int>( g_bandPrims.size() ),
			viewDef->worldSpace.modelViewMatrix,
			worldViewProj,
			cfg,
			g_batchWorkspace,
			parallelExec );

		const openq4::transparency::BatchStats_t &bs = g_batchWorkspace.stats;
		viewStats.inputPrims += bs.inputPrims;
		viewStats.culledOffscreenPrims += bs.culledOffscreenPrims;
		viewStats.survivingPrims += bs.survivingPrims;
		viewStats.droppedPrims += bs.droppedPrims;
		viewStats.clippedPrims += bs.clippedPrims;
		viewStats.exemptSmallPrims += bs.exemptSmallPrims;
		viewStats.emittedVerts += bs.emittedVerts;
		viewStats.emittedAbsorbingTris += bs.emittedAbsorbingTris;
		viewStats.emittedEmissiveTris += bs.emittedEmissiveTris;
		viewStats.absorbingRuns += bs.absorbingRuns;
		viewStats.emissiveRuns += bs.emissiveRuns;
		viewStats.cappedTiles += bs.cappedTiles;
		if ( bs.peakTileLayers > viewStats.peakTileLayers ) {
			viewStats.peakTileLayers = bs.peakTileLayers;
		}
		viewStats.droppedTileLayerSlots += bs.droppedTileLayerSlots;
		viewStats.uncappedScreenPixels += bs.uncappedScreenPixels;
		viewStats.emittedScreenPixels += bs.emittedScreenPixels;

		if ( overlay != NULL && static_cast<int>( g_batchWorkspace.tileRawHeat.size() ) == numTiles ) {
			for ( int t = 0; t < numTiles; ++t ) {
				const int rSum = static_cast<int>( overlay->rawLayers[t] )
					+ static_cast<int>( g_batchWorkspace.tileRawHeat[static_cast<size_t>( t )] );
				const int cSum = static_cast<int>( overlay->cappedLayers[t] )
					+ static_cast<int>( g_batchWorkspace.tileCappedHeat[static_cast<size_t>( t )] );
				overlay->rawLayers[t] = static_cast<uint8_t>( rSum > 255 ? 255 : rSum );
				overlay->cappedLayers[t] = static_cast<uint8_t>( cSum > 255 ? 255 : cSum );
			}
		}

		// Allocate shared frame vertex buffer and separate absorbing / emissive index streams.
		const size_t totalVertsSz = g_batchWorkspace.outVerts.size();
		const size_t totalAbsIndexesSz = g_batchWorkspace.outAbsorbingIndexes.size();
		const size_t totalEmIndexesSz = g_batchWorkspace.outEmissiveIndexes.size();
		const size_t maxSafeVerts = static_cast<size_t>( idMath::INT_MAX - 16 ) / sizeof( idDrawVert );
		const size_t maxSafeIndexes = static_cast<size_t>( idMath::INT_MAX - 16 ) / sizeof( glIndex_t );

		idDrawVert *frameVerts = NULL;
		vertCache_t *sharedVertCache = NULL;
		glIndex_t *frameAbsIndexes = NULL;
		glIndex_t *frameEmIndexes = NULL;
		bool bandUploadOk = true;
		int totalVerts = 0;

		if ( totalVertsSz > maxSafeVerts || totalAbsIndexesSz > maxSafeIndexes || totalEmIndexesSz > maxSafeIndexes ) {
			bandUploadOk = false;
		} else if ( totalVertsSz > 0u && !g_batchWorkspace.outRuns.empty() ) {
			totalVerts = static_cast<int>( totalVertsSz );
			const int totalAbsIndexes = static_cast<int>( totalAbsIndexesSz );
			const int totalEmIndexes = static_cast<int>( totalEmIndexesSz );
			const size_t vertBytes = totalVertsSz * sizeof( idDrawVert );
			frameVerts = static_cast<idDrawVert *>( R_FrameAlloc( static_cast<int>( vertBytes ) ) );
			const openq4::transparency::BatchVertex_t *srcVerts = g_batchWorkspace.outVerts.data();
			auto copyVertsWorker = [srcVerts, frameVerts]( int begin, int end ) {
				for ( int v = begin; v < end; ++v ) {
					const openq4::transparency::BatchVertex_t &sv = srcVerts[v];
					idDrawVert &dv = frameVerts[v];
					dv.xyz.Set( sv.xyz[0], sv.xyz[1], sv.xyz[2] );
					dv.st.Set( sv.st[0], sv.st[1] );
					dv.normal.Set( sv.normal[0], sv.normal[1], sv.normal[2] );
					dv.tangents[0].Set( sv.tangent0[0], sv.tangent0[1], sv.tangent0[2] );
					dv.tangents[1].Set( sv.tangent1[0], sv.tangent1[1], sv.tangent1[2] );
					dv.color[0] = sv.color[0];
					dv.color[1] = sv.color[1];
					dv.color[2] = sv.color[2];
					dv.color[3] = sv.color[3];
					dv.color2[0] = 0;
					dv.color2[1] = 0;
					dv.color2[2] = 0;
					dv.color2[3] = 0;
				}
			};
			if ( totalVerts >= 512 ) {
				parallelExec( totalVerts, copyVertsWorker );
			} else {
				copyVertsWorker( 0, totalVerts );
			}
			sharedVertCache = vertexCache.AllocFrameTemp( frameVerts, static_cast<int>( vertBytes ) );
			if ( sharedVertCache == NULL ) {
				bandUploadOk = false;
			} else {
				R_TouchVertexCache( sharedVertCache );
				if ( totalAbsIndexes > 0 ) {
					const size_t absBytes = totalAbsIndexesSz * sizeof( glIndex_t );
					frameAbsIndexes = static_cast<glIndex_t *>( R_FrameAlloc( static_cast<int>( absBytes ) ) );
					if ( sizeof( glIndex_t ) == sizeof( uint32_t ) ) {
						std::memcpy( frameAbsIndexes, g_batchWorkspace.outAbsorbingIndexes.data(), absBytes );
					} else {
						for ( int k = 0; k < totalAbsIndexes; ++k ) {
							frameAbsIndexes[k] = static_cast<glIndex_t>( g_batchWorkspace.outAbsorbingIndexes[static_cast<size_t>( k )] );
						}
					}
				}
				if ( totalEmIndexes > 0 ) {
					const size_t emBytes = totalEmIndexesSz * sizeof( glIndex_t );
					frameEmIndexes = static_cast<glIndex_t *>( R_FrameAlloc( static_cast<int>( emBytes ) ) );
					if ( sizeof( glIndex_t ) == sizeof( uint32_t ) ) {
						std::memcpy( frameEmIndexes, g_batchWorkspace.outEmissiveIndexes.data(), emBytes );
					} else {
						for ( int k = 0; k < totalEmIndexes; ++k ) {
							frameEmIndexes[k] = static_cast<glIndex_t>( g_batchWorkspace.outEmissiveIndexes[static_cast<size_t>( k )] );
						}
					}
				}
			}
		}

		if ( !bandUploadOk ) {
			// Graceful fallback on vertex cache allocation failure: keep original surfaces.
			for ( int i = bandStart; i < bandEnd; ++i ) {
				g_rebuiltSurfs.push_back( drawSurfs[i] );
				viewStats.passthroughSurfs++;
			}
			bandStart = bandEnd;
			continue;
		}

		anyBandModified = true;
		bool emittedBatchAtInsertionPoint = false;
		const int firstConsumedDrawIdx = g_bandCandidates[0].drawSurfIndex;
		const float baseInsertionSort = drawSurfs[firstConsumedDrawIdx]->sort;

		for ( int i = bandStart; i < bandEnd; ++i ) {
			if ( !emittedBatchAtInsertionPoint && i == firstConsumedDrawIdx ) {
				emittedBatchAtInsertionPoint = true;
				for ( size_t r = 0; r < g_batchWorkspace.outRuns.size(); ++r ) {
					const openq4::transparency::BatchRun_t &run = g_batchWorkspace.outRuns[r];
					if ( run.indexCount == 0 || run.stateIndex >= g_bandStates.size() ) {
						continue;
					}
					const batchStateRecord_t &st = g_bandStates[run.stateIndex];
					glIndex_t *streamBase = ( run.stream == openq4::transparency::STREAM_ABSORBING )
						? frameAbsIndexes : frameEmIndexes;
					if ( streamBase == NULL ) {
						continue;
					}

					srfTriangles_t *runTri = static_cast<srfTriangles_t *>( R_ClearedFrameAlloc( sizeof( *runTri ) ) );
					runTri->bounds[0].Set( run.boundsMin[0], run.boundsMin[1], run.boundsMin[2] );
					runTri->bounds[1].Set( run.boundsMax[0], run.boundsMax[1], run.boundsMax[2] );
					runTri->numVerts = totalVerts;
					runTri->verts = frameVerts;
					runTri->ambientCache = sharedVertCache;
					runTri->tempAmbientCache = true;
					runTri->tempAmbientCacheFrame = tr.frameCount;
					runTri->numIndexes = static_cast<int>( run.indexCount );
					runTri->indexes = streamBase + run.firstIndex;
					runTri->surfaceFlags = st.key.surfaceFlags;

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
					ds->material = st.key.material;
					ds->shaderRegisters = st.shaderRegisters;
					ds->scissorRect = st.scissorRect;
					ds->area = st.area;
					ds->dsFlags = st.key.dsFlags;
					ds->sort = baseInsertionSort + static_cast<float>( r ) * 1e-6f;
					R_ClassicDeformDomain_BeginDrawSurf( ds );
					R_ClassicDeformDomain_EndDrawSurf( ds );

					g_rebuiltSurfs.push_back( ds );
					viewStats.emittedSurfs++;
					if ( mainView ) {
						RecordDiagMaterial( viewStats, st.key.material,
							static_cast<int>( run.stream ),
							st.sourceSurfCount,
							static_cast<int>( run.emittedTriCount ) );
					}
				}
			}

			if ( g_surfConsumed[static_cast<size_t>( i - bandStart )] == 0u ) {
				g_rebuiltSurfs.push_back( drawSurfs[i] );
				viewStats.passthroughSurfs++;
			}
		}

		bandStart = bandEnd;
	}

	if ( anyBandModified ) {
		for ( int i = translucentEnd; i < numDrawSurfs; ++i ) {
			g_rebuiltSurfs.push_back( drawSurfs[i] );
		}
		const int newCount = static_cast<int>( g_rebuiltSurfs.size() );
		if ( newCount > viewDef->maxDrawSurfs ) {
			viewDef->drawSurfs = static_cast<drawSurf_t **>(
				R_FrameAlloc( newCount * static_cast<int>( sizeof( drawSurf_t * ) ) ) );
			viewDef->maxDrawSurfs = newCount;
		}
		if ( newCount > 0 ) {
			std::memcpy( viewDef->drawSurfs, g_rebuiltSurfs.data(),
				static_cast<size_t>( newCount ) * sizeof( drawSurf_t * ) );
		}
		viewDef->numDrawSurfs = newCount;
	}

	if ( mainView ) {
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
				"REN-29 transparency frame=%d: surfs %d->%d (abs=%d em=%d pass=%d) prims=%d cull=%d drop=%d clip=%d exempt=%d tris(abs=%d em=%d) cappedTiles=%d peakLayers=%d fillSaved=%.1f%% cpuUs=%.1f\n",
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
				viewStats.cpuUsec );
		}
	}
}

void R_TransparencyBatch_Status_f( const idCmdArgs &args ) {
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
		"droppedLayerSlots=%d uncappedPx=%.0f emittedPx=%.0f fillSaved=%.1f%% cpuUs=%.1f\n",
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
		st.peakTileLayers,
		st.droppedTileLayerSlots,
		st.uncappedScreenPixels,
		st.emittedScreenPixels,
		fillSavedPct,
		st.cpuUsec );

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
