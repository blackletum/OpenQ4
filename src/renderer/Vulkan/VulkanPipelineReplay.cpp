// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.

#include "../tr_local.h"
#include "VulkanPipelineReplay.h"

#include <mutex>
#include <unordered_map>

// Some sixty places create shader modules and thirty create layouts. Rather
// than have each of them name what it made, volk's function pointers lead here
// and on to the driver.
static PFN_vkCreateShaderModule			replayCreateShaderModule;
static PFN_vkDestroyShaderModule		replayDestroyShaderModule;
static PFN_vkCreateDescriptorSetLayout	replayCreateDescriptorSetLayout;
static PFN_vkCreatePipelineLayout		replayCreatePipelineLayout;
static PFN_vkDestroyPipelineLayout		replayDestroyPipelineLayout;

// Handle to content hash, 0 for contents a hash cannot name.
typedef std::unordered_map<uint64_t, uint64_t> replayNames_t;

static std::mutex				replayMutex;	// the warm-up worker creates modules too
static replayNames_t			replayModules;
static replayNames_t			replaySetLayouts;
static replayNames_t			replayPipelineLayouts;
static vkPipelineRecipeList_t	replayList;
static bool						replayListChanged = false;
static uint64_t					replayDevice = 0;

// Non-dispatchable handles are pointers on 64-bit platforms, integers elsewhere.
template<class handle_t>
static uint64_t VK_Replay_Key( handle_t handle ) {
	return (uint64_t)handle;
}

template<class handle_t>
static handle_t VK_Replay_Handle( uint64_t key ) {
	return (handle_t)key;
}

static uint64_t VK_Replay_NameOf( const replayNames_t &names, uint64_t key ) {
	const auto found = names.find( key );
	return found != names.end() ? found->second : 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL VK_Replay_CreateShaderModule( VkDevice device,
		const VkShaderModuleCreateInfo *info, const VkAllocationCallbacks *callbacks, VkShaderModule *module ) {
	const VkResult result = replayCreateShaderModule( device, info, callbacks, module );
	if ( result == VK_SUCCESS ) {
		const uint64_t name = VK_RecipeHash( info->pCode, info->codeSize );
		std::lock_guard<std::mutex> lock( replayMutex );
		replayModules[ VK_Replay_Key( *module ) ] = name;
	}
	return result;
}

static VKAPI_ATTR void VKAPI_CALL VK_Replay_DestroyShaderModule( VkDevice device,
		VkShaderModule module, const VkAllocationCallbacks *callbacks ) {
	{
		std::lock_guard<std::mutex> lock( replayMutex );
		replayModules.erase( VK_Replay_Key( module ) );
	}
	replayDestroyShaderModule( device, module, callbacks );
}

static uint64_t VK_Replay_NameSetLayout( const VkDescriptorSetLayoutCreateInfo &info ) {
	uint64_t name = VK_RecipeHash( &info.flags, sizeof( info.flags ) );
	for ( uint32_t i = 0; i < info.bindingCount; ++i ) {
		const VkDescriptorSetLayoutBinding &binding = info.pBindings[ i ];
		if ( binding.pImmutableSamplers != NULL ) {
			return 0;
		}
		const uint32_t fields[ 4 ] = { binding.binding, static_cast<uint32_t>( binding.descriptorType ),
			binding.descriptorCount, binding.stageFlags };
		name = VK_RecipeHash( fields, sizeof( fields ), name );
	}
	for ( const VkBaseInStructure *next = static_cast<const VkBaseInStructure *>( info.pNext ); next != NULL; next = next->pNext ) {
		if ( next->sType != VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO ) {
			return 0;
		}
		const VkDescriptorSetLayoutBindingFlagsCreateInfo &flags = *reinterpret_cast<const VkDescriptorSetLayoutBindingFlagsCreateInfo *>( next );
		name = VK_RecipeHash( flags.pBindingFlags, flags.bindingCount * sizeof( flags.pBindingFlags[ 0 ] ), name );
	}
	return name;
}

static VKAPI_ATTR VkResult VKAPI_CALL VK_Replay_CreateDescriptorSetLayout( VkDevice device,
		const VkDescriptorSetLayoutCreateInfo *info, const VkAllocationCallbacks *callbacks, VkDescriptorSetLayout *layout ) {
	const VkResult result = replayCreateDescriptorSetLayout( device, info, callbacks, layout );
	if ( result == VK_SUCCESS ) {
		const uint64_t name = VK_Replay_NameSetLayout( *info );
		std::lock_guard<std::mutex> lock( replayMutex );
		replaySetLayouts[ VK_Replay_Key( *layout ) ] = name;
	}
	return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL VK_Replay_CreatePipelineLayout( VkDevice device,
		const VkPipelineLayoutCreateInfo *info, const VkAllocationCallbacks *callbacks, VkPipelineLayout *layout ) {
	const VkResult result = replayCreatePipelineLayout( device, info, callbacks, layout );
	if ( result == VK_SUCCESS ) {
		uint64_t name = VK_RecipeHash( &info->flags, sizeof( info->flags ) );
		name = VK_RecipeHash( info->pPushConstantRanges, info->pushConstantRangeCount * sizeof( VkPushConstantRange ), name );
		std::lock_guard<std::mutex> lock( replayMutex );
		for ( uint32_t i = 0; i < info->setLayoutCount; ++i ) {
			const uint64_t setName = VK_Replay_NameOf( replaySetLayouts, VK_Replay_Key( info->pSetLayouts[ i ] ) );
			name = setName != 0 && name != 0 ? VK_RecipeHash( &setName, sizeof( setName ), name ) : 0;
		}
		replayPipelineLayouts[ VK_Replay_Key( *layout ) ] = info->pNext == NULL ? name : 0;
	}
	return result;
}

static VKAPI_ATTR void VKAPI_CALL VK_Replay_DestroyPipelineLayout( VkDevice device,
		VkPipelineLayout layout, const VkAllocationCallbacks *callbacks ) {
	{
		std::lock_guard<std::mutex> lock( replayMutex );
		replayPipelineLayouts.erase( VK_Replay_Key( layout ) );
	}
	replayDestroyPipelineLayout( device, layout, callbacks );
}

void VK_PipelineReplay_Attach( uint64_t device ) {
	{
		// a new device: volk just loaded its own functions again
		std::lock_guard<std::mutex> lock( replayMutex );
		replayModules.clear();
		replaySetLayouts.clear();
		replayPipelineLayouts.clear();
		replayDevice = device;
	}
	replayCreateShaderModule = vkCreateShaderModule;
	replayDestroyShaderModule = vkDestroyShaderModule;
	replayCreateDescriptorSetLayout = vkCreateDescriptorSetLayout;
	replayCreatePipelineLayout = vkCreatePipelineLayout;
	replayDestroyPipelineLayout = vkDestroyPipelineLayout;
	vkCreateShaderModule = VK_Replay_CreateShaderModule;
	vkDestroyShaderModule = VK_Replay_DestroyShaderModule;
	vkCreateDescriptorSetLayout = VK_Replay_CreateDescriptorSetLayout;
	vkCreatePipelineLayout = VK_Replay_CreatePipelineLayout;
	vkDestroyPipelineLayout = VK_Replay_DestroyPipelineLayout;
}

// Like the pipeline cache, read from the save path only, never from a PK4.
void VK_PipelineReplay_Load( const char *relativePath ) {
	std::vector<unsigned char> data;
	const char *osPath = fileSystem->RelativePathToOSPath( relativePath, "fs_savepath" );
	idFile *file = osPath != NULL ? fileSystem->OpenExplicitFileRead( osPath ) : NULL;
	if ( file != NULL ) {
		const int length = file->Length();
		if ( length > 0 && length < ( 1 << 20 ) ) {
			data.resize( length );
			if ( file->Read( data.data(), length ) != length ) {
				data.clear();
			}
		}
		fileSystem->CloseFile( file );
	}
	std::lock_guard<std::mutex> lock( replayMutex );
	replayListChanged = false;
	(void)replayList.Read( data.data(), data.size(), replayDevice );
}

void VK_PipelineReplay_Save( const char *relativePath ) {
	std::vector<unsigned char> data;
	{
		std::lock_guard<std::mutex> lock( replayMutex );
		if ( !replayListChanged ) {
			return;
		}
		replayListChanged = false;
		data = replayList.Write( replayDevice );
	}
	// no staging: a file cut short fails its checksum and is not used
	(void)fileSystem->WriteFile( relativePath, data.data(), static_cast<int>( data.size() ), "fs_savepath" );
}

void VK_PipelineReplay_Note( VkShaderModule vertModule, VkShaderModule fragModule,
		VkPipelineLayout layout, vkPipelineRecipe_t &recipe ) {
	std::lock_guard<std::mutex> lock( replayMutex );
	recipe.vertexShader = VK_Replay_NameOf( replayModules, VK_Replay_Key( vertModule ) );
	recipe.fragmentShader = VK_Replay_NameOf( replayModules, VK_Replay_Key( fragModule ) );
	recipe.layout = VK_Replay_NameOf( replayPipelineLayouts, VK_Replay_Key( layout ) );
	if ( recipe.vertexShader != 0 && recipe.fragmentShader != 0 && recipe.layout != 0 && replayList.Add( recipe ) ) {
		replayListChanged = true;
	}
}

static replayNames_t VK_Replay_Reverse( const replayNames_t &names ) {
	replayNames_t handles;
	for ( const auto &entry : names ) {
		handles[ entry.second ] = entry.first;
	}
	return handles;
}

void VK_PipelineReplay_Resolve( std::vector<vkPipelineReplayItem_t> &items, int &unresolved ) {
	items.clear();
	unresolved = 0;
	std::lock_guard<std::mutex> lock( replayMutex );
	const replayNames_t modules = VK_Replay_Reverse( replayModules );
	const replayNames_t layouts = VK_Replay_Reverse( replayPipelineLayouts );
	for ( size_t i = 0; i < replayList.Num(); ++i ) {
		const vkPipelineRecipe_t &recipe = replayList[ i ];
		const uint64_t vert = VK_Replay_NameOf( modules, recipe.vertexShader );
		const uint64_t frag = VK_Replay_NameOf( modules, recipe.fragmentShader );
		const uint64_t layout = VK_Replay_NameOf( layouts, recipe.layout );
		if ( vert == 0 || frag == 0 || layout == 0 ) {
			unresolved++;
			continue;
		}
		vkPipelineReplayItem_t item;
		item.recipe = recipe;
		item.vertModule = VK_Replay_Handle<VkShaderModule>( vert );
		item.fragModule = VK_Replay_Handle<VkShaderModule>( frag );
		item.layout = VK_Replay_Handle<VkPipelineLayout>( layout );
		items.push_back( item );
	}
}
