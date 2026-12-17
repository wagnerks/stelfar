#pragma once

#include "systemsModule/SystemBase.h"

namespace SFE::SystemsModule {
	// Keeps SFE::Ground (systemsModule/Ground.h) to the world: the heightfields there when it is made and in each scene
	// loaded after. Made with the scene's core (Modules::addSceneCore); never ticked.
	class GroundSystem final : public ecss::System {
	public:
		GroundSystem();
		~GroundSystem() override;
	};
}
