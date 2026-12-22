#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "rhi/RenderHardwareInterface.h"

// The shaders of the Direct3D backends: the GLSL every backend draws from, compiled to SPIR-V as for Vulkan
// (compileSpirv), written out as HLSL by SPIRV-Cross and that compiled by FXC (shader model 5.0, Direct3D 11) or DXC
// (shader model 6, Direct3D 12). Windows only.
namespace SFE::Render::D3DShader {
	enum class ResourceKind : uint8_t { UniformBuffer, StorageBuffer, Texture, StorageImage };

	// A descriptor a module's entry point reaches.
	struct Resource {
		uint32_t set = 0;
		uint32_t binding = 0;
		ResourceKind kind = ResourceKind::UniformBuffer;
		uint32_t count = 1;      // an array's length; 0 a runtime array
		bool writable = false;   // a storage buffer or image it writes
	};

	struct Reflection {
		bool ok = false;
		std::string error;
		std::vector<Resource> resources;      // only what the entry point reaches
		std::vector<uint32_t> inputLocations;  // a vertex shader's attributes, a fragment shader's varyings
		std::vector<uint32_t> outputLocations; // a vertex shader's varyings, a fragment shader's colour outputs
		uint32_t pushConstantSize = 0;
		uint32_t localSize[3] = { 1, 1, 1 };   // a compute shader's work group
	};
	Reflection reflect(const std::vector<uint32_t>& spirv);

	// Where one descriptor (set, binding) lands in HLSL: a register in each class it may be declared as -- a uniform
	// buffer a cbv, a texture an srv and a sampler, a storage buffer an srv where it is only read and a uav where written,
	// a storage image a uav -- all in one space. An array takes as many registers from there.
	struct Slot {
		uint32_t set = 0;
		uint32_t binding = 0;
		uint32_t cbv = 0;
		uint32_t srv = 0;
		uint32_t uav = 0;
		uint32_t sampler = 0;
		uint32_t space = 0;
		// A storage buffer some stage of the pipeline writes: a uav in this stage too, though it only reads it, so every
		// stage sees the one view the pipeline binds.
		bool writable = false;
	};

	struct HlslOptions {
		uint32_t shaderModel = 50;        // 50: FXC; 60 and past: DXC
		// The stage that hands the rasterizer its positions: y negated, so a picture lies in memory as it does on Vulkan
		// (Direct3D's framebuffer rows run from the top, Vulkan's clip y from the bottom row of memory up).
		bool lastBeforeRaster = false;
		// OpenGL's clip z of -1..1 into Direct3D's 0..1 (a pass without RenderPassDepthAttachmentDesc::clipZeroToOne).
		bool halveClipZ = false;
		// Every storage buffer declared to be read and written (RWByteAddressBuffer, a uav), even one only read.
		bool storageBuffersAsUav = false;
		// A combined sampler's sampler declared without a register: the compiler numbers those the shader samples with,
		// and the caller reads them back from its reflection (Direct3D 11's 16 a stage then go to textures sampled only).
		bool samplersByCompiler = false;
		std::vector<Slot> slots;          // every descriptor the module uses
		uint32_t pushRegister = 0;        // the push constants' cbuffer
		uint32_t pushSpace = 0;
		uint32_t vertexInfoRegister = 0;  // below shader model 6.8: the draw's base vertex and instance (SPIRV_Cross_VertexInfo)
		uint32_t vertexInfoSpace = 0;
		uint32_t workgroupsRegister = 0;  // a compute shader's gl_NumWorkGroups, which HLSL lacks: the dispatch's group counts
		uint32_t workgroupsSpace = 0;     // (SPIRV_Cross_NumWorkgroups, three uints)
		// Locations of outputs the next stage does not read, made private: Direct3D links stages register by register,
		// so both sides must declare the same varyings in the same order.
		std::vector<uint32_t> unreadOutputs;
	};

	struct Hlsl {
		std::string text;
		std::string error;
		bool usesVertexInfo = false; // reads SPIRV_Cross_VertexInfo
		bool usesWorkgroups = false; // reads SPIRV_Cross_NumWorkgroups: the backend gives it each dispatch's group counts
	};
	Hlsl toHlsl(const std::vector<uint32_t>& spirv, ShaderStage stage, const HlslOptions& options);

	// The bytecode of `hlsl` for the stage: DXBC by FXC for shader model 5.0, DXIL by DXC for 6.x. Kept under `cacheDir`
	// (when not empty) by a hash of the text, the profile and the compiler's flags. Empty, with `error` set, on failure.
	std::vector<uint8_t> compile(const std::string& hlsl, ShaderStage stage, uint32_t shaderModel, std::string_view name,
		const std::filesystem::path& cacheDir, std::string& error);

	// Whether DXC could be loaded (beside the executable, or from the Windows SDK the engine was built with).
	bool dxcAvailable();
}
