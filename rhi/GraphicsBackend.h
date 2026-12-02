#pragma once

namespace SFE::Render {

	enum class GraphicsBackend {
		OpenGL,
		Vulkan,
		// No window and no GPU: every call succeeds and draws nothing. For running the game without a picture.
		None,
		// Windows only: Direct3D 11 and 12, drawing from the same GLSL through SPIR-V and HLSL.
		D3D11,
		D3D12,
	};

	// From STELFORGE_BACKEND, then --backend. False, with the backend unchanged, when a name is not one of
	// opengl/gl, vulkan/vk, none/null, d3d11/dx11, d3d12/dx12.
	bool configureGraphicsBackend(int argc, char** argv);
	GraphicsBackend activeGraphicsBackend();
	const char* graphicsBackendName(GraphicsBackend backend);

}
