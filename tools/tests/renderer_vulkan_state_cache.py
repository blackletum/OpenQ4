#!/usr/bin/env python3
"""Exercise VulkanStateCache.h and VK-06 state-cache / compose-tile wiring.

Compiles the production src/renderer/Vulkan/VulkanStateCache.h directly into a
native C++ test binary and verifies:
  - 5-level hierarchical dirty-version propagation (view/light/space/material/stage)
  - pipeline, set-0, and compatible/incompatible static descriptor-prefix skips
  - material image-handle descriptor memoization
  - dynamic state deduplication including separate front/back stencil face state
  - BeginMainRendering baseline seeding and scope-generation invalidation
  - r_vkStateCache 0 rollback (enabled=false forces every command through)
  - production wiring in vk_GuiExecutor.cpp, vk_Interactions.cpp, and vk_ShadowMap.cpp
"""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]

HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#define VK_NULL_HANDLE 0
typedef uint32_t VkBool32;
static const VkBool32 VK_FALSE = 0;
static const VkBool32 VK_TRUE = 1;
typedef uint64_t VkDeviceSize;
typedef uintptr_t VkBuffer;
typedef uintptr_t VkPipeline;
typedef uintptr_t VkPipelineLayout;
typedef uintptr_t VkDescriptorSet;
typedef uint32_t VkCullModeFlags;
typedef uint32_t VkStencilFaceFlags;

enum VkCullModeFlagBits {
	VK_CULL_MODE_NONE = 0,
	VK_CULL_MODE_FRONT_BIT = 1,
	VK_CULL_MODE_BACK_BIT = 2,
};
enum VkFrontFace {
	VK_FRONT_FACE_COUNTER_CLOCKWISE = 0,
	VK_FRONT_FACE_CLOCKWISE = 1,
};
enum VkCompareOp {
	VK_COMPARE_OP_NEVER = 0,
	VK_COMPARE_OP_LESS = 1,
	VK_COMPARE_OP_EQUAL = 2,
	VK_COMPARE_OP_LESS_OR_EQUAL = 3,
	VK_COMPARE_OP_GREATER = 4,
	VK_COMPARE_OP_NOT_EQUAL = 5,
	VK_COMPARE_OP_GREATER_OR_EQUAL = 6,
	VK_COMPARE_OP_ALWAYS = 7,
};
enum VkStencilOp {
	VK_STENCIL_OP_KEEP = 0,
	VK_STENCIL_OP_INCREMENT_AND_WRAP = 6,
	VK_STENCIL_OP_DECREMENT_AND_WRAP = 7,
};
enum VkStencilFaceFlagBits {
	VK_STENCIL_FACE_FRONT_BIT = 1,
	VK_STENCIL_FACE_BACK_BIT = 2,
	VK_STENCIL_FACE_FRONT_AND_BACK = 3,
};
struct VkViewport {
	float x, y, width, height, minDepth, maxDepth;
};

#include "VulkanStateCache.h"

static void TestHierarchyAndBaseline() {
	vkHierarchicalStateCache_t cache;
	vkStateCacheStats_t stats;
	stats.Reset();

	cache.Reset( 1, &stats );
	assert( stats.scopeResets == 1 );
	const uint64_t v0 = cache.viewVersion;
	const uint64_t l0 = cache.lightVersion;
	const uint64_t s0 = cache.spaceVersion;
	const uint64_t m0 = cache.materialVersion;
	const uint64_t st0 = cache.stageVersion;

	cache.BeginLight();
	assert( cache.viewVersion == v0 );
	assert( cache.lightVersion == l0 + 1 );
	assert( cache.spaceVersion == s0 + 1 );
	assert( cache.materialVersion == m0 + 1 );
	assert( cache.stageVersion == st0 + 1 );

	cache.BeginSpace();
	assert( cache.lightVersion == l0 + 1 );
	assert( cache.spaceVersion == s0 + 2 );
	assert( cache.materialVersion == m0 + 2 );

	cache.BeginMaterial();
	assert( cache.spaceVersion == s0 + 2 );
	assert( cache.materialVersion == m0 + 3 );
	assert( cache.stageVersion == st0 + 3 );

	// Baseline seeding suppresses redundant initial calls matching BeginMainRendering.
	cache.SeedMainScopeBaseline( VK_FRONT_FACE_COUNTER_CLOCKWISE, true );
	assert( !cache.NeedSetDepthTestEnable( VK_FALSE, true, &stats ) );
	assert( !cache.NeedSetDepthWriteEnable( VK_FALSE, true, &stats ) );
	assert( !cache.NeedSetDepthCompareOp( VK_COMPARE_OP_ALWAYS, true, &stats ) );
	assert( !cache.NeedSetCullMode( VK_CULL_MODE_NONE, true, &stats ) );
	assert( !cache.NeedSetFrontFace( VK_FRONT_FACE_COUNTER_CLOCKWISE, true, &stats ) );
	assert( !cache.NeedSetDepthBiasEnable( VK_FALSE, true, &stats ) );
	assert( !cache.NeedSetDepthBiasValues( 0.0f, 0.0f, true, &stats ) );
	assert( !cache.NeedSetDepthBoundsTestEnable( VK_FALSE, true, &stats ) );
	assert( !cache.NeedSetDepthBoundsValues( 0.0f, 1.0f, true, &stats ) );
	assert( !cache.NeedSetStencilTestEnable( VK_FALSE, true, &stats ) );
	assert( !cache.NeedSetStencilOp( VK_STENCIL_FACE_FRONT_AND_BACK,
		VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, true, &stats ) );
	assert( !cache.NeedSetStencilCompareMask( VK_STENCIL_FACE_FRONT_AND_BACK, 255u, true, &stats ) );
	assert( !cache.NeedSetStencilWriteMask( VK_STENCIL_FACE_FRONT_AND_BACK, 255u, true, &stats ) );
	assert( !cache.NeedSetStencilReference( VK_STENCIL_FACE_FRONT_AND_BACK, 128u, true, &stats ) );
	assert( stats.dynStateCalls == 0 );
	assert( stats.skippedDynStateCalls == 14 );

	// Scope bump invalidates every tracked state so next calls emit.
	cache.SyncScope( 2, &stats );
	assert( stats.scopeResets == 2 );
	assert( cache.NeedSetDepthTestEnable( VK_FALSE, true, &stats ) );
	assert( !cache.NeedSetDepthTestEnable( VK_FALSE, true, &stats ) );
	assert( cache.NeedSetDepthTestEnable( VK_TRUE, true, &stats ) );
}

static void TestPipelineDescriptorsAndImageMemo() {
	vkHierarchicalStateCache_t cache;
	vkStateCacheStats_t stats;
	stats.Reset();
	cache.Reset( 10, &stats );

	const VkPipeline p1 = 0x101, p2 = 0x102;
	assert( cache.NeedBindPipeline( p1, true, &stats ) );
	assert( !cache.NeedBindPipeline( p1, true, &stats ) );
	assert( cache.NeedBindPipeline( p2, true, &stats ) );
	assert( stats.pipelineBinds == 2 && stats.skippedPipelineBinds == 1 );

	// Set-0 caching + layout-change invalidation.
	const VkPipelineLayout layBase = 0x201, layInter = 0x202, layShadow = 0x203, layBlend = 0x204;
	const VkDescriptorSet d0 = 0x300, d1 = 0x301, d2 = 0x302, d3 = 0x303, d4 = 0x304, d5 = 0x305, d4b = 0x344;
	assert( cache.NeedBindDescSet0( layBase, d0, true, &stats ) );
	assert( !cache.NeedBindDescSet0( layBase, d0, true, &stats ) );
	assert( cache.NeedBindDescSet0( layInter, d0, true, &stats ) ); // layout changed
	assert( !cache.NeedBindDescSet0( layInter, d0, true, &stats ) );

	// Static prefix skip across compatible interaction / shadow-interaction layouts.
	VkDescriptorSet setsA[ 6 ] = { d0, d1, d2, d3, d4, d5 };
	assert( cache.ResolveStaticDescriptorPrefix( layInter, true, setsA, 6, true, &stats ) == 1 ); // set 0 already matched!
	assert( cache.ResolveStaticDescriptorPrefix( layInter, true, setsA, 6, true, &stats ) == 6 ); // all 6 matched!
	// Switch to compatible shadow layout with only set 4 changed -> prefix 0..3 skipped!
	VkDescriptorSet setsB[ 6 ] = { d0, d1, d2, d3, d4b, d5 };
	assert( cache.ResolveStaticDescriptorPrefix( layShadow, true, setsB, 6, true, &stats ) == 4 );
	// Switch to incompatible blend layout -> full rebind from set 0!
	assert( cache.ResolveStaticDescriptorPrefix( layBlend, false, setsB, 6, true, &stats ) == 0 );

	// Explicit descriptor invalidation forces rebind from 0.
	cache.InvalidateDescriptors();
	assert( cache.ResolveStaticDescriptorPrefix( layShadow, true, setsB, 6, true, &stats ) == 0 );

	// Image-handle memoization.
	VkDescriptorSet outSet = VK_NULL_HANDLE;
	assert( !cache.LookupImageMemo( 1, 42u, outSet, true, &stats ) );
	cache.StoreImageMemo( 1, 42u, d1 );
	assert( cache.LookupImageMemo( 1, 42u, outSet, true, &stats ) && outSet == d1 );
	assert( !cache.LookupImageMemo( 1, 0u, outSet, true, &stats ) ); // handle 0 never hits
	assert( stats.imgMemoHits == 1 );
	cache.InvalidateImageMemo();
	assert( !cache.LookupImageMemo( 1, 42u, outSet, true, &stats ) );
}

static void TestSeparateStencilFacesAndRollback() {
	vkHierarchicalStateCache_t cache;
	vkStateCacheStats_t stats;
	stats.Reset();
	cache.Reset( 20, &stats );

	// FRONT_AND_BACK initializes both faces.
	assert( cache.NeedSetStencilOp( VK_STENCIL_FACE_FRONT_AND_BACK,
		VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_GREATER_OR_EQUAL, true, &stats ) );
	assert( !cache.NeedSetStencilOp( VK_STENCIL_FACE_FRONT_BIT,
		VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_GREATER_OR_EQUAL, true, &stats ) );
	assert( !cache.NeedSetStencilOp( VK_STENCIL_FACE_BACK_BIT,
		VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_GREATER_OR_EQUAL, true, &stats ) );

	// Shadow volume sets front and back separately.
	assert( cache.NeedSetStencilOp( VK_STENCIL_FACE_FRONT_BIT,
		VK_STENCIL_OP_KEEP, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, true, &stats ) );
	assert( cache.NeedSetStencilOp( VK_STENCIL_FACE_BACK_BIT,
		VK_STENCIL_OP_KEEP, VK_STENCIL_OP_DECREMENT_AND_WRAP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, true, &stats ) );
	// Consecutive external shadow volume skips both!
	assert( !cache.NeedSetStencilOp( VK_STENCIL_FACE_FRONT_BIT,
		VK_STENCIL_OP_KEEP, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, true, &stats ) );
	assert( !cache.NeedSetStencilOp( VK_STENCIL_FACE_BACK_BIT,
		VK_STENCIL_OP_KEEP, VK_STENCIL_OP_DECREMENT_AND_WRAP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, true, &stats ) );
	// Restoring FRONT_AND_BACK must emit because both faces differ.
	assert( cache.NeedSetStencilOp( VK_STENCIL_FACE_FRONT_AND_BACK,
		VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_GREATER_OR_EQUAL, true, &stats ) );

	// Viewport + weapon depth range toggle.
	VkViewport vpFull = { 0, 1080, 1920, -1080, 0.0f, 1.0f };
	VkViewport vpWeap = { 0, 1080, 1920, -1080, 0.0f, 0.5f };
	assert( cache.NeedSetViewport( vpFull, true, &stats ) );
	assert( !cache.NeedSetViewport( vpFull, true, &stats ) );
	assert( cache.NeedSetViewport( vpWeap, true, &stats ) );
	assert( !cache.NeedSetViewport( vpWeap, true, &stats ) );

	// r_vkStateCache 0 (enabled = false) never skips anything.
	vkStateCacheStats_t offStats;
	offStats.Reset();
	const VkPipeline p1 = 0x101;
	const VkPipelineLayout lay = 0x201;
	VkDescriptorSet sets[ 6 ] = { 0x300, 0x301, 0x302, 0x303, 0x304, 0x305 };
	assert( cache.NeedBindPipeline( p1, false, &offStats ) );
	assert( cache.NeedBindPipeline( p1, false, &offStats ) );
	assert( cache.NeedBindDescSet0( lay, sets[ 0 ], false, &offStats ) );
	assert( cache.NeedBindDescSet0( lay, sets[ 0 ], false, &offStats ) );
	assert( cache.ResolveStaticDescriptorPrefix( lay, true, sets, 6, false, &offStats ) == 0 );
	assert( cache.NeedSetCullMode( VK_CULL_MODE_FRONT_BIT, false, &offStats ) );
	assert( cache.NeedSetCullMode( VK_CULL_MODE_FRONT_BIT, false, &offStats ) );
	cache.StoreImageMemo( 0, 7u, sets[ 0 ] );
	VkDescriptorSet outSet = VK_NULL_HANDLE;
	assert( !cache.LookupImageMemo( 0, 7u, outSet, false, &offStats ) );
	assert( offStats.skippedPipelineBinds == 0 );
	assert( offStats.skippedDescBinds == 0 );
	assert( offStats.skippedDescSets == 0 );
	assert( offStats.skippedDynStateCalls == 0 );
	assert( offStats.imgMemoHits == 0 );
}

// Whatever is bound and drawn, a surface must read the bytes its streams start at.
static void TestTriStreamBinds() {
	const VkBuffer ring = 0x501, resident = 0x502, ringIndexes = 0x503, residentIndexes = 0x504;
	struct { VkBuffer vb; VkDeviceSize vbo; VkBuffer ib; VkDeviceSize ibo; } surfs[] = {
		{ resident, 0, residentIndexes, 0 },
		{ resident, 6400, residentIndexes, 1200 },
		{ resident, 6400, residentIndexes, 1200 },			// the next stage of the same surface
		{ resident, 64, ringIndexes, 36 },					// streamed indexes over a resident stream
		{ ring, 128, ringIndexes, 4 },
		{ ring, 100, ringIndexes, 6 },						// off the vertex and index grids
		{ ring, 192, ringIndexes, 8 },
		{ resident, 64ull * 0x80000000ull, residentIndexes, 4ull * 0x100000000ull },	// out of the draw's range
		{ resident, 64ull * 0x7FFFFFFFull, residentIndexes, 4ull * 0xFFFFFFFFull },
	};
	int binds[ 2 ] = { 0, 0 };
	for ( int rebase = 0; rebase < 2; ++rebase ) {
		vkTriStreamBinds_t streams( rebase != 0 );
		VkBuffer vb = 0, ib = 0;
		VkDeviceSize vbo = ~0ull, ibo = ~0ull;
		for ( const auto &surf : surfs ) {
			const int need = streams.Next( surf.vb, surf.vbo, 64, surf.ib, surf.ibo, 4 );
			if ( need & vkTriStreamBinds_t::BIND_VERTEX ) {
				vb = streams.vertexBuffer;
				vbo = streams.vertexBindOffset;
				++binds[ rebase ];
			}
			if ( need & vkTriStreamBinds_t::BIND_INDEX ) {
				ib = streams.indexBuffer;
				ibo = streams.indexBindOffset;
				++binds[ rebase ];
			}
			assert( vb == surf.vb && vbo + 64ull * streams.vertexOffset == surf.vbo && streams.vertexOffset >= 0 );
			assert( ib == surf.ib && ibo + 4ull * streams.firstIndex == surf.ibo );
			assert( rebase || ( streams.vertexOffset == 0 && streams.firstIndex == 0 ) );
		}
	}
	assert( binds[ 0 ] == 16 && binds[ 1 ] == 12 );
	// A row of resident surfaces costs one bind of each buffer.
	vkTriStreamBinds_t row( true );
	int rowBinds = 0;
	for ( int i = 0; i < 100; ++i ) {
		rowBinds += row.Next( resident, i * 640ull, 64, residentIndexes, i * 60ull, 4 ) != 0;
	}
	assert( rowBinds == 1 && row.vertexOffset == 990 && row.firstIndex == 1485 );
}

int main() {
	TestTriStreamBinds();
	TestHierarchyAndBaseline();
	TestPipelineDescriptorsAndImageMemo();
	TestSeparateStencilFacesAndRollback();
	std::printf( "VulkanStateCache native tests: hierarchy, baseline, descriptors, stencil faces, stream binds, rollback passed\n" );
	return 0;
}
'''


def verify_source_contracts() -> None:
	executor = (ROOT / 'src/renderer/Vulkan/vk_GuiExecutor.cpp').read_text(encoding='utf-8')
	interactions = (ROOT / 'src/renderer/Vulkan/vk_Interactions.cpp').read_text(encoding='utf-8')
	shadow = (ROOT / 'src/renderer/Vulkan/vk_ShadowMap.cpp').read_text(encoding='utf-8')
	hooks = (ROOT / 'src/renderer/Vulkan/vk_ExecutorHooks.h').read_text(encoding='utf-8')

	for needle, ctx in (
		('#include "VulkanStateCache.h"', 'executor includes VulkanStateCache.h'),
		('static idCVar r_vkStateCache( "r_vkStateCache", "1",', 'r_vkStateCache defaults on'),
		('vkExec.stateCache.SeedMainScopeBaseline(', 'BeginMainRendering seeds baseline'),
		('Vulkan executor state cache: enabled=%d', 'resource profile reports state cache'),
		('VK_Exec_CmdBindPipeline( cmd, passPlan.pipeline );', 'shared classic GUI/ambient routes pipeline through state cache'),
		('VK_Exec_CmdBindDescSet0( cmd, vkExec.pipelineLayout, passPlan.descriptor );', 'shared classic GUI/ambient routes set 0 through state cache'),
	):
		if needle not in executor:
			raise AssertionError(f'Missing {needle!r} ({ctx}) in vk_GuiExecutor.cpp')

	# The wrappers run several thousand times a frame: they take both cvars as
	# the frame began instead of reading them again.
	for needle in ('vkExec.stateCacheOn = r_vkStateCache.GetBool();', 'vkExec.resourceProfileOn = r_vkResourceProfile.GetBool();'):
		if needle not in executor:
			raise AssertionError(f'Missing {needle!r} at frame begin in vk_GuiExecutor.cpp')
	for first, last in (
		('static ID_INLINE void VK_Exec_CmdBindVertexBuffer(', 'bool VK_Exec_BindTriGeometry('),
		('void VK_Exec_SetScissorClampedCached(', 'VkRect2D VK_Exec_ComputeScissorRect('),
	):
		wrappers = executor[executor.index(first):executor.index(last)]
		if 'GetBool()' in wrappers:
			raise AssertionError(f'a wrapper between {first!r} and {last!r} reads a cvar')

	# A base vertex moves every per-vertex stream, so only the item recorders,
	# which bind one, may use it. Each draws with what the streams ask for.
	for source, name in (
		(executor, 'static void VK_Exec_RecordDepthItems('),
		(interactions, 'static void VK_Inter_RecordItems('),
		(shadow, 'static void VK_ShadowMap_RecordProjectedItems('),
		(shadow, 'static void VK_ShadowMap_RecordPointCasters('),
	):
		body = source[source.index(name):]
		body = body[:body.index('\n}\n')]
		if 'VK_Exec_CmdBindTriStreams( cmd, streams,' not in body or 'vkCmdBindVertexBuffers' in body:
			raise AssertionError(f'{name} must bind through VK_Exec_CmdBindTriStreams')
		if body.count('vkCmdDrawIndexed(') != 1 or 'streams.firstIndex, streams.vertexOffset, 0 );' not in body:
			raise AssertionError(f'{name} must draw from the place VK_Exec_CmdBindTriStreams gave')

	# The caster is culled before its geometry is resolved, which can stream it.
	staging = shadow[shadow.index('auto appendProjChain = [&]('):]
	if not 0 < staging.index('VK_ShadowMap_CasterOutsideCascade(') < staging.index('VK_Exec_ResolveTriGeometry('):
		raise AssertionError('projected casters must be culled before their geometry is resolved')

	for needle, ctx in (
		('VK_Exec_CmdBindDescriptorSetsStaticPrefix(', 'interactions use static-prefix descriptor cache'),
		('VK_Exec_ImageDescriptorMemoized(', 'interactions memoize material image descriptors'),
		('VK_Exec_StateCacheBeginLight();', 'interactions signal light-scope boundary'),
		('VK_Exec_CmdSetStencilOp(', 'stencil shadow pass routes stencil ops through state cache'),
	):
		if needle not in interactions:
			raise AssertionError(f'Missing {needle!r} ({ctx}) in vk_Interactions.cpp')

	# The chain's closing depth-bounds disable must reach the cache that its
	# per-surface enable went through; a raw disable leaves the cache believing
	# the test is on, so the next chain's and shadow pass's enable are skipped.
	# The chain walk and the clustered pass's leftovers share that ending.
	if interactions.count('VK_Inter_BeginChainDepthBounds( ') != 3 or interactions.count('VK_Inter_EndChainDepthBounds();') != 2:
		raise AssertionError('every walk that sets depth bounds up must end through VK_Inter_EndChainDepthBounds')
	chain_start = interactions.find('static void VK_Inter_EndChainDepthBounds( void ) {')
	chain_end = interactions.find('\n}\n', chain_start)
	if chain_start < 0 or chain_end < 0:
		raise AssertionError('VK_Inter_EndChainDepthBounds not found in vk_Interactions.cpp')
	chain = interactions[chain_start:chain_end]
	if 'vkCmdSetDepthBoundsTestEnable(' in chain:
		raise AssertionError('VK_Inter_EndChainDepthBounds must not bypass the state cache with a raw depth-bounds enable')
	if 'VK_Exec_CmdSetDepthBoundsTestEnable( interPass.cmd, VK_FALSE );' not in chain:
		raise AssertionError('VK_Inter_EndChainDepthBounds must disable depth bounds through VK_Exec_CmdSetDepthBoundsTestEnable')

	if 'VK_Exec_CmdSetFrontFace( cmd,' not in hooks:
		raise AssertionError('vkSurfaceWinding_t must route front face through VK_Exec_CmdSetFrontFace')

	for needle, ctx in (
		('static idCVar r_vkShadowComposeDirtyRect( "r_vkShadowComposeDirtyRect", "1",', 'r_vkShadowComposeDirtyRect defaults on'),
		('VK_ShadowMap_DestroyComposeTiles( deferDestroy );', 'compose tiles torn down with projected cache'),
		('VK_Exec_RefreshShadowMomentSets( vkShadow.composeTiles[ i ].sets );', 'compose tiles follow moment atlas'),
		('VK_ShadowMap_CopyDepthRects(', 'dirty-rect restore uses batched image copy'),
		('vkCmdSetScissor( cmd, 0, 1, &newCascadeRects[ c ] );', 'compose draw scissor matches recorded dirty rect'),
	):
		if needle not in shadow:
			raise AssertionError(f'Missing {needle!r} ({ctx}) in vk_ShadowMap.cpp')


def verify_recording_contracts() -> None:
	"""Rules of the parallel recording (VK-09) that no picture would show broken."""
	def body(path: str, signature: str) -> str:
		text = (ROOT / 'src/renderer/Vulkan' / path).read_text(encoding='utf-8')
		start = text.index(signature)
		return text[start:text.index('\n}\n', start)]

	def require(condition: bool, message: str) -> None:
		if not condition:
			raise AssertionError(message)

	# r_vkParallelRecord 0 has to reach every pass, the GPU-driven one included.
	flush = body('vk_ShadowMap.cpp', 'static void VK_ShadowMap_FlushProjectedSegmentParallel(')
	require('VK_Device_ParallelRecordActive()' in flush[flush.index('const bool useParallel ='):],
		'the projected caster flush must record inline while r_vkParallelRecord is 0')
	workers = body('VulkanDevice.cpp', 'int VK_Device_ParallelRecordMaxWorkers(')
	require('if ( !VK_Device_ParallelRecordActive() ) {\n\t\treturn 0;' in workers,
		'no pass gets workers while r_vkParallelRecord is 0')
	require('GetParallelWorkerCountForLane( JOB_LANE_FOREGROUND ) + 1' in workers,
		'a pass must not get more buckets than there are threads to record them')

	# Other threads read the counters, and a declined pass counts once.
	acquire = body('VulkanDevice.cpp', 'bool VK_Device_AcquireWorkerSecondaryCmds(')
	lock = acquire.index('std::lock_guard<std::mutex> lock( vkProfilerStatsMutex );')
	require('vkParallelStats.' not in acquire[:lock], 'recording counters must be written under their lock')
	require('fallbacksCapacity' not in acquire, 'the caller counts a capacity fallback, not the pool')
	for signature in ('void VK_Device_RecordParallelPassStats(', 'void VK_Device_RecordParallelPassTimes(',
			'void VK_Device_NoteParallelFallback('):
		note = body('VulkanDevice.cpp', signature)
		require(note.index('vkProfilerStatsMutex') < note.index('vkParallelStats.'), f'{signature} must take the lock first')

	# Interactions are captured per run of lights between two stencil lights.
	lights = body('vk_Interactions.cpp', 'void VK_Interactions_DrawLights(')
	require(lights.count('interPass.parallelCapture = captureLight( vLight );') == 2
		and 'interPass.parallelCapture = parallelInteractionsEnabled' not in lights,
		'every light must ask whether its run is long enough to be captured')

	# The prepass gate looks at the phase it is about to record.
	depth = body('vk_GuiExecutor.cpp', 'static bool VK_Exec_FillDepthPhaseParallel(')
	require('if ( phaseSurfs < minDraws ) {' in depth and 'numDrawSurfs < minDraws' not in depth,
		"the depth fill must compare the phase's own surfaces with the threshold")

	# A shared light block is only good while its slice of the ring is: every
	# place that rewinds the ring forgets it.
	executor = (ROOT / 'src/renderer/Vulkan/vk_GuiExecutor.cpp').read_text(encoding='utf-8')
	rewinds = re.findall(r'uniformRings\[[^\]]*\]\.cursor = [^;]*;\s*([^;]*;)', executor)
	require(len(rewinds) == 3 and all(line == 'vkExec.sharedUniformBytes = 0;' for line in rewinds),
		'a uniform ring rewind must drop the shared light block')

	# Materials without custom lighting never walk their stages for it, and no
	# draw takes the lock around the program names.
	single = body('vk_Interactions.cpp', 'static void VK_CreateSingleDrawInteractions(')
	require(single.count('HasActiveCustomGLSLLighting(') == 1 and '\t\tif ( hasCustomLighting ) {' in single,
		'the custom-lighting stage walk must be skipped for materials without any')
	for path in ('vk_Interactions.cpp', 'vk_GuiExecutor.cpp'):
		source = (ROOT / 'src/renderer/Vulkan' / path).read_text(encoding='utf-8')
		require('VK_MaterialPrograms_StageFamily( newStage )' in source and 'R_GetGLSLProgramFamily(' not in source,
			f'{path} must take the program family from the validated stage')


def main() -> None:
	verify_source_contracts()
	verify_recording_contracts()
	compiler = next((path for name in ('clang++', 'g++', 'c++') if (path := shutil.which(name))), None)
	if not compiler:
		raise RuntimeError('C++ compiler required')
	(ROOT / '.tmp').mkdir(exist_ok=True)
	with tempfile.TemporaryDirectory(prefix='vulkan-state-cache-', dir=ROOT / '.tmp') as folder:
		cpp = Path(folder) / 'state_cache_test.cpp'
		binary = Path(folder) / 'state_cache_test.exe'
		cpp.write_text(HARNESS, encoding='utf-8')
		subprocess.run([
			compiler, '-std=c++17', '-Wall', '-Wextra', '-Werror',
			'-I', str(ROOT / 'src/renderer/Vulkan'),
			str(cpp), '-o', str(binary)
		], check=True)
		subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
	main()
