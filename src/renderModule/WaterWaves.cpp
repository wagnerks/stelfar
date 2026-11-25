#include "renderModule/WaterWaves.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>

#include "core/Engine.h"
#include "core/Params.h"

namespace SFE::Render::WaterWaves {
	namespace {
		constexpr float kG = 9.81f;
		constexpr float kPi = 3.14159265f;
		// The spread over directions: cos^(2s) of half the angle off the wind, s this (a wind sea's near its peak is
		// narrower, its short waves wider; one for all).
		constexpr float kSpread = 4.f;
		// A train with less of its band than this is left out, faded out above it so none drops in or out at once.
		constexpr float kLeast = 0.03f;
		// gF/U^2 past which the sea is fully grown: JONSWAP's height there is Pierson-Moskowitz's 0.21 U^2 / g.
		constexpr float kGrown = 17000.f;

		float hashed(uint32_t n) {
			n ^= n >> 16;
			n *= 0x7feb352du;
			n ^= n >> 15;
			n *= 0x846ca68bu;
			n ^= n >> 16;
			return static_cast<float>(n & 0xffffffu) / static_cast<float>(0x1000000u);
		}

		// The angle between two directions, -pi..pi.
		float between(const float a, const float b) {
			float d = std::fmod(a - b, 2.f * kPi);
			if (d > kPi) {
				d -= 2.f * kPi;
			}
			if (d < -kPi) {
				d += 2.f * kPi;
			}
			return d;
		}

		std::mutex gMutex;
		Field gNow;
		std::atomic<uint64_t> gRaised{ 0 };
	}

	Field raised(const float alongX, const float alongZ, const float speed, const float gain) {
		Field field;
		// As WindComponent's direction: 0 toward +z, a quarter turn toward +x.
		const float wind = std::atan2(alongX, alongZ);
		const float bandWidth = std::sqrt(1.f / std::sqrt(kShorter)) - std::sqrt(std::sqrt(kShorter)); // dw / w of a band
		int count = 0;
		for (int b = 0; b < kBands; ++b) {
			auto& band = field.bands[b];
			const float length = kLongest * std::pow(kShorter, static_cast<float>(b));
			band.k = 2.f * kPi / length;
			band.omega = std::sqrt(kG * band.k);
			band.first = count;
			// Each way a little off its place round the circle (a train's own), so no two bands run the very same ways.
			std::array<float, kWays> way{};
			std::array<float, kWays> spread{};
			float sum = 0.f;
			for (int w = 0; w < kWays; ++w) {
				const uint32_t seed = static_cast<uint32_t>(b * kWays + w) * 2u + 1u;
				way[w] = (static_cast<float>(w) + (hashed(seed) - 0.5f) * 0.6f) * 2.f * kPi / static_cast<float>(kWays);
				spread[w] = std::pow(std::cos(0.5f * between(way[w], wind)), 2.f * kSpread);
				sum += spread[w];
			}
			for (int w = 0; w < kWays && count < kTrains; ++w) {
				float share = std::sqrt(spread[w] / (std::max)(sum, 1e-9f));
				if (share <= kLeast) {
					continue;
				}
				const float t = std::clamp((share - kLeast) / kLeast, 0.f, 1.f);
				share *= t * t * (3.f - 2.f * t);
				auto& train = field.trains[count++];
				train.kx = band.k * std::sin(way[w]);
				train.kz = band.k * std::cos(way[w]);
				train.phase = hashed(static_cast<uint32_t>(b * kWays + w) * 2u + 2u) * 2.f * kPi;
				train.share = share;
			}
			band.count = count - band.first;
		}
		field.count = count;

		const float wind2 = speed * speed;
		if (speed < 0.1f || gain <= 0.f) {
			return field;
		}
		for (int s = 0; s < kFetchSteps; ++s) {
			const float fetch = kFirstFetch * std::pow(2.f, static_cast<float>(s));
			const float grown = (std::min)(kG * fetch / wind2, kGrown);
			const float significant = 0.0016f * std::sqrt(grown) * wind2 / kG;
			const float period = 0.286f * std::cbrt(grown) * speed / kG;
			const float peak = 2.f * kPi / (std::max)(period, 1e-3f);
			const float m0 = significant * significant / 16.f;
			for (int b = 0; b < kBands; ++b) {
				const float w = field.bands[b].omega;
				// Pierson-Moskowitz's shape, scaled so that over all lengths it holds m0: 5 m0 wp^4 w^-5 e^(-5/4 (wp/w)^4).
				const float ratio = peak / w;
				const float density = 5.f * m0 * std::pow(ratio, 4.f) / w * std::exp(-1.25f * std::pow(ratio, 4.f));
				field.height[s * kBands + b] = gain * std::sqrt(2.f * density * bandWidth * w);
			}
		}
		return field;
	}

	float amplitude(const Field& field, const int band, const float fetch) {
		if (band < 0 || band >= kBands) {
			return 0.f;
		}
		const float steps = std::clamp(std::log2((std::max)(fetch, 1e-3f) / kFirstFetch), 0.f, static_cast<float>(kFetchSteps - 1));
		const int s0 = (std::min)(static_cast<int>(steps), kFetchSteps - 1);
		const int s1 = (std::min)(s0 + 1, kFetchSteps - 1);
		const float f = steps - static_cast<float>(s0);
		const float under = std::clamp(fetch / kFirstFetch, 0.f, 1.f);
		return (field.height[s0 * kBands + band] * (1.f - f) + field.height[s1 * kBands + band] * f) * under;
	}

	At at(const Field& field, const float x, const float z, const float fetch, const float seconds, const float shortest) {
		At out;
		float energy = 0.f;
		float byK = 0.f;
		for (int b = 0; b < kBands; ++b) {
			const auto& band = field.bands[b];
			if (band.k <= 0.f || 2.f * kPi / band.k < shortest) {
				break;
			}
			const float a = amplitude(field, b, fetch);
			if (a < 1e-5f) {
				continue;
			}
			for (int t = band.first; t < band.first + band.count; ++t) {
				const auto& train = field.trains[t];
				const float h = a * train.share;
				// As sfe_waves.glsl sums it, in floats the same way.
				const float phase = train.kx * x + train.kz * z - band.omega * seconds + train.phase;
				const float s = std::sin(phase);
				const float c = std::cos(phase);
				out.height += h * s;
				out.slopeX += h * train.kx * c;
				out.slopeZ += h * train.kz * c;
				// Deep water's orbit at the surface: forward along the way it runs on a crest, back in a trough, up as the
				// surface rises.
				const float orbit = h * band.omega / band.k;
				out.flowX += orbit * train.kx * s;
				out.flowZ += orbit * train.kz * s;
				out.flowY -= h * band.omega * c;
				energy += h * h;
				byK += h * h * band.k;
			}
		}
		out.wavenumber = energy > 0.f ? byK / energy : 0.f;
		return out;
	}

	void Patch::sample(const Field& field, const float x, const float z, const float size, const float step, const float fetch, const float seconds) {
		mStep = (std::max)(step, 0.01f);
		mSide = (std::max)(2, static_cast<int>(std::ceil(size / mStep)) + 1);
		mX0 = x - 0.5f * mStep * static_cast<float>(mSide - 1);
		mZ0 = z - 0.5f * mStep * static_cast<float>(mSide - 1);
		mPoints.assign(static_cast<size_t>(mSide) * static_cast<size_t>(mSide), At{});
		float energy = 0.f;
		float byK = 0.f;
		for (int b = 0; b < kBands; ++b) {
			const auto& band = field.bands[b];
			if (band.k <= 0.f || 2.f * kPi / band.k < shortest()) {
				break;
			}
			const float a = amplitude(field, b, fetch);
			if (a < 1e-5f) {
				continue;
			}
			for (int t = band.first; t < band.first + band.count; ++t) {
				const auto& train = field.trains[t];
				const float h = a * train.share;
				const float orbit = h * band.omega / band.k;
				energy += h * h;
				byK += h * h * band.k;
				// Along the grid a train's phase goes up by the same step each point: its sine and cosine turned on by that
				// step's, instead of worked out at each.
				const float stepI = train.kx * mStep;
				const float stepJ = train.kz * mStep;
				const float turnIC = std::cos(stepI), turnIS = std::sin(stepI);
				const float turnJC = std::cos(stepJ), turnJS = std::sin(stepJ);
				const float base = train.kx * mX0 + train.kz * mZ0 - band.omega * seconds + train.phase;
				float rowC = std::cos(base), rowS = std::sin(base);
				for (int j = 0; j < mSide; ++j) {
					float c = rowC, s = rowS;
					At* point = &mPoints[static_cast<size_t>(j) * mSide];
					for (int i = 0; i < mSide; ++i, ++point) {
						point->height += h * s;
						point->slopeX += h * train.kx * c;
						point->slopeZ += h * train.kz * c;
						point->flowX += orbit * train.kx * s;
						point->flowZ += orbit * train.kz * s;
						point->flowY -= h * band.omega * c;
						const float nextC = c * turnIC - s * turnIS;
						s = s * turnIC + c * turnIS;
						c = nextC;
					}
					const float nextC = rowC * turnJC - rowS * turnJS;
					rowS = rowS * turnJC + rowC * turnJS;
					rowC = nextC;
				}
			}
		}
		mWavenumber = energy > 0.f ? byK / energy : 0.f;
		for (auto& point : mPoints) {
			point.wavenumber = mWavenumber;
		}
	}

	At Patch::at(const float x, const float z) const {
		if (mSide == 0) {
			return {};
		}
		const float u = std::clamp((x - mX0) / mStep, 0.f, static_cast<float>(mSide - 1));
		const float v = std::clamp((z - mZ0) / mStep, 0.f, static_cast<float>(mSide - 1));
		const int i = (std::min)(static_cast<int>(u), mSide - 2);
		const int j = (std::min)(static_cast<int>(v), mSide - 2);
		const float fu = u - static_cast<float>(i);
		const float fv = v - static_cast<float>(j);
		const auto& a = mPoints[static_cast<size_t>(j) * mSide + i];
		const auto& b = mPoints[static_cast<size_t>(j) * mSide + i + 1];
		const auto& c = mPoints[static_cast<size_t>(j + 1) * mSide + i];
		const auto& d = mPoints[static_cast<size_t>(j + 1) * mSide + i + 1];
		const auto mix = [&](const float At::*field) {
			return (a.*field * (1.f - fu) + b.*field * fu) * (1.f - fv) + (c.*field * (1.f - fu) + d.*field * fu) * fv;
		};
		At out;
		out.height = mix(&At::height);
		out.slopeX = mix(&At::slopeX);
		out.slopeZ = mix(&At::slopeZ);
		out.flowX = mix(&At::flowX);
		out.flowY = mix(&At::flowY);
		out.flowZ = mix(&At::flowZ);
		out.wavenumber = mWavenumber;
		return out;
	}

	float windSpeed(const float strength) {
		static float& atFull = SFE::Params::value("Water", "wind speed", 12.f, { .help = "Metres a second of wind at a wind's "
			"full strength (WindComponent's 1, a strong breeze): what raises the waves.", .min = 0.f, .max = 30.f });
		return (std::max)(strength, 0.f) * atFull;
	}

	void raise(const float alongX, const float alongZ, const float strength) {
		static float& gain = SFE::Params::value("Water", "wave height", 1.f, { .help = "The waves the wind raises, times "
			"the heights measured on lakes and seas of their fetch (0 still water).", .min = 0.f, .max = 4.f });
		auto field = raised(alongX, alongZ, windSpeed(strength), gain);
		std::lock_guard lock(gMutex);
		gNow = field;
		gRaised.fetch_add(1, std::memory_order_release);
	}

	const Field& now() {
		// Each thread's own copy, taken again only when they were raised anew: asked for each floating thing, each step.
		thread_local Field copy;
		thread_local uint64_t seen = ~uint64_t{ 0 };
		const uint64_t raised = gRaised.load(std::memory_order_acquire);
		if (raised != seen) {
			std::lock_guard lock(gMutex);
			copy = gNow;
			seen = raised;
		}
		return copy;
	}

	float clock() {
		// Asked of an engine that is there: instance() would make one.
		return SFE::Singleton<SFE::Engine>::isAlive() ? static_cast<float>(std::fmod(SFE::Engine::instance()->animationClock(), 3600.0)) : 0.f;
	}
}
