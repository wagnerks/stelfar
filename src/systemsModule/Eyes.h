#pragma once

#include <optional>

#include "mathModule/Forward.h"

namespace SFE::SystemsModule {
	// Where the current camera (CameraSystem) is and the way it looks, a unit vector.
	struct Eyes {
		Math::Vec3 at;
		Math::Vec3 look;
	};
	// Nothing where there is no camera. The camera is let go of before this returns.
	std::optional<Eyes> cameraEyes();
}
