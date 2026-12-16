#pragma once

#include "mathModule/Forward.h"

namespace SFE::ComponentsModule {
	// World metres. The transform positions the centre of a sphere/shell (radius > 0)
	// or the bottom of an exponential layer (radius == 0). Coefficients are per metre.
	struct MediumComponent {
		float radius = 0.f;
		float innerRadius = 0.f;
		float scaleHeight = 10.f;
		float density = 1.f;
		float scattering = 0.01f;
		float absorption = 0.f;
		float anisotropy = 0.f;
		Math::Vec3 color{ 1.f, 1.f, 1.f };
	};
}
