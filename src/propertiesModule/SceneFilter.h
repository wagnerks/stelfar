#pragma once

#include <functional>

#include <json/forwards.h>

namespace SFE::PropertiesModule {
	// What the application does to a scene as it is read, before anything is made of it (a world laid out by its seed,
	// say): loadScene and reloadScene run it over the file's JSON.
	void setSceneFilter(std::function<void(Json::Value&)> filter);
}
