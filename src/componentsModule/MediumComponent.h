#pragma once

#include <cstdint>

#include "mathModule/Forward.h"

namespace SFE::ComponentsModule {
	// A volume of matter light passes through and scatters off (docs/primitives.md, Media): a planet's air, a valley's
	// mist, a lake's water, a room's smoke. Placed by its entity's transform; lit by every directional light and by the
	// environment, all of them integrated alike by MediaPass. World metres, coefficients per metre.
	struct MediumComponent {
		enum class Shape : uint8_t {
			// All on the side of the plane through the transform's origin its local +Y points to, thinning away from the
			// plane over `scaleHeight`, even with none.
			Layer,
			// Between `innerRadius` and `radius` round the transform's origin, even.
			Shell,
			// The transform's unit cube (-0.5..0.5 on each axis, scaled and turned with it), even.
			Box,
		};
		Shape shape = Shape::Layer;
		float radius = 0.f;
		float innerRadius = 0.f;
		float scaleHeight = 10.f;
		float density = 1.f;
		float scattering = 0.01f;
		float absorption = 0.f;
		float anisotropy = 0.f;
		Math::Vec3 color{ 1.f, 1.f, 1.f };
		// Its density varied by a noise over it, read where a ray is four of the pattern's sizes out: the metres across
		// its pattern (0 for none), how far it goes (0..1: the density from 1 - strength to 1 + strength times its own),
		// and how the pattern drifts, world metres a second.
		float noiseScale = 0.f;
		float noiseStrength = 0.f;
		Math::Vec3 noiseVelocity{};
	};
}
