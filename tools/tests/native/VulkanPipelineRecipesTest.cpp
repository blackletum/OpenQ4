// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#include "src/renderer/Vulkan/VulkanPipelineRecipes.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::exit(1); } } while (0)

static vkPipelineRecipe_t Recipe(int n) {
	vkPipelineRecipe_t r;
	std::memset(&r,0,sizeof(r));
	r.vertexShader = 100+n; r.fragmentShader = 200; r.layout = 300;
	r.colorCount = 1; r.colorFormats[0] = 44; r.samples = 1; r.bindingCount = 1; r.attributeCount = 3;
	return r;
}

static void TestAdd() {
	vkPipelineRecipeList_t list;
	CHECK(list.Add(Recipe(1)) && !list.Add(Recipe(1)) && list.Num() == 1);
	// Any difference makes another pipeline.
	vkPipelineRecipe_t other = Recipe(1); other.samples = 4;
	CHECK(list.Add(other) && list.Num() == 2 && list[1].samples == 4);
	other.constantCount = 1; other.constants[0] = -1;
	CHECK(list.Add(other) && list.Num() == 3);
}

static void TestFull() {
	const int cap = int(vkPipelineRecipeList_t::MAX_RECIPES);
	vkPipelineRecipeList_t old;
	for (int i=0; i<cap; ++i) CHECK(old.Add(Recipe(i)));
	// All of them built by this launch: a new one has no place.
	CHECK(!old.Add(Recipe(cap)) && old.Num() == size_t(cap));
	const std::vector<unsigned char> file = old.Write(7);
	vkPipelineRecipeList_t list;
	CHECK(list.Read(file.data(),file.size(),7) && list.Num() == size_t(cap));
	// Read back, only those built again are kept from making room.
	CHECK(!list.Add(Recipe(0)) && !list.Add(Recipe(2)));
	CHECK(list.Add(Recipe(cap)) && list.Num() == size_t(cap));
	CHECK(list[0].vertexShader == 100 && list[1].vertexShader == uint64_t(100+cap) && list[2].vertexShader == 102);
	CHECK(list.Add(Recipe(cap+1)) && list[3].vertexShader == uint64_t(101+cap));
}

static void TestFile() {
	vkPipelineRecipeList_t list, read;
	for (int i=0; i<5; ++i) list.Add(Recipe(i));
	std::vector<unsigned char> file = list.Write(42);
	CHECK(read.Read(file.data(),file.size(),42) && read.Num() == 5);
	for (int i=0; i<5; ++i) CHECK(std::memcmp(&read[i],&list[i],sizeof(vkPipelineRecipe_t)) == 0);
	CHECK(read.Write(42) == file);
	// Another GPU, a file cut short, too long or changed anywhere: nothing of it is used.
	CHECK(!read.Read(file.data(),file.size(),43) && read.Num() == 0);
	for (size_t bytes=0; bytes<file.size(); ++bytes) CHECK(!read.Read(file.data(),bytes,42) && read.Num() == 0);
	for (size_t i=0; i<file.size(); ++i) {
		std::vector<unsigned char> bad = file; bad[i] ^= 0x20;
		CHECK(!read.Read(bad.data(),bad.size(),42) && read.Num() == 0);
	}
	file.push_back(0);
	CHECK(!read.Read(file.data(),file.size(),42) && !read.Read(NULL,100,42));
	// Counts past the arrays are refused even in a file whose checksum holds.
	vkPipelineRecipe_t wild = Recipe(1); wild.attributeCount = 9;
	vkPipelineRecipeList_t bad; bad.Add(wild);
	const std::vector<unsigned char> wildFile = bad.Write(42);
	CHECK(!read.Read(wildFile.data(),wildFile.size(),42) && read.Num() == 0);
	const std::vector<unsigned char> none = vkPipelineRecipeList_t().Write(42);
	CHECK(read.Read(none.data(),none.size(),42) && read.Num() == 0);
}

int main() {
	TestAdd();
	TestFull();
	TestFile();
	std::puts("vulkan pipeline recipes: dedupe, a full list and damaged files passed");
}
