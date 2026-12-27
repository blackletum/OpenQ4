// Copyright (C) 2026 DarkMatter Productions
//

#include "../tr_local.h"
#include "gl_GpuDriven.h"

#if defined( OPENQ4_RENDERER_GLES_MODULE ) || defined( OPENQ4_RENDERER_VK_MODULE )

bool GL_GpuDriven_Active( void ) { return false; }
void GL_GpuDriven_Shutdown( void ) {}
void GL_GpuDriven_InvalidateHistory( void ) {}
bool GL_GpuDriven_BeginDepthPhase( drawSurf_t **, int, glGpuDrivenSurfFilter_t, bool, idList<drawSurf_t *> &, int &outHandledSurfaces ) {
	outHandledSurfaces = 0;
	return false;
}
void GL_GpuDriven_DrawDepthPhase1( void ) {}
void GL_GpuDriven_FinishDepthPhase( void ) {}

#else

#include "../GLStateCache.h"
#include "../OcclusionCulling.h"
#include "../Vulkan/VulkanGpuDrivenMath.h"
#include "FramebufferSamples.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

static const uint32_t GL_GPU_DRIVEN_MAX_VERTS = 1048576u;		// 12 MiB xyz stream
static const uint32_t GL_GPU_DRIVEN_MAX_INDEXES = 4194304u;		// 16 MiB uint32 index stream
static const uint32_t GL_GPU_DRIVEN_MAX_DRAWS = 8192u;
static const uint32_t GL_GPU_DRIVEN_MAX_BUCKETS = 64u;			// (cullType x reflected x portalScissor)
static const uint32_t GL_GPU_DRIVEN_CACHE_BUCKETS = 16384u;		// power-of-two hash table

#ifndef GL_PARAMETER_BUFFER
#define GL_PARAMETER_BUFFER 0x80EE
#endif

struct glGpuDrivenMeshSlot_t {
	uint64_t	serial;
	int			numVerts;
	int			numIndexes;
	int32_t		baseVertex;
	uint32_t	firstIndex;
};

struct glGpuDrivenIndirectCmd_t {
	uint32_t	count;
	uint32_t	instanceCount;
	uint32_t	firstIndex;
	int32_t		baseVertex;
	uint32_t	baseInstance;
};
static_assert( sizeof( glGpuDrivenIndirectCmd_t ) == 20, "GL DrawElementsIndirectCommand must be 20 bytes" );

struct glGpuDrivenBucket_t {
	int				cullType;
	bool			reflected;
	idScreenRect	scissorRect;
	uint32_t		firstCandidate;
	uint32_t		candidateCount;
};

struct glGpuDrivenCullUniforms_t {
	float		currVP[ 16 ];
	float		prevVP[ 16 ];
	float		frustumPlanes[ 6 ][ 4 ];
	float		viewportDims[ 4 ];		// vpW, vpH, hizW0, hizH0
	float		hizParams[ 4 ];			// mipCount, hasHiZ, mode (0/1/2), depthBias
	uint32_t	cullCounts[ 4 ];		// candidateCount, bucketCount, flags, reserved
};
static_assert( sizeof( glGpuDrivenCullUniforms_t ) == 272, "glGpuDrivenCullUniforms_t layout mismatch" );

struct glGpuDrivenHiZPyramid_t {
	GLuint		tex;
	uint32_t	vpWidth;
	uint32_t	vpHeight;
	uint32_t	width0;
	uint32_t	height0;
	uint32_t	mipCount;
	vkGpuDrivenHiZLevel_t levels[ VK_GPU_DRIVEN_MAX_HIZ_MIPS ];
};

struct glGpuDrivenEyeHistory_t {
	int			currHiZIndex;
	bool		prevValid;
	int			prevFrameCount;
	uint32_t	prevVpW;
	uint32_t	prevVpH;
	float		prevVP[ 16 ];
	float		prevViewOrg[ 3 ];
};

struct glGpuDrivenActivePhase_t {
	bool		active;
	bool		allowHiZ;
	bool		twoPhase;
	bool		usedPrevHiZ;
	int			eye;
	int			statsSlot;
	int			vpX;
	int			vpY;
	uint32_t	vpW;
	uint32_t	vpH;
	uint32_t	candidateCount;
	uint32_t	bucketCount;
	uint32_t	totalRawIndexes;
	uint32_t	totalRawVerts;
	float		currVP[ 16 ];
	float		prevVP[ 16 ];
	glGpuDrivenBucket_t buckets[ GL_GPU_DRIVEN_MAX_BUCKETS ];
};

struct glGpuDrivenState_t {
	bool		initialized;
	bool		initFailed;
	bool		loggedFirstUse;
	bool		hasIndirectCount;

	GLuint		depthProgram;
	GLuint		hizProgram;
	GLuint		cullProgram;

	GLint		hizLocSrcSize;
	GLint		hizLocDstSize;
	GLint		hizLocSrcMip;
	GLint		hizLocNumOutMips;

	GLuint		vao;
	GLuint		megaVbo;
	GLuint		megaIbo;

	GLuint		viewUbo;
	GLuint		candidateSsbo;
	GLuint		batchRangeSsbo;
	GLuint		indirectCmdSsbo[ 2 ];	// 0 = phase 1, 1 = phase 2
	GLuint		drawCountSsbo[ 2 ];		// 0 = phase 1, 1 = phase 2
	GLuint		phase2QueueSsbo;
	GLuint		statsSsbo;				// scratch sink when both readback fences are still pending

	uint32_t	megaVertsUsed;
	uint32_t	megaIndexesUsed;
	const idRenderWorld *cachedRenderWorld;
	glGpuDrivenMeshSlot_t meshCache[ GL_GPU_DRIVEN_CACHE_BUCKETS ];

	GLuint		srcDepthTex;
	uint32_t	srcDepthW;
	uint32_t	srcDepthH;
	GLuint		dummyHiZTex;

	GLuint		statsReadbackSsbo[ 2 ];
	GLsync		statsReadbackFence[ 2 ];
	int			statsNextIdx;

	glGpuDrivenHiZPyramid_t hizPyramids[ VK_GPU_DRIVEN_MAX_EYES ][ 2 ];	// [eye][curr/prev]
	glGpuDrivenEyeHistory_t eyeHistory[ VK_GPU_DRIVEN_MAX_EYES ];

	glGpuDrivenActivePhase_t phase;
};

static glGpuDrivenState_t glGpuDriven;

static inline bool GL_GpuDriven_UseIndirectCount( void ) {
	return glGpuDriven.hasIndirectCount && r_occlusionIndirectCount.GetBool();
}

static inline int GL_GpuDriven_ActiveEye( void ) {
	const idRenderTexture *defTarget = R_GetDefaultRenderTarget();
	return ( defTarget != NULL && tr.vrTargets[ 2 ] != NULL && defTarget == tr.vrTargets[ 2 ] ) ? 1 : 0;
}

// Use #version 430 compatibility + invariant ftransform() so MDI depth writes
// match ARB2/GLSL interaction passes' ftransform() depth bit-for-bit under GL_EQUAL
// (zero 1-ULP z-fighting across NVIDIA, AMD, and Intel).
static const char *kGlDepthVertSrc = R"(
#version 430 compatibility
invariant gl_Position;
void main() {
	gl_Position = ftransform();
}
)";

static const char *kGlDepthFragSrc = R"(
#version 430 compatibility
layout(location = 0) out vec4 outColor;
void main() {
	outColor = vec4(0.0, 0.0, 0.0, 1.0);
}
)";

// 5-mip-per-dispatch LDS conservative MAX Hi-Z downsample (3 dispatches for 720p/1440p).
static const char *kGlHiZCompSrc = R"(
#version 430 core
layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

layout(binding = 0) uniform sampler2D uSrcDepth;
layout(r32f, binding = 0) uniform writeonly image2D uDstMip0;
layout(r32f, binding = 1) uniform writeonly image2D uDstMip1;
layout(r32f, binding = 2) uniform writeonly image2D uDstMip2;
layout(r32f, binding = 3) uniform writeonly image2D uDstMip3;
layout(r32f, binding = 4) uniform writeonly image2D uDstMip4;

uniform ivec2 uSrcSize;
uniform ivec2 uDstSize;
uniform int   uSrcMip;
uniform int   uNumOutMips;

shared float s_a[16][16];
shared float s_b[8][8];

float FetchPass0(int sx, int sy) {
	if (sx < 0 || sy < 0 || sx >= uSrcSize.x || sy >= uSrcSize.y) {
		return 1.0;
	}
	return texelFetch(uSrcDepth, ivec2(sx, sy), 0).r;
}

float FetchPrevMip(int sx, int sy) {
	int cx = clamp(sx, 0, max(uSrcSize.x - 1, 0));
	int cy = clamp(sy, 0, max(uSrcSize.y - 1, 0));
	return texelFetch(uSrcDepth, ivec2(cx, cy), uSrcMip).r;
}

void main() {
	int lx = int(gl_LocalInvocationID.x);
	int ly = int(gl_LocalInvocationID.y);
	int wgx = int(gl_WorkGroupID.x);
	int wgy = int(gl_WorkGroupID.y);

	int w0 = uDstSize.x;
	int h0 = uDstSize.y;
	int gx0 = wgx * 16 + lx;
	int gy0 = wgy * 16 + ly;
	float d0 = 0.0;
	if (gx0 < w0 && gy0 < h0) {
		int bx = gx0 * 2;
		int by = gy0 * 2;
		float f00, f10, f01, f11;
		if (uSrcMip < 0) {
			f00 = FetchPass0(bx + 0, by + 0);
			f10 = FetchPass0(bx + 1, by + 0);
			f01 = FetchPass0(bx + 0, by + 1);
			f11 = FetchPass0(bx + 1, by + 1);
		} else {
			f00 = FetchPrevMip(bx + 0, by + 0);
			f10 = FetchPrevMip(bx + 1, by + 0);
			f01 = FetchPrevMip(bx + 0, by + 1);
			f11 = FetchPrevMip(bx + 1, by + 1);
		}
		d0 = max(max(f00, f10), max(f01, f11));
		imageStore(uDstMip0, ivec2(gx0, gy0), vec4(d0, 0.0, 0.0, 0.0));
	}
	if (uNumOutMips <= 1) {
		return;
	}
	s_a[ly][lx] = d0;
	barrier();

	int lw0 = min(16, w0);
	int lh0 = min(16, h0);
	int w1 = max(w0 >> 1, 1);
	int h1 = max(h0 >> 1, 1);
	if (lx < 8 && ly < 8) {
		int gx1 = wgx * 8 + lx;
		int gy1 = wgy * 8 + ly;
		float d1 = 0.0;
		if (gx1 < w1 && gy1 < h1) {
			int x0 = lx * 2;
			int y0 = ly * 2;
			int x1 = min(x0 + 1, lw0 - 1);
			int y1 = min(y0 + 1, lh0 - 1);
			d1 = max(max(s_a[y0][x0], s_a[y0][x1]), max(s_a[y1][x0], s_a[y1][x1]));
			imageStore(uDstMip1, ivec2(gx1, gy1), vec4(d1, 0.0, 0.0, 0.0));
		}
		s_b[ly][lx] = d1;
	}
	if (uNumOutMips <= 2) {
		return;
	}
	barrier();

	int lw1 = min(8, w1);
	int lh1 = min(8, h1);
	int w2 = max(w1 >> 1, 1);
	int h2 = max(h1 >> 1, 1);
	if (lx < 4 && ly < 4) {
		int gx2 = wgx * 4 + lx;
		int gy2 = wgy * 4 + ly;
		float d2 = 0.0;
		if (gx2 < w2 && gy2 < h2) {
			int x0 = lx * 2;
			int y0 = ly * 2;
			int x1 = min(x0 + 1, lw1 - 1);
			int y1 = min(y0 + 1, lh1 - 1);
			d2 = max(max(s_b[y0][x0], s_b[y0][x1]), max(s_b[y1][x0], s_b[y1][x1]));
			imageStore(uDstMip2, ivec2(gx2, gy2), vec4(d2, 0.0, 0.0, 0.0));
		}
		s_a[ly][lx] = d2;
	}
	if (uNumOutMips <= 3) {
		return;
	}
	barrier();

	int lw2 = min(4, w2);
	int lh2 = min(4, h2);
	int w3 = max(w2 >> 1, 1);
	int h3 = max(h2 >> 1, 1);
	if (lx < 2 && ly < 2) {
		int gx3 = wgx * 2 + lx;
		int gy3 = wgy * 2 + ly;
		float d3 = 0.0;
		if (gx3 < w3 && gy3 < h3) {
			int x0 = lx * 2;
			int y0 = ly * 2;
			int x1 = min(x0 + 1, lw2 - 1);
			int y1 = min(y0 + 1, lh2 - 1);
			d3 = max(max(s_a[y0][x0], s_a[y0][x1]), max(s_a[y1][x0], s_a[y1][x1]));
			imageStore(uDstMip3, ivec2(gx3, gy3), vec4(d3, 0.0, 0.0, 0.0));
		}
		s_b[ly][lx] = d3;
	}
	if (uNumOutMips <= 4) {
		return;
	}
	barrier();

	int lw3 = min(2, w3);
	int lh3 = min(2, h3);
	int w4 = max(w3 >> 1, 1);
	int h4 = max(h3 >> 1, 1);
	if (lx == 0 && ly == 0) {
		int gx4 = wgx;
		int gy4 = wgy;
		if (gx4 < w4 && gy4 < h4) {
			int x1 = min(1, lw3 - 1);
			int y1 = min(1, lh3 - 1);
			float d4 = max(max(s_b[0][0], s_b[0][x1]), max(s_b[y1][0], s_b[y1][x1]));
			imageStore(uDstMip4, ivec2(gx4, gy4), vec4(d4, 0.0, 0.0, 0.0));
		}
	}
}
)";

static const char *kGlCullCompSrc = R"(
#version 430 core
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

const uint kCandAllowHiZ     = 1u << 0;
const uint kCandAllowFrustum = 1u << 1;

const uint kViewFlagIndirectCount = 1u << 1;
const uint kViewFlagTwoPhase      = 1u << 2;

layout(std140, binding = 0) uniform CullViewUniforms {
	mat4  currVP;
	mat4  prevVP;
	vec4  frustumPlanes[6];
	vec4  viewportDims;
	vec4  hizParams;
	uvec4 cullCounts;
} view;

struct Candidate {
	vec4 boundsMin;
	vec4 boundsMax;
	uint indexCount;
	uint firstIndex;
	int  vertexOffset;
	uint flags;
};

struct BatchRange {
	uint outCmdOffset;
	uint maxCmds;
	uint firstCandidate;
	uint reserved;
};

struct DrawElementsIndirectCmd {
	uint count;
	uint instanceCount;
	uint firstIndex;
	int  baseVertex;
	uint baseInstance;
};

layout(std430, binding = 1) readonly buffer CandidatesBuf {
	Candidate candidates[];
};
layout(std430, binding = 2) readonly buffer BatchRangesBuf {
	BatchRange batches[];
};
layout(std430, binding = 3) writeonly buffer OutIndirectCmdsBuf {
	DrawElementsIndirectCmd outCmds[];
};
layout(std430, binding = 4) buffer OutDrawCountsBuf {
	uint outCounts[];
};
layout(std430, binding = 5) buffer Phase2QueueBuf {
	uint phase2Count;
	uint phase2Indices[];
};
layout(std430, binding = 6) buffer StatsBuf {
	uint stats[8];
};
layout(binding = 0) uniform sampler2D uHiZ;

bool FrustumIntersectsAABB(vec3 bMin, vec3 bMax) {
	for (int p = 0; p < 6; ++p) {
		vec4 plane = view.frustumPlanes[p];
		vec3 pos = vec3(
			plane.x >= 0.0 ? bMax.x : bMin.x,
			plane.y >= 0.0 ? bMax.y : bMin.y,
			plane.z >= 0.0 ? bMax.z : bMin.z);
		if (dot(plane.xyz, pos) + plane.w < 0.0) {
			return false;
		}
	}
	return true;
}

bool HiZOccludesAABB(mat4 vp, vec3 bMin, vec3 bMax) {
	int vpW = int(view.viewportDims.x);
	int vpH = int(view.viewportDims.y);
	int hizW0 = int(view.viewportDims.z);
	int hizH0 = int(view.viewportDims.w);
	int mipCount = int(view.hizParams.x);
	if (vpW <= 0 || vpH <= 0 || hizW0 <= 0 || hizH0 <= 0 || mipCount <= 0) {
		return false;
	}
	const float nearSafety = 1.0e-2;
	float minX = 1.0e30, maxX = -1.0e30;
	float minY = 1.0e30, maxY = -1.0e30;
	float minZ = 1.0;
	for (int c = 0; c < 8; ++c) {
		vec3 corner = vec3(
			(c & 1) != 0 ? bMax.x : bMin.x,
			(c & 2) != 0 ? bMax.y : bMin.y,
			(c & 4) != 0 ? bMax.z : bMin.z);
		vec4 clip = vp * vec4(corner, 1.0);
		if (clip.w <= nearSafety || (clip.z + clip.w) <= nearSafety) {
			return false;
		}
		float invW = 1.0 / clip.w;
		vec3 ndc = clip.xyz * invW;
		// OpenGL framebuffer depth is bottom-up (ndc.y = -1 -> sy = 0).
		float sx = (ndc.x * 0.5 + 0.5) * float(vpW);
		float sy = (ndc.y * 0.5 + 0.5) * float(vpH);
		float sz = ndc.z * 0.5 + 0.5;
		minX = min(minX, sx);
		maxX = max(maxX, sx);
		minY = min(minY, sy);
		maxY = max(maxY, sy);
		minZ = min(minZ, sz);
	}
	if (maxX < 0.0 || minX >= float(vpW) || maxY < 0.0 || minY >= float(vpH)) {
		return false;
	}
	int px0 = clamp(int(floor(minX)) - 1, 0, vpW - 1);
	int py0 = clamp(int(floor(minY)) - 1, 0, vpH - 1);
	int px1 = clamp(int(ceil(maxX)) + 1, 0, vpW - 1);
	int py1 = clamp(int(ceil(maxY)) + 1, 0, vpH - 1);
	if (px0 > px1 || py0 > py1) {
		return false;
	}
	int mip = 0;
	int tx0 = px0 >> 1, ty0 = py0 >> 1;
	int tx1 = px1 >> 1, ty1 = py1 >> 1;
	while (mip + 1 < mipCount && ((tx1 - tx0) > 1 || (ty1 - ty0) > 1)) {
		tx0 >>= 1; ty0 >>= 1;
		tx1 >>= 1; ty1 >>= 1;
		++mip;
	}
	int mipW = max(1, hizW0 >> mip);
	int mipH = max(1, hizH0 >> mip);
	tx0 = clamp(tx0, 0, mipW - 1);
	ty0 = clamp(ty0, 0, mipH - 1);
	tx1 = clamp(tx1, 0, mipW - 1);
	ty1 = clamp(ty1, 0, mipH - 1);
	float maxZ = 0.0;
	for (int y = ty0; y <= ty1; ++y) {
		for (int x = tx0; x <= tx1; ++x) {
			maxZ = max(maxZ, texelFetch(uHiZ, ivec2(x, y), mip).r);
		}
	}
	return (minZ - view.hizParams.w) > maxZ;
}

void EmitDraw(Candidate cand, uint candIndex, uint batchIdx, bool useIndirectCount) {
	BatchRange br = batches[batchIdx];
	uint drawDataIdx = floatBitsToUint(cand.boundsMin.w);
	uint outSlot;
	if (useIndirectCount) {
		uint localSlot = atomicAdd(outCounts[batchIdx], 1u);
		if (localSlot >= br.maxCmds) {
			return;
		}
		outSlot = br.outCmdOffset + localSlot;
	} else {
		uint rel = candIndex - br.firstCandidate;
		if (rel >= br.maxCmds) {
			return;
		}
		outSlot = br.outCmdOffset + rel;
	}
	outCmds[outSlot].count = cand.indexCount;
	outCmds[outSlot].instanceCount = 1u;
	outCmds[outSlot].firstIndex = cand.firstIndex;
	outCmds[outSlot].baseVertex = cand.vertexOffset;
	outCmds[outSlot].baseInstance = drawDataIdx;
}

void main() {
	uint gid = gl_GlobalInvocationID.x;
	uint mode = uint(view.hizParams.z + 0.5);
	uint viewFlags = view.cullCounts.z;
	bool useIndirectCount = (viewFlags & kViewFlagIndirectCount) != 0u;
	bool twoPhase = (viewFlags & kViewFlagTwoPhase) != 0u;
	bool hasHiZ = view.hizParams.y > 0.5;

	if (mode == 1u) {
		uint p2Count = phase2Count;
		if (gid >= p2Count) {
			return;
		}
		uint candIdx = phase2Indices[gid];
		if (candIdx >= view.cullCounts.x) {
			return;
		}
		Candidate cand = candidates[candIdx];
		uint batchIdx = floatBitsToUint(cand.boundsMax.w);
		uint tris = cand.indexCount / 3u;
		bool occluded = hasHiZ && ((cand.flags & kCandAllowHiZ) != 0u)
			&& HiZOccludesAABB(view.currVP, cand.boundsMin.xyz, cand.boundsMax.xyz);
		if (occluded) {
			atomicAdd(stats[4], 1u);
			atomicAdd(stats[6], tris);
			return;
		}
		atomicAdd(stats[3], 1u);
		EmitDraw(cand, candIdx, batchIdx, useIndirectCount);
		return;
	}

	if (gid >= view.cullCounts.x) {
		return;
	}
	Candidate cand = candidates[gid];
	uint batchIdx = floatBitsToUint(cand.boundsMax.w);
	uint tris = cand.indexCount / 3u;
	atomicAdd(stats[5], tris);

	if ((cand.flags & kCandAllowFrustum) != 0u) {
		if (!FrustumIntersectsAABB(cand.boundsMin.xyz, cand.boundsMax.xyz)) {
			atomicAdd(stats[0], 1u);
			atomicAdd(stats[6], tris);
			return;
		}
	}

	bool hizOccluded = false;
	if (hasHiZ && ((cand.flags & kCandAllowHiZ) != 0u)) {
		mat4 testVP = (mode == 0u) ? view.prevVP : view.currVP;
		hizOccluded = HiZOccludesAABB(testVP, cand.boundsMin.xyz, cand.boundsMax.xyz);
	}
	if (hizOccluded) {
		if (mode == 0u) {
			atomicAdd(stats[2], 1u);
			if (twoPhase) {
				uint qSlot = atomicAdd(phase2Count, 1u);
				if (qSlot < view.cullCounts.x) {
					phase2Indices[qSlot] = gid;
				}
				return;
			}
		}
		atomicAdd(stats[6], tris);
		return;
	}
	atomicAdd(stats[1], 1u);
	EmitDraw(cand, gid, batchIdx, useIndirectCount);
}
)";

static GLuint GL_GpuDriven_CompileShader( GLenum type, const char *src, const char *label ) {
	GLuint sh = glCreateShader( type );
	if ( sh == 0 ) {
		return 0;
	}
	glShaderSource( sh, 1, &src, NULL );
	glCompileShader( sh );
	GLint ok = 0;
	glGetShaderiv( sh, GL_COMPILE_STATUS, &ok );
	if ( !ok ) {
		char log[ 1024 ];
		GLsizei len = 0;
		glGetShaderInfoLog( sh, sizeof( log ) - 1, &len, log );
		log[ len ] = '\0';
		common->Warning( "OpenGL REN-16 %s shader compile failed: %s", label, log );
		glDeleteShader( sh );
		return 0;
	}
	return sh;
}

static GLuint GL_GpuDriven_LinkProgram( GLuint sh0, GLuint sh1, const char *label ) {
	GLuint prog = glCreateProgram();
	if ( prog == 0 ) {
		return 0;
	}
	glAttachShader( prog, sh0 );
	if ( sh1 != 0 ) {
		glAttachShader( prog, sh1 );
	}
	glLinkProgram( prog );
	GLint ok = 0;
	glGetProgramiv( prog, GL_LINK_STATUS, &ok );
	if ( !ok ) {
		char log[ 1024 ];
		GLsizei len = 0;
		glGetProgramInfoLog( prog, sizeof( log ) - 1, &len, log );
		log[ len ] = '\0';
		common->Warning( "OpenGL REN-16 %s program link failed: %s", label, log );
		glDeleteProgram( prog );
		return 0;
	}
	return prog;
}

static bool GL_GpuDriven_HasEntryPoints( void ) {
	if ( !glConfig.isInitialized ) {
		return false;
	}
	if ( !glConfig.backendCaps.hasSSBO || !glConfig.backendCaps.hasCompute
			|| !glConfig.backendCaps.hasDrawIndirect || !glConfig.backendCaps.hasMultiDrawIndirect ) {
		return false;
	}
	return glGenVertexArrays != NULL && glBindVertexArray != NULL && glDeleteVertexArrays != NULL
			&& glGenBuffers != NULL && glBindBuffer != NULL && glDeleteBuffers != NULL
			&& glBufferData != NULL && glBufferSubData != NULL && glBindBufferBase != NULL
			&& glEnableVertexAttribArray != NULL && glVertexAttribPointer != NULL
			&& glVertexAttribIPointer != NULL && glVertexAttribDivisor != NULL
			&& glCreateShader != NULL && glShaderSource != NULL && glCompileShader != NULL
			&& glGetShaderiv != NULL && glGetShaderInfoLog != NULL && glDeleteShader != NULL
			&& glCreateProgram != NULL && glAttachShader != NULL && glLinkProgram != NULL
			&& glGetProgramiv != NULL && glGetProgramInfoLog != NULL && glUseProgram != NULL
			&& glDeleteProgram != NULL && glGetUniformLocation != NULL
			&& glUniform1i != NULL && glUniform2i != NULL
			&& glDispatchCompute != NULL && glMemoryBarrier != NULL
			&& glMultiDrawElementsIndirect != NULL
			&& glTexStorage2D != NULL && glBindImageTexture != NULL;
}

static void GL_GpuDriven_ResetMeshCache( void ) {
	glGpuDriven.megaVertsUsed = 0u;
	glGpuDriven.megaIndexesUsed = 0u;
	memset( glGpuDriven.meshCache, 0, sizeof( glGpuDriven.meshCache ) );
}

static bool GL_GpuDriven_EnsureInit( void ) {
	if ( glGpuDriven.initialized ) {
		return true;
	}
	if ( glGpuDriven.initFailed || !GL_GpuDriven_HasEntryPoints() ) {
		glGpuDriven.initFailed = true;
		return false;
	}

	GLuint dv = GL_GpuDriven_CompileShader( GL_VERTEX_SHADER, kGlDepthVertSrc, "depth.vert" );
	GLuint df = GL_GpuDriven_CompileShader( GL_FRAGMENT_SHADER, kGlDepthFragSrc, "depth.frag" );
	GLuint hc = GL_GpuDriven_CompileShader( GL_COMPUTE_SHADER, kGlHiZCompSrc, "hiz.comp" );
	GLuint cc = GL_GpuDriven_CompileShader( GL_COMPUTE_SHADER, kGlCullCompSrc, "cull.comp" );
	if ( dv == 0 || df == 0 || hc == 0 || cc == 0 ) {
		if ( dv ) glDeleteShader( dv );
		if ( df ) glDeleteShader( df );
		if ( hc ) glDeleteShader( hc );
		if ( cc ) glDeleteShader( cc );
		glGpuDriven.initFailed = true;
		return false;
	}

	glGpuDriven.depthProgram = GL_GpuDriven_LinkProgram( dv, df, "depth" );
	glGpuDriven.hizProgram = GL_GpuDriven_LinkProgram( hc, 0, "hiz" );
	glGpuDriven.cullProgram = GL_GpuDriven_LinkProgram( cc, 0, "cull" );
	glDeleteShader( dv );
	glDeleteShader( df );
	glDeleteShader( hc );
	glDeleteShader( cc );
	if ( glGpuDriven.depthProgram == 0 || glGpuDriven.hizProgram == 0 || glGpuDriven.cullProgram == 0 ) {
		GL_GpuDriven_Shutdown();
		glGpuDriven.initFailed = true;
		return false;
	}

	glGpuDriven.hizLocSrcSize = glGetUniformLocation( glGpuDriven.hizProgram, "uSrcSize" );
	glGpuDriven.hizLocDstSize = glGetUniformLocation( glGpuDriven.hizProgram, "uDstSize" );
	glGpuDriven.hizLocSrcMip = glGetUniformLocation( glGpuDriven.hizProgram, "uSrcMip" );
	glGpuDriven.hizLocNumOutMips = glGetUniformLocation( glGpuDriven.hizProgram, "uNumOutMips" );
	glGpuDriven.hasIndirectCount = ( glMultiDrawElementsIndirectCount != NULL );

	glGenVertexArrays( 1, &glGpuDriven.vao );
	glGenBuffers( 1, &glGpuDriven.megaVbo );
	glGenBuffers( 1, &glGpuDriven.megaIbo );
	glGenBuffers( 1, &glGpuDriven.viewUbo );
	glGenBuffers( 1, &glGpuDriven.candidateSsbo );
	glGenBuffers( 1, &glGpuDriven.batchRangeSsbo );
	glGenBuffers( 2, glGpuDriven.indirectCmdSsbo );
	glGenBuffers( 2, glGpuDriven.drawCountSsbo );
	glGenBuffers( 1, &glGpuDriven.phase2QueueSsbo );
	glGenBuffers( 1, &glGpuDriven.statsSsbo );

	glBindVertexArray( glGpuDriven.vao );

	glBindBuffer( GL_ARRAY_BUFFER, glGpuDriven.megaVbo );
	glBufferData( GL_ARRAY_BUFFER, static_cast<GLsizeiptr>( GL_GPU_DRIVEN_MAX_VERTS ) * 3 * sizeof( float ), NULL, GL_STATIC_DRAW );
	glEnableClientState( GL_VERTEX_ARRAY );
	glVertexPointer( 3, GL_FLOAT, 3 * sizeof( float ), reinterpret_cast<const void *>( 0 ) );

	glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, glGpuDriven.megaIbo );
	glBufferData( GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>( GL_GPU_DRIVEN_MAX_INDEXES ) * sizeof( uint32_t ), NULL, GL_STATIC_DRAW );

	glBindVertexArray( 0 );
	glBindBuffer( GL_ARRAY_BUFFER, 0 );
	glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, 0 );

	glBindBuffer( GL_UNIFORM_BUFFER, glGpuDriven.viewUbo );
	glBufferData( GL_UNIFORM_BUFFER, sizeof( glGpuDrivenCullUniforms_t ), NULL, GL_DYNAMIC_DRAW );
	glBindBuffer( GL_UNIFORM_BUFFER, 0 );

	glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.candidateSsbo );
	glBufferData( GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>( GL_GPU_DRIVEN_MAX_DRAWS ) * sizeof( vkGpuDrivenCandidate_t ), NULL, GL_DYNAMIC_DRAW );
	glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.batchRangeSsbo );
	glBufferData( GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>( GL_GPU_DRIVEN_MAX_BUCKETS ) * sizeof( vkGpuDrivenBatchRange_t ), NULL, GL_DYNAMIC_DRAW );
	for ( int p = 0; p < 2; ++p ) {
		glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.indirectCmdSsbo[ p ] );
		glBufferData( GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>( GL_GPU_DRIVEN_MAX_DRAWS ) * sizeof( glGpuDrivenIndirectCmd_t ), NULL, GL_DYNAMIC_DRAW );
		glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.drawCountSsbo[ p ] );
		glBufferData( GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>( GL_GPU_DRIVEN_MAX_BUCKETS ) * sizeof( uint32_t ), NULL, GL_DYNAMIC_DRAW );
	}
	glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.phase2QueueSsbo );
	glBufferData( GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>( GL_GPU_DRIVEN_MAX_DRAWS + 1u ) * sizeof( uint32_t ), NULL, GL_DYNAMIC_DRAW );
	glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.statsSsbo );
	const uint32_t zeroStats[ 8 ] = {};
	glBufferData( GL_SHADER_STORAGE_BUFFER, sizeof( zeroStats ), zeroStats, GL_DYNAMIC_DRAW );
	glGenBuffers( 2, glGpuDriven.statsReadbackSsbo );
	for ( int p = 0; p < 2; ++p ) {
		glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.statsReadbackSsbo[ p ] );
		glBufferData( GL_SHADER_STORAGE_BUFFER, sizeof( zeroStats ), zeroStats, GL_DYNAMIC_READ );
		glGpuDriven.statsReadbackFence[ p ] = NULL;
	}
	glGpuDriven.statsNextIdx = 0;
	glBindBuffer( GL_SHADER_STORAGE_BUFFER, 0 );

	glGenTextures( 1, &glGpuDriven.dummyHiZTex );
	glActiveTexture( GL_TEXTURE0 );
	glBindTexture( GL_TEXTURE_2D, glGpuDriven.dummyHiZTex );
	glTexStorage2D( GL_TEXTURE_2D, 1, GL_R32F, 1, 1 );
	const float farOne = 1.0f;
	glTexSubImage2D( GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RED, GL_FLOAT, &farOne );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
	glBindTexture( GL_TEXTURE_2D, 0 );

	GL_GpuDriven_ResetMeshCache();
	vertexCache.InvalidateBufferBindings();
	R_GLStateCache_InvalidateAll( "gl_GpuDriven init" );

	glGpuDriven.initialized = true;
	return true;
}

static bool GL_GpuDriven_EnsureHiZTextures( uint32_t vpW, uint32_t vpH, int eye, int pyrIdx ) {
	if ( vpW == 0u || vpH == 0u ) {
		return false;
	}
	if ( glGpuDriven.srcDepthTex == 0 || glGpuDriven.srcDepthW != vpW || glGpuDriven.srcDepthH != vpH ) {
		if ( glGpuDriven.srcDepthTex != 0 ) {
			glDeleteTextures( 1, &glGpuDriven.srcDepthTex );
			glGpuDriven.srcDepthTex = 0;
		}
		glGenTextures( 1, &glGpuDriven.srcDepthTex );
		glActiveTexture( GL_TEXTURE0 );
		glBindTexture( GL_TEXTURE_2D, glGpuDriven.srcDepthTex );
		glTexStorage2D( GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT32F, static_cast<GLsizei>( vpW ), static_cast<GLsizei>( vpH ) );
		glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
		glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
		glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
		glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
		glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE );
		glBindTexture( GL_TEXTURE_2D, 0 );
		glGpuDriven.srcDepthW = vpW;
		glGpuDriven.srcDepthH = vpH;
	}

	glGpuDrivenHiZPyramid_t &pyr = glGpuDriven.hizPyramids[ eye ][ pyrIdx ];
	if ( pyr.tex != 0 && pyr.vpWidth == vpW && pyr.vpHeight == vpH ) {
		return true;
	}
	if ( pyr.tex != 0 ) {
		glDeleteTextures( 1, &pyr.tex );
		memset( &pyr, 0, sizeof( pyr ) );
	}
	const uint32_t mips = VK_GpuDriven_ComputePow2HiZ( vpW, vpH, pyr.width0, pyr.height0, pyr.levels );
	if ( mips == 0u ) {
		return false;
	}
	glGenTextures( 1, &pyr.tex );
	glActiveTexture( GL_TEXTURE0 );
	glBindTexture( GL_TEXTURE_2D, pyr.tex );
	glTexStorage2D( GL_TEXTURE_2D, static_cast<GLsizei>( mips ), GL_R32F,
			static_cast<GLsizei>( pyr.width0 ),
			static_cast<GLsizei>( pyr.height0 ) );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0 );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, static_cast<GLint>( mips - 1u ) );
	glBindTexture( GL_TEXTURE_2D, 0 );

	pyr.vpWidth = vpW;
	pyr.vpHeight = vpH;
	pyr.mipCount = mips;
	return true;
}

static bool GL_GpuDriven_PromoteStaticMesh( const srfTriangles_t *tri, int32_t &outBaseVertex, uint32_t &outFirstIndex ) {
	if ( tri == NULL || tri->ambientCache == NULL || tri->ambientCache->serial == 0u
			|| tri->ambientCache->tag == TAG_TEMP || tri->ambientCache->tag == TAG_FIXED
			|| tri->verts == NULL || tri->indexes == NULL
			|| tri->numVerts <= 0 || tri->numIndexes <= 0 ) {
		return false;
	}
	const uint64_t serial = static_cast<uint64_t>( tri->ambientCache->serial );
	const uint32_t mask = GL_GPU_DRIVEN_CACHE_BUCKETS - 1u;
	uint32_t slot = static_cast<uint32_t>( ( serial * 0x9e3779b97f4a7c15ULL ) >> 32 ) & mask;
	for ( uint32_t probe = 0u; probe < 32u; ++probe ) {
		glGpuDrivenMeshSlot_t &e = glGpuDriven.meshCache[ slot ];
		if ( e.serial == serial && e.numVerts == tri->numVerts && e.numIndexes == tri->numIndexes ) {
			outBaseVertex = e.baseVertex;
			outFirstIndex = e.firstIndex;
			return true;
		}
		if ( e.serial == 0u ) {
			const uint32_t nv = static_cast<uint32_t>( tri->numVerts );
			const uint32_t ni = static_cast<uint32_t>( tri->numIndexes );
			if ( glGpuDriven.megaVertsUsed + nv > GL_GPU_DRIVEN_MAX_VERTS
					|| glGpuDriven.megaIndexesUsed + ni > GL_GPU_DRIVEN_MAX_INDEXES ) {
				return false;
			}
			static idList<float> tmpPos;
			static idList<uint32_t> tmpIdx;
			tmpPos.SetNum( tri->numVerts * 3, false );
			for ( int v = 0; v < tri->numVerts; ++v ) {
				tmpPos[ v * 3 + 0 ] = tri->verts[ v ].xyz.x;
				tmpPos[ v * 3 + 1 ] = tri->verts[ v ].xyz.y;
				tmpPos[ v * 3 + 2 ] = tri->verts[ v ].xyz.z;
			}
			tmpIdx.SetNum( tri->numIndexes, false );
			for ( int i = 0; i < tri->numIndexes; ++i ) {
				tmpIdx[ i ] = static_cast<uint32_t>( tri->indexes[ i ] );
			}

			const int32_t baseV = static_cast<int32_t>( glGpuDriven.megaVertsUsed );
			const uint32_t firstI = glGpuDriven.megaIndexesUsed;

			glBindBuffer( GL_ARRAY_BUFFER, glGpuDriven.megaVbo );
			glBufferSubData( GL_ARRAY_BUFFER,
					static_cast<GLintptr>( glGpuDriven.megaVertsUsed ) * 3 * sizeof( float ),
					static_cast<GLsizeiptr>( nv ) * 3 * sizeof( float ),
					tmpPos.Ptr() );
			glBindBuffer( GL_ARRAY_BUFFER, 0 );

			glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, glGpuDriven.megaIbo );
			glBufferSubData( GL_ELEMENT_ARRAY_BUFFER,
					static_cast<GLintptr>( glGpuDriven.megaIndexesUsed ) * sizeof( uint32_t ),
					static_cast<GLsizeiptr>( ni ) * sizeof( uint32_t ),
					tmpIdx.Ptr() );
			glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, 0 );

			glGpuDriven.megaVertsUsed += nv;
			glGpuDriven.megaIndexesUsed += ni;
			e.serial = serial;
			e.numVerts = tri->numVerts;
			e.numIndexes = tri->numIndexes;
			e.baseVertex = baseV;
			e.firstIndex = firstI;
			outBaseVertex = baseV;
			outFirstIndex = firstI;
			return true;
		}
		slot = ( slot + 1u ) & mask;
	}
	return false;
}

static bool GL_GpuDriven_CurrentFBOIsSingleSampled( void ) {
	if ( backEnd.renderTexture != NULL ) {
		idImage *depthImg = backEnd.renderTexture->GetDepthImage();
		if ( depthImg != NULL && depthImg->GetOpts().numMSAASamples > 1 ) {
			return false;
		}
		idImage *colorImg = ( backEnd.renderTexture->GetNumColorImages() > 0 )
				? backEnd.renderTexture->GetColorImage( 0 ) : NULL;
		return colorImg == NULL || colorImg->GetOpts().numMSAASamples <= 1;
	}
	const int defaultSamples = R_DefaultFramebufferSamples();
	if ( defaultSamples >= 0 ) {
		return defaultSamples <= 1;
	}
	GLint samples = 0;
	glGetIntegerv( GL_SAMPLES, &samples );
	return samples <= 1;
}

static void GL_GpuDriven_RunCullCompute( const glGpuDrivenCullUniforms_t &ubo, int phaseIdx,
		GLuint hizTex, uint32_t workItems, bool clearPhase2Queue ) {
	const bool useIndirectCount = GL_GpuDriven_UseIndirectCount();
	glBindBuffer( GL_UNIFORM_BUFFER, glGpuDriven.viewUbo );
	glBufferSubData( GL_UNIFORM_BUFFER, 0, sizeof( ubo ), &ubo );
	glBindBuffer( GL_UNIFORM_BUFFER, 0 );

	// Zero draw counts (and indirect commands when not using drawIndirectCount).
	static const uint32_t zeroCounts[ GL_GPU_DRIVEN_MAX_BUCKETS ] = {};
	glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.drawCountSsbo[ phaseIdx ] );
	glBufferSubData( GL_SHADER_STORAGE_BUFFER, 0,
			static_cast<GLsizeiptr>( ubo.cullCounts[ 1 ] ) * sizeof( uint32_t ), zeroCounts );
	if ( clearPhase2Queue ) {
		const uint32_t zeroU = 0u;
		glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.phase2QueueSsbo );
		glBufferSubData( GL_SHADER_STORAGE_BUFFER, 0, sizeof( uint32_t ), &zeroU );
	}
	if ( !useIndirectCount && ubo.cullCounts[ 0 ] > 0u ) {
		static idList<glGpuDrivenIndirectCmd_t> zeros;
		zeros.SetNum( static_cast<int>( ubo.cullCounts[ 0 ] ), false );
		memset( zeros.Ptr(), 0, static_cast<size_t>( ubo.cullCounts[ 0 ] ) * sizeof( glGpuDrivenIndirectCmd_t ) );
		glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.indirectCmdSsbo[ phaseIdx ] );
		glBufferSubData( GL_SHADER_STORAGE_BUFFER, 0,
				static_cast<GLsizeiptr>( ubo.cullCounts[ 0 ] ) * sizeof( glGpuDrivenIndirectCmd_t ), zeros.Ptr() );
	}
	glBindBuffer( GL_SHADER_STORAGE_BUFFER, 0 );

	glUseProgram( glGpuDriven.cullProgram );
	glBindBufferBase( GL_UNIFORM_BUFFER, 0, glGpuDriven.viewUbo );
	glBindBufferBase( GL_SHADER_STORAGE_BUFFER, 1, glGpuDriven.candidateSsbo );
	glBindBufferBase( GL_SHADER_STORAGE_BUFFER, 2, glGpuDriven.batchRangeSsbo );
	glBindBufferBase( GL_SHADER_STORAGE_BUFFER, 3, glGpuDriven.indirectCmdSsbo[ phaseIdx ] );
	glBindBufferBase( GL_SHADER_STORAGE_BUFFER, 4, glGpuDriven.drawCountSsbo[ phaseIdx ] );
	glBindBufferBase( GL_SHADER_STORAGE_BUFFER, 5, glGpuDriven.phase2QueueSsbo );
	const GLuint statsTarget = ( glGpuDriven.phase.statsSlot >= 0 )
			? glGpuDriven.statsReadbackSsbo[ glGpuDriven.phase.statsSlot ] : glGpuDriven.statsSsbo;
	glBindBufferBase( GL_SHADER_STORAGE_BUFFER, 6, statsTarget );

	glActiveTexture( GL_TEXTURE0 );
	glBindTexture( GL_TEXTURE_2D, ( hizTex != 0 ) ? hizTex : glGpuDriven.dummyHiZTex );

	const uint32_t groups = ( workItems + 63u ) / 64u;
	if ( groups > 0u ) {
		glDispatchCompute( groups, 1u, 1u );
	}
	glMemoryBarrier( GL_COMMAND_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT );

	glBindTexture( GL_TEXTURE_2D, 0 );
	glUseProgram( 0 );
}

static void GL_GpuDriven_DrawPhaseBuckets( int phaseIdx ) {
	const glGpuDrivenActivePhase_t &ph = glGpuDriven.phase;
	if ( ph.bucketCount == 0u ) {
		return;
	}
	const bool useIndirectCount = GL_GpuDriven_UseIndirectCount();

	GL_State( GLS_DEPTHFUNC_LESS );
	glDepthRange( 0.0f, 1.0f );
	glEnable( GL_STENCIL_TEST );
	glStencilFunc( GL_ALWAYS, 1, 255 );
	glDisable( GL_POLYGON_OFFSET_FILL );
	glDisable( GL_ALPHA_TEST );

	// Ensure view scissor is set.
	if ( r_useScissor.GetBool() ) {
		backEnd.currentScissor = backEnd.viewDef->scissor;
		glScissor(
				backEnd.viewDef->viewport.x1 + backEnd.currentScissor.x1,
				backEnd.viewDef->viewport.y1 + backEnd.currentScissor.y1,
				backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
				backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
	}

	glMatrixMode( GL_PROJECTION );
	glLoadMatrixf( backEnd.viewDef->projectionMatrix );
	glMatrixMode( GL_MODELVIEW );
	glLoadMatrixf( backEnd.viewDef->worldSpace.modelViewMatrix );

	glUseProgram( glGpuDriven.depthProgram );
	glBindVertexArray( glGpuDriven.vao );
	glBindBuffer( GL_DRAW_INDIRECT_BUFFER, glGpuDriven.indirectCmdSsbo[ phaseIdx ] );
	if ( useIndirectCount ) {
		glBindBuffer( GL_PARAMETER_BUFFER, glGpuDriven.drawCountSsbo[ phaseIdx ] );
	}

	const bool useScissor = r_useScissor.GetBool();
	uint32_t runningOffset = 0u;
	for ( uint32_t b = 0u; b < ph.bucketCount; ++b ) {
		const glGpuDrivenBucket_t &bk = ph.buckets[ b ];
		if ( bk.candidateCount == 0u ) {
			continue;
		}
		if ( useScissor && !backEnd.currentScissor.Equals( bk.scissorRect ) ) {
			backEnd.currentScissor = bk.scissorRect;
			glScissor(
					backEnd.viewDef->viewport.x1 + backEnd.currentScissor.x1,
					backEnd.viewDef->viewport.y1 + backEnd.currentScissor.y1,
					backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
					backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
		}
		GL_Cull( bk.cullType );
		R_GLStateCache().SetFrontFace( bk.reflected ? GL_CW : GL_CCW );

		const uintptr_t cmdOff = static_cast<uintptr_t>( runningOffset ) * sizeof( glGpuDrivenIndirectCmd_t );
		if ( useIndirectCount ) {
			const GLintptr cntOff = static_cast<GLintptr>( b ) * sizeof( uint32_t );
			glMultiDrawElementsIndirectCount(
					GL_TRIANGLES, GL_UNSIGNED_INT,
					reinterpret_cast<const void *>( cmdOff ),
					cntOff,
					static_cast<GLsizei>( bk.candidateCount ),
					static_cast<GLsizei>( sizeof( glGpuDrivenIndirectCmd_t ) ) );
		} else {
			glMultiDrawElementsIndirect(
					GL_TRIANGLES, GL_UNSIGNED_INT,
					reinterpret_cast<const void *>( cmdOff ),
					static_cast<GLsizei>( bk.candidateCount ),
					static_cast<GLsizei>( sizeof( glGpuDrivenIndirectCmd_t ) ) );
		}
		runningOffset += bk.candidateCount;
	}

	if ( useIndirectCount ) {
		glBindBuffer( GL_PARAMETER_BUFFER, 0 );
	}
	glBindBuffer( GL_DRAW_INDIRECT_BUFFER, 0 );
	glBindVertexArray( 0 );
	glUseProgram( 0 );
	if ( useScissor && !backEnd.currentScissor.Equals( backEnd.viewDef->scissor ) ) {
		backEnd.currentScissor = backEnd.viewDef->scissor;
		glScissor(
				backEnd.viewDef->viewport.x1 + backEnd.currentScissor.x1,
				backEnd.viewDef->viewport.y1 + backEnd.currentScissor.y1,
				backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
				backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
	}
	R_GLStateCache().SetFrontFace( GL_CCW );
	GL_Cull( CT_FRONT_SIDED );
	vertexCache.InvalidateBufferBindings();
	R_GLStateCache_InvalidateAll( "gl_GpuDriven draw" );
	backEnd.glState.forceGlState = true;
	backEnd.currentSpace = NULL;
}

static bool GL_GpuDriven_BuildCurrentHiZ( int eye, int pyrIdx ) {
	const glGpuDrivenActivePhase_t &ph = glGpuDriven.phase;
	if ( !GL_GpuDriven_EnsureHiZTextures( ph.vpW, ph.vpH, eye, pyrIdx ) ) {
		return false;
	}
	glGpuDrivenHiZPyramid_t &pyr = glGpuDriven.hizPyramids[ eye ][ pyrIdx ];

	glActiveTexture( GL_TEXTURE0 );
	glBindTexture( GL_TEXTURE_2D, glGpuDriven.srcDepthTex );
	glCopyTexSubImage2D( GL_TEXTURE_2D, 0, 0, 0, ph.vpX, ph.vpY,
			static_cast<GLsizei>( ph.vpW ), static_cast<GLsizei>( ph.vpH ) );

	glUseProgram( glGpuDriven.hizProgram );
	for ( uint32_t baseMip = 0u; baseMip < pyr.mipCount; baseMip += VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS ) {
		const uint32_t numOut = Min( VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS, pyr.mipCount - baseMip );
		const uint32_t dstW = pyr.levels[ baseMip ].width;
		const uint32_t dstH = pyr.levels[ baseMip ].height;
		const uint32_t srcW = ( baseMip == 0u ) ? ph.vpW : pyr.levels[ baseMip - 1u ].width;
		const uint32_t srcH = ( baseMip == 0u ) ? ph.vpH : pyr.levels[ baseMip - 1u ].height;

		glActiveTexture( GL_TEXTURE0 );
		glBindTexture( GL_TEXTURE_2D, ( baseMip == 0u ) ? glGpuDriven.srcDepthTex : pyr.tex );
		for ( uint32_t k = 0u; k < VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS; ++k ) {
			if ( k < numOut ) {
				glBindImageTexture( k, pyr.tex, static_cast<GLint>( baseMip + k ), GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F );
			} else {
				glBindImageTexture( k, glGpuDriven.dummyHiZTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F );
			}
		}

		glUniform2i( glGpuDriven.hizLocSrcSize, static_cast<GLint>( srcW ), static_cast<GLint>( srcH ) );
		glUniform2i( glGpuDriven.hizLocDstSize, static_cast<GLint>( dstW ), static_cast<GLint>( dstH ) );
		glUniform1i( glGpuDriven.hizLocSrcMip, ( baseMip == 0u ) ? -1 : static_cast<GLint>( baseMip - 1u ) );
		glUniform1i( glGpuDriven.hizLocNumOutMips, static_cast<GLint>( numOut ) );

		glDispatchCompute( ( dstW + 15u ) / 16u, ( dstH + 15u ) / 16u, 1u );
		glMemoryBarrier( GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT );
	}
	for ( uint32_t k = 0u; k < VK_GPU_DRIVEN_HIZ_MIPS_PER_PASS; ++k ) {
		glBindImageTexture( k, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F );
	}
	glBindTexture( GL_TEXTURE_2D, 0 );
	glUseProgram( 0 );
	R_GLStateCache_InvalidateAll( "gl_GpuDriven hiz" );
	backEnd.glState.forceGlState = true;
	return true;
}

} // namespace

bool GL_GpuDriven_Active( void ) {
	return r_occlusionCulling.GetInteger() > 0
			&& r_occlusionGpuDriven.GetBool()
			&& !glGpuDriven.initFailed
			&& GL_GpuDriven_HasEntryPoints();
}

void GL_GpuDriven_InvalidateHistory( void ) {
	for ( uint32_t e = 0u; e < VK_GPU_DRIVEN_MAX_EYES; ++e ) {
		glGpuDriven.eyeHistory[ e ].prevValid = false;
	}
	glGpuDriven.phase.active = false;
}

void GL_GpuDriven_Shutdown( void ) {
	if ( glGpuDriven.depthProgram != 0 && glDeleteProgram != NULL ) {
		glDeleteProgram( glGpuDriven.depthProgram );
	}
	if ( glGpuDriven.hizProgram != 0 && glDeleteProgram != NULL ) {
		glDeleteProgram( glGpuDriven.hizProgram );
	}
	if ( glGpuDriven.cullProgram != 0 && glDeleteProgram != NULL ) {
		glDeleteProgram( glGpuDriven.cullProgram );
	}
	if ( glGpuDriven.vao != 0 && glDeleteVertexArrays != NULL ) {
		glDeleteVertexArrays( 1, &glGpuDriven.vao );
	}
	if ( glDeleteBuffers != NULL ) {
		GLuint bufs[] = {
			glGpuDriven.megaVbo, glGpuDriven.megaIbo,
			glGpuDriven.viewUbo, glGpuDriven.candidateSsbo,
			glGpuDriven.batchRangeSsbo, glGpuDriven.indirectCmdSsbo[ 0 ], glGpuDriven.indirectCmdSsbo[ 1 ],
			glGpuDriven.drawCountSsbo[ 0 ], glGpuDriven.drawCountSsbo[ 1 ],
			glGpuDriven.phase2QueueSsbo, glGpuDriven.statsSsbo,
			glGpuDriven.statsReadbackSsbo[ 0 ], glGpuDriven.statsReadbackSsbo[ 1 ]
		};
		for ( GLuint b : bufs ) {
			if ( b != 0 ) {
				glDeleteBuffers( 1, &b );
			}
		}
	}
	if ( glDeleteSync != NULL ) {
		for ( int i = 0; i < 2; ++i ) {
			if ( glGpuDriven.statsReadbackFence[ i ] != NULL ) {
				glDeleteSync( glGpuDriven.statsReadbackFence[ i ] );
			}
		}
	}
	if ( glGpuDriven.srcDepthTex != 0 ) {
		glDeleteTextures( 1, &glGpuDriven.srcDepthTex );
	}
	if ( glGpuDriven.dummyHiZTex != 0 ) {
		glDeleteTextures( 1, &glGpuDriven.dummyHiZTex );
	}
	for ( uint32_t e = 0u; e < VK_GPU_DRIVEN_MAX_EYES; ++e ) {
		for ( int i = 0; i < 2; ++i ) {
			if ( glGpuDriven.hizPyramids[ e ][ i ].tex != 0 ) {
				glDeleteTextures( 1, &glGpuDriven.hizPyramids[ e ][ i ].tex );
			}
		}
	}
	memset( &glGpuDriven, 0, sizeof( glGpuDriven ) );
}

bool GL_GpuDriven_BeginDepthPhase(
		drawSurf_t **drawSurfs,
		int numDrawSurfs,
		glGpuDrivenSurfFilter_t filter,
		bool allowHiZ,
		idList<drawSurf_t *> &outFallbackSurfs,
		int &outHandledSurfaces ) {
	outFallbackSurfs.SetNum( 0, false );
	outHandledSurfaces = 0;
	glGpuDriven.phase.active = false;

	if ( !GL_GpuDriven_Active() || backEnd.viewDef == NULL || drawSurfs == NULL || numDrawSurfs <= 0 ) {
		return false;
	}
	const viewDef_t *viewDef = backEnd.viewDef;
	if ( viewDef->isSubview || viewDef->isMirror || viewDef->obliqueNearPlane
			|| ( viewDef->renderFlags & ( RF_PORTAL_SKY | RF_INDEPENDENT_VIEW ) ) != 0
			|| r_showOverDraw.GetBool()
			|| RB_TileOffsetX() != 0 || RB_TileOffsetY() != 0 ) {
		return false;
	}
	if ( !GL_GpuDriven_EnsureInit() ) {
		return false;
	}

	// Reset static mega-buffer mesh cache and Hi-Z history across map / renderWorld transitions.
	if ( viewDef->renderWorld != glGpuDriven.cachedRenderWorld ) {
		GL_GpuDriven_ResetMeshCache();
		glGpuDriven.cachedRenderWorld = viewDef->renderWorld;
		GL_GpuDriven_InvalidateHistory();
	}

	// Non-blocking fence-retired GPU stats readback (poll both slots; never overwrite in-flight slot or leak GLsync).
	if ( glClientWaitSync != NULL && glDeleteSync != NULL && glGetBufferSubData != NULL ) {
		for ( int i = 0; i < 2; ++i ) {
			if ( glGpuDriven.statsReadbackFence[ i ] != NULL ) {
				const GLenum status = glClientWaitSync( glGpuDriven.statsReadbackFence[ i ], 0, 0 );
				if ( status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED ) {
					uint32_t s[ 8 ] = {};
					glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.statsReadbackSsbo[ i ] );
					glGetBufferSubData( GL_SHADER_STORAGE_BUFFER, 0, sizeof( s ), s );
					const uint32_t zeros[ 8 ] = {};
					glBufferSubData( GL_SHADER_STORAGE_BUFFER, 0, sizeof( zeros ), zeros );
					glBindBuffer( GL_SHADER_STORAGE_BUFFER, 0 );
					glDeleteSync( glGpuDriven.statsReadbackFence[ i ] );
					glGpuDriven.statsReadbackFence[ i ] = NULL;
					R_Occlusion_ReportGpuReadbackDeltas( s[ 0 ], s[ 1 ], s[ 2 ], s[ 3 ], s[ 4 ], s[ 5 ], s[ 6 ], s[ 7 ] );
				}
			}
		}
	}

	const int vpX = viewDef->viewport.x1;
	const int vpY = viewDef->viewport.y1;
	const uint32_t vpW = static_cast<uint32_t>( Max( 0, viewDef->viewport.x2 - viewDef->viewport.x1 + 1 ) );
	const uint32_t vpH = static_cast<uint32_t>( Max( 0, viewDef->viewport.y2 - viewDef->viewport.y1 + 1 ) );
	if ( vpW == 0u || vpH == 0u ) {
		return false;
	}

	struct glTempItem_t {
		drawSurf_t *	surf;
		int32_t			baseVertex;
		uint32_t		firstIndex;
		uint32_t		bucketIdx;
	};
	static idList<glTempItem_t> tempItems;
	tempItems.SetNum( 0, false );

	glGpuDrivenActivePhase_t &ph = glGpuDriven.phase;
	ph.bucketCount = 0u;
	auto findOrAddBucket = [&]( int cullType, bool reflected, const idScreenRect &sc ) -> int {
		for ( uint32_t b = 0u; b < ph.bucketCount; ++b ) {
			if ( ph.buckets[ b ].cullType == cullType && ph.buckets[ b ].reflected == reflected
					&& ph.buckets[ b ].scissorRect.Equals( sc ) ) {
				return static_cast<int>( b );
			}
		}
		if ( ph.bucketCount >= GL_GPU_DRIVEN_MAX_BUCKETS ) {
			return -1;
		}
		const uint32_t idx = ph.bucketCount++;
		ph.buckets[ idx ].cullType = cullType;
		ph.buckets[ idx ].reflected = reflected;
		ph.buckets[ idx ].scissorRect = sc;
		ph.buckets[ idx ].firstCandidate = 0u;
		ph.buckets[ idx ].candidateCount = 0u;
		return static_cast<int>( idx );
	};

	const bool useScissor = r_useScissor.GetBool();

	for ( int i = 0; i < numDrawSurfs; ++i ) {
		drawSurf_t *ds = drawSurfs[ i ];
		if ( ds == NULL || ds->geo == NULL || ds->space == NULL || ds->material == NULL ) {
			continue;
		}
		if ( filter != NULL && !filter( ds ) ) {
			continue;
		}
		const idMaterial *shader = ds->material;
		const srfTriangles_t *tri = ds->geo;
		if ( !shader->IsDrawn() || tri->numIndexes <= 0 || shader->Coverage() == MC_TRANSLUCENT ) {
			continue;
		}

		// Verify at least one active stage (same check as RB_T_FillDepthBuffer).
		const float *regs = ds->shaderRegisters;
		const int stageCount = shader->GetNumStages();
		int st = 0;
		for ( ; st < stageCount; ++st ) {
			if ( regs != NULL && regs[ shader->GetStage( st )->conditionRegister ] != 0.0f ) {
				break;
			}
		}
		if ( st == stageCount ) {
			continue;
		}

		const bool nonEmptyScissor = !useScissor || !ds->scissorRect.IsEmpty();
		// Batch world-space surfaces (matching viewDef->worldSpace.modelViewMatrix)
		// so ftransform() yields exact bit-for-bit depth parity with ARB2 GL_EQUAL receivers.
		const bool sameWorldSpace = ( ds->space == &viewDef->worldSpace )
				|| ( memcmp( ds->space->modelViewMatrix, viewDef->worldSpace.modelViewMatrix, sizeof( float ) * 16 ) == 0 );
		const bool eligible = ( shader->Coverage() == MC_OPAQUE )
				&& sameWorldSpace
				&& ( shader->GetSort() != SS_SUBVIEW )
				&& !shader->TestMaterialFlag( MF_POLYGONOFFSET )
				&& !ds->space->weaponDepthHack
				&& ds->space->modelDepthHack == 0.0f
				&& !R_TriHasPrimBatchMesh( tri )
				&& nonEmptyScissor
				&& !tri->bounds.IsCleared()
				&& static_cast<uint32_t>( tempItems.Num() ) < GL_GPU_DRIVEN_MAX_DRAWS;

		int32_t baseV = 0;
		uint32_t firstI = 0u;
		if ( !eligible || !GL_GpuDriven_PromoteStaticMesh( tri, baseV, firstI ) ) {
			outFallbackSurfs.Append( ds );
			continue;
		}

		const bool reflected = R_SpaceWindsReflected( ds->space );
		const idScreenRect &bucketScissor = useScissor ? ds->scissorRect : viewDef->scissor;
		const int bIdx = findOrAddBucket( shader->GetCullType(), reflected, bucketScissor );
		if ( bIdx < 0 ) {
			outFallbackSurfs.Append( ds );
			continue;
		}

		glTempItem_t item;
		item.surf = ds;
		item.baseVertex = baseV;
		item.firstIndex = firstI;
		item.bucketIdx = static_cast<uint32_t>( bIdx );
		tempItems.Append( item );
	}

	const uint32_t numMdi = static_cast<uint32_t>( tempItems.Num() );
	const uint32_t minMdi = ( r_occlusionCulling.GetInteger() == 1 )
			? static_cast<uint32_t>( Max( 4, r_occlusionMinSurfaces.GetInteger() ) ) : 4u;
	if ( numMdi < minMdi || ph.bucketCount == 0u ) {
		outFallbackSurfs.SetNum( 0, false );
		return false;
	}

	if ( ph.bucketCount > 1u ) {
		std::stable_sort( tempItems.Ptr(), tempItems.Ptr() + numMdi,
				[]( const glTempItem_t &a, const glTempItem_t &b ) {
					return a.bucketIdx < b.bucketIdx;
				} );
	}

	static idList<vkGpuDrivenCandidate_t> cands;
	cands.SetNum( static_cast<int>( numMdi ), false );

	uint32_t sumIdx = 0u, sumVerts = 0u;
	for ( uint32_t i = 0u; i < numMdi; ++i ) {
		const glTempItem_t &it = tempItems[ i ];
		const uint32_t b = it.bucketIdx;
		if ( ph.buckets[ b ].candidateCount == 0u ) {
			ph.buckets[ b ].firstCandidate = i;
		}
		ph.buckets[ b ].candidateCount++;

		float wMin[ 3 ], wMax[ 3 ];
		VK_GpuDriven_TransformBounds(
				it.surf->space->modelMatrix,
				it.surf->geo->bounds[ 0 ].ToFloatPtr(),
				it.surf->geo->bounds[ 1 ].ToFloatPtr(),
				wMin, wMax );
		const float pad = 1.0f;
		vkGpuDrivenCandidate_t &c = cands[ i ];
		c.boundsMin[ 0 ] = wMin[ 0 ] - pad;
		c.boundsMin[ 1 ] = wMin[ 1 ] - pad;
		c.boundsMin[ 2 ] = wMin[ 2 ] - pad;
		memcpy( &c.boundsMin[ 3 ], &i, sizeof( uint32_t ) );
		c.boundsMax[ 0 ] = wMax[ 0 ] + pad;
		c.boundsMax[ 1 ] = wMax[ 1 ] + pad;
		c.boundsMax[ 2 ] = wMax[ 2 ] + pad;
		memcpy( &c.boundsMax[ 3 ], &b, sizeof( uint32_t ) );
		c.indexCount = static_cast<uint32_t>( it.surf->geo->numIndexes );
		c.firstIndex = it.firstIndex;
		c.vertexOffset = it.baseVertex;
		c.flags = VK_GPU_DRIVEN_CAND_FLAG_ALLOW_FRUSTUM | VK_GPU_DRIVEN_CAND_FLAG_ALLOW_HIZ;

		sumIdx += static_cast<uint32_t>( it.surf->geo->numIndexes );
		sumVerts += static_cast<uint32_t>( it.surf->geo->numVerts );
	}

	vkGpuDrivenBatchRange_t ranges[ GL_GPU_DRIVEN_MAX_BUCKETS ];
	uint32_t runningOff = 0u;
	for ( uint32_t b = 0u; b < ph.bucketCount; ++b ) {
		ranges[ b ].outCmdOffset = runningOff;
		ranges[ b ].maxCmds = ph.buckets[ b ].candidateCount;
		ranges[ b ].firstCandidate = ph.buckets[ b ].firstCandidate;
		ranges[ b ].reserved = 0u;
		runningOff += ph.buckets[ b ].candidateCount;
	}

	glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.candidateSsbo );
	glBufferSubData( GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>( numMdi ) * sizeof( vkGpuDrivenCandidate_t ), cands.Ptr() );
	glBindBuffer( GL_SHADER_STORAGE_BUFFER, glGpuDriven.batchRangeSsbo );
	glBufferSubData( GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>( ph.bucketCount ) * sizeof( vkGpuDrivenBatchRange_t ), ranges );
	glBindBuffer( GL_SHADER_STORAGE_BUFFER, 0 );

	// Claim an idle stats readback slot if available (otherwise route compute stats to scratch sink).
	int chosenStatsSlot = -1;
	if ( glFenceSync != NULL && glClientWaitSync != NULL && glDeleteSync != NULL && glGetBufferSubData != NULL ) {
		for ( int k = 0; k < 2; ++k ) {
			const int idx = ( glGpuDriven.statsNextIdx + k ) & 1;
			if ( glGpuDriven.statsReadbackFence[ idx ] == NULL ) {
				chosenStatsSlot = idx;
				glGpuDriven.statsNextIdx = ( idx + 1 ) & 1;
				break;
			}
		}
	}
	ph.statsSlot = chosenStatsSlot;

	myGlMultMatrix( viewDef->worldSpace.modelViewMatrix, viewDef->projectionMatrix, ph.currVP );

	const int eye = GL_GpuDriven_ActiveEye();
	const glGpuDrivenEyeHistory_t &hist = glGpuDriven.eyeHistory[ eye ];
	const bool wantTwoPhase = r_occlusionTwoPhase.GetBool();
	const bool canUseHiZ = allowHiZ && wantTwoPhase && GL_GpuDriven_CurrentFBOIsSingleSampled();
	bool usePrevHiZ = false;
	GLuint prevHiZTex = 0;
	uint32_t prevW0 = 0u, prevH0 = 0u, prevMips = 0u;
	const int prevPyrIdx = 1 - hist.currHiZIndex;
	if ( canUseHiZ && hist.prevValid
			&& hist.prevVpW == vpW && hist.prevVpH == vpH
			&& hist.prevFrameCount + 1 == backEnd.frameCount ) {
		const float dx = viewDef->renderView.vieworg.x - hist.prevViewOrg[ 0 ];
		const float dy = viewDef->renderView.vieworg.y - hist.prevViewOrg[ 1 ];
		const float dz = viewDef->renderView.vieworg.z - hist.prevViewOrg[ 2 ];
		const glGpuDrivenHiZPyramid_t &prevPyr = glGpuDriven.hizPyramids[ eye ][ prevPyrIdx ];
		if ( dx * dx + dy * dy + dz * dz < 1024.0f * 1024.0f
				&& prevPyr.tex != 0 && prevPyr.vpWidth == vpW && prevPyr.vpHeight == vpH ) {
			usePrevHiZ = true;
			prevHiZTex = prevPyr.tex;
			prevW0 = prevPyr.width0;
			prevH0 = prevPyr.height0;
			prevMips = prevPyr.mipCount;
			memcpy( ph.prevVP, hist.prevVP, sizeof( ph.prevVP ) );
		}
	}
	if ( !usePrevHiZ ) {
		memcpy( ph.prevVP, ph.currVP, sizeof( ph.prevVP ) );
	}

	const bool twoPhase = usePrevHiZ;
	const bool useIndirectCount = GL_GpuDriven_UseIndirectCount();

	glGpuDrivenCullUniforms_t ubo;
	memset( &ubo, 0, sizeof( ubo ) );
	memcpy( ubo.currVP, ph.currVP, sizeof( ubo.currVP ) );
	memcpy( ubo.prevVP, ph.prevVP, sizeof( ubo.prevVP ) );
	VK_GpuDriven_ExtractFrustumPlanes( ph.currVP, false, ubo.frustumPlanes );
	ubo.viewportDims[ 0 ] = static_cast<float>( vpW );
	ubo.viewportDims[ 1 ] = static_cast<float>( vpH );
	ubo.viewportDims[ 2 ] = static_cast<float>( prevW0 );
	ubo.viewportDims[ 3 ] = static_cast<float>( prevH0 );
	ubo.hizParams[ 0 ] = static_cast<float>( prevMips );
	ubo.hizParams[ 1 ] = usePrevHiZ ? 1.0f : 0.0f;
	ubo.hizParams[ 2 ] = static_cast<float>( VK_GPU_DRIVEN_MODE_PHASE1 );
	ubo.hizParams[ 3 ] = idMath::ClampFloat( 0.0f, 0.02f, r_occlusionDepthBias.GetFloat() );
	ubo.cullCounts[ 0 ] = numMdi;
	ubo.cullCounts[ 1 ] = ph.bucketCount;
	ubo.cullCounts[ 2 ] = ( useIndirectCount ? VK_GPU_DRIVEN_VIEW_FLAG_INDIRECT_COUNT : 0u )
			| ( twoPhase ? VK_GPU_DRIVEN_VIEW_FLAG_TWO_PHASE : 0u );

	GL_GpuDriven_RunCullCompute( ubo, 0, prevHiZTex, numMdi, twoPhase );

	ph.active = true;
	ph.allowHiZ = canUseHiZ;
	ph.twoPhase = twoPhase;
	ph.usedPrevHiZ = usePrevHiZ;
	ph.eye = eye;
	ph.vpX = vpX;
	ph.vpY = vpY;
	ph.vpW = vpW;
	ph.vpH = vpH;
	ph.candidateCount = numMdi;
	ph.totalRawIndexes = sumIdx;
	ph.totalRawVerts = sumVerts;

	outHandledSurfaces = static_cast<int>( numMdi );
	if ( !glGpuDriven.loggedFirstUse ) {
		glGpuDriven.loggedFirstUse = true;
		common->Printf( "OpenGL: REN-16 GPU-driven Hi-Z & Multi-Draw Indirect active (indirectCount=%d twoPhase=%d)\n",
				useIndirectCount ? 1 : 0, wantTwoPhase ? 1 : 0 );
	}
	return true;
}

void GL_GpuDriven_DrawDepthPhase1( void ) {
	if ( !glGpuDriven.phase.active ) {
		return;
	}
	GL_GpuDriven_DrawPhaseBuckets( 0 );
	backEnd.pc.c_drawElements += static_cast<int>( glGpuDriven.phase.bucketCount );
	backEnd.pc.c_drawIndexes += static_cast<int>( glGpuDriven.phase.totalRawIndexes );
	backEnd.pc.c_drawVertexes += static_cast<int>( glGpuDriven.phase.totalRawVerts );
}

void GL_GpuDriven_FinishDepthPhase( void ) {
	glGpuDrivenActivePhase_t &ph = glGpuDriven.phase;
	if ( !ph.active ) {
		return;
	}

	const int eye = ph.eye;
	glGpuDrivenEyeHistory_t &hist = glGpuDriven.eyeHistory[ eye ];
	const bool useIndirectCount = GL_GpuDriven_UseIndirectCount();
	uint32_t depthIndirectCalls = ph.bucketCount;
	bool hizBuilt = false;
	const int currPyrIdx = hist.currHiZIndex;
	if ( ph.allowHiZ ) {
		hizBuilt = GL_GpuDriven_BuildCurrentHiZ( eye, currPyrIdx );
	}

	if ( ph.twoPhase && hizBuilt ) {
		const glGpuDrivenHiZPyramid_t &currPyr = glGpuDriven.hizPyramids[ eye ][ currPyrIdx ];
		glGpuDrivenCullUniforms_t ubo;
		memset( &ubo, 0, sizeof( ubo ) );
		memcpy( ubo.currVP, ph.currVP, sizeof( ubo.currVP ) );
		memcpy( ubo.prevVP, ph.currVP, sizeof( ubo.prevVP ) );
		VK_GpuDriven_ExtractFrustumPlanes( ph.currVP, false, ubo.frustumPlanes );
		ubo.viewportDims[ 0 ] = static_cast<float>( ph.vpW );
		ubo.viewportDims[ 1 ] = static_cast<float>( ph.vpH );
		ubo.viewportDims[ 2 ] = static_cast<float>( currPyr.width0 );
		ubo.viewportDims[ 3 ] = static_cast<float>( currPyr.height0 );
		ubo.hizParams[ 0 ] = static_cast<float>( currPyr.mipCount );
		ubo.hizParams[ 1 ] = 1.0f;
		ubo.hizParams[ 2 ] = static_cast<float>( VK_GPU_DRIVEN_MODE_PHASE2 );
		ubo.hizParams[ 3 ] = idMath::ClampFloat( 0.0f, 0.02f, r_occlusionDepthBias.GetFloat() );
		ubo.cullCounts[ 0 ] = ph.candidateCount;
		ubo.cullCounts[ 1 ] = ph.bucketCount;
		ubo.cullCounts[ 2 ] = ( useIndirectCount ? VK_GPU_DRIVEN_VIEW_FLAG_INDIRECT_COUNT : 0u );

		GL_GpuDriven_RunCullCompute( ubo, 1, currPyr.tex, ph.candidateCount, false );
		GL_GpuDriven_DrawPhaseBuckets( 1 );
		depthIndirectCalls += ph.bucketCount;
		backEnd.pc.c_drawElements += static_cast<int>( ph.bucketCount );
	}

	if ( hizBuilt && backEnd.viewDef != NULL ) {
		hist.prevValid = true;
		hist.prevFrameCount = backEnd.frameCount;
		hist.prevVpW = ph.vpW;
		hist.prevVpH = ph.vpH;
		memcpy( hist.prevVP, ph.currVP, sizeof( hist.prevVP ) );
		hist.prevViewOrg[ 0 ] = backEnd.viewDef->renderView.vieworg.x;
		hist.prevViewOrg[ 1 ] = backEnd.viewDef->renderView.vieworg.y;
		hist.prevViewOrg[ 2 ] = backEnd.viewDef->renderView.vieworg.z;
		hist.currHiZIndex = 1 - currPyrIdx;
	} else if ( !ph.allowHiZ ) {
		hist.prevValid = false;
	}

	if ( ph.statsSlot >= 0 && glFenceSync != NULL && glGpuDriven.statsReadbackFence[ ph.statsSlot ] == NULL ) {
		glGpuDriven.statsReadbackFence[ ph.statsSlot ] = glFenceSync( GL_SYNC_GPU_COMMANDS_COMPLETE, 0 );
	}

	R_Occlusion_ReportGpuPass(
			"OpenGL",
			useIndirectCount,
			ph.twoPhase,
			hizBuilt ? 1u : 0u,
			depthIndirectCalls,
			ph.candidateCount,
			0u, 0u, 0u, 0u );

	ph.active = false;
}

#endif /* !OPENQ4_RENDERER_GLES_MODULE && !OPENQ4_RENDERER_VK_MODULE */
