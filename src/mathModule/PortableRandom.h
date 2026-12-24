#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

// Numbers drawn from a std::mt19937, the same on every system. The generator's own numbers are set by the standard to the bit;
// what std::uniform_real_distribution, uniform_int_distribution, discrete_distribution and shuffle make of them is each
// library's own. For what two machines draw apart from one seed and must agree on (PortableMath.h).
//
// Two draws in one expression, or in one call's arguments, come in whichever order the compiler takes them: each on a line of
// its own, or in braces ({ a(), b() } is taken from the left).
namespace SFE::Math::Portable {
	// The next 32 random bits.
	template<class Random>
	uint32_t bits(Random& random) {
		static_assert((Random::min)() == 0u && (Random::max)() == 0xFFFFFFFFu, "a generator of 32 bits, such as std::mt19937");
		return static_cast<uint32_t>(random());
	}

	// 0 to 1, never 1.
	template<class Random>
	float unit(Random& random) {
		return static_cast<float>(bits(random) >> 8) * (1.f / 16777216.f);
	}

	template<class Random>
	float between(Random& random, const float low, const float high) {
		return unit(random) * (high - low) + low;
	}

	// Below `many`, which is 1 at least: each as likely.
	template<class Random>
	uint32_t below(Random& random, const uint32_t many) {
		while (true) {
			const uint32_t drawn = bits(random);
			if (drawn / many < 0xFFFFFFFFu / many || 0xFFFFFFFFu % many == many - 1u) {
				return drawn % many;
			}
		}
	}

	// `least` to `most`, both of them too: each as likely.
	template<class Random>
	int whole(Random& random, const int least, const int most) {
		const uint32_t many = static_cast<uint32_t>(most) - static_cast<uint32_t>(least) + 1u;
		if (many == 0u) {
			return static_cast<int>(bits(random));
		}
		uint64_t product = static_cast<uint64_t>(bits(random)) * many;
		if (static_cast<uint32_t>(product) < many) {
			const uint32_t over = (0u - many) % many;
			while (static_cast<uint32_t>(product) < over) {
				product = static_cast<uint64_t>(bits(random)) * many;
			}
		}
		return static_cast<int>(static_cast<uint32_t>(least) + static_cast<uint32_t>(product >> 32));
	}

	template<class It, class Random>
	void shuffle(const It first, const It last, Random& random) {
		const auto count = std::distance(first, last);
		for (std::ptrdiff_t at = 1; at < count; ++at) {
			const auto other = static_cast<std::ptrdiff_t>(below(random, static_cast<uint32_t>(at + 1)));
			if (other != at) {
				std::iter_swap(first + at, first + other);
			}
		}
	}

	// One of several, each as often as its weight says: its number. Of none, or of weights that are all 0, the first.
	class Weighted {
	public:
		Weighted() = default;
		template<class It>
		Weighted(const It first, const It last) {
			double all = 0.0;
			for (It it = first; it != last; ++it) {
				all += static_cast<double>(*it);
			}
			double sum = 0.0;
			for (It it = first; it != last; ++it) {
				sum += all > 0.0 ? static_cast<double>(*it) / all : 0.0;
				mUpTo.push_back(sum);
			}
		}

		template<class Random>
		size_t operator()(Random& random) const {
			const uint64_t low = bits(random) >> 11;
			const uint64_t high = bits(random);
			const double at = static_cast<double>(low | high << 21) * (1.0 / 9007199254740992.0);
			if (mUpTo.empty()) {
				return 0;
			}
			const auto found = std::lower_bound(mUpTo.begin(), mUpTo.end() - 1, at);
			return static_cast<size_t>(found - mUpTo.begin());
		}

	private:
		std::vector<double> mUpTo; // each one's share of the weights and all before it
	};
}
