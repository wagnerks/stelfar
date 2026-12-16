#pragma once

#include <cstdint>

#include "mathModule/Forward.h"

// What C++ and the shaders share is written once, in the shaders: a struct the GPU reads -- a buffer's record, a uniform
// block's, a push constant block's -- is declared in a shader file (bin/shaders/*.glsl) outside its `#ifndef
// SFE_SHARED_TYPES` part, and C++ compiles that very text, in one header of its own (the file's home), in the namespace
// the C++ reads it in:
//
//     namespace SFE {
//     #include "../../../bin/shaders/sfe_gpu_meshes.glsl"
//     }
//
// so the two cannot part. Anything else that reads it includes that header; a shared file that names another's struct
// includes that file, and its home that one's home first. A block a shader declares holds the struct as its one member, named as the block's instance
// was (`uniform Frame { SfeFrame frame; };`), and what C++ fills and hands over is that struct.
//
// Written in what GLSL and C++ share: structs of the types below, arrays of them by a constant's length, constants
// (`const uint k = 6u;`), comments. C++ makes one with `{}`, every member zero but those given another by SFE_INIT
// (`uint count SFE_INIT(1u);`), which GLSL reads as nothing (sfe_shared.glsl, which every shared file includes first).
//
// Here the GLSL types as C++ lays them out: each as big as std430 makes it and aligned as std430 aligns it, but a vec3
// (and uvec3), which C++ cannot both align to 16 and keep at 12 bytes: one stands where std430 puts it only on a 16-byte
// boundary. A uniform or push constant block lays its struct out by std140 as well (OpenGL's push constants are a
// uniform block), which parts from std430 in an array of scalars or of vec2s and in a struct's size; Direct3D's constant
// buffers by HLSL's packing, which parts from std140 where a vec2 follows one scalar. The engine's test SharedTypes
// compares every member of every shared struct with where the compiled shader puts it, by each layout its blocks use.
#define SFE_SHARED_TYPES
#define SFE_INIT(...) = __VA_ARGS__

namespace SFE::Render::Glsl {
	using uint = std::uint32_t;

	// A GLSL vector or matrix: the Math type it is, aligned as std430 aligns it, walked as an array (std::begin, std::copy).
#define SFE_GLSL_TYPE(Name, Align, Base, Element, Count)                                      \
	struct alignas(Align) Name : Base {                                                     \
		using Base::Base;                                                                   \
		Name() = default;                                                                   \
		Name(const Base& v) : Base(v) {}                                                    \
		Element* begin() { return reinterpret_cast<Element*>(this); }                       \
		const Element* begin() const { return reinterpret_cast<const Element*>(this); }     \
		Element* end() { return begin() + (Count); }                                        \
		const Element* end() const { return begin() + (Count); }                            \
	}
	// Each base by one name, as the macro inherits its constructors by it.
	using FVector2 = Math::Vec2;
	using FVector3 = Math::Vec3;
	using FVector4 = Math::Vec4;
	using UVector2 = Math::Vector<uint, 2>;
	using UVector3 = Math::Vector<uint, 3>;
	using UVector4 = Math::Vector<uint, 4>;
	using IVector2 = Math::IVec2;
	using IVector4 = Math::IVec4;
	using FMatrix4 = Math::Mat4;
	SFE_GLSL_TYPE(vec2, 8, FVector2, float, 2);
	SFE_GLSL_TYPE(vec3, 4, FVector3, float, 3);
	SFE_GLSL_TYPE(vec4, 16, FVector4, float, 4);
	SFE_GLSL_TYPE(uvec2, 8, UVector2, uint, 2);
	SFE_GLSL_TYPE(uvec3, 4, UVector3, uint, 3);
	SFE_GLSL_TYPE(uvec4, 16, UVector4, uint, 4);
	SFE_GLSL_TYPE(ivec2, 8, IVector2, int, 2);
	SFE_GLSL_TYPE(ivec4, 16, IVector4, int, 4);
	// Column-major, a column a vec4: std430's and std140's mat4 alike.
	SFE_GLSL_TYPE(mat4, 16, FMatrix4, float, 16);
#undef SFE_GLSL_TYPE

	static_assert(sizeof(vec2) == 8 && alignof(vec2) == 8 && sizeof(vec3) == 12 && sizeof(vec4) == 16 && alignof(vec4) == 16);
	static_assert(sizeof(uvec2) == 8 && sizeof(uvec3) == 12 && sizeof(uvec4) == 16 && alignof(uvec4) == 16);
	static_assert(sizeof(ivec2) == 8 && sizeof(ivec4) == 16 && sizeof(mat4) == 64 && alignof(mat4) == 16);
}

// In SFE, so a shared file's text compiles in any of its namespaces.
namespace SFE {
	using Render::Glsl::uint;
	using Render::Glsl::vec2;
	using Render::Glsl::vec3;
	using Render::Glsl::vec4;
	using Render::Glsl::uvec2;
	using Render::Glsl::uvec3;
	using Render::Glsl::uvec4;
	using Render::Glsl::ivec2;
	using Render::Glsl::ivec4;
	using Render::Glsl::mat4;
}
