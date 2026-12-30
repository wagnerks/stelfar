#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "rhi/SpirvCompiler.h"
#include "rhi/SpirvReflect.h"
#include "assetsModule/shaderModule/ShaderBase.h"
#include "core/FileSystem.h"
#include "mathModule/MatrixOperations.h"
#include "mathModule/Utils.h"
#ifdef _WIN32
#include "rhi/D3DShaderCompiler.h"
#endif

namespace SFE::EngineTests {
	using namespace SFE::Render;

	namespace {
		// GLSL compiled as the Vulkan backend compiles it, without its cache.
		std::vector<uint32_t> compiled(const ShaderStage stage, const char* source) {
			auto code = compileSpirv(stage, "spirv_reflect_test", source, std::filesystem::path{});
			EXPECT_FALSE(code.empty()) << "did not compile:\n" << source;
			return code;
		}

		const SpirvResource* resourceAt(const SpirvReflection& reflection, const uint32_t set, const uint32_t binding) {
			for (const auto& resource : reflection.resources) {
				if (resource.set == set && resource.binding == binding) {
					return &resource;
				}
			}
			return nullptr;
		}

		SpirvResource resource(const uint32_t set, const uint32_t binding, const SpirvResourceKind kind, const uint32_t count = 1, const bool used = true) {
			SpirvResource made;
			made.set = set;
			made.binding = binding;
			made.kind = kind;
			made.count = count;
			made.used = used;
			return made;
		}

		DescriptorSetLayoutDesc layoutOf(std::vector<DescriptorSetLayoutBinding> bindings) {
			DescriptorSetLayoutDesc desc;
			desc.bindings = std::move(bindings);
			return desc;
		}

		const ShaderStage kGraphics = ShaderStage::Vertex | ShaderStage::Fragment;
	}

	// Used is named by a function the entry point reaches, at any depth; a variable read only in a function nobody
	// calls, or never named at all, is declared and unused.
	TEST(SpirvReflect, UsedOnlyThroughCalledFunctions) {
		const auto code = compiled(ShaderStage::Fragment, R"(#version 450
layout(set = 0, binding = 0) uniform sampler2D readInHelper;
layout(set = 0, binding = 1) uniform sampler2D readInUncalled;
layout(set = 0, binding = 2) uniform sampler2D neverNamed;
layout(location = 0) out vec4 color;
vec4 helper() { return texture(readInHelper, vec2(0.5)); }
vec4 deeper() { return helper() * 2.0; }
vec4 uncalled() { return texture(readInUncalled, vec2(0.5)); }
void main() { color = deeper(); }
)");
		const auto reflection = reflectSpirv(code);
		ASSERT_TRUE(reflection.ok);
		const auto* helper = resourceAt(reflection, 0, 0);
		const auto* uncalled = resourceAt(reflection, 0, 1);
		const auto* never = resourceAt(reflection, 0, 2);
		ASSERT_TRUE(helper && uncalled && never);
		EXPECT_TRUE(helper->used);
		EXPECT_FALSE(uncalled->used);
		EXPECT_FALSE(never->used);
		EXPECT_EQ(helper->kind, SpirvResourceKind::Texture);
	}

	// A uniform block, a storage block with a runtime array, an array of eight samplers and a 2D array sampler.
	TEST(SpirvReflect, KindsAndCounts) {
		const auto code = compiled(ShaderStage::Fragment, R"(#version 450
layout(set = 0, binding = 0, std140) uniform Settings { vec4 tint; } settings;
layout(set = 0, binding = 1, std430) readonly buffer Items { vec4 items[]; };
layout(set = 1, binding = 2) uniform sampler2D maps[8];
layout(set = 1, binding = 3) uniform sampler2DArray layers;
layout(location = 0) out vec4 color;
void main() {
    color = settings.tint + items[0] + texture(maps[3], vec2(0.5)) + texture(layers, vec3(0.5, 0.5, 0.0));
}
)");
		const auto reflection = reflectSpirv(code);
		ASSERT_TRUE(reflection.ok);
		ASSERT_EQ(reflection.resources.size(), 4u);
		const auto* settings = resourceAt(reflection, 0, 0);
		const auto* items = resourceAt(reflection, 0, 1);
		const auto* maps = resourceAt(reflection, 1, 2);
		const auto* layers = resourceAt(reflection, 1, 3);
		ASSERT_TRUE(settings && items && maps && layers);
		EXPECT_EQ(settings->kind, SpirvResourceKind::UniformBuffer);
		EXPECT_EQ(settings->count, 1u);
		EXPECT_EQ(items->kind, SpirvResourceKind::StorageBuffer);
		EXPECT_EQ(items->count, 1u) << "the runtime array is the block's member, not a descriptor array";
		EXPECT_EQ(maps->kind, SpirvResourceKind::Texture);
		EXPECT_EQ(maps->count, 8u);
		EXPECT_EQ(layers->kind, SpirvResourceKind::Texture);
		EXPECT_EQ(layers->count, 1u);
		for (const auto& resource : reflection.resources) {
			EXPECT_TRUE(resource.used) << "set " << resource.set << " binding " << resource.binding;
		}
	}

	// A sampler handed to a function is used where it is handed on.
	TEST(SpirvReflect, SamplerPassedAsAnArgumentIsUsed) {
		const auto code = compiled(ShaderStage::Fragment, R"(#version 450
layout(set = 0, binding = 4) uniform sampler2D handedOn;
layout(location = 0) out vec4 color;
vec4 sampleIt(sampler2D map) { return texture(map, vec2(0.5)); }
void main() { color = sampleIt(handedOn); }
)");
		const auto reflection = reflectSpirv(code);
		ASSERT_TRUE(reflection.ok);
		const auto* handedOn = resourceAt(reflection, 0, 4);
		ASSERT_TRUE(handedOn);
		EXPECT_TRUE(handedOn->used);
	}

	// Asking a buffer's runtime array its length reads the buffer.
	TEST(SpirvReflect, ArrayLengthAloneIsAUse) {
		const auto code = compiled(ShaderStage::Fragment, R"(#version 450
layout(set = 0, binding = 5, std430) readonly buffer Counted { vec4 counted[]; };
layout(location = 0) out vec4 color;
void main() { color = vec4(float(counted.length())); }
)");
		const auto reflection = reflectSpirv(code);
		ASSERT_TRUE(reflection.ok);
		const auto* counted = resourceAt(reflection, 0, 5);
		ASSERT_TRUE(counted);
		EXPECT_EQ(counted->kind, SpirvResourceKind::StorageBuffer);
		EXPECT_TRUE(counted->used);
	}

	// Push constants have no set or binding: no descriptor.
	TEST(SpirvReflect, PushConstantsAreNotResources) {
		const auto code = compiled(ShaderStage::Fragment, R"(#version 450
layout(push_constant) uniform Push { vec4 tint; } pc;
layout(set = 0, binding = 6) uniform sampler2D tinted;
layout(location = 0) out vec4 color;
void main() { color = pc.tint * texture(tinted, vec2(0.5)); }
)");
		const auto reflection = reflectSpirv(code);
		ASSERT_TRUE(reflection.ok);
		ASSERT_EQ(reflection.resources.size(), 1u);
		EXPECT_EQ(reflection.resources[0].binding, 6u);
		EXPECT_TRUE(reflection.resources[0].used);
	}

	// A vertex shader's inputs by the locations they take: a matrix a column each, an array an element each, built-ins
	// none; what the Vulkan backend gives a pipeline of the layout's attributes.
	TEST(SpirvReflect, InputLocationsAreEveryLocationTheInputsTake) {
		const auto code = compiled(ShaderStage::Vertex, R"(#version 450
layout(location = 0) in vec3 position;
layout(location = 2) in vec2 uv;
layout(location = 4) in mat4 model;
layout(location = 9) in vec4 extra[2];
void main() { gl_Position = model * vec4(position, 1.0) + vec4(uv, 0.0, 0.0) + extra[1] * float(gl_VertexIndex); }
)");
		const auto reflection = reflectSpirv(code);
		ASSERT_TRUE(reflection.ok);
		EXPECT_EQ(reflection.inputLocations, (std::vector<uint32_t>{ 0, 2, 4, 5, 6, 7, 9, 10 }));
	}

	// Words that are not SPIR-V, or a module cut off inside an instruction, are refused without reading past them.
	TEST(SpirvReflect, NotSpirvIsRefused) {
		EXPECT_FALSE(reflectSpirv(nullptr, 0).ok);
		const std::vector<uint32_t> garbage{ 0xDEADBEEFu, 1u, 2u, 3u, 4u, 5u, 6u };
		EXPECT_FALSE(reflectSpirv(garbage).ok);
		const std::vector<uint32_t> headerOnly{ 0x07230203u, 0x00010500u, 0u, 1u };
		EXPECT_FALSE(reflectSpirv(headerOnly).ok) << "shorter than a header";
		const std::vector<uint32_t> zeroLength{ 0x07230203u, 0x00010500u, 0u, 1u, 0u, 0u };
		EXPECT_FALSE(reflectSpirv(zeroLength).ok) << "an instruction of no words";

		const auto code = compiled(ShaderStage::Fragment, R"(#version 450
layout(set = 0, binding = 0) uniform sampler2D map;
layout(location = 0) out vec4 color;
void main() { color = texture(map, vec2(0.5)); }
)");
		ASSERT_TRUE(reflectSpirv(code).ok);
		// Cut inside the first instruction of more than one word.
		size_t at = 5;
		while (at < code.size() && (code[at] >> 16) <= 1u) {
			at += (std::max)(1u, code[at] >> 16);
		}
		ASSERT_LT(at, code.size());
		EXPECT_FALSE(reflectSpirv(code.data(), at + 1).ok) << "cut short";
	}

	// A compute shader's image it writes texel by texel is a storage image, one it samples a texture; a layout gives the
	// one by StorageImage alone.
	TEST(SpirvReflect, AnImageWrittenIsAStorageImage) {
		const auto code = compiled(ShaderStage::Compute, R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D picture;
layout(set = 0, binding = 1, r8ui) uniform writeonly uimage2D rates;
layout(set = 0, binding = 2, rgba16f) uniform image2D both;
void main() {
    const ivec2 at = ivec2(gl_GlobalInvocationID.xy);
    imageStore(rates, at, uvec4(uint(texelFetch(picture, at, 0).r * 4.0)));
    imageStore(both, at, imageLoad(both, at) * 0.5);
}
)");
		const auto reflection = reflectSpirv(code);
		ASSERT_TRUE(reflection.ok);
		const auto* picture = resourceAt(reflection, 0, 0);
		const auto* rates = resourceAt(reflection, 0, 1);
		const auto* both = resourceAt(reflection, 0, 2);
		ASSERT_TRUE(picture && rates && both);
		EXPECT_EQ(picture->kind, SpirvResourceKind::Texture);
		EXPECT_EQ(rates->kind, SpirvResourceKind::StorageImage);
		EXPECT_EQ(both->kind, SpirvResourceKind::StorageImage);

		const std::vector<SpirvStage> stages{ { ShaderStage::Compute, "a.cs", &reflection.resources } };
		const auto giving = layoutOf({
			{ 0, DescriptorType::CombinedImageSampler, ShaderStage::Compute },
			{ 1, DescriptorType::StorageImage, ShaderStage::Compute },
			{ 2, DescriptorType::StorageImage, ShaderStage::Compute },
		});
		EXPECT_TRUE(layoutMismatches(stages, { &giving }).empty());
		const auto sampling = layoutOf({
			{ 0, DescriptorType::CombinedImageSampler, ShaderStage::Compute },
			{ 1, DescriptorType::CombinedImageSampler, ShaderStage::Compute },
			{ 2, DescriptorType::StorageImage, ShaderStage::Compute },
		});
		EXPECT_EQ(layoutMismatches(stages, { &sampling }), (std::vector<std::string>{
			"a.cs: set 0 binding 1 (storage image) is a texture in its layout",
		}));
	}

	// Each fault of a layout named once, an unused binding never; a layout that gives everything, nothing.
	TEST(LayoutCheck, NamesWhatTheLayoutLacks) {
		const std::vector<SpirvResource> fragment{
			resource(0, 0, SpirvResourceKind::Texture),
			resource(0, 1, SpirvResourceKind::UniformBuffer),
			resource(0, 2, SpirvResourceKind::Texture, 8),
			resource(0, 3, SpirvResourceKind::StorageBuffer),
			resource(1, 0, SpirvResourceKind::Texture),
			resource(0, 9, SpirvResourceKind::Texture, 1, false),
			resource(2, 0, SpirvResourceKind::Texture, 1, false),
		};
		const std::vector<SpirvResource> vertex{ resource(0, 0, SpirvResourceKind::Texture) };
		const std::vector<SpirvStage> stages{ { ShaderStage::Vertex, "a.vs", &vertex }, { ShaderStage::Fragment, "a.fs", &fragment } };

		const auto lacking = layoutOf({
			{ 0, DescriptorType::CombinedImageSampler, ShaderStage::Vertex },
			{ 1, DescriptorType::StorageBuffer, ShaderStage::Fragment },
			{ 2, DescriptorType::CombinedImageSampler, ShaderStage::Fragment, 4 },
		});
		EXPECT_EQ(layoutMismatches(stages, { &lacking, nullptr }), (std::vector<std::string>{
			"a.fs: set 0 binding 0 (texture) is not given to the fragment stage",
			"a.fs: set 0 binding 1 (uniform buffer) is a storage buffer in its layout",
			"a.fs: set 0 binding 2 (texture) is an array of 8, its layout has 4",
			"a.fs: set 0 binding 3 (storage buffer) is not in its layout",
			"a.fs: set 1 binding 0 (texture) is not in its layout",
		}));

		const auto giving = layoutOf({
			{ 0, DescriptorType::CombinedImageSampler, kGraphics },
			{ 1, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment },
			{ 2, DescriptorType::CombinedImageSampler, ShaderStage::Fragment, 8 },
			{ 3, DescriptorType::StorageBuffer, kGraphics },
		});
		const auto second = layoutOf({ { 0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment } });
		EXPECT_TRUE(layoutMismatches(stages, { &giving, &second }).empty());
	}

	// Layouts defined alike, their bindings in any order, are one id at every index.
	TEST(LayoutCompat, AlikeLayoutsShareIds) {
		LayoutCompat compat;
		const auto first = layoutOf({ { 5, DescriptorType::UniformBuffer, kGraphics }, { 7, DescriptorType::StorageBuffer, ShaderStage::Vertex } });
		const auto reordered = layoutOf({ { 7, DescriptorType::StorageBuffer, ShaderStage::Vertex }, { 5, DescriptorType::UniformBuffer, kGraphics } });
		const auto textures = layoutOf({ { 1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment } });
		const auto a = compat.idsOf({ &first, &textures }, 0, kGraphics);
		const auto b = compat.idsOf({ &reordered, &textures }, 0, kGraphics);
		ASSERT_EQ(a.size(), 2u);
		EXPECT_EQ(a, b);
		EXPECT_NE(a[0], a[1]);
	}

	// A set layout that differs makes the ids differ from its index on, and only from there.
	TEST(LayoutCompat, ADifferentLayoutSplitsFromItsIndexOn) {
		LayoutCompat compat;
		const auto own = layoutOf({ { 5, DescriptorType::UniformBuffer, kGraphics } });
		const auto textures = layoutOf({ { 1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment } });
		const auto otherTextures = layoutOf({ { 1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment, 2 } });
		const auto user = layoutOf({ { 40, DescriptorType::CombinedImageSampler, kGraphics } });
		const auto a = compat.idsOf({ &own, &textures, &user }, 0, kGraphics);
		const auto b = compat.idsOf({ &own, &otherTextures, &user }, 0, kGraphics);
		ASSERT_EQ(a.size(), 3u);
		ASSERT_EQ(b.size(), 3u);
		EXPECT_EQ(a[0], b[0]);
		EXPECT_NE(a[1], b[1]);
		EXPECT_NE(a[2], b[2]) << "compatible for set 2 only with sets 0 and 1 alike";
	}

	// The push range is part of every prefix; without one its stages make no range and do not count.
	TEST(LayoutCompat, PushRangeCounts) {
		LayoutCompat compat;
		const auto own = layoutOf({ { 5, DescriptorType::UniformBuffer, kGraphics } });
		const auto small = compat.idsOf({ &own }, 16, kGraphics);
		const auto large = compat.idsOf({ &own }, 32, kGraphics);
		EXPECT_NE(small[0], large[0]);
		EXPECT_EQ(compat.idsOf({ &own }, 0, kGraphics), compat.idsOf({ &own }, 0, ShaderStage::Vertex));
		EXPECT_NE(compat.idsOf({ &own }, 16, kGraphics), compat.idsOf({ &own }, 16, ShaderStage::Vertex));
	}

	// An index without a live layout is a layout of nothing.
	TEST(LayoutCompat, PadIsAnEmptyLayout) {
		LayoutCompat compat;
		const auto own = layoutOf({ { 5, DescriptorType::UniformBuffer, kGraphics } });
		const auto user = layoutOf({ { 40, DescriptorType::CombinedImageSampler, kGraphics } });
		const DescriptorSetLayoutDesc empty{};
		EXPECT_EQ(compat.idsOf({ &own, nullptr, &user }, 0, kGraphics), compat.idsOf({ &own, &empty, &user }, 0, kGraphics));
	}

	namespace {
		// The pipeline layouts of the bound-set tests: an own pair (A, its alike B), one unlike at 0 (C), a pipeline with
		// the user set behind two pads (P), and another pipeline's pair (Q).
		struct Layouts {
			DescriptorSetLayoutDesc own = layoutOf({ { 5, DescriptorType::UniformBuffer, kGraphics } });
			DescriptorSetLayoutDesc textures = layoutOf({ { 1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment } });
			DescriptorSetLayoutDesc other = layoutOf({ { 7, DescriptorType::StorageBuffer, ShaderStage::Vertex } });
			DescriptorSetLayoutDesc user = layoutOf({ { 40, DescriptorType::CombinedImageSampler, kGraphics } });
			LayoutCompat compat;
			std::vector<uint32_t> a = compat.idsOf({ &own, &textures }, 0, kGraphics);
			std::vector<uint32_t> b = compat.idsOf({ &own, &textures }, 0, kGraphics);
			std::vector<uint32_t> c = compat.idsOf({ &other, &textures }, 0, kGraphics);
			std::vector<uint32_t> p = compat.idsOf({ &own, &textures, nullptr, &user }, 0, kGraphics);
			std::vector<uint32_t> q = compat.idsOf({ &other, &other }, 0, kGraphics);
		};

		// Every binding of every set written.
		bool allWritten(uint32_t, uint32_t) {
			return true;
		}

		constexpr std::array<uint32_t, BoundSets::kMaxSets> kNoneKnown{ BoundSets::kNone, BoundSets::kNone, BoundSets::kNone, BoundSets::kNone,
			BoundSets::kNone, BoundSets::kNone, BoundSets::kNone, BoundSets::kNone };

		const std::vector<SpirvResource> kOwnUsed{ resource(0, 5, SpirvResourceKind::UniformBuffer), resource(1, 1, SpirvResourceKind::Texture) };
	}

	// Sets bound with one layout are read by a pipeline whose layout is alike.
	TEST(BoundSets, ACompatiblePipelineSeesTheSets) {
		Layouts layouts;
		BoundSets bound;
		const uint32_t sets[] = { 100, 101 };
		bound.bind(layouts.a, 0, sets, 2);
		EXPECT_TRUE(bound.missing(layouts.b, kOwnUsed, kNoneKnown, allWritten).empty());
		EXPECT_EQ(bound.setAt(0), 100u);
		EXPECT_EQ(bound.setAt(1), 101u);
		EXPECT_EQ(bound.setAt(2), BoundSets::kNone);
	}

	// The pads of a pipeline with the user set need no set: nothing there is used.
	TEST(BoundSets, UnusedSetsNeedNoBind) {
		Layouts layouts;
		BoundSets bound;
		const uint32_t own[] = { 100, 101 };
		const uint32_t user[] = { 103 };
		bound.bind(layouts.p, 0, own, 2);
		bound.bind(layouts.p, 3, user, 1);
		const std::vector<SpirvResource> used{ resource(0, 5, SpirvResourceKind::UniformBuffer), resource(3, 40, SpirvResourceKind::Texture) };
		EXPECT_TRUE(bound.missing(layouts.p, used, kNoneKnown, allWritten).empty());
	}

	TEST(BoundSets, UsedSetNeverBound) {
		Layouts layouts;
		BoundSets bound;
		const uint32_t own[] = { 100, 101 };
		bound.bind(layouts.p, 0, own, 2);
		const std::vector<SpirvResource> used{ resource(0, 5, SpirvResourceKind::UniformBuffer), resource(3, 40, SpirvResourceKind::Texture) };
		EXPECT_EQ(bound.missing(layouts.p, used, kNoneKnown, allWritten), (std::vector<std::string>{ "set 3 unbound" }));
	}

	// A bind with a layout unlike the bound one at a lower index takes that lower set away.
	TEST(BoundSets, AnIncompatibleBindDisturbsTheLower) {
		Layouts layouts;
		BoundSets bound;
		const uint32_t own[] = { 100, 101 };
		const uint32_t textures[] = { 201 };
		bound.bind(layouts.a, 0, own, 2);
		bound.bind(layouts.c, 1, textures, 1);
		const std::vector<SpirvResource> used{ resource(0, 7, SpirvResourceKind::StorageBuffer), resource(1, 1, SpirvResourceKind::Texture) };
		EXPECT_EQ(bound.missing(layouts.c, used, kNoneKnown, allWritten), (std::vector<std::string>{ "set 0 unbound" }));
	}

	// Set 3 bound before the lower sets, while another pipeline's were there, goes when the pass binds its own; bound
	// after them it stays, and binding them again alike keeps it.
	TEST(BoundSets, HigherSetsGoWhenTheLowerAreReplaced) {
		Layouts layouts;
		const uint32_t mine[] = { 100, 101 };
		const uint32_t theirs[] = { 300, 301 };
		const uint32_t user[] = { 103 };
		const std::vector<SpirvResource> used{ resource(0, 5, SpirvResourceKind::UniformBuffer), resource(1, 1, SpirvResourceKind::Texture),
			resource(3, 40, SpirvResourceKind::Texture) };
		{
			BoundSets bound;
			bound.bind(layouts.q, 0, theirs, 2);
			bound.bind(layouts.p, 3, user, 1);
			bound.bind(layouts.p, 0, mine, 2);
			EXPECT_EQ(bound.missing(layouts.p, used, kNoneKnown, allWritten), (std::vector<std::string>{ "set 3 unbound" }));
		}
		{
			BoundSets bound;
			bound.bind(layouts.p, 0, mine, 2);
			bound.bind(layouts.p, 3, user, 1);
			EXPECT_TRUE(bound.missing(layouts.p, used, kNoneKnown, allWritten).empty());
			bound.bind(layouts.p, 0, mine, 2);
			EXPECT_TRUE(bound.missing(layouts.p, used, kNoneKnown, allWritten).empty()) << "the lower bound again alike";
			EXPECT_EQ(bound.setAt(3), 103u);
		}
	}

	// A used binding the bound set never had is named, unless the set is the one last found complete.
	TEST(BoundSets, AnUnwrittenBindingIsNamed) {
		Layouts layouts;
		BoundSets bound;
		const uint32_t own[] = { 100 };
		bound.bind(layouts.a, 0, own, 1);
		const std::vector<SpirvResource> used{ resource(0, 5, SpirvResourceKind::UniformBuffer), resource(0, 38, SpirvResourceKind::Texture) };
		const std::set<std::pair<uint32_t, uint32_t>> written{ { 100, 5 } };
		const auto has = [&](const uint32_t set, const uint32_t binding) { return written.contains({ set, binding }); };
		EXPECT_EQ(bound.missing(layouts.a, used, kNoneKnown, has), (std::vector<std::string>{ "set 0 binding 38 never written" }));
		auto known = kNoneKnown;
		known[0] = 100;
		EXPECT_TRUE(bound.missing(layouts.a, used, known, has).empty());
	}

	// The masks answer as missing() does, bound set by bound set: readable exactly when missing() names nothing. A binding
	// at kMaskBindings or past is not masked, and an unused one, or one in a set past the layout's, is not asked for.
	TEST(BoundSets, MasksAnswerAsMissing) {
		Layouts layouts;
		const std::vector<SpirvResource> used{ resource(0, 5, SpirvResourceKind::UniformBuffer), resource(1, 1, SpirvResourceKind::Texture),
			resource(1, 63, SpirvResourceKind::Texture), resource(1, 66, SpirvResourceKind::Texture), resource(3, 40, SpirvResourceKind::Texture), resource(1, 9, SpirvResourceKind::Texture, 1, false),
			resource(6, 2, SpirvResourceKind::Texture) };
		std::array<BoundSets::Mask, BoundSets::kMaxSets> masks{};
		ASSERT_TRUE(BoundSets::usedMasks(used, masks));
		const auto bits = [](const std::initializer_list<size_t> on) {
			BoundSets::Mask mask;
			for (const size_t bit : on) {
				mask.set(bit);
			}
			return mask;
		};
		EXPECT_EQ(masks[0], bits({ 5 }));
		EXPECT_EQ(masks[1], bits({ 1, 63, 66 }));
		EXPECT_EQ(masks[3], bits({ 40 }));
		std::array<BoundSets::Mask, BoundSets::kMaxSets> wide{};
		EXPECT_FALSE(BoundSets::usedMasks({ resource(0, BoundSets::kMaskBindings, SpirvResourceKind::Texture) }, wide));

		// Each set's written bindings, by its id, as a set of pairs and as masks.
		std::set<std::pair<uint32_t, uint32_t>> written{ { 100, 5 }, { 101, 1 }, { 101, 63 }, { 101, 66 }, { 103, 40 } };
		const auto has = [&](const uint32_t set, const uint32_t binding) { return written.contains({ set, binding }); };
		const auto maskOf = [&](const uint32_t set) {
			BoundSets::Mask mask;
			for (const auto& [id, binding] : written) {
				if (id == set && binding < BoundSets::kMaskBindings) {
					mask.set(binding);
				}
			}
			return mask;
		};
		const auto agree = [&](const BoundSets& bound, const std::vector<uint32_t>& compat, const bool expected) {
			EXPECT_EQ(bound.missing(compat, used, kNoneKnown, has).empty(), expected);
			EXPECT_EQ(bound.readable(compat, masks, maskOf), expected);
		};
		const uint32_t own[] = { 100, 101 };
		const uint32_t user[] = { 103 };
		BoundSets bound;
		agree(bound, layouts.p, false); // nothing bound
		bound.bind(layouts.p, 0, own, 2);
		agree(bound, layouts.p, false); // set 3 unbound
		bound.bind(layouts.p, 3, user, 1);
		agree(bound, layouts.p, true);
		agree(bound, layouts.a, true); // set 3 past A's layout: the layout check's
		written.erase({ 101, 63 });
		agree(bound, layouts.p, false); // set 1 binding 63 never written
		written.insert({ 101, 63 });
		const uint32_t theirs[] = { 300, 301 };
		bound.bind(layouts.q, 0, theirs, 2);
		agree(bound, layouts.p, false); // the lower sets another layout's
	}

	namespace {
		// The engine's shaders by the names they are loaded by: each file, and each variant of one that the engine's code
		// names whole ("shaders/x.fs?SFE_A&SFE_B", ShaderBase): what is off in the plain file is compiled nowhere else.
		std::vector<std::string> engineShaders() {
			std::set<std::string> names;
			for (const auto& entry : std::filesystem::directory_iterator(FileSystem::engineRoot() / "shaders")) {
				names.insert("shaders/" + entry.path().filename().string());
			}
			const std::regex variant("\"(shaders/[A-Za-z0-9_.]+\\?[A-Za-z0-9_=&]+)\"");
			for (const auto& entry : std::filesystem::recursive_directory_iterator(FileSystem::engineRoot().parent_path() / "src/renderModule")) {
				if (entry.path().extension() != ".cpp") {
					continue;
				}
				std::ifstream in(entry.path(), std::ios::binary);
				const std::string text((std::istreambuf_iterator<char>(in)), {});
				for (std::sregex_iterator at(text.begin(), text.end(), variant), end; at != end; ++at) {
					names.insert((*at)[1].str());
				}
			}
			return { names.begin(), names.end() };
		}

		ShaderStage stageOf(const std::string& name) {
			const auto ext = std::filesystem::path(name.substr(0, name.find('?'))).extension().string();
			return ext == ".vs" ? ShaderStage::Vertex : ext == ".fs" ? ShaderStage::Fragment : ext == ".cs" ? ShaderStage::Compute
				: ext == ".tesc" ? ShaderStage::TessControl : ext == ".tese" ? ShaderStage::TessEval : ShaderStage{};
		}
	}

	// Every shader the engine has for Vulkan (#version 450; what is older is left from the OpenGL renderer), its
	// tessellation's too, compiles as the Vulkan backend compiles it, its includes in: one that does not, its pipeline is never made, and its pass draws
	// nothing (the liquid drops' g-buffer, a name left behind when its depth went to gl_FragDepth).
	// No engine shader puts a whole number built of bits (an index, flags: |, <<, &) into a float's lane with
	// uintBitsToFloat or intBitsToFloat: Direct3D 11's compiler takes a small one for a denormal and folds it to nought
	// (docs/extending.md, "Whole numbers in a shader's data"). Reading a float back out of a word -- uintBitsToFloat(words[i]) -- is
	// left alone: those bits were a float's.
	TEST(Shaders, NoWholeNumberRidesInAFloat) {
		const auto dir = FileSystem::engineRoot() / "shaders";
		ASSERT_TRUE(std::filesystem::is_directory(dir)) << dir;
		std::string found;
		for (const auto& entry : std::filesystem::directory_iterator(dir)) {
			std::ifstream in(entry.path(), std::ios::binary);
			const std::string text((std::istreambuf_iterator<char>(in)), {});
			for (const std::string call : { "uintBitsToFloat(", "intBitsToFloat(" }) {
				for (size_t at = text.find(call); at != std::string::npos; at = text.find(call, at + 1)) {
					if (at > 0 && (std::isalnum(static_cast<unsigned char>(text[at - 1])) || text[at - 1] == '_')) {
						continue;
					}
					size_t end = at + call.size();
					for (int depth = 1; end < text.size() && depth > 0; ++end) {
						depth += text[end] == '(' ? 1 : text[end] == ')' ? -1 : 0;
					}
					const std::string argument = text.substr(at + call.size(), end - at - call.size() - 1);
					if (argument.find("<<") != std::string::npos || argument.find('|') != std::string::npos || argument.find('&') != std::string::npos) {
						found += entry.path().filename().string() + ": " + call + argument + ")\n";
					}
				}
			}
		}
		EXPECT_TRUE(found.empty()) << found;
	}

	TEST(Shaders, EveryEngineShaderCompiles) {
		// The tests run in the engine's bin, where its shaders are.
		const auto dir = FileSystem::engineRoot() / "shaders";
		ASSERT_TRUE(std::filesystem::is_directory(dir)) << dir;
		int compiledCount = 0;
		for (const auto& name : engineShaders()) {
			const auto stage = stageOf(name);
			if (stage == ShaderStage{}) {
				continue;
			}
			const auto source = ShaderModule::ShaderBase::loadShaderCode(name);
			if (source.find("#version 450") == std::string::npos) {
				continue;
			}
			EXPECT_FALSE(compileSpirv(stage, name, source, std::filesystem::path{}).empty()) << name << " did not compile";
			++compiledCount;
		}
		EXPECT_GT(compiledCount, 100);
	}

	// sfeUnprojected (sfe.glsl) reads of a projection's inverse what may be other than nought, and nothing else is: its eye in the
	// middle or off it, by the frame's jitter; both depths' projections; one without an eye.
	TEST(Shaders, WhatUnprojectingLeavesOutIsNought) {
		auto jittered = Math::perspectiveRH_NO(1.1f, 16.f / 9.f, 0.15f, 5000.f);
		jittered[2][0] -= 0.37f / 1920.f;
		jittered[2][1] += 0.21f / 1080.f;
		const auto source = ShaderModule::ShaderBase::loadShaderCode("shaders/sfe.glsl");
		const auto from = source.find("vec4 sfeUnprojected(");
		ASSERT_NE(from, std::string::npos);
		const auto body = source.substr(from, source.find("\n}", from) - from);
		for (const auto& projection : { jittered, Math::perspectiveRH_ZO(0.7f, 1.f, 0.1f, 300.f), Math::orthoRH_NO(-3.f, 5.f, -2.f, 9.f, 0.1f, 50.f) }) {
			const auto inverse = Math::inverse(projection);
			for (int column = 0; column < 4; ++column) {
				for (int row = 0; row < 4; ++row) {
					const auto number = "invProjection[" + std::to_string(column) + "][" + std::to_string(row) + "]";
					if (body.find(number) == std::string::npos) {
						EXPECT_EQ(inverse[column][row], 0.f) << number;
					}
				}
			}
		}
	}

#ifdef _WIN32
	namespace {
		// A Direct3D 11 stage that declares more samplers than its 16, as that backend compiles it at a draw
		// (D3D11RHI, shareSamplers): one state for every sampler not in an array, here all the first state, the comparisons
		// the second.
		std::string samplersShared(const std::string& hlsl) {
			constexpr std::string_view kTypes[] = { "SamplerState ", "SamplerComparisonState " };
			const auto typeOf = [&](const std::string_view line) -> int {
				for (int t = 0; t < 2; ++t) {
					if (line.starts_with(kTypes[t])) {
						return t;
					}
				}
				return -1;
			};
			std::vector<std::string_view> lines;
			for (size_t at = 0; at <= hlsl.size();) {
				const size_t end = (std::min)(hlsl.find('\n', at), hlsl.size());
				lines.push_back(std::string_view(hlsl).substr(at, end - at));
				at = end + 1;
			}
			if (std::count_if(lines.begin(), lines.end(), [&](const auto line) { return typeOf(line) >= 0; }) <= 16) {
				return hlsl;
			}
			std::string out;
			bool declared = false;
			for (const auto line : lines) {
				const int type = typeOf(line);
				if (type >= 0 && line.ends_with(';') && line.find_first_of("[:") == std::string_view::npos) {
					if (!declared) {
						out += "SamplerState sfeShared : register(s0);\nSamplerComparisonState sfeSharedComparison : register(s1);\n";
						declared = true;
					}
					const auto name = line.substr(kTypes[type].size(), line.size() - kTypes[type].size() - 1);
					out.append("#define ").append(name).append(type ? " sfeSharedComparison\n" : " sfeShared\n");
					continue;
				}
				out.append(line).push_back('\n');
			}
			return out;
		}
	}

	// Every engine shader the Vulkan backend compiles (EveryEngineShaderCompiles), but tessellation's, which Direct3D
	// draws without here, written as HLSL and compiled as each Direct3D backend compiles it: by FXC for Direct3D 11's
	// shader model 5.0, by DXC for Direct3D 12's 6.0, each descriptor its own registers as a pipeline gives them. One that
	// does not makes no pipeline on that device, and what it draws is missing there alone, with nothing on the screen to
	// say so but a line in the log: the voxels on Direct3D 11 (a vector's part written by an index worked out), the
	// grass's shadow (a texture array indexed in an if's condition).
	TEST(Shaders, EveryEngineShaderCompilesForDirect3D) {
		const auto dir = FileSystem::engineRoot() / "shaders";
		ASSERT_TRUE(std::filesystem::is_directory(dir)) << dir;
		const bool dxc = D3DShader::dxcAvailable();
		std::string failed;
		int compiledCount = 0;
		// SFE_DUMP_HLSL=<dir>: each shader's HLSL for each model written there, as compiled (to read what a backend runs);
		// SFE_DUMP_ONLY=<part of a name>: only those.
		const char* dump = std::getenv("SFE_DUMP_HLSL");
		const char* only = std::getenv("SFE_DUMP_ONLY");
		for (const auto& name : engineShaders()) {
			const auto stage = stageOf(name);
			if (stage == ShaderStage{} || stage == ShaderStage::TessControl || stage == ShaderStage::TessEval) {
				continue;
			}
			if (only && name.find(only) == std::string::npos) {
				continue;
			}
			const auto source = ShaderModule::ShaderBase::loadShaderCode(name);
			if (source.find("#version 450") == std::string::npos) {
				continue;
			}
			const auto spirv = compileSpirv(stage, name, source, std::filesystem::path{});
			if (spirv.empty()) {
				continue; // EveryEngineShaderCompiles says so
			}
			const auto reflection = D3DShader::reflect(spirv);
			ASSERT_TRUE(reflection.ok) << name << ": " << reflection.error;
			for (const uint32_t model : { 50u, 60u }) {
				if (model >= 60 && !dxc) {
					continue;
				}
				// An array of uniform buffers: shader model 5.1's (ConstantBuffer<T>[]), which Direct3D 11 has not, its backend
				// refusing such a pipeline and saying why (RhiDescriptorTests' arrays).
				if (model < 51 && std::any_of(reflection.resources.begin(), reflection.resources.end(), [](const auto& resource) {
						return resource.kind == D3DShader::ResourceKind::UniformBuffer && resource.count != 1;
					})) {
					continue;
				}
				D3DShader::HlslOptions options;
				options.shaderModel = model;
				options.lastBeforeRaster = stage == ShaderStage::Vertex;
				options.samplersByCompiler = model < 60;
				// The registers each backend keeps for itself (D3D11RHIImpl.h, D3D12RHIImpl.h; D3DCommon::kReservedSpace).
				const uint32_t reserved = model < 60 ? 0u : 999u;
				options.pushRegister = model < 60 ? 12u : 0u;
				options.vertexInfoRegister = model < 60 ? 13u : 1u;
				options.workgroupsRegister = model < 60 ? 13u : 2u;
				options.pushSpace = options.vertexInfoSpace = options.workgroupsSpace = reserved;
				uint32_t next[4] = {}; // cbv, srv, uav, sampler
				for (const auto& resource : reflection.resources) {
					using Kind = D3DShader::ResourceKind;
					const uint32_t count = (std::max)(resource.count, 1u);
					D3DShader::Slot slot;
					slot.set = resource.set;
					slot.binding = resource.binding;
					slot.writable = resource.kind == Kind::StorageBuffer && resource.writable;
					const auto take = [&](uint32_t& reg, const int kind) {
						reg = next[kind];
						next[kind] += count;
					};
					switch (resource.kind) {
					case Kind::UniformBuffer: take(slot.cbv, 0); break;
					case Kind::StorageBuffer: slot.writable ? take(slot.uav, 2) : take(slot.srv, 1); break;
					case Kind::Texture: take(slot.srv, 1); take(slot.sampler, 3); break;
					case Kind::StorageImage: take(slot.uav, 2); break;
					}
					options.slots.push_back(slot);
				}
				const char* device = model < 60 ? "Direct3D 11" : "Direct3D 12";
				const auto hlsl = D3DShader::toHlsl(spirv, stage, options);
				if (hlsl.text.empty()) {
					failed += name + ", " + device + ": not written as HLSL: " + hlsl.error + "\n";
					continue;
				}
				const auto text = model < 60 && stage != ShaderStage::Vertex ? samplersShared(hlsl.text) : hlsl.text;
				if (dump) {
					std::ofstream(std::filesystem::path(dump) / (std::regex_replace(name.substr(std::string_view("shaders/").size()), std::regex("[?&=]"), ".") + "." + std::to_string(model) + ".hlsl"), std::ios::binary) << text;
				}
				std::string error;
				if (D3DShader::compile(text, stage, model, name, std::filesystem::path{}, error).empty()) {
					// The compiler's errors come first (errorsFirst): its first lines say why.
					size_t cut = 0;
					for (int line = 0; line < 3 && cut != std::string::npos; ++line) {
						cut = error.find('\n', cut == 0 ? 0 : cut + 1);
					}
					failed += name + ", " + device + ":\n" + error.substr(0, cut) + "\n";
				}
				++compiledCount;
			}
		}
		EXPECT_TRUE(failed.empty()) << failed;
		EXPECT_GT(compiledCount, 100);
	}
#endif

	// A clustered group's vertex shaders (GpuScene::VertexKind::Clustered: SFE_RIGID with SFE_CLUSTERED) compile, read no
	// vertex input -- their pipelines have none -- and pull their vertices from the cluster pool's lists and the streams at
	// MeshVaoRegistry::kPullBindings; the same shaders drawing from the streams read their attributes, and none of those.
	// A skinned clustered group's (ClusteredSkinned: SFE_CLUSTERED alone) pull the skin stream's bones and weights too, and
	// the copies' bones; a rigid one's no skin.
	TEST(Shaders, ClusteredVertexShadersPullTheirVertices) {
		const auto reflected = [](const std::string& name) {
			const auto code = compileSpirv(ShaderStage::Vertex, name, ShaderModule::ShaderBase::loadShaderCode(name), std::filesystem::path{});
			EXPECT_FALSE(code.empty()) << name << " did not compile";
			return reflectSpirv(code);
		};
		for (const std::string shader : { "shaders/g_buffer.vs", "shaders/cascadeShadowMap_csm.vs", "shaders/pointLightMap.vs" }) {
			const auto pulled = reflected(shader + "?SFE_RIGID&SFE_CLUSTERED");
			ASSERT_TRUE(pulled.ok) << shader;
			EXPECT_TRUE(pulled.inputLocations.empty()) << shader;
			const auto streamed = reflected(shader + "?SFE_RIGID");
			ASSERT_TRUE(streamed.ok) << shader;
			EXPECT_FALSE(streamed.inputLocations.empty()) << shader;
			for (const uint32_t binding : { 80u, 81u, 82u }) {
				const auto* read = resourceAt(pulled, 0, binding);
				ASSERT_NE(read, nullptr) << shader << " binding " << binding;
				EXPECT_TRUE(read->used) << shader << " binding " << binding;
				EXPECT_EQ(read->kind, SpirvResourceKind::StorageBuffer) << shader << " binding " << binding;
				EXPECT_EQ(resourceAt(streamed, 0, binding), nullptr) << shader << " binding " << binding;
			}
			EXPECT_EQ(resourceAt(pulled, 0, 83), nullptr) << shader << " pulls a skin";
			const auto skinned = reflected(shader + "?SFE_CLUSTERED");
			ASSERT_TRUE(skinned.ok) << shader;
			EXPECT_TRUE(skinned.inputLocations.empty()) << shader;
			for (const uint32_t binding : { 80u, 81u, 82u, 83u, 2u }) {
				const auto* read = resourceAt(skinned, 0, binding);
				ASSERT_NE(read, nullptr) << shader << " skinned, binding " << binding;
				EXPECT_TRUE(read->used) << shader << " skinned, binding " << binding;
				EXPECT_EQ(read->kind, SpirvResourceKind::StorageBuffer) << shader << " skinned, binding " << binding;
			}
		}
	}

	// Two variants of one file (ShaderBase::loadShaderCode's "x.fs?NAME=VALUE") are cached apart, each under a name a file
	// may have, and each read back as it was compiled.
	TEST(SpirvCache, VariantsOfOneFileAreCachedApart) {
		const auto dir = std::filesystem::temp_directory_path() / "sfe_spirv_variants";
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
		const auto source = [](const int step) {
			return "#version 450 core\n#define SFE_ROUND " + std::to_string(step) + "\nlayout(location = 0) out vec4 colour;\n"
				"void main() { colour = vec4(SFE_ROUND == 0 ? 0.25 : 0.75); }\n";
		};
		const auto first = compileSpirv(ShaderStage::Fragment, "shaders/turned.fs?SFE_ROUND=0", source(0), dir);
		const auto second = compileSpirv(ShaderStage::Fragment, "shaders/turned.fs?SFE_ROUND=1", source(1), dir);
		ASSERT_FALSE(first.empty());
		ASSERT_FALSE(second.empty());
		EXPECT_NE(first, second);
		size_t kept = 0;
		for (const auto& entry : std::filesystem::directory_iterator(dir)) {
			const auto file = entry.path().filename().string();
			EXPECT_TRUE(file.starts_with("turned.fs_SFE_ROUND_0.") || file.starts_with("turned.fs_SFE_ROUND_1.")) << file;
			EXPECT_TRUE(file.ends_with(".spv")) << file;
			++kept;
		}
		EXPECT_EQ(kept, 2u);
		bool compiledAgain = false;
		const auto again = compileSpirv(ShaderStage::Fragment, "shaders/turned.fs?SFE_ROUND=0", source(0), dir,
			[&compiledAgain] { compiledAgain = true; });
		EXPECT_FALSE(compiledAgain);
		EXPECT_EQ(again, first);
		std::filesystem::remove_all(dir, ec);
	}

	// Two programs that share a cache folder and have a shader of one name each (checkouts of one application) take turns:
	// neither compiles what it has compiled before. Past the last few texts of a name the longest unused go.
	TEST(SpirvCache, TextsOfOneNameAreKeptEach) {
		const auto dir = std::filesystem::temp_directory_path() / "sfe_spirv_texts";
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
		int compiled = 0;
		const auto ask = [&](const int text) {
			const auto source = "#version 450 core\nlayout(location = 0) out vec4 colour;\nvoid main() { colour = vec4("
				+ std::to_string(text) + ".0); }\n";
			return compileSpirv(ShaderStage::Fragment, "shaders/shared.fs", source, dir, [&compiled] { ++compiled; });
		};
		const auto one = ask(1);
		const auto two = ask(2);
		ASSERT_FALSE(one.empty());
		EXPECT_NE(one, two);
		for (int turn = 0; turn < 3; ++turn) {
			EXPECT_EQ(ask(1), one);
			EXPECT_EQ(ask(2), two);
		}
		EXPECT_EQ(compiled, 2);

		// Another shader's, whose name begins as this one's does, is no text of it.
		std::ofstream(dir / "shared.fs_WIDE.0123456789abcdef.spv") << "kept";
		// The first is used all along, the second never again.
		for (int text = 3; text < 40; ++text) {
			ask(text);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
			ask(1);
		}
		EXPECT_EQ(compiled, 39);
		size_t files = 0;
		for (const auto& entry : std::filesystem::directory_iterator(dir)) {
			files += entry.path().filename().string().starts_with("shared.fs.") ? 1 : 0;
		}
		EXPECT_EQ(files, 16u);
		EXPECT_TRUE(std::filesystem::exists(dir / "shared.fs_WIDE.0123456789abcdef.spv"));
		ask(1);
		EXPECT_EQ(compiled, 39);
		ask(2);
		EXPECT_EQ(compiled, 40);
		std::filesystem::remove_all(dir, ec);
	}
}
