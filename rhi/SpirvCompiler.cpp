#include "rhi/SpirvCompiler.h"

#include <cstdio>
#include <fstream>
#include <iterator>

#include <shaderc/shaderc.hpp>
#include <spirv_glsl.hpp>

#include "rhi/RhiLog.h"

namespace SFE::Render {
	namespace {
		shaderc_shader_kind kindFromStage(const ShaderStage stage) {
			switch (stage) {
			case ShaderStage::Vertex: return shaderc_glsl_vertex_shader;
			case ShaderStage::Fragment: return shaderc_glsl_fragment_shader;
			case ShaderStage::Geometry: return shaderc_glsl_geometry_shader;
			case ShaderStage::Compute: return shaderc_glsl_compute_shader;
			case ShaderStage::TessControl: return shaderc_glsl_tess_control_shader;
			case ShaderStage::TessEval: return shaderc_glsl_tess_evaluation_shader;
			default: return shaderc_glsl_infer_from_source;
			}
		}

		shaderc::CompileOptions makeOptions() {
			shaderc::CompileOptions options;
			options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_2);
			options.SetOptimizationLevel(shaderc_optimization_level_zero);
			// No AddMacroDefinition("VULKAN", ...) here: targeting Vulkan makes glslang predefine
			// VULKAN itself (as 100), and adding it again with a different value fails the compile
			// with "Macro redefined". sfe.glsl only tests #ifdef VULKAN, so the predefined value is all
			// it needs.
			return options;
		}

		// OpenGL's rules: VULKAN not defined, sfe.glsl's OpenGL branch taken; every block, texture and image is given a
		// binding and every interface variable a location where the text leaves them out, as SPIR-V for OpenGL needs one
		// (the program binds each by its name after).
		shaderc::CompileOptions makeOpenGlOptions() {
			shaderc::CompileOptions options;
			options.SetTargetEnvironment(shaderc_target_env_opengl, shaderc_env_version_opengl_4_5);
			options.SetOptimizationLevel(shaderc_optimization_level_zero);
			options.SetAutoBindUniforms(true);
			options.SetAutoMapLocations(true);
			return options;
		}

		// Part of the cache key, so changing the compile options above invalidates every cached binary.
		constexpr std::string_view kOptionsKey = "vulkan1.2;O0";
		constexpr std::string_view kOpenGlOptionsKey = "opengl4.5;O0;autobind;automap";

		std::string hashOf(const std::string& source, const std::string_view optionsKey = kOptionsKey) {
			uint64_t hash = 14695981039346656037ull;
			const auto mix = [&hash](std::string_view bytes) {
				for (const char c : bytes) {
					hash ^= static_cast<unsigned char>(c);
					hash *= 1099511628211ull;
				}
			};
			mix(optionsKey);
			mix(source);
			char text[17];
			std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
			return text;
		}

		// A shader's name made a file name: a variant's ("x.fs?SFE_ROUND=1", ShaderBase::loadShaderCode) has '?' and others
		// that may not be in one on Windows.
		std::string cacheBase(const std::string_view name) {
			auto base = std::filesystem::path(name).filename().string();
			for (auto& c : base) {
				if (c == '?' || c == '&' || c == '=' || c == ':' || c == '*' || c == '"' || c == '<' || c == '>' || c == '|') {
					c = '_';
				}
			}
			return base;
		}

		std::string readText(const std::filesystem::path& path) {
			std::ifstream in(path, std::ios::binary);
			return in ? std::string(std::istreambuf_iterator<char>(in), {}) : std::string{};
		}

		std::vector<uint32_t> readSpirv(const std::filesystem::path& path) {
			std::ifstream in(path, std::ios::binary | std::ios::ate);
			const auto size = in ? static_cast<std::streamoff>(in.tellg()) : 0;
			if (size <= 0 || size % 4 != 0) {
				return {};
			}
			std::vector<uint32_t> code(static_cast<size_t>(size / 4));
			in.seekg(0);
			in.read(reinterpret_cast<char*>(code.data()), size);
			return in ? code : std::vector<uint32_t>{};
		}

		void writeCache(const std::filesystem::path& spv, const std::filesystem::path& key,
			const std::vector<uint32_t>& code, const std::string& hash)
		{
			std::error_code ec;
			std::filesystem::create_directories(spv.parent_path(), ec);
			std::ofstream out(spv, std::ios::binary | std::ios::trunc);
			out.write(reinterpret_cast<const char*>(code.data()), static_cast<std::streamsize>(code.size() * sizeof(uint32_t)));
			if (!out) {
				RhiLog::error("SPIR-V: cannot write %s", spv.string().c_str());
				return;
			}
			out.close();
			std::ofstream(key, std::ios::binary | std::ios::trunc) << hash;
		}
	}

	namespace {
		// `source` compiled with `options`, cached under <basename><suffix>.spv while its hash with `optionsKey` holds.
		std::vector<uint32_t> compileCached(const ShaderStage stage, const std::string_view name, const std::string& source,
			const std::filesystem::path& cacheDir, const std::function<void()>& beforeCompile, const shaderc::CompileOptions& options,
			const std::string_view optionsKey, const std::string_view suffix);
	}

	std::vector<uint32_t> compileSpirv(const ShaderStage stage, const std::string_view name, const std::string& source,
		const std::filesystem::path& cacheDir, const std::function<void()>& beforeCompile)
	{
		return compileCached(stage, name, source, cacheDir, beforeCompile, makeOptions(), kOptionsKey, "");
	}

	std::string glslForOpenGl(const ShaderStage stage, const std::string_view name, const std::string& source,
		const std::filesystem::path& cacheDir)
	{
		const auto code = compileCached(stage, name, source, cacheDir, {}, makeOpenGlOptions(), kOpenGlOptionsKey, ".gl");
		if (code.empty()) {
			return {};
		}
		try {
			spirv_cross::CompilerGLSL writer(code);
			// What the entry point reaches, and nothing else declared.
			const auto active = writer.get_active_interface_variables();
			writer.set_enabled_interface_variables(active);
			// The numbers each stage was given on its own (bindings, and the locations of textures and other plain
			// uniforms) left out: two stages given them apart disagree when linked, and the program binds each by its name.
			// The stages' inputs and outputs keep the locations the text gives them.
			const auto resources = writer.get_shader_resources(active);
			for (const auto* list : { &resources.uniform_buffers, &resources.storage_buffers, &resources.sampled_images,
				&resources.storage_images, &resources.separate_images, &resources.separate_samplers, &resources.atomic_counters,
				&resources.gl_plain_uniforms }) {
				for (const auto& resource : *list) {
					writer.unset_decoration(resource.id, spv::DecorationBinding);
					writer.unset_decoration(resource.id, spv::DecorationLocation);
				}
			}
			auto options = writer.get_common_options();
			options.version = 460;
			options.es = false;
			options.vulkan_semantics = false;
			options.enable_420pack_extension = true;
			// The text's own names for blocks and their members: the program finds them by those.
			options.emit_uniform_buffer_as_plain_uniforms = false;
			options.separate_shader_objects = false;
			writer.set_common_options(options);
			auto text = writer.compile();
			// Beside the SPIR-V it was written from, to read what the driver was given.
			if (!cacheDir.empty()) {
				std::ofstream(cacheDir / (cacheBase(name) + ".gl.glsl"), std::ios::binary | std::ios::trunc) << text;
			}
			return text;
		}
		catch (const std::exception& error) {
			RhiLog::error("OpenGL GLSL from SPIR-V failed (%s): %s", std::string(name).c_str(), error.what());
			return {};
		}
	}

	namespace {
	std::vector<uint32_t> compileCached(const ShaderStage stage, const std::string_view name, const std::string& source,
		const std::filesystem::path& cacheDir, const std::function<void()>& beforeCompile, const shaderc::CompileOptions& options,
		const std::string_view optionsKey, const std::string_view suffix)
	{
		if (source.empty()) {
			RhiLog::error("SPIR-V: no source for %s", std::string(name).c_str());
			return {};
		}

		const auto hash = hashOf(source, optionsKey);
		std::filesystem::path spv;
		std::filesystem::path key;
		if (!cacheDir.empty()) {
			const auto base = cacheBase(name);
			spv = cacheDir / (base + std::string(suffix) + ".spv");
			key = cacheDir / (base + std::string(suffix) + ".spv.hash");
			if (readText(key) == hash) {
				if (auto cached = readSpirv(spv); !cached.empty()) {
					return cached;
				}
			}
		}

		if (beforeCompile) {
			beforeCompile();
		}
		shaderc::Compiler compiler;
		const std::string nameText(name);
		const auto result = compiler.CompileGlslToSpv(source, kindFromStage(stage), nameText.c_str(), options);
		if (result.GetCompilationStatus() != shaderc_compilation_status_success) {
			RhiLog::error("SPIR-V compile failed (%s): %s", nameText.c_str(), result.GetErrorMessage().c_str());
			return {};
		}

		std::vector<uint32_t> code(result.cbegin(), result.cend());
		if (!cacheDir.empty()) {
			writeCache(spv, key, code, hash);
		}
		return code;
	}
	}

	std::string preprocessGlsl(const ShaderStage stage, const std::string_view name, const std::string& source) {
		shaderc::CompileOptions options;
		// OpenGL's: VULKAN not defined, sfe.glsl's OpenGL branch taken.
		options.SetTargetEnvironment(shaderc_target_env_opengl, shaderc_env_version_opengl_4_5);
		// One for the process: shaderc's compiler is used from several threads at once as it is made to be.
		static const shaderc::Compiler compiler;
		const std::string nameText(name);
		const auto result = compiler.PreprocessGlsl(source, kindFromStage(stage), nameText.c_str(), options);
		if (result.GetCompilationStatus() != shaderc_compilation_status_success) {
			RhiLog::error("GLSL preprocess failed (%s): %s", nameText.c_str(), result.GetErrorMessage().c_str());
			return {};
		}
		return std::string(result.cbegin(), result.cend());
	}
}
