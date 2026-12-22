#pragma once
#include <cstdint>

namespace SFE::ComponentsModule {
	// Response to a vector field. Values are also packed into the GPU material table.
	enum class Sway : uint8_t {
		None,
		Bend,
		Flutter
	};
}
