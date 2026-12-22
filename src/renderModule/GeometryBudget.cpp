#include "mathModule/Easing.h"
#include "renderModule/GeometryBudget.h"

#include <algorithm>
#include <cmath>

namespace SFE::Render {
	void GeometryBudget::step(float ms, float seconds, const GeometryBudgetSettings& settings) {
		if (settings.budgetMs <= 0.f) {
			*this = {};
			return;
		}
		if (ms < 0.f || !std::isfinite(ms)) {
			return;
		}
		// A hitch moves it no further than a quarter of a second does.
		seconds = std::clamp(std::isfinite(seconds) ? seconds : 0.f, 0.f, 0.25f);
		mSmoothed = mSmoothed < 0.f ? ms : mSmoothed + (ms - mSmoothed) * Math::eased(1.f / kSmoothing, seconds);

		const float most = std::log2((std::max)(settings.most, 1.f));
		const float off = std::abs(std::log2((std::max)(mSmoothed, 1e-6f) / settings.budgetMs));
		const float move = (std::max)(settings.rate, 0.f) * seconds * std::clamp(off / kFullRateOff, kLeastRate, 1.f);
		const float dead = std::clamp(settings.deadZone, 0.f, 0.9f);
		const float over = settings.budgetMs * (1.f + dead);
		const float under = settings.budgetMs * (1.f - dead);
		mOctaves = (std::min)(mOctaves, most);

		if (mGaveUp) {
			// What bought nothing given back, then held, till the time rises past where it gave up or falls under the budget.
			mOctaves = (std::max)(mOctaves - move, mGiveBackTo);
			if (mSmoothed <= mGaveUpMs * (1.f + dead) && mSmoothed >= under) {
				return;
			}
			mGaveUp = false;
			mFromMs = -1.f;
		}
		// An octave grown, waited on, then judged by what it took off the time: kept, and the next octave judged from
		// here, or given back. The time back within the budget meanwhile, it worked.
		if (mSettling > 0.f && mSmoothed > over) {
			mSettling -= seconds;
			if (mSettling <= 0.f) {
				if (mSmoothed > mFromMs * (1.f - kLeastGain)) {
					mGaveUp = true;
					mGaveUpMs = mSmoothed;
					mGiveBackTo = mFromOctaves;
					mFromMs = -1.f;
				}
				else {
					mFromMs = mSmoothed;
					mFromOctaves = mOctaves;
				}
			}
			return;
		}
		mSettling = 0.f;
		if (mSmoothed > over && mOctaves < most) {
			if (mFromMs < 0.f) {
				mFromMs = mSmoothed;
				mFromOctaves = mOctaves;
			}
			mOctaves = (std::min)(mOctaves + move, most);
			// Less than an octave is not judged: the time shows the scale a smoothing and a few frames late.
			if (mOctaves - mFromOctaves >= 1.f) {
				mSettling = kSettle;
			}
		}
		else if (mSmoothed < under) {
			mFromMs = -1.f;
			mOctaves = (std::max)(mOctaves - move, 0.f);
		}
		else {
			// Within the dead zone, or grown as far as it may: holds, and the growth being judged ends.
			mFromMs = -1.f;
		}
	}

	float GeometryBudget::scale() const {
		return std::exp2(mOctaves);
	}
}
