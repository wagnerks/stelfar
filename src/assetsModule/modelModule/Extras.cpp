#include "assetsModule/modelModule/Extras.h"

#include <sstream>

namespace AssetsModule {
	std::string extraText(const Extras& extras, const std::string& key) {
		const auto found = extras.find(key);
		return found == extras.end() ? std::string{} : found->second;
	}

	std::vector<float> extraNumbers(const Extras& extras, const std::string& key) {
		std::vector<float> numbers;
		if (const auto found = extras.find(key); found != extras.end()) {
			std::istringstream text(found->second);
			for (float number; text >> number;) {
				numbers.push_back(number);
			}
		}
		return numbers;
	}

	float extraNumber(const Extras& extras, const std::string& key, const float otherwise) {
		const auto numbers = extraNumbers(extras, key);
		return numbers.empty() ? otherwise : numbers.front();
	}

	std::optional<SFE::Math::Vec3> extraVector(const Extras& extras, const std::string& key) {
		const auto numbers = extraNumbers(extras, key);
		if (numbers.size() != 3) {
			return std::nullopt;
		}
		return SFE::Math::Vec3{ numbers[0], numbers[1], numbers[2] };
	}
}
