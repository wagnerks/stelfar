#ifdef _WIN32
#include "rhi/D3DShaderCompiler.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <spirv_hlsl.hpp>

#include "rhi/RhiLog.h"

namespace SFE::Render::D3DShader {
	namespace {
		using Microsoft::WRL::ComPtr;

		spv::ExecutionModel modelOf(const ShaderStage stage) {
			switch (stage) {
			case ShaderStage::Vertex: return spv::ExecutionModelVertex;
			case ShaderStage::Fragment: return spv::ExecutionModelFragment;
			case ShaderStage::Geometry: return spv::ExecutionModelGeometry;
			case ShaderStage::TessControl: return spv::ExecutionModelTessellationControl;
			case ShaderStage::TessEval: return spv::ExecutionModelTessellationEvaluation;
			case ShaderStage::Compute: return spv::ExecutionModelGLCompute;
			}
			return spv::ExecutionModelVertex;
		}

		// SPIRV-Cross's HLSL writer, able to keep an output the next stage does not read as the shader's own variable. Its
		// output mask is not read when it writes HLSL, and Direct3D 12 refuses a pipeline whose stages' signatures differ
		// register by register: an output left in would move every one after it, SV_Position among them.
		class HlslWriter final : public spirv_cross::CompilerHLSL {
		public:
			explicit HlslWriter(std::vector<uint32_t> spirv) : CompilerHLSL(std::move(spirv)) {}
			void keepPrivate(const spirv_cross::ID id) {
				get<spirv_cross::SPIRVariable>(id).storage = spv::StorageClassPrivate;
				// How it would have been interpolated means nothing to a variable of the shader's own, and HLSL refuses it there.
				for (const auto decoration : { spv::DecorationFlat, spv::DecorationNoPerspective, spv::DecorationCentroid, spv::DecorationSample,
					spv::DecorationInvariant }) {
					unset_decoration(id, decoration);
				}
			}
			// Gives every name GLSL allows but HLSL does not an underscore in front, as SPIRV-Cross does for the keywords it
			// knows. It misses C++'s words HLSL keeps for itself (DXC refuses a variable named new or private) and the
			// vector and matrix names of types HLSL lacks: FXC reads long2, short3 or ushort2x2 as a type it cannot make and
			// gives up with "out of memory while parsing".
			void renameReservedNames() {
				const auto rename = [](std::string& name) {
					if (reservedInHlsl(name)) {
						name.insert(name.begin(), '_');
					}
				};
				for (auto& [id, meta] : ir.meta) {
					rename(meta.decoration.alias);
					for (auto& member : meta.members) {
						rename(member.alias);
					}
				}
			}

		private:
			static bool reservedInHlsl(const std::string& name) {
				static const std::unordered_set<std::string_view> words = {
					"auto", "catch", "char", "const_cast", "delete", "dynamic_cast", "explicit", "friend", "long", "mutable", "new",
					"operator", "private", "protected", "reinterpret_cast", "short", "static_cast", "throw", "try", "typename", "virtual",
				};
				if (words.contains(name)) {
					return true;
				}
				// [u](long|short)N or [u](long|short)NxM, N and M 1 to 4.
				std::string_view rest = name;
				if (rest.starts_with('u')) {
					rest.remove_prefix(1);
				}
				if (rest.starts_with("long")) {
					rest.remove_prefix(4);
				} else if (rest.starts_with("short")) {
					rest.remove_prefix(5);
				} else {
					return false;
				}
				const auto size = [](const char c) { return c >= '1' && c <= '4'; };
				return (rest.size() == 1 && size(rest[0])) || (rest.size() == 3 && size(rest[0]) && rest[1] == 'x' && size(rest[2]));
			}
		};

		uint32_t arrayLength(const spirv_cross::SPIRType& type) {
			if (type.array.empty()) {
				return 1;
			}
			uint32_t count = 1;
			for (size_t i = 0; i < type.array.size(); ++i) {
				if (!type.array_size_literal[i]) {
					return 0;
				}
				if (type.array[i] == 0) {
					return 0;
				}
				count *= type.array[i];
			}
			return count;
		}

		uint64_t fnv(const void* data, const size_t size, uint64_t hash = 14695981039346656037ull) {
			const auto* bytes = static_cast<const unsigned char*>(data);
			for (size_t i = 0; i < size; ++i) {
				hash ^= bytes[i];
				hash *= 1099511628211ull;
			}
			return hash;
		}

		const char* profileStage(const ShaderStage stage) {
			switch (stage) {
			case ShaderStage::Vertex: return "vs";
			case ShaderStage::Fragment: return "ps";
			case ShaderStage::Geometry: return "gs";
			case ShaderStage::TessControl: return "hs";
			case ShaderStage::TessEval: return "ds";
			case ShaderStage::Compute: return "cs";
			}
			return "vs";
		}

		// textureQueryLod gives the level accessed in x and the level of detail as computed, before any clamp, in y, which
		// the engine's shaders read. SPIRV-Cross writes the clamped CalculateLevelOfDetail into both:
		//     float _38_tmp = tex.CalculateLevelOfDetail(sampler, uv);
		//     float2 _38 = _38_tmp.xx;
		// and a sampler without mipmaps would give y 0 everywhere. y becomes CalculateLevelOfDetailUnclamped.
		std::string unclampQueriedLod(std::string hlsl) {
			static constexpr std::string_view kCall = ".CalculateLevelOfDetail(";
			const auto trimmed = [](std::string_view line) {
				const size_t first = line.find_first_not_of(" \t");
				return first == std::string_view::npos ? std::string_view{} : line.substr(first);
			};
			size_t at = 0;
			while ((at = hlsl.find(kCall, at)) != std::string::npos) {
				const size_t lineStart = hlsl.rfind('\n', at) + 1;
				const size_t lineEnd = hlsl.find('\n', at);
				at += kCall.size();
				if (lineEnd == std::string::npos) {
					break;
				}
				const std::string_view line = trimmed(std::string_view(hlsl).substr(lineStart, lineEnd - lineStart));
				const size_t nameEnd = line.find("_tmp = ");
				const size_t call = line.find(kCall);
				if (!line.starts_with("float ") || nameEnd == std::string_view::npos || call < nameEnd || !line.ends_with(");")) {
					continue;
				}
				const std::string name(line.substr(6, nameEnd - 6));
				const std::string image(line.substr(nameEnd + 7, call - nameEnd - 7));
				const std::string args(line.substr(call + kCall.size(), line.size() - 2 - call - kCall.size()));
				const size_t nextStart = lineEnd + 1;
				const size_t nextEnd = std::min(hlsl.find('\n', nextStart), hlsl.size());
				const std::string_view next = std::string_view(hlsl).substr(nextStart, nextEnd - nextStart);
				if (trimmed(next) != "float2 " + name + " = " + name + "_tmp.xx;") {
					continue;
				}
				const size_t indent = next.size() - trimmed(next).size();
				hlsl.replace(nextStart + indent, nextEnd - nextStart - indent,
					"float2 " + name + " = float2(" + name + "_tmp, " + image + ".CalculateLevelOfDetailUnclamped(" + args + "));");
			}
			return hlsl;
		}

		// A fragment shader that moves its depth one way only (GLSL's depth_less or depth_greater, HLSL's SV_DepthLessEqual
		// or SV_DepthGreaterEqual) must read its position at the centroid or at a sample: Direct3D 12 refuses the
		// pipeline otherwise. Without multisampling the centroid is the pixel's middle, where it was read before.
		std::string centroidPositionForOneWayDepth(std::string hlsl) {
			if (hlsl.find(": SV_DepthLessEqual") == std::string::npos && hlsl.find(": SV_DepthGreaterEqual") == std::string::npos) {
				return hlsl;
			}
			static constexpr std::string_view kPosition = "float4 gl_FragCoord : SV_Position;";
			if (const size_t at = hlsl.find(kPosition); at != std::string::npos) {
				hlsl.insert(at, "noperspective centroid ");
			}
			return hlsl;
		}

		bool identifierChar(const char c) {
			return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
		}

		// The first index in a statement into one of the arrays that is not a number written in the code: its text and the
		// array's length.
		std::optional<std::pair<std::string, uint32_t>> valueIndex(const std::string& line, const std::unordered_map<std::string, uint32_t>& arrays) {
			for (size_t i = 0; i < line.size(); ++i) {
				if (!identifierChar(line[i]) || (i > 0 && identifierChar(line[i - 1]))) {
					continue;
				}
				size_t end = i;
				while (end < line.size() && identifierChar(line[end])) {
					++end;
				}
				const auto array = arrays.find(line.substr(i, end - i));
				i = end - 1;
				if (array == arrays.end() || end >= line.size() || line[end] != '[') {
					continue;
				}
				size_t close = end + 1;
				for (int depth = 1; close < line.size(); ++close) {
					depth += line[close] == '[' ? 1 : line[close] == ']' ? -1 : 0;
					if (depth == 0) {
						break;
					}
				}
				if (close >= line.size()) {
					return std::nullopt;
				}
				std::string index = line.substr(end + 1, close - end - 1);
				if (!std::all_of(index.begin(), index.end(), [](const char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == ' '; })) {
					return std::pair{ std::move(index), array->second };
				}
			}
			return std::nullopt;
		}

		void replaceAll(std::string& text, const std::string& what, const std::string& with) {
			for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + with.size())) {
				text.replace(at, what.size(), with);
			}
		}

		void writeWithLiteralIndices(const std::string& line, const std::unordered_map<std::string, uint32_t>& arrays, std::vector<std::string>& out,
			uint32_t& conditions) {
			const auto found = valueIndex(line, arrays);
			const size_t first = line.find_first_not_of(' ');
			const std::string_view statement = first == std::string::npos ? std::string_view{} : std::string_view(line).substr(first);
			// A branch's condition that indexes one, "if (...)" on its line: worked out first, as a statement of its own under
			// the switch, into a bool the branch then takes.
			if (found && statement.starts_with("if (") && statement.ends_with(")")) {
				const std::string indent = line.substr(0, first);
				const std::string name = "sfeLiteralCondition" + std::to_string(conditions++);
				out.push_back(indent + "bool " + name + " = false;");
				writeWithLiteralIndices(indent + name + " = " + std::string(statement.substr(4, statement.size() - 5)) + ";", arrays, out, conditions);
				out.push_back(indent + "if (" + name + ")");
				return;
			}
			// Only a statement of its own can be written again under a switch: not a loop's or a branch's condition.
			const bool returns = statement.starts_with("return") && statement.ends_with(';');
			const bool alone = statement.ends_with(';') && !statement.starts_with("for ") &&
				!statement.starts_with("for(") && !statement.starts_with("while") && !statement.starts_with("if") && !statement.starts_with("else");
			if (!found || !alone) {
				out.push_back(line);
				return;
			}
			const auto& [index, count] = *found;
			const std::string indent = line.substr(0, first);
			std::string body(statement);
			// "Type name = value;" declares name before the switch, so what comes after it still sees it.
			const size_t equals = body.find('=');
			if (equals != std::string::npos && equals > 0 && body[equals + 1] != '=' && std::string_view("+-*/%&|^<>!").find(body[equals - 1]) == std::string_view::npos) {
				std::string left = body.substr(0, equals);
				while (!left.empty() && left.back() == ' ') {
					left.pop_back();
				}
				const size_t space = left.rfind(' ');
				if (space != std::string::npos) {
					const std::string name = left.substr(space + 1);
					const std::string type = left.substr(0, space);
					if (!name.empty() && std::all_of(name.begin(), name.end(), identifierChar)) {
						out.push_back(indent + type + " " + name + " = (" + type + ")0;");
						body = name + " =" + body.substr(equals + 1);
					}
				}
			}
			out.push_back(indent + "switch (" + index + ")");
			out.push_back(indent + "{");
			for (uint32_t k = 0; k < count; ++k) {
				std::string copy = body;
				replaceAll(copy, "[" + index + "]", "[" + std::to_string(k) + "]");
				out.push_back(indent + "    case " + std::to_string(k) + ":");
				out.push_back(indent + "    {");
				writeWithLiteralIndices(indent + "        " + copy, arrays, out, conditions);
				if (!returns) {
					out.push_back(indent + "        break;");
				}
				out.push_back(indent + "    }");
			}
			out.push_back(indent + "}");
			// Every way out of the function gives a value: an index past the array gives the first element's.
			if (returns) {
				replaceAll(body, "[" + index + "]", "[0]");
				writeWithLiteralIndices(indent + body, arrays, out, conditions);
			}
		}

		// Shader model 5.0 indexes an array of textures, samplers or images only by a number written in the code (X3512);
		// 5.1 and Direct3D 12 take any value. A statement that indexes one by a value is written once for each element,
		// under a switch on the value: within case k the value is k, so every [value] in it -- the sampler's beside its
		// texture's, any other array's -- becomes [k]. A variable it declares is declared before the switch, at zero, what
		// an index past the array leaves; one that returns the value is followed by the same of the first element.
		std::string literalResourceIndices(const std::string& hlsl) {
			std::vector<std::string> lines;
			for (size_t begin = 0; begin <= hlsl.size();) {
				const size_t end = std::min(hlsl.find('\n', begin), hlsl.size());
				lines.push_back(hlsl.substr(begin, end - begin));
				begin = end + 1;
			}
			// "Type name[N] : register(...)" at the top level: every array of resources.
			std::unordered_map<std::string, uint32_t> arrays;
			for (const auto& line : lines) {
				const size_t reg = line.find(" : register(");
				const size_t open = line.find('[');
				if (line.empty() || line[0] == ' ' || reg == std::string::npos || open == std::string::npos || open > reg) {
					continue;
				}
				const size_t close = line.find(']', open);
				size_t name = open;
				while (name > 0 && identifierChar(line[name - 1])) {
					--name;
				}
				const std::string length = line.substr(open + 1, close - open - 1);
				if (close < reg && name < open && !length.empty() && std::all_of(length.begin(), length.end(), [](const char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
					arrays[line.substr(name, open - name)] = static_cast<uint32_t>(std::stoul(length));
				}
			}
			if (arrays.empty()) {
				return hlsl;
			}
			std::vector<std::string> out;
			out.reserve(lines.size());
			uint32_t conditions = 0;
			for (const auto& line : lines) {
				if (!line.empty() && line[0] == ' ') {
					writeWithLiteralIndices(line, arrays, out, conditions);
				}
				else {
					out.push_back(line);
				}
			}
			std::string text;
			text.reserve(hlsl.size());
			for (size_t i = 0; i < out.size(); ++i) {
				text += out[i];
				if (i + 1 < out.size()) {
					text += '\n';
				}
			}
			return text;
		}

		std::vector<uint8_t> readFile(const std::filesystem::path& path) {
			std::ifstream in(path, std::ios::binary);
			return in ? std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {}) : std::vector<uint8_t>{};
		}

		void writeFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
			std::error_code ec;
			std::filesystem::create_directories(path.parent_path(), ec);
			// Written aside and moved over: another process reading the cache never sees half a file.
			auto partial = path;
			partial += ".part" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetCurrentThreadId());
			{
				std::ofstream out(partial, std::ios::binary | std::ios::trunc);
				out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
				if (!out) {
					return;
				}
			}
			std::filesystem::rename(partial, path, ec);
			if (ec) {
				std::filesystem::remove(partial, ec);
			}
		}

		// DXC from dxcompiler.dll, loaded once: beside the executable first, then the SDK the engine was built with.
		struct Dxc {
			HMODULE module = nullptr;
			DxcCreateInstanceProc create = nullptr;
		};
		const Dxc& dxc() {
			static Dxc loaded = [] {
				Dxc found;
				wchar_t exe[MAX_PATH]{};
				GetModuleFileNameW(nullptr, exe, MAX_PATH);
				const std::filesystem::path exeDir = std::filesystem::path(exe).parent_path();
				std::vector<std::filesystem::path> dirs = { exeDir, exeDir / "ThirdParty" };
#ifdef SFE_DXC_DIR
				dirs.emplace_back(SFE_DXC_DIR);
#endif
				for (const auto& dir : dirs) {
					const auto path = dir / "dxcompiler.dll";
					if (!std::filesystem::exists(path)) {
						continue;
					}
					// Its own folder searched for what it loads in turn: dxil.dll, which signs what it makes.
					found.module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
					if (found.module) {
						found.create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(found.module, "DxcCreateInstance"));
						if (found.create) {
							break;
						}
						FreeLibrary(found.module);
						found.module = nullptr;
					}
				}
				if (!found.create) {
					RhiLog::error("D3D shaders: dxcompiler.dll not found beside the executable or in the Windows SDK");
				}
				return found;
			}();
			return loaded;
		}

		// The compiler's report, its errors before its warnings and each line once: a log message has a length, and why a
		// shader did not compile stood after a warning repeated hundreds of times, past it.
		std::string errorsFirst(const std::string_view report) {
			std::vector<std::string_view> errors;
			std::vector<std::string_view> rest;
			std::unordered_set<std::string_view> seen;
			for (size_t at = 0; at < report.size();) {
				const size_t end = (std::min)(report.find('\n', at), report.size());
				std::string_view line = report.substr(at, end - at);
				at = end + 1;
				while (!line.empty() && (line.back() == '\r' || line.back() == '\0')) {
					line.remove_suffix(1);
				}
				if (!line.empty() && seen.insert(line).second) {
					(line.find(": error") != std::string_view::npos ? errors : rest).push_back(line);
				}
			}
			std::string out;
			for (const auto* lines : { &errors, &rest }) {
				for (const auto line : *lines) {
					out.append(line).push_back('\n');
				}
			}
			return out;
		}

		std::vector<uint8_t> compileFxc(const std::string& hlsl, const std::string& profile, const std::string_view name, std::string& error) {
			ComPtr<ID3DBlob> code;
			ComPtr<ID3DBlob> errors;
			const std::string label(name);
			// Level 1, FXC's default: level 3 takes minutes over the biggest shaders, and the driver optimizes again.
			const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL1;
			const HRESULT hr = D3DCompile(hlsl.data(), hlsl.size(), label.c_str(), nullptr, nullptr, "main", profile.c_str(), flags, 0, &code, &errors);
			if (FAILED(hr) || !code) {
				error = errors ? errorsFirst({ static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize() }) : "D3DCompile failed";
				return {};
			}
			const auto* begin = static_cast<const uint8_t*>(code->GetBufferPointer());
			return std::vector<uint8_t>(begin, begin + code->GetBufferSize());
		}

		std::vector<uint8_t> compileDxc(const std::string& hlsl, const std::string& profile, const std::string_view name, std::string& error) {
			const auto& lib = dxc();
			if (!lib.create) {
				error = "no DXC";
				return {};
			}
			ComPtr<IDxcCompiler3> compiler;
			if (FAILED(lib.create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
				error = "DxcCreateInstance failed";
				return {};
			}
			const std::wstring wprofile(profile.begin(), profile.end());
			const std::wstring wname(name.begin(), name.end());
			std::vector<LPCWSTR> args = { wname.c_str(), L"-E", L"main", L"-T", wprofile.c_str(), L"-HV", L"2021", L"-O3",
				L"-Qstrip_debug", L"-Qstrip_reflect" };
			DxcBuffer source{};
			source.Ptr = hlsl.data();
			source.Size = hlsl.size();
			source.Encoding = DXC_CP_UTF8;
			ComPtr<IDxcResult> result;
			if (FAILED(compiler->Compile(&source, args.data(), static_cast<UINT32>(args.size()), nullptr, IID_PPV_ARGS(&result))) || !result) {
				error = "DXC Compile failed";
				return {};
			}
			HRESULT status = E_FAIL;
			result->GetStatus(&status);
			ComPtr<IDxcBlobUtf8> errors;
			result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
			if (FAILED(status)) {
				error = errors && errors->GetStringLength() ? errorsFirst({ errors->GetStringPointer(), errors->GetStringLength() }) : "DXC failed";
				return {};
			}
			ComPtr<IDxcBlob> object;
			result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
			if (!object || object->GetBufferSize() == 0) {
				error = "DXC made no object";
				return {};
			}
			const auto* begin = static_cast<const uint8_t*>(object->GetBufferPointer());
			return std::vector<uint8_t>(begin, begin + object->GetBufferSize());
		}

		// Part of the cache key: a change to the flags above makes every cached binary stale.
		constexpr std::string_view kCompileKey = "fxc-O1;dxc-O3-HV2021-strip;v1";
	}

	bool dxcAvailable() {
		return dxc().create != nullptr;
	}

	Reflection reflect(const std::vector<uint32_t>& spirv) {
		Reflection out;
		try {
			spirv_cross::Compiler compiler(spirv);
			const auto active = compiler.get_active_interface_variables();
			const auto resources = compiler.get_shader_resources(active);
			const auto add = [&](const spirv_cross::Resource& res, const ResourceKind kind, const bool writable) {
				Resource r;
				r.set = compiler.get_decoration(res.id, spv::DecorationDescriptorSet);
				r.binding = compiler.get_decoration(res.id, spv::DecorationBinding);
				r.kind = kind;
				r.count = arrayLength(compiler.get_type(res.type_id));
				r.writable = writable;
				out.resources.push_back(r);
			};
			for (const auto& res : resources.uniform_buffers) {
				add(res, ResourceKind::UniformBuffer, false);
			}
			for (const auto& res : resources.storage_buffers) {
				const auto flags = compiler.get_buffer_block_flags(res.id);
				add(res, ResourceKind::StorageBuffer, !flags.get(spv::DecorationNonWritable));
			}
			for (const auto& res : resources.sampled_images) {
				add(res, ResourceKind::Texture, false);
			}
			for (const auto& res : resources.storage_images) {
				add(res, ResourceKind::StorageImage, !compiler.has_decoration(res.id, spv::DecorationNonWritable));
			}
			for (const auto& res : resources.push_constant_buffers) {
				const auto& type = compiler.get_type(res.base_type_id);
				out.pushConstantSize = (std::max)(out.pushConstantSize, static_cast<uint32_t>(compiler.get_declared_struct_size(type)));
			}
			// Every input and output declared, used or not, as toHlsl declares them all: what one stage hands the next is
			// matched to what that one declares.
			const auto declared = compiler.get_shader_resources();
			for (const auto& res : declared.stage_inputs) {
				if (compiler.has_decoration(res.id, spv::DecorationLocation)) {
					out.inputLocations.push_back(compiler.get_decoration(res.id, spv::DecorationLocation));
				}
			}
			for (const auto& res : declared.stage_outputs) {
				if (compiler.has_decoration(res.id, spv::DecorationLocation)) {
					out.outputLocations.push_back(compiler.get_decoration(res.id, spv::DecorationLocation));
				}
			}
			const auto& entry = compiler.get_entry_point(compiler.get_entry_points_and_stages().front().name,
				compiler.get_entry_points_and_stages().front().execution_model);
			if (entry.model == spv::ExecutionModelGLCompute) {
				out.localSize[0] = (std::max)(1u, entry.workgroup_size.x);
				out.localSize[1] = (std::max)(1u, entry.workgroup_size.y);
				out.localSize[2] = (std::max)(1u, entry.workgroup_size.z);
			}
			out.ok = true;
		}
		catch (const std::exception& e) {
			out.error = e.what();
		}
		return out;
	}

	Hlsl toHlsl(const std::vector<uint32_t>& spirv, const ShaderStage stage, const HlslOptions& options) {
		Hlsl out;
		try {
			HlslWriter compiler(spirv);
			compiler.renameReservedNames();
			auto common = compiler.get_common_options();
			common.vertex.flip_vert_y = options.lastBeforeRaster;
			common.vertex.fixup_clipspace = options.halveClipZ;
			// Every local starts at zero: FXC refuses a variable it cannot prove set before it is read (X4000), which
			// SPIR-V's out parameters, written on some paths only, often are.
			common.force_zero_initialized_variables = true;
			compiler.set_common_options(common);
			// gl_NumWorkGroups has no value in HLSL: SPIRV-Cross reads it from a cbuffer of its own (put at its register
			// below), which the entry point's instructions do not name, so it is declared by name.
			const uint32_t workgroupCounts = stage == ShaderStage::Compute ? uint32_t(compiler.remap_num_workgroups_builtin()) : 0u;
			// Only the resources the entry point reaches are declared: one it does not keeps the binding it has in the
			// GLSL, a register past what the slots give and past Direct3D's limits. The stage's inputs and outputs all
			// stay, so the stages on either side still match register by register.
			{
				auto enabled = compiler.get_active_interface_variables();
				if (workgroupCounts) {
					enabled.insert(workgroupCounts);
				}
				const auto all = compiler.get_shader_resources();
				for (const auto* list : { &all.stage_inputs, &all.stage_outputs }) {
					for (const auto& res : *list) {
						enabled.insert(res.id);
					}
				}
				compiler.set_enabled_interface_variables(std::move(enabled));
				// What the next stage does not read leaves the outputs, so both sides declare the same ones in the same order.
				for (const auto& res : all.stage_outputs) {
					if (compiler.has_decoration(res.id, spv::DecorationLocation)) {
						const uint32_t location = compiler.get_decoration(res.id, spv::DecorationLocation);
						if (std::find(options.unreadOutputs.begin(), options.unreadOutputs.end(), location) != options.unreadOutputs.end()) {
							compiler.keepPrivate(res.id);
						}
					}
				}
			}

			spirv_cross::CompilerHLSL::Options hlsl;
			hlsl.shader_model = options.shaderModel;
			hlsl.point_size_compat = true;
			hlsl.point_coord_compat = true;
			hlsl.support_nonzero_base_vertex_base_instance = true;
			hlsl.force_storage_buffer_as_uav = options.storageBuffersAsUav;
			// A matrix attribute takes consecutive locations, each its own TEXCOORD, as the input layout gives them.
			hlsl.flatten_matrix_vertex_input_semantics = true;
			compiler.set_hlsl_options(hlsl);
			if (options.samplersByCompiler) {
				compiler.set_resource_binding_flags(spirv_cross::HLSL_BINDING_AUTO_SAMPLER_BIT);
			}

			const auto model = modelOf(stage);
			for (const auto& slot : options.slots) {
				spirv_cross::HLSLResourceBinding binding;
				binding.stage = model;
				binding.desc_set = slot.set;
				binding.binding = slot.binding;
				binding.cbv = { slot.space, slot.cbv };
				binding.srv = { slot.space, slot.srv };
				binding.uav = { slot.space, slot.uav };
				binding.sampler = { slot.space, slot.sampler };
				compiler.add_hlsl_resource_binding(binding);
				if (slot.writable) {
					compiler.set_hlsl_force_storage_buffer_as_uav(slot.set, slot.binding);
				}
			}
			spirv_cross::HLSLResourceBinding push;
			push.stage = model;
			push.desc_set = spirv_cross::ResourceBindingPushConstantDescriptorSet;
			push.binding = spirv_cross::ResourceBindingPushConstantBinding;
			push.cbv = { options.pushSpace, options.pushRegister };
			compiler.add_hlsl_resource_binding(push);
			compiler.set_hlsl_aux_buffer_binding(spirv_cross::HLSL_AUX_BINDING_BASE_VERTEX_INSTANCE, options.vertexInfoRegister, options.vertexInfoSpace);
			// gl_NumWorkGroups' cbuffer at the register asked for, by a set no module uses.
			if (workgroupCounts) {
				constexpr uint32_t kWorkgroupsSet = 0x7FFFFFF0u;
				compiler.set_decoration(workgroupCounts, spv::DecorationDescriptorSet, kWorkgroupsSet);
				compiler.set_decoration(workgroupCounts, spv::DecorationBinding, 0);
				spirv_cross::HLSLResourceBinding workgroups;
				workgroups.stage = model;
				workgroups.desc_set = kWorkgroupsSet;
				workgroups.binding = 0;
				workgroups.cbv = { options.workgroupsSpace, options.workgroupsRegister };
				compiler.add_hlsl_resource_binding(workgroups);
				out.usesWorkgroups = true;
			}
			// GLSL's dFdx, dFdy and fwidth leave coarse or fine to the implementation, and OpenGL and Vulkan take fine on this
			// machine's driver; HLSL's ddx, ddy and fwidth are coarse, one value for a whole 2x2 quad. Fine here too, so a
			// derivative, a textureGrad and an fwidth-drawn line are the same on every backend. SPIRV-Cross writes the plain
			// intrinsics for them and keeps its writer for each instruction to itself, so the HLSL redefines the names.
			compiler.add_header_line("#define ddx(v) ddx_fine(v)");
			compiler.add_header_line("#define ddy(v) ddy_fine(v)");
			compiler.add_header_line("#define fwidth(v) (abs(ddx_fine(v)) + abs(ddy_fine(v)))");
			out.text = centroidPositionForOneWayDepth(unclampQueriedLod(compiler.compile()));
			if (options.shaderModel < 51) {
				out.text = literalResourceIndices(out.text);
			}
			out.usesVertexInfo = compiler.is_hlsl_aux_buffer_binding_used(spirv_cross::HLSL_AUX_BINDING_BASE_VERTEX_INSTANCE);
		}
		catch (const std::exception& e) {
			out.error = e.what();
			out.text.clear();
		}
		return out;
	}

	std::vector<uint8_t> compile(const std::string& hlsl, const ShaderStage stage, const uint32_t shaderModel, const std::string_view name,
		const std::filesystem::path& cacheDir, std::string& error)
	{
		char profile[16];
		std::snprintf(profile, sizeof(profile), "%s_%u_%u", profileStage(stage), shaderModel / 10, shaderModel % 10);
		const bool dxil = shaderModel >= 60;

		uint64_t hash = fnv(kCompileKey.data(), kCompileKey.size());
		hash = fnv(profile, std::strlen(profile), hash);
		hash = fnv(hlsl.data(), hlsl.size(), hash);
		// What failed once fails again: its error is kept for the process, so a caller that asks again (a pipeline tried
		// every frame) does not wait for the compiler each time.
		static std::mutex failedLock;
		static std::unordered_map<uint64_t, std::string> failed;
		{
			std::lock_guard lock(failedLock);
			if (const auto it = failed.find(hash); it != failed.end()) {
				error = it->second;
				return {};
			}
		}
		const auto hlslPath = [&](const char* folder) {
			std::string file(name);
			for (char& c : file) {
				if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_' && c != '-') {
					c = '_';
				}
			}
			return cacheDir / folder / (file + "." + profile + ".hlsl");
		};
		// SFE_D3D_HLSL set: every HLSL asked for, beside the cache, to be read where a pipeline made of it is refused.
		if (!cacheDir.empty() && GetEnvironmentVariableA("SFE_D3D_HLSL", nullptr, 0) > 0) {
			writeFile(hlslPath("hlsl"), std::vector<uint8_t>(hlsl.begin(), hlsl.end()));
		}
		std::filesystem::path cached;
		std::filesystem::path refused;
		if (!cacheDir.empty()) {
			char file[40];
			std::snprintf(file, sizeof(file), "%016llx_%zx.bin", static_cast<unsigned long long>(hash), hlsl.size());
			cached = cacheDir / (dxil ? "dxil" : "dxbc") / file;
			auto bytes = readFile(cached);
			if (!bytes.empty()) {
				return bytes;
			}
			// Refused in a run before, as it will be again: the compiler can take a minute to say so of a large
			// shader (Direct3D 11's, of a material's rounds), all that while holding the device.
			refused = cached;
			refused.replace_extension(".refused");
			if (const auto said = readFile(refused); !said.empty()) {
				error.assign(said.begin(), said.end());
				std::lock_guard lock(failedLock);
				failed.emplace(hash, error);
				return {};
			}
		}
		auto bytes = dxil ? compileDxc(hlsl, profile, name, error) : compileFxc(hlsl, profile, name, error);
		if (!bytes.empty() && !cached.empty()) {
			writeFile(cached, bytes);
		}
		if (bytes.empty()) {
			// The HLSL that failed, beside the cache, to be read with the error's line numbers.
			if (!cacheDir.empty()) {
				const auto path = hlslPath("failed");
				writeFile(path, std::vector<uint8_t>(hlsl.begin(), hlsl.end()));
				error += "\n(the HLSL: " + path.string() + ")";
				writeFile(refused, std::vector<uint8_t>(error.begin(), error.end()));
			}
			std::lock_guard lock(failedLock);
			failed.emplace(hash, error);
		}
		return bytes;
	}
}
#endif
