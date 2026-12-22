#pragma once

#include <cstdint>

namespace SFE::ShaderModule {
	// How many times the shaders were read again from their files (the bridge's reloadShaders). What is kept of a shader's
	// source apart from its program (GeometryPass: how many rounds a material is drawn in) is read again when it moves.
	uint32_t shaderReloads();
	// Told by whatever reads the shaders again, once it has.
	void countShaderReload();
}
