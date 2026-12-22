#pragma once

#include <cstdint>

namespace SFE::ComponentsModule {
	// On a heightfield's entity (HeightfieldComponent, a TransformComponent where it stands): the ground the scatter's
	// layers grow on (Render::Scatter), drawn round the camera by ScatterPass. The first such field in the world is taken,
	// and each scene loaded after with one in place of the one before.
	struct ScatterComponent {
		// The layers that grow here, a bit each by their order of declaration (Scatter::add); all of them by default.
		uint64_t layers = ~0ull;
	};
}

using SFE::ComponentsModule::ScatterComponent;
