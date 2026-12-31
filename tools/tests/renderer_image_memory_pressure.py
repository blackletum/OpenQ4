#!/usr/bin/env python3
"""Execute what happens to textures when memory runs out, around doubles of the device.

- A texture whose upload fails must give its storage back: with storage and no
  contents it counts as loaded and is sampled as undefined memory for the rest
  of the level.
- Textures kept from the previous level go before the new level loses detail.
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

from filesystem_case_segments import function_body

ROOT = Path(__file__).resolve().parents[2]

STAGING_SUPPORT = r'''
#undef NDEBUG
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
typedef unsigned long long VkDeviceSize;
typedef struct buffer_s *VkBuffer;
typedef struct allocation_s *VmaAllocation;
typedef int VkResult;
#define VK_NULL_HANDLE nullptr
enum { VK_SUCCESS = 0, VK_ERROR_OUT_OF_HOST_MEMORY = -1, VK_ERROR_OUT_OF_DEVICE_MEMORY = -2 };
enum { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 12, VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 1, VMA_MEMORY_USAGE_AUTO = 7,
	VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT = 2, VMA_ALLOCATION_CREATE_MAPPED_BIT = 4 };
struct VkBufferCreateInfo { int sType; VkDeviceSize size; int usage; };
struct VmaAllocationCreateInfo { int usage, flags; };
struct VmaAllocationInfo { void *pMappedData; };
struct { int value; int GetInteger() const { return value; } void SetInteger( int v ) { value = v; } } r_vkStagingFailureTest = { 0 };
struct { bool presentationBlocked; void *allocator; } vkCtx = { false, nullptr };
static VkDeviceSize ringFree = 64, heapFree = 1000, inFlight = 0;
static int waits = 0;
static char memory[ 4096 ];
static bool blockOnWait = false;
static void VK_Device_FlushUploadBatch() {}
static void VK_Device_WaitUploadBatch() { waits++; heapFree += inFlight; inFlight = 0; vkCtx.presentationBlocked |= blockOnWait; }
static bool VK_Device_AllocUploadStaging( VkDeviceSize bytes, VkDeviceSize, VkBuffer &buffer, VkDeviceSize &offset, void *&mapped ) {
	buffer = VK_NULL_HANDLE; offset = 0; mapped = nullptr;
	if ( bytes > ringFree ) return false;
	buffer = (VkBuffer)memory; offset = 16; mapped = memory + 16;
	return true;
}
static VkResult vmaCreateBuffer( void *, const VkBufferCreateInfo *bci, const VmaAllocationCreateInfo *, VkBuffer *buffer,
		VmaAllocation *allocation, VmaAllocationInfo *info ) {
	assert( bci->sType == VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO && bci->usage == VK_BUFFER_USAGE_TRANSFER_SRC_BIT );
	if ( bci->size > heapFree ) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	heapFree -= bci->size;
	*buffer = (VkBuffer)( memory + 1 ); *allocation = (VmaAllocation)( memory + 2 ); info->pMappedData = memory;
	return VK_SUCCESS;
}
'''

STAGING_CASES = r'''
int main() {
	VkBuffer buffer; VmaAllocation allocation; VkDeviceSize offset; void *mapped; VkResult result;
	const auto get = [&]( VkDeviceSize bytes ) {
		return VK_Image_AllocStaging( bytes, 16, buffer, allocation, offset, mapped, result );
	};
	// the ring first; its memory is never freed by the caller
	assert( get( 64 ) && allocation == nullptr && buffer != nullptr && offset == 16 && mapped == memory + 16 );
	assert( get( 500 ) && allocation != nullptr && offset == 0 && mapped == memory && waits == 0 );
	inFlight = 500;
	// recorded uploads give their buffers back, and the second attempt fits
	assert( get( 800 ) && allocation != nullptr && waits == 1 );
	heapFree = 0;
	// nothing to give back: fails after one wait, with nothing for the caller to free
	assert( !get( 800 ) && waits == 2 && buffer == nullptr && allocation == nullptr && result == VK_ERROR_OUT_OF_DEVICE_MEMORY );
	assert( get( 32 ) && waits == 2 );
	// the diagnostic fails exactly the attempts it was asked for
	r_vkStagingFailureTest.value = 3;
	assert( !get( 32 ) && r_vkStagingFailureTest.value == 1 && result == VK_ERROR_OUT_OF_HOST_MEMORY );
	assert( get( 32 ) && r_vkStagingFailureTest.value == 0 );
	// a device found lost while waiting is not tried again, though it would fit
	blockOnWait = true;
	inFlight = 1000;
	assert( !get( 800 ) && vkCtx.presentationBlocked && heapFree == 1000 && buffer == nullptr );
	std::puts( "Staging memory: ring, own buffer, one retry after recorded uploads give theirs back" );
}
'''

BUDGET_SUPPORT = r'''
#undef NDEBUG
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
typedef long long int64;
typedef unsigned long long VkDeviceSize;
template<class T> static T Min( T a, T b ) { return a < b ? a : b; }
template<class T> static T Max( T a, T b ) { return a > b ? a : b; }
enum { VK_MAX_MEMORY_HEAPS = 16, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT = 1 };
struct VkPhysicalDeviceMemoryProperties { uint32_t memoryHeapCount; struct { VkDeviceSize size; int flags; } memoryHeaps[ VK_MAX_MEMORY_HEAPS ]; };
struct VmaStatistics { uint32_t blockCount, allocationCount; VkDeviceSize blockBytes, allocationBytes; };
struct VmaBudget { VmaStatistics statistics; VkDeviceSize usage, budget; };
struct vkFormatInfo_t { int blockDim, bytesPerBlock; };
struct { bool initialized; void *allocator; } vkCtx = { true, &vkCtx };
struct { int value; int GetInteger() const { return value; } } r_vkTextureMemoryLimit = { 0 };
static VkPhysicalDeviceMemoryProperties heaps = { 2, { { 8ull << 30, 1 }, { 16ull << 30, 0 } } };
static VmaBudget now;
static void vmaGetMemoryProperties( void *, const VkPhysicalDeviceMemoryProperties **p ) { *p = &heaps; }
static void vmaGetHeapBudgets( void *, VmaBudget *budgets ) { budgets[ 0 ] = now; }
'''

BUDGET_CASES = r'''
int main() {
	const VkDeviceSize MiB = 1 << 20;
	const vkFormatInfo_t rgba = { 1, 4 };
	int grown = 0;
	int64 used = 0, limit = 0;
	const auto drop = [&]() { return VK_Image_BudgetDroppedLevels( rgba, 1024, 1024, 11, 1, grown ); };
	r_vkTextureMemoryLimit.value = 1024;
	// full blocks, and memory outside them: what the driver reports counts
	now = { { 10, 100, 900 * MiB, 900 * MiB }, 1000 * MiB, 7000 * MiB };
	assert( drop() == 2 && grown == 2 );
	assert( R_ImageVideoMemory( used, limit ) && used == (int64)( 1000 * MiB ) && limit == (int64)( 1024 * MiB ) );
	// game/building_b after game/convoy1: over the limit in blocks, a third of them free
	now = { { 88, 1964, 1162 * MiB, 768 * MiB }, 1272 * MiB, 7188 * MiB };
	assert( drop() == 1 && grown == 4 );	// 878 of 1024 MiB really used
	assert( R_ImageVideoMemory( used, limit ) && used == (int64)( 878 * MiB ) );
	r_vkTextureMemoryLimit.value = 1100;
	assert( drop() == 0 && grown == 4 );
	// without the cvar 90% of the driver's budget is the limit
	r_vkTextureMemoryLimit.value = 0;
	assert( drop() == 0 && grown == 0 );
	assert( R_ImageVideoMemory( used, limit ) && limit == (int64)( 7188 * MiB / 10 * 9 ) );
	// a driver that reports less than the blocks hold must not wrap around
	now = { { 1, 1, 500 * MiB, 0 }, 100 * MiB, 7000 * MiB };
	assert( drop() == 0 && R_ImageVideoMemory( used, limit ) && used == 0 );
	std::puts( "Texture memory limit: free space in held memory blocks is not counted as used" );
}
'''

RETENTION_SUPPORT = r'''
#undef NDEBUG
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
typedef long long int64;
template<class T> static T Max( T a, T b ) { return a > b ? a : b; }
static const int MAX_RESIDENT_IMAGES_WITH_LRU = 3328;
struct { bool isPersistant = false; } defaultOpts;
struct idImage {
	bool loaded = true, retainedInLru = false, levelLoadReferenced = false, referencedOutsideLevelLoad = false;
	void *generatorFunction = nullptr;
	uint64_t lruTransitionSeq = 0;
	int64 bytes = 0;
	bool IsLoaded() const { return loaded; }
	int64 StorageSize() const { return loaded ? bytes : 0; }
	const decltype( defaultOpts ) &GetOpts() const { return defaultOpts; }
	void ClearResidencyTracking() { retainedInLru = false; }
	void PurgeImage() { loaded = false; }
};
template<class T> struct idList {
	std::vector<T> items;
	int Num() const { return (int)items.size(); }
	void Append( const T &item ) { items.push_back( item ); }
	T &operator[]( int i ) { return items[ i ]; }
	T *Ptr() { return items.data(); }
};
static bool knowsMemory = true;
static int64 usedNow = 0, limitNow = 0, lruBudget = 0;
static int reclaims = 0, scans = 0, limitCvar = 0;
static bool R_ImageVideoMemory( int64 &used, int64 &limit ) { used = usedNow; limit = limitNow; return knowsMemory; }
static bool R_ImageReclaimVideoMemory() { reclaims++; return true; }
static int64 R_TextureLruBudgetBytes() { return lruBudget; }
static void R_RenderThread_Sync( const char * ) { scans++; }
struct { int GetCVarInteger( const char * ) { return limitCvar; } } cvarDouble, *cvarSystem = &cvarDouble;
struct { void Printf( const char *, ... ) {} void DPrintf( const char *, ... ) {} } commonDouble, *common = &commonDouble;
struct idImageManager {
	idList<idImage *> images;
	bool retainedImagesExist = false;
	int64 textureLruEvictions = 0, texturePeakResidentBytes = 0;
	int currentLevelTextureLruHits = 0, pendingLoads = 0;
	int CountPendingLevelLoads() const { return pendingLoads; }
	int EvictRetainedLruImages( const char *reason );
	void EnforceTextureLruBudget( bool beforeLevelLoad );
};
'''

RETENTION_CASES = r'''
int main() {
	const int64 MiB = 1 << 20;
	idImage kept[ 4 ], shared, level;
	idImageManager manager;
	const auto reset = [&]() {
		manager.images.items.clear();
		for ( int i = 0; i < 4; i++ ) {
			kept[ i ] = idImage();
			kept[ i ].bytes = 10 * MiB; kept[ i ].retainedInLru = true; kept[ i ].lruTransitionSeq = 4 - i;	// the last is the oldest
			manager.images.Append( &kept[ i ] );
		}
		shared = idImage(); shared.bytes = 10 * MiB; shared.retainedInLru = shared.levelLoadReferenced = true;
		level = idImage(); level.loaded = false; level.levelLoadReferenced = true;
		manager.images.Append( &shared ); manager.images.Append( &level ); manager.images.Append( nullptr );
		manager.retainedImagesExist = true; manager.pendingLoads = 1; reclaims = 0;
	};
	const auto residentKept = [&]() { int n = 0; for ( const idImage &i : kept ) n += i.loaded; return n; };
	lruBudget = 1000 * MiB;
	// room left: every kept texture stays
	reset(); usedNow = 500 * MiB; limitNow = 1000 * MiB;
	manager.EnforceTextureLruBudget( true );
	assert( residentKept() == 4 && reclaims == 0 );
	// without r_vkTextureMemoryLimit the driver's budget counts, everything in video memory included
	reset(); usedNow = 1015 * MiB;
	manager.EnforceTextureLruBudget( true );
	assert( residentKept() == 2 && kept[ 0 ].loaded && kept[ 1 ].loaded && reclaims == 1 );	// oldest first
	assert( shared.loaded );
	// after the load it only keeps the pool to its size
	reset(); usedNow = 500 * MiB; lruBudget = 25 * MiB;
	manager.EnforceTextureLruBudget( false );
	assert( residentKept() == 2 && reclaims == 0 );
	// OpenGL says nothing about its memory: the cvar and the sizes of the textures, as before
	reset(); knowsMemory = false; lruBudget = 1000 * MiB; limitCvar = 0; usedNow = 5000 * MiB;
	manager.EnforceTextureLruBudget( true );
	assert( residentKept() == 4 );
	limitCvar = 40;
	manager.EnforceTextureLruBudget( true );
	assert( residentKept() == 2 );		// 10 shared + 20 kept + 0.25 to come
	knowsMemory = true;
	// a failed allocation takes them all, but nothing the level uses, and asks only once
	reset();
	assert( manager.EvictRetainedLruImages( "test" ) == 4 && residentKept() == 0 && shared.loaded );
	scans = 0;
	for ( int i = 0; i < 1000; i++ ) assert( manager.EvictRetainedLruImages( "test" ) == 0 );
	assert( scans == 0 );
	std::puts( "Texture retention: the driver's limit, oldest first, all of it before the new level loses detail" );
}
'''


def run(directory: Path, name: str, source: str) -> None:
    compiler = next((path for candidate in ("clang++", "g++", "c++") if (path := shutil.which(candidate))), None)
    if compiler is None:
        raise RuntimeError("a C++ compiler is required")
    cpp, binary = directory / f"{name}.cpp", directory / f"{name}.exe"
    cpp.write_text(source, encoding="utf-8")
    subprocess.run([compiler, "-std=c++20", str(cpp), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)


def order(text: str, *needles: str) -> None:
    position = -1
    for needle in needles:
        found = text.find(needle, position + 1)
        if found < 0:
            raise AssertionError(f"missing or out of order: {needle!r}")
        position = found


def check_uploads(vulkan: str) -> None:
    """Every early return of an upload that reached the device marks the image."""
    single = function_body(vulkan, "void idImage::SubImageUpload(")
    whole = function_body(vulkan, "void idImage::UploadWholeImage(")
    assert single.count("VK_Image_NoteFailedUpload( entry );") == 3, "staging, flush and recording of one level"
    assert whole.count("VK_Image_NoteFailedUpload( entry );") == 2, "flush and recording of a whole image"
    # a whole image that finds no staging memory goes level by level
    order(whole, "if ( !VK_Image_AllocStaging(", "fallbackPerMip();", "return;", "renderImageOperation_t firstOp(")
    for body in (single, whole):
        assert "vmaCreateBuffer" not in body, "uploads share one staging allocator"
    note = function_body(vulkan, "static void VK_Image_NoteFailedUpload(")
    assert "!vkCtx.presentationBlocked" in note, "a device that waits for its restart keeps its images for the restart"
    load = function_body((ROOT / "src/renderer/Image_load.cpp").read_text(encoding="utf-8"), "void idImage::ActuallyLoadImage(")
    order(load, "if ( image->UploadFailed() ) {", "image->PurgeImage();", "if ( scratchImage ) {", "UploadWholeImage( im );")


def check_allocation(vulkan: str) -> None:
    alloc = function_body(vulkan, "void idImage::AllocImage( void )")
    order(alloc,
          "VK_Image_BudgetDroppedLevels(", "if ( droppedLevels > 0 && VK_Image_ReleaseRetained(", "VK_Image_BudgetDroppedLevels(",
          "int slot = VK_Image_AllocSlot();", "EvictRetainedLruImages(", "slot = VK_Image_AllocSlot();",
          "vmaCreateImage(", "VK_Image_ReleaseRetained(", "continue;", "droppedLevels++;")
    reclaim = function_body(vulkan, "bool R_ImageReclaimVideoMemory( void )")
    # inside a frame its commands may still read what was purged
    order(reclaim, "VK_GuiExecutor_FrameIsOpen()", "return false;", "VK_Device_WaitIdleForTiming();", "VK_Device_FlushDeferredDestroys( i );")
    # a freed slot of either kind ends the refusal of a full table
    for signature in ("static void VK_Image_EvictSplitResizeSlot(", "void idImage::PurgeImage( void )"):
        order(function_body(vulkan, signature), "VK_Image_FreeSlot( ", "vkImageTableWarned = false;")
    assert "memset( &entry, 0, sizeof( entry ) );" in function_body(vulkan, "static void VK_Image_FreeSlot(")


def main() -> None:
    vulkan = (ROOT / "src/renderer/Vulkan/vk_Image.cpp").read_text(encoding="utf-8")
    manager = (ROOT / "src/renderer/ImageManager.cpp").read_text(encoding="utf-8")
    check_uploads(vulkan)
    check_allocation(vulkan)
    scratch = ROOT / ".tmp/renderer-image-memory-pressure"
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as directory:
        run(Path(directory), "staging", STAGING_SUPPORT
            + function_body(vulkan, "static bool VK_Image_AllocStaging(") + STAGING_CASES)
        run(Path(directory), "budget", BUDGET_SUPPORT + "\n".join(
            function_body(vulkan, signature) for signature in (
                "static VkDeviceSize VK_Image_EstimateBytes(",
                "static int VK_Image_ChooseDroppedLevels(",
                "static bool VK_Image_DeviceLocalBudget(",
                "bool R_ImageVideoMemory(",
                "static int VK_Image_BudgetDroppedLevels(")) + BUDGET_CASES)
        run(Path(directory), "retention", RETENTION_SUPPORT + "\n".join(
            function_body(manager, signature) for signature in (
                "static int64 R_TextureVramLimitBytes()",
                "static int64 R_TextureVramUsedBytes(",
                "int idImageManager::EvictRetainedLruImages(",
                "void idImageManager::EnforceTextureLruBudget(")) + RETENTION_CASES)


if __name__ == "__main__":
    main()
