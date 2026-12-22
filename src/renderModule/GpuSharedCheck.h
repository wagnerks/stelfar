#pragma once

#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// What keeps a struct C++ and the shaders share (GpuShared.h) one: the C++ compiles the shader's text, and this checks the
// layout C++ gives it against where the compiled shader puts every member. The engine's test SharedTypes runs it over the
// engine's shared files, an application's tests over its own.
namespace SFE::Render::GpuSharedCheck {
	// The shared structs a shader file declares outside its `#ifndef SFE_SHARED_TYPES` part, in order. Empty for a file
	// that does not include sfe_shared.glsl: not a shared file.
	std::vector<std::string> declared(const std::string& text);

	// The shared structs a uniform or push constant block of the shaders in `texts` holds as its one member: these are laid
	// out by std140 and by HLSL's packing as well as by std430.
	std::set<std::string> inBlocks(const std::vector<std::string>& texts);

	// Where C++ and the shader part over the struct `type` of shared file `file` (a path ShaderBase::loadShaderCode takes,
	// "shaders/sfe_scene.glsl"), whose C++ size is `cppSize`: one line each, a member at another offset, an array of
	// another stride, the struct of another size. By std430; with `inBlock`, by std140 and HLSL's packing too, where its
	// size must also be a multiple of 16. Empty when they agree.
	std::vector<std::string> mismatches(std::string_view file, std::string_view type, size_t cppSize, bool inBlock);
	// The same over a shared file's text (`text`, its includes already in it, as ShaderBase::loadShaderCode gives it), `name` naming it in what it says.
	std::vector<std::string> mismatchesIn(const std::string& text, std::string_view name, std::string_view type, size_t cppSize, bool inBlock);
}
