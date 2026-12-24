#pragma once
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// What a SPIR-V module binds: every variable decorated with a descriptor set and a binding, and whether its entry
	// point uses it -- names it in a function the entry point calls at any depth (Vulkan's "statically used"). A pure
	// reader of the words: no Vulkan, no compiler.
	// StorageImage: an image a shader reads and writes texel by texel (imageLoad, imageStore), Texture one it samples.
	enum class SpirvResourceKind : uint8_t { Texture, UniformBuffer, StorageBuffer, StorageImage, Other };
	struct SpirvResource {
		uint32_t set = 0;
		uint32_t binding = 0;
		SpirvResourceKind kind = SpirvResourceKind::Other;
		uint32_t count = 1;  // an array's length; 0 a runtime array
		bool used = false;
		// What the GLSL calls it, as OpenGL's program finds it: a block's name (its type's, "Frame" of `uniform Frame {...}
		// frame`), any other's variable's. Empty where the module keeps no names.
		std::string name;
	};
	struct SpirvReflection {
		bool ok = false;                      // false: not SPIR-V, or cut short
		std::vector<SpirvResource> resources; // in the module's order
		// Every location the module's inputs take (built-ins left out), a matrix one a column, an array one an element:
		// the vertex attributes a vertex shader reads. Sorted, each once.
		std::vector<uint32_t> inputLocations;
		// The push constant block's name (its type's), empty where there is none.
		std::string pushBlock;
	};
	SpirvReflection reflectSpirv(const uint32_t* words, size_t count);
	inline SpirvReflection reflectSpirv(const std::vector<uint32_t>& code) { return reflectSpirv(code.data(), code.size()); }

	// A module's types as it lays them out in memory: what a struct shared with C++ (renderModule/GpuShared.h) is checked
	// by, member by member. Each by its id.
	struct SpirvType {
		enum class Kind : uint8_t { Scalar, Vector, Matrix, Array, Struct, Other };
		struct Member {
			std::string name;
			uint32_t type = 0;
			uint32_t offset = 0; // its Offset
		};
		Kind kind = Kind::Other;
		uint32_t bytes = 0;   // a scalar's size
		uint32_t count = 0;   // a vector's parts, a matrix's columns, an array's length (0 a runtime array)
		uint32_t element = 0; // a vector's part, a matrix's column, an array's element: its type's id
		uint32_t stride = 0;  // an array's ArrayStride
		std::string name;     // a struct's OpName
		std::vector<Member> members;
	};
	std::unordered_map<uint32_t, SpirvType> spirvTypes(const std::vector<uint32_t>& code);

	// One stage of a pipeline as the layout check sees it.
	struct SpirvStage {
		ShaderStage stage;
		const char* name;                            // the shader's, for messages
		const std::vector<SpirvResource>* resources; // its module's
	};
	// What the stages use that the pipeline's set layouts (in set order; nullptr where an index has no live layout)
	// do not give them, one line each: "<shader>: set S binding B (texture) is not in its layout" / "is a uniform buffer
	// in its layout" / "is not given to the fragment stage" / "is an array of 8, its layout has 4". Unused ones are
	// never named. Empty when they agree.
	std::vector<std::string> layoutMismatches(const std::vector<SpirvStage>& stages, const std::vector<const DescriptorSetLayoutDesc*>& sets);

	// Pipeline layouts as Vulkan compares them: two are "compatible for set N" when their push constant ranges and their
	// set layouts 0..N are defined alike (the same bindings, types, counts and stages, in any order). Each pipeline
	// layout gets one small id per set index, equal ids at index N meaning compatible for set N -- what Vulkan's
	// validation layers call compat ids.
	class LayoutCompat {
	public:
		// `sets` in set order, nullptr for an index without a live layout (a pad: no bindings).
		std::vector<uint32_t> idsOf(const std::vector<const DescriptorSetLayoutDesc*>& sets, uint32_t pushSize, ShaderStage pushStages);
	private:
		std::vector<std::vector<uint64_t>> mKnown; // each prefix seen, by its id: push, then each layout's sorted bindings
	};

	// The descriptor sets one command list has bound at one bind point, as Vulkan keeps them between binds (the
	// validation layers' "last bound" state): a bind puts its sets at firstSet..last; one bound below firstSet goes
	// ("disturbed") unless its compat id there equals the bind's; those above last go unless what was bound at last
	// was bound compatibly with the bind for last. Nothing is assumed bound when a list begins.
	class BoundSets {
	public:
		static constexpr uint32_t kMaxSets = 8;
		static constexpr uint32_t kNone = 0xFFFFFFFFu;
		// The bindings of a set, a bit each.
		static constexpr uint32_t kMaskBindings = 128;
		using Mask = std::bitset<kMaskBindings>;
		// `compat` the bind's pipeline layout's ids (LayoutCompat::idsOf); `sets` the bound sets' ids.
		void bind(const std::vector<uint32_t>& compat, uint32_t firstSet, const uint32_t* sets, uint32_t count);
		// What a draw with a pipeline of `compat` whose stages use `used` (SpirvResource::used) cannot read, one line
		// each: "set S unbound" for a used set with nothing bound there compatibly; "set S binding B never written" for
		// a used binding `written(set id, B)` says the bound set has never had. A set index whose bound id equals
		// known[S] is taken as written (the caller's memory of a set it found complete). Empty when it can read them all.
		std::vector<std::string> missing(const std::vector<uint32_t>& compat, const std::vector<SpirvResource>& used,
			const std::array<uint32_t, kMaxSets>& known, const std::function<bool(uint32_t set, uint32_t binding)>& written) const;
		// What `used` reads at each set index, a bit a binding (a set at kMaxSets or past it left out, as missing() leaves
		// it out). False when one it reads is at kMaskBindings or past: only missing() checks that one.
		static bool usedMasks(const std::vector<SpirvResource>& used, std::array<Mask, kMaxSets>& masks);
		// missing() found nothing, told by masks with nothing made on the way, cheap enough for every draw: each set index
		// `used` (usedMasks) reads, within the layout's, has a set bound compatibly whose written bindings (`writtenOf(set
		// id)`, a bit each) hold every one it reads.
		template <class WrittenOf>
		bool readable(const std::vector<uint32_t>& compat, const std::array<Mask, kMaxSets>& used, WrittenOf&& writtenOf) const {
			for (uint32_t set = 0; set < kMaxSets && set < compat.size(); ++set) {
				if (used[set].none()) {
					continue;
				}
				const auto& bound = mBound[set];
				if (bound.set == kNone || bound.compat != compat[set] || (used[set] & ~writtenOf(bound.set)).any()) {
					return false;
				}
			}
			return true;
		}
		uint32_t setAt(uint32_t index) const; // kNone for none
	private:
		struct Bound { uint32_t set = kNone; uint32_t compat = kNone; };
		std::array<Bound, kMaxSets> mBound{};
	};
}
