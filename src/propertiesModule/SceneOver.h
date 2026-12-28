#pragma once

#include <string>

#include <json/forwards.h>

namespace SFE::PropertiesModule {
	// A scene said by what it has other than another: a small one of a big one's ground, plants and people, with nothing of
	// them written twice. Its file names the other and what differs:
	//
	//     { "id": "one_tree", "Over": "scenes/forest.json", "Keep": ["terrain", "player"],
	//       "Children": [ { "id": "terrain", "Properties": { "TerrainComponent": { "size": 256, "roads": null } } } ] }
	//
	// "Keep" names the children of the other taken, by id; without it, all of them. A child of the same id is laid over its
	// own there, one of an id of its own comes after them. A node's components are laid over the other's member by member:
	// an object over an object by its members, null takes the member out, anything else -- a list too -- stands in its place.
	// The other may be over a third in its turn.
	//
	// `scene` laid over `under` so: "Over" and "Keep" are gone from what comes of it.
	Json::Value sceneOver(Json::Value under, const Json::Value& scene);

	// The scene file at `path` as it stands with all it is over: null, with why logged, where one of them is not there, does
	// not parse, or comes back to itself.
	Json::Value readSceneFile(const std::string& path);
	// The texts of those files, a scene over none not parsed for it: what a cache of it goes by. Empty where a file is not there.
	std::string sceneFileText(const std::string& path);
}
