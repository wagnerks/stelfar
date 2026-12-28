#pragma once

#include <functional>
#include <string>

#include <json/forwards.h>

namespace SFE::PropertiesModule {
	// What the application does to a scene as it is read -- whole, with what it is over (SceneOver.h) --, before anything is made of it (a world laid out by its seed,
	// say): loadScene and reloadScene run it over the file's JSON.
	// `inputs`, where given, is everything the filter's result depends on besides the scene file, as text: the files it
	// reads, its code and the numbers that code reads (CodeIdentity::of; BinaryCache::build and Params::snapshot where
	// nobody knows which). The filtered scene is then kept in the cache by them and the file (cache/scene_<file's
	// name>_*.bin, the last few) and read from there while none changed: a filter given inputs is one whose result
	// follows from them alone.
	void setSceneFilter(std::function<void(Json::Value&)> filter, std::function<std::string()> inputs = {});
	// The scene at `path` read and run through the filter from now on, on a worker, while the application makes the rest
	// (its systems): loadScene(path) takes it, waiting for it where it is not done yet. The filter is set before.
	void readSceneAhead(const std::string& path);
	// What the application starts making of a scene read ahead, on the same worker once it is read (filtered or from the
	// cache), while the systems are still being made: work its components ask for anyway as the scene is made (a ground's
	// maps, kept by what they are made from), done by then. loadScene waits for it with the read. Never run for a scene
	// loadScene reads itself.
	void setSceneAhead(std::function<void(const Json::Value&)> work);
}
