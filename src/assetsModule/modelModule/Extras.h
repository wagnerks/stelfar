#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "mathModule/Forward.h"

namespace AssetsModule {
	// What a model's file says of a node or a material over what its format has words for (glTF's extras): text by its key,
	// numbers in it set apart by spaces.
	using Extras = std::map<std::string, std::string>;

	// `key`'s text, empty where there is none.
	std::string extraText(const Extras& extras, const std::string& key);
	// `key`'s first number, `otherwise` where it has none.
	float extraNumber(const Extras& extras, const std::string& key, float otherwise);
	// All of `key`'s numbers, up to the first that is none.
	std::vector<float> extraNumbers(const Extras& extras, const std::string& key);
	// `key`'s three numbers, nothing where they are not three.
	std::optional<SFE::Math::Vec3> extraVector(const Extras& extras, const std::string& key);
}
