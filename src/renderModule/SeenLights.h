#pragma once

#include <algorithm>
#include <array>

#include "mathModule/Forward.h"

namespace SFE::Render {
	// The lights that shine into the eye the picture is seen by, as the application finds them each frame (a frame input gives them,
	// RenderData::seen): a lamp in the face dazzles by the light it throws there, however few pixels of the picture it takes. FinalPass
	// spreads each over the picture round the way to it, as the eye itself does, and has the eye adapt to them with the picture's
	// brightness. Neutral: none, and the eye as fast as the settings have it.
	struct SeenLight {
		Math::Vec3 way{};   // to it from the eye, unit, the world's
		Math::Vec3 light{}; // what of it falls on the eye, as it falls on a surface turned to it
	};
	struct SeenLights {
		static constexpr size_t kMost = 4; // kSfeSeenLights (sfe_post.glsl)
		std::array<SeenLight, kMost> lights{};
		size_t count = 0;
		float veil = 0.f;     // how bright the light spread over the picture is at its source, of its light
		float wide = 0.07f;   // radians off the source where half of that is left
		float dazzle = 0.f;   // the luminance the eye adapts to over the picture's own
		float toBright = 0.f; // how fast it adapts to more light and to less, per second; 0 the settings' adaptation speed
		float toDark = 0.f;
		float pupil = 1.f;    // what the pupil, quicker than the rest of the eye, lets in over what it would once used to the light

		// The brightest kMost of those given are kept.
		void add(const SeenLight& one) {
			const auto bright = [](const SeenLight& l) { return l.light.x + l.light.y + l.light.z; };
			if (count < kMost) {
				lights[count++] = one;
				return;
			}
			auto& least = *std::min_element(lights.begin(), lights.end(), [&](const SeenLight& a, const SeenLight& b) { return bright(a) < bright(b); });
			if (bright(one) > bright(least)) {
				least = one;
			}
		}
	};
}
