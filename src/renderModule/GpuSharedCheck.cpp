#include "renderModule/GpuSharedCheck.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <regex>
#include <unordered_map>

#include "assetsModule/shaderModule/ShaderBase.h"
#include "rhi/SpirvCompiler.h"
#include "rhi/SpirvReflect.h"

namespace SFE::Render::GpuSharedCheck {
	namespace {
		using Types = std::unordered_map<uint32_t, SpirvType>;
		// A struct's members by their paths ("a.b", "a.list[0].c"): each one's offset, each array's stride ("a.list
		// stride").
		using Places = std::map<std::string, uint32_t>;

		// The text without its comments.
		std::string uncommented(const std::string& text) {
			static const std::regex comments(R"(//[^\n]*|/\*[\s\S]*?\*/)");
			return std::regex_replace(text, comments, " ");
		}

		uint32_t roundUp(const uint32_t value, const uint32_t to) {
			return (value + to - 1) / to * to;
		}

		// How C++ lays out the GLSL types (GpuShared.h): as std430, but a three-part vector aligned to its part. And how
		// HLSL packs a constant buffer: by 16-byte registers, a vector never across two, an array's every element, a
		// matrix and a struct from a register's start, and what follows a struct from the next.
		enum class Rule { Cpp, Hlsl };
		struct Laid {
			uint32_t size = 0;
			uint32_t align = 1;
		};

		class Model {
		public:
			Model(const Types& types, const Rule rule) : mTypes(types), mRule(rule) {}

			Laid laid(const uint32_t id) const {
				const auto& type = mTypes.at(id);
				switch (type.kind) {
				case SpirvType::Kind::Scalar:
					return { type.bytes, type.bytes };
				case SpirvType::Kind::Vector: {
					const uint32_t part = laid(type.element).size;
					if (mRule == Rule::Hlsl) {
						return { part * type.count, part };
					}
					return { part * type.count, part * (type.count == 3 ? 1 : type.count) };
				}
				case SpirvType::Kind::Matrix: {
					const Laid column = laid(type.element);
					return { 16 * (type.count - 1) + roundUp(column.size, mRule == Rule::Hlsl ? 1 : column.align), 16 };
				}
				case SpirvType::Kind::Array: {
					const Laid element = laid(type.element);
					const uint32_t stride = strideOf(element);
					const uint32_t count = (std::max)(type.count, 1u);
					return { mRule == Rule::Hlsl ? (count - 1) * stride + element.size : count * stride, mRule == Rule::Hlsl ? 16 : element.align };
				}
				case SpirvType::Kind::Struct: {
					uint32_t at = 0;
					uint32_t most = 1;
					for (const auto& member : type.members) {
						const Laid one = laid(member.type);
						at = place(at, member.type, one) + one.size;
						at = after(at, member.type);
						most = (std::max)(most, one.align);
					}
					return mRule == Rule::Hlsl ? Laid{ at, 16 } : Laid{ roundUp(at, most), most };
				}
				default:
					return {};
				}
			}

			// Every member's offset and every array's stride under `id` placed at `base`, by this rule.
			void places(const uint32_t id, const uint32_t base, const std::string& name, Places& out) const {
				const auto& type = mTypes.at(id);
				if (type.kind == SpirvType::Kind::Struct) {
					uint32_t at = 0;
					for (const auto& member : type.members) {
						const Laid one = laid(member.type);
						at = place(at, member.type, one);
						const auto path = name.empty() ? member.name : name + "." + member.name;
						out[path] = base + at;
						places(member.type, base + at, path, out);
						at = after(at + one.size, member.type);
					}
				} else if (type.kind == SpirvType::Kind::Array) {
					out[name + " stride"] = strideOf(laid(type.element));
					places(type.element, base, name + "[0]", out);
				}
			}

		private:
			uint32_t strideOf(const Laid& element) const {
				return mRule == Rule::Hlsl ? roundUp(element.size, 16) : roundUp(element.size, element.align);
			}
			uint32_t place(const uint32_t at, const uint32_t id, const Laid& one) const {
				if (mRule == Rule::Cpp) {
					return roundUp(at, one.align);
				}
				const auto kind = mTypes.at(id).kind;
				if (kind == SpirvType::Kind::Struct || kind == SpirvType::Kind::Array || kind == SpirvType::Kind::Matrix
					|| at % 16 + one.size > 16) {
					return roundUp(at, 16);
				}
				return at;
			}
			uint32_t after(const uint32_t end, const uint32_t id) const {
				return mRule == Rule::Hlsl && mTypes.at(id).kind == SpirvType::Kind::Struct ? roundUp(end, 16) : end;
			}

			const Types& mTypes;
			Rule mRule;
		};

		// The same as the compiled shader decorates it.
		void decorated(const Types& types, const uint32_t id, const uint32_t base, const std::string& name, Places& out) {
			const auto& type = types.at(id);
			if (type.kind == SpirvType::Kind::Struct) {
				for (const auto& member : type.members) {
					const auto path = name.empty() ? member.name : name + "." + member.name;
					out[path] = base + member.offset;
					decorated(types, member.type, base + member.offset, path, out);
				}
			} else if (type.kind == SpirvType::Kind::Array) {
				out[name + " stride"] = type.stride;
				decorated(types, type.element, base, name + "[0]", out);
			}
		}

		const SpirvType* named(const Types& types, const std::string_view name) {
			for (const auto& [id, type] : types) {
				if (type.kind == SpirvType::Kind::Struct && type.name == name) {
					return &type;
				}
			}
			return nullptr;
		}

		void compare(const std::string_view type, const Places& cpp, const Places& shader, const char* layout, std::vector<std::string>& out) {
			for (const auto& [path, at] : shader) {
				const auto it = cpp.find(path);
				if (it == cpp.end()) {
					out.push_back(std::string(type) + "." + path + ": not in C++'s layout (" + layout + ")");
				} else if (it->second != at) {
					out.push_back(std::string(type) + "." + path + ": C++ " + std::to_string(it->second) + ", " + layout + " " + std::to_string(at));
				}
			}
		}
	}

	std::vector<std::string> declared(const std::string& text) {
		std::vector<std::string> out;
		if (text.find("\"sfe_shared.glsl\"") == std::string::npos) {
			return out;
		}
		auto shared = uncommented(text);
		if (const auto glslOnly = shared.find("#ifndef SFE_SHARED_TYPES"); glslOnly != std::string::npos) {
			shared.resize(glslOnly);
		}
		static const std::regex structs(R"(\bstruct\s+(Sfe\w+)\s*\{)");
		for (auto it = std::sregex_iterator(shared.begin(), shared.end(), structs); it != std::sregex_iterator(); ++it) {
			out.push_back((*it)[1].str());
		}
		return out;
	}

	std::set<std::string> inBlocks(const std::vector<std::string>& texts) {
		std::set<std::string> out;
		static const std::regex blocks(R"((?:\buniform|\bSFE_PUSH_BLOCK)\s+\w+\s*\{\s*(Sfe\w+)\s+\w+\s*;\s*\})");
		for (const auto& text : texts) {
			const auto plain = uncommented(text);
			for (auto it = std::sregex_iterator(plain.begin(), plain.end(), blocks); it != std::sregex_iterator(); ++it) {
				out.insert((*it)[1].str());
			}
		}
		return out;
	}

	std::vector<std::string> mismatches(const std::string_view file, const std::string_view type, const size_t cppSize, const bool inBlock) {
		const auto text = ShaderModule::ShaderBase::loadShaderCode(file);
		if (text.empty()) {
			return { std::string(file) + ": not found" };
		}
		return mismatchesIn(text, file, type, cppSize, inBlock);
	}

	std::vector<std::string> mismatchesIn(const std::string& text, const std::string_view file, const std::string_view type, const size_t cppSize,
		const bool inBlock) {
		std::vector<std::string> out;
		const std::string head = "#version 450\n#define SFE_SHARED_TYPES\n" + text + "\n";
		const std::string name(type);
		const auto compiled = [&](const std::string& probe, const char* layout) -> Types {
			const auto code = compileSpirv(ShaderStage::Compute, std::string(file) + "_" + name + "_" + layout, head + probe, std::filesystem::path{});
			if (code.empty()) {
				out.push_back(name + ": its " + layout + " probe did not compile");
				return {};
			}
			return spirvTypes(code);
		};

		// By std430: a runtime array of it, its stride its size.
		const auto std430 = compiled("layout(std430, binding = 0) buffer SfeProbe { " + name + " sfeProbe[]; };\n"
			"layout(local_size_x = 1) in;\nvoid main() { sfeProbe[0] = sfeProbe[1]; }\n", "std430");
		const auto* probe = named(std430, "SfeProbe");
		if (!probe || probe->members.empty()) {
			if (!std430.empty()) {
				out.push_back(name + ": its std430 probe holds no block");
			}
			return out;
		}
		const auto& array = std430.at(probe->members[0].type);
		const uint32_t id = array.element;
		const Model cppModel(std430, Rule::Cpp);
		const Laid cpp = cppModel.laid(id);
		if (cpp.size != cppSize) {
			out.push_back(name + ": C++ is " + std::to_string(cppSize) + " bytes, its layout as read here " + std::to_string(cpp.size));
		}
		if (array.stride != cppSize) {
			out.push_back(name + ": C++ is " + std::to_string(cppSize) + " bytes, std430's array of it steps " + std::to_string(array.stride));
		}
		Places cppPlaces;
		cppModel.places(id, 0, "", cppPlaces);
		Places shaderPlaces;
		decorated(std430, id, 0, "", shaderPlaces);
		compare(name, cppPlaces, shaderPlaces, "std430", out);
		if (!inBlock) {
			return out;
		}

		// By std140: as a uniform block's member, what follows it where its size ends.
		if (cppSize % 16 != 0) {
			out.push_back(name + ": C++ is " + std::to_string(cppSize) + " bytes, not a multiple of 16, in a block");
		}
		const auto std140 = compiled("layout(std140, binding = 0) uniform SfeProbe { " + name + " sfeProbe; float sfeAfter; };\n"
			"layout(std430, binding = 1) buffer SfeSink { " + name + " sfeSink; float sfeSinkAfter; };\n"
			"layout(local_size_x = 1) in;\nvoid main() { sfeSink = sfeProbe; sfeSinkAfter = sfeAfter; }\n", "std140");
		if (const auto* block = named(std140, "SfeProbe"); block && block->members.size() == 2) {
			if (block->members[1].offset != roundUp(static_cast<uint32_t>(cppSize), 16)) {
				out.push_back(name + ": C++ is " + std::to_string(cppSize) + " bytes, std140 " + std::to_string(block->members[1].offset));
			}
			Places shader140;
			decorated(std140, block->members[0].type, 0, "", shader140);
			compare(name, cppPlaces, shader140, "std140", out);
		} else if (!std140.empty()) {
			out.push_back(name + ": its std140 probe holds no block");
		}

		// By HLSL's packing, as Direct3D's constant buffers have it.
		Places hlsl;
		Model(std430, Rule::Hlsl).places(id, 0, "", hlsl);
		compare(name, cppPlaces, hlsl, "HLSL", out);
		return out;
	}
}
