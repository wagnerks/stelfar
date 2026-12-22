#pragma once

#include <algorithm>
#include <cstdint>

namespace AssetsModule::Streaming {
	// The shares of what is asked held so that all of it fits the budget: `unseen` of what all users ask for, `seen` of what
	// those seen on the last frame do. The unseen give way first, down to nothing, and only then the seen. Both 1: every
	// need whole.
	struct Fit {
		float seen = 1.f;
		float unseen = 1.f;
	};

	// The two shares as one step, 0 to 2: from 2 down the unseen give way, from 1 down the seen.
	inline Fit fitAt(const float step) {
		return { std::clamp(step, 0.f, 1.f), std::clamp(step - 1.f, 0.f, 1.f) };
	}
	inline float stepOf(const Fit fit) {
		return fit.seen < 1.f ? (std::max)(0.f, fit.seen) : 1.f + std::clamp(fit.unseen, 0.f, 1.f);
	}

	// The largest fit whose asks are within `budget`: every need whole where that is, nothing but what is held whatever is
	// asked where not even that is. `asked` the bytes asked for at a fit, which only grow with its step. Raised past `last`,
	// the fit held now, only as far as the asks fit in the `lowerAt` share of the budget, so that what is held does not go
	// back and forth on the budget's edge.
	template <class Asked>
	Fit fitWithin(const uint64_t budget, const float lowerAt, const Fit last, const Asked& asked) {
		// Halved toward it: 25 halvings put it within a texel in 16 million of a level's edge.
		const auto stepWithin = [&](const uint64_t limit) {
			if (asked(fitAt(2.f)) <= limit) {
				return 2.f;
			}
			float low = 0.f;
			float high = 2.f;
			for (int halving = 0; halving < 25; ++halving) {
				const float middle = 0.5f * (low + high);
				(asked(fitAt(middle)) <= limit ? low : high) = middle;
			}
			return low;
		};
		const float lastStep = stepOf(last);
		float step = stepWithin(budget);
		if (step > lastStep) {
			step = (std::max)(lastStep, stepWithin(static_cast<uint64_t>(static_cast<double>(budget) * lowerAt)));
		}
		return fitAt(step);
	}
}
