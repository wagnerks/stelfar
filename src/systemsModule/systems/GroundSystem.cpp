#include "GroundSystem.h"

#include "propertiesModule/SceneEvents.h"
#include "systemsModule/Ground.h"

namespace SFE::SystemsModule {
	GroundSystem::GroundSystem() {
		Ground::take();
		PropertiesModule::onSceneLoaded(this, [](const PropertiesModule::SceneLoaded&) { Ground::take(); });
	}

	GroundSystem::~GroundSystem() {
		Ground::forget();
	}
}
