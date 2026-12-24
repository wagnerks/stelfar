#pragma once

#include <algorithm>
#include <cmath>

#include "PortableMath.h"

namespace SFE::Math {
	// The share of the way to what it follows that a thing covers in `seconds`, `rate` a second: `now += (wanted - now) *
	// eased(rate, dt)` closes in quickly at first and ever slower, alike however the time is cut into frames, and never
	// goes past. 1 / rate is the seconds in which it covers 63 % of it. None in no time.
	inline float eased(const float rate, const float seconds) {
		return 1.f - Portable::exp(-(std::max)(rate, 0.f) * (std::max)(seconds, 0.f));
	}
}
