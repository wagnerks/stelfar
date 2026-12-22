#pragma once

#include <vector>

#include "renderModule/GpuShared.h"

namespace SFE::Render {
	// A medium as the shaders read it: SfeMedium.
#include "../../bin/shaders/sfe_medium.glsl"

	// The scene's media (MediumComponent, docs/primitives.md): what the light in the air (VolumeLightPass) and the air itself
	// (MediaPass) are both worked out from, so the shafts of light are as thick as the haze they stand in.
	namespace Media {
		// Whether the scene has a medium that scatters or absorbs.
		bool any();
		// Those of them, at most kSfeMedia, as they stand now. The main thread's, as a pass gathers.
		std::vector<SfeMedium> gather();
	}
}
