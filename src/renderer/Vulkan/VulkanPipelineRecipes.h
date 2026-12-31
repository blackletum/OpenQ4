// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#ifndef __VULKANPIPELINERECIPES_H__
#define __VULKANPIPELINERECIPES_H__

/*
===============================================================================

	The pipelines earlier launches built, so that the next one can build them
	before they are drawn (r_vkPipelineReplay)

	The pipeline cache makes a known pipeline cheap only while the driver
	accepts it. After a driver update, or on a new installation of one, every
	pipeline is compiled again in the frame that first draws it. A recipe is
	what one graphics pipeline was made from, with its shaders and its layout
	named by a hash of their contents: one whose shader changed names nothing
	that exists, and is skipped.

	Nothing here calls Vulkan, prints or opens a file, so the native test
	(tools/tests/native/VulkanPipelineRecipesTest.cpp) covers all of it.

===============================================================================
*/

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <vector>

static const int VK_RECIPE_MAX_COLORS = 5;
static const int VK_RECIPE_MAX_BINDINGS = 2;
static const int VK_RECIPE_MAX_ATTRIBUTES = 8;
static const int VK_RECIPE_MAX_CONSTANTS = 4;

enum {
	VK_RECIPE_DEPTH_ONLY = 1 << 0,
	VK_RECIPE_NO_COLOR_WRITE = 1 << 1,
	VK_RECIPE_DEPTH_CLAMP = 1 << 2,
	VK_RECIPE_ALPHA_TO_COVERAGE = 1 << 3,
	VK_RECIPE_LOWER_ORIGIN = 1 << 4,
	VK_RECIPE_PREMULTIPLIED = 1 << 5,
	VK_RECIPE_HDR_ACCUMULATION = 1 << 6
};

// Only 32 and 64 bit members in an order without padding: recipes are compared
// and stored as bytes. Unused array entries stay zero.
struct vkPipelineRecipe_t {
	uint64_t	vertexShader;
	uint64_t	fragmentShader;
	uint64_t	layout;
	uint32_t	flags;
	int32_t		blendBits;
	uint32_t	topology;
	uint32_t	polygonMode;
	uint32_t	colorCount;
	uint32_t	colorFormats[ VK_RECIPE_MAX_COLORS ];
	uint32_t	depthFormat;
	uint32_t	stencilFormat;
	uint32_t	samples;
	uint32_t	bindingCount;
	uint32_t	bindings[ VK_RECIPE_MAX_BINDINGS ][ 3 ];		// binding, stride, input rate
	uint32_t	attributeCount;
	uint32_t	attributes[ VK_RECIPE_MAX_ATTRIBUTES ][ 4 ];	// location, binding, format, offset
	uint32_t	constantCount;
	int32_t		constants[ VK_RECIPE_MAX_CONSTANTS ];
};
static_assert( sizeof( vkPipelineRecipe_t ) == 3 * 8 + 58 * 4, "a recipe must hold no padding" );

inline uint64_t VK_RecipeHash( const void *data, size_t bytes, uint64_t hash = 14695981039346656037ull ) {
	const unsigned char *at = static_cast<const unsigned char *>( data );
	for ( size_t i = 0; i < bytes; ++i ) {
		hash = ( hash ^ at[ i ] ) * 1099511628211ull;
	}
	return hash;
}

class vkPipelineRecipeList_t {
public:
	static const uint32_t	MAGIC = 0x52505156u;	// "VQPR"
	static const uint32_t	VERSION = 1u;
	static const size_t		MAX_RECIPES = 512;

	// Notes that a frame built this pipeline. True if the list changed. When it
	// is full, one this launch has not used makes room.
	bool Add( const vkPipelineRecipe_t &recipe ) {
		size_t unused = entries.size();
		for ( size_t i = 0; i < entries.size(); ++i ) {
			if ( memcmp( &entries[ i ].recipe, &recipe, sizeof( recipe ) ) == 0 ) {
				entries[ i ].used = true;
				return false;
			}
			if ( !entries[ i ].used && unused == entries.size() ) {
				unused = i;
			}
		}
		const entry_t added = { recipe, true };
		if ( entries.size() < MAX_RECIPES ) {
			entries.push_back( added );
			return true;
		}
		if ( unused == entries.size() ) {
			return false;
		}
		entries[ unused ] = added;
		return true;
	}

	size_t Num( void ) const { return entries.size(); }
	const vkPipelineRecipe_t &operator[]( size_t index ) const { return entries[ index ].recipe; }
	void Clear( void ) { entries.clear(); }

	// device names the GPU: another one may not draw to the same formats.
	std::vector<unsigned char> Write( uint64_t device ) const {
		header_t header = {};
		header.magic = MAGIC;
		header.version = VERSION;
		header.recipeBytes = static_cast<uint32_t>( sizeof( vkPipelineRecipe_t ) );
		header.count = static_cast<uint32_t>( entries.size() );
		header.device = device;
		std::vector<unsigned char> out( sizeof( header ) + entries.size() * sizeof( vkPipelineRecipe_t ) );
		for ( size_t i = 0; i < entries.size(); ++i ) {
			memcpy( &out[ sizeof( header ) + i * sizeof( vkPipelineRecipe_t ) ], &entries[ i ].recipe, sizeof( vkPipelineRecipe_t ) );
		}
		header.checksum = VK_RecipeHash( out.data() + sizeof( header ), out.size() - sizeof( header ), device );
		memcpy( out.data(), &header, sizeof( header ) );
		return out;
	}

	// Takes a stored list whole or not at all: a file cut short, changed or
	// made for another GPU or version leaves the list empty.
	bool Read( const void *data, size_t bytes, uint64_t device ) {
		entries.clear();
		header_t header;
		if ( data == NULL || bytes < sizeof( header ) ) {
			return false;
		}
		memcpy( &header, data, sizeof( header ) );
		const unsigned char *body = static_cast<const unsigned char *>( data ) + sizeof( header );
		if ( header.magic != MAGIC || header.version != VERSION || header.recipeBytes != sizeof( vkPipelineRecipe_t )
				|| header.count > MAX_RECIPES || header.device != device
				|| bytes != sizeof( header ) + header.count * sizeof( vkPipelineRecipe_t )
				|| header.checksum != VK_RecipeHash( body, bytes - sizeof( header ), device ) ) {
			return false;
		}
		for ( uint32_t i = 0; i < header.count; ++i ) {
			entry_t entry = {};
			memcpy( &entry.recipe, body + i * sizeof( vkPipelineRecipe_t ), sizeof( vkPipelineRecipe_t ) );
			if ( entry.recipe.colorCount > static_cast<uint32_t>( VK_RECIPE_MAX_COLORS )
					|| entry.recipe.bindingCount > static_cast<uint32_t>( VK_RECIPE_MAX_BINDINGS )
					|| entry.recipe.attributeCount > static_cast<uint32_t>( VK_RECIPE_MAX_ATTRIBUTES )
					|| entry.recipe.constantCount > static_cast<uint32_t>( VK_RECIPE_MAX_CONSTANTS ) ) {
				entries.clear();
				return false;
			}
			entries.push_back( entry );
		}
		return true;
	}

private:
	struct header_t {
		uint32_t	magic;
		uint32_t	version;
		uint32_t	recipeBytes;
		uint32_t	count;
		uint64_t	device;
		uint64_t	checksum;
	};
	struct entry_t {
		vkPipelineRecipe_t	recipe;
		bool				used;		// built by this launch, not only read from the file
	};
	std::vector<entry_t>	entries;
};

#endif /* !__VULKANPIPELINERECIPES_H__ */
