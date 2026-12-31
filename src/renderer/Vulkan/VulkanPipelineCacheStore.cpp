// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.

#include "VulkanPipelineCacheStore.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined( _WIN32 )
#include <io.h>
#else
#include <unistd.h>
#endif

static std::thread vkCacheWriter;
static std::atomic<bool> vkCacheWriterDone{ false };
static bool vkCacheWriterStarted = false;				// main thread
static vkPipelineCacheWrite_t vkCacheWriterResult = {};	// the writer's until done
static size_t vkPersistedBytes = 0;						// the writer's while one runs
static uint64_t vkPersistedHash = 0;

// FNV-1a over eight bytes at a time; it only has to notice a changed cache.
static uint64_t VK_PipelineCacheStore_Hash( const void *blob, size_t bytes ) {
	const unsigned char *data = static_cast<const unsigned char *>( blob );
	uint64_t hash = 1469598103934665603ull;
	size_t i = 0;
	for ( ; i + 8 <= bytes; i += 8 ) {
		uint64_t word = 0;
		for ( int b = 0; b < 8; ++b ) {
			word |= static_cast<uint64_t>( data[ i + b ] ) << ( b * 8 );
		}
		hash = ( hash ^ word ) * 1099511628211ull;
		hash ^= hash >> 32;
	}
	for ( ; i < bytes; ++i ) {
		hash = ( hash ^ data[ i ] ) * 1099511628211ull;
	}
	return hash;
}

void VK_PipelineCacheStore_SetPersisted( const void *blob, size_t bytes ) {
	vkPersistedBytes = blob != NULL ? bytes : 0;
	vkPersistedHash = blob != NULL ? VK_PipelineCacheStore_Hash( blob, bytes ) : 0;
}

bool VK_PipelineCacheStore_IsPersisted( const void *blob, size_t bytes ) {
	return bytes != 0 && bytes == vkPersistedBytes && VK_PipelineCacheStore_Hash( blob, bytes ) == vkPersistedHash;
}

static bool VK_PipelineCacheStore_WriteFile( const std::string &stagedPath, const std::string &finalPath,
		const std::vector<unsigned char> &blob ) {
	std::error_code error;
	const std::filesystem::path staged( stagedPath );
	std::filesystem::create_directories( staged.parent_path(), error );
	FILE *file = fopen( stagedPath.c_str(), "wb" );
	if ( file == NULL ) {
		return false;
	}
	// On disk before the rename: the loader checks a blob's header only, so a
	// power cut must not leave a short file under the final name.
	bool written = fwrite( blob.data(), 1, blob.size(), file ) == blob.size() && fflush( file ) == 0;
#if defined( _WIN32 )
	written = written && _commit( _fileno( file ) ) == 0;
#else
	written = written && fsync( fileno( file ) ) == 0;
#endif
	written = fclose( file ) == 0 && written;
	if ( written ) {
		std::filesystem::rename( staged, std::filesystem::path( finalPath ), error );
		written = !error;
	}
	if ( !written ) {
		std::filesystem::remove( staged, error );
	}
	return written;
}

static void VK_PipelineCacheStore_ReadAndWrite( VkDevice device, VkPipelineCache cache,
		const std::string &stagedPath, const std::string &finalPath, size_t minBytes, size_t maxBytes ) {
	std::vector<unsigned char> blob;
	VkResult read = VK_INCOMPLETE;
	// Frames may add pipelines between the two queries, so leave room and retry.
	for ( int attempt = 0; attempt < 4 && read == VK_INCOMPLETE; ++attempt ) {
		size_t bytes = 0;
		read = vkGetPipelineCacheData( device, cache, &bytes, NULL );
		if ( read != VK_SUCCESS || bytes >= maxBytes ) {
			break;
		}
		bytes += 65536;
		blob.resize( bytes );
		read = vkGetPipelineCacheData( device, cache, &bytes, blob.data() );
		blob.resize( bytes );
	}
	if ( read == VK_SUCCESS && blob.size() >= minBytes && blob.size() < maxBytes ) {
		vkCacheWriterResult.bytes = blob.size();
		if ( VK_PipelineCacheStore_IsPersisted( blob.data(), blob.size() ) ) {
			vkCacheWriterResult.outcome = VK_PIPELINE_CACHE_WRITE_UNCHANGED;
		} else if ( VK_PipelineCacheStore_WriteFile( stagedPath, finalPath, blob ) ) {
			VK_PipelineCacheStore_SetPersisted( blob.data(), blob.size() );
			vkCacheWriterResult.outcome = VK_PIPELINE_CACHE_WRITE_DONE;
		}
	}
}

static void VK_PipelineCacheStore_Write( VkDevice device, VkPipelineCache cache,
		std::string stagedPath, std::string finalPath, size_t minBytes, size_t maxBytes ) {
	const auto begin = std::chrono::steady_clock::now();
	vkCacheWriterResult = vkPipelineCacheWrite_t();
	vkCacheWriterResult.outcome = VK_PIPELINE_CACHE_WRITE_FAILED;
	try {
		VK_PipelineCacheStore_ReadAndWrite( device, cache, stagedPath, finalPath, minBytes, maxBytes );
	} catch ( const std::exception & ) {
		// no memory for the blob, or a path the C++ library cannot convert:
		// a lost write, never a lost game
		vkCacheWriterResult.outcome = VK_PIPELINE_CACHE_WRITE_FAILED;
	}
	vkCacheWriterResult.milliseconds = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - begin ).count();
	vkCacheWriterDone.store( true, std::memory_order_release );
}

bool VK_PipelineCacheStore_Begin( VkDevice device, VkPipelineCache cache,
		const char *stagedPath, const char *finalPath, size_t minBytes, size_t maxBytes ) {
	if ( vkCacheWriterStarted || device == VK_NULL_HANDLE || cache == VK_NULL_HANDLE
			|| stagedPath == NULL || finalPath == NULL ) {
		return false;
	}
	vkCacheWriterDone.store( false, std::memory_order_relaxed );
	try {
		vkCacheWriter = std::thread( VK_PipelineCacheStore_Write, device, cache,
			std::string( stagedPath ), std::string( finalPath ), minBytes, maxBytes );
	} catch ( const std::system_error & ) {
		return false;	// no thread to be had: the next level load writes the cache
	}
	vkCacheWriterStarted = true;
	return true;
}

bool VK_PipelineCacheStore_Busy( void ) {
	return vkCacheWriterStarted;
}

bool VK_PipelineCacheStore_Finish( bool wait, vkPipelineCacheWrite_t &result ) {
	if ( !vkCacheWriterStarted || ( !wait && !vkCacheWriterDone.load( std::memory_order_acquire ) ) ) {
		return false;
	}
	vkCacheWriter.join();
	vkCacheWriterStarted = false;
	result = vkCacheWriterResult;
	return true;
}
