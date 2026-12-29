#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// GLSL -> SPIR-V with in-process shaderc. `source` is include-expanded GLSL; `name` is only used for
	// the cache file name and messages. With a cache directory it is kept as <cacheDir>/<basename>.<hash of
	// the text>.spv, so any change to the text -- an included file too -- compiles anew and leaves what
	// other texts of the name made, the last few of them. An empty directory compiles every time.
	// `beforeCompile` runs only when a compile actually happens. Returns an empty vector on failure: never the previous, stale binary.
	std::vector<uint32_t> compileSpirv(ShaderStage stage, std::string_view name, const std::string& source,
		const std::filesystem::path& cacheDir, const std::function<void()>& beforeCompile = {});

	// What a backend keeps of a module's text once it is compiled, to tell whether the text read again is another one
	// (reloadShaders): a hash. The texts themselves, their includes in, take half a megabyte a module.
	uint64_t shaderTextKey(std::string_view source);

	// `source` (include-expanded GLSL) as OpenGL is given it: compiled to SPIR-V by OpenGL's rules (VULKAN not defined,
	// sfe.glsl's OpenGL branch), then written back as GLSL 4.60 by SPIRV-Cross with only what the stage's entry point
	// reaches -- its functions, and the blocks, textures and images it uses. A driver that gives every block a shader
	// declares a unit of its own, used or not (NVIDIA's OpenGL: 16 storage blocks a stage), then binds what a shader
	// uses, whatever a header shared by many declares. Names are kept, so the program finds each by its name as before.
	// The SPIR-V cached as compileSpirv's, under <basename>.gl.<hash>.spv. Empty on failure, said in the log.
	std::string glslForOpenGl(ShaderStage stage, std::string_view name, const std::string& source,
		const std::filesystem::path& cacheDir);

	// `source` (include-expanded GLSL) through the preprocessor alone, as OpenGL's compiler takes it: the branches its
	// #if lines leave in, no comments. For what reads a shader's text and must not see what is switched off or only
	// mentioned. Empty if the preprocessor fails.
	std::string preprocessGlsl(ShaderStage stage, std::string_view name, const std::string& source);
}
