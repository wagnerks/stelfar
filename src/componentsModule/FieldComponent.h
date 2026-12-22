#pragma once

#include <cstdint>

#include "mathModule/Forward.h"

namespace SFE::ComponentsModule {
	// A value every point of space has (docs/primitives.md, Fields), placed by its entity's transform: a planet's gravity,
	// a flat world's, a wind. Fields of one role add up (SFE::Fields::at).
	struct FieldComponent {
		enum class Role : uint8_t {
			Gravity, // metres a second squared; the local up is against it (SFE::Fields::up)
			Wind,    // 0 still air, 1 a strong breeze
		};
		enum class Shape : uint8_t {
			Uniform, // `direction` times `strength` everywhere
			Radial,  // towards the transform's origin, `strength` at `reference` metres from it, as (reference / distance)
			         // to the power `falloff`; a negative strength pushes away
		};
		Role role = Role::Wind;
		Shape shape = Shape::Uniform;
		// Kept when the strength is 0, so what turns with it keeps its way.
		Math::Vec3 direction{ 1.f, 0.f, 0.f };
		float strength = 0.f;
		float reference = 1.f;
		float falloff = 2.f;
	};
}
