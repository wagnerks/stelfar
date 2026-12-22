#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <type_traits>
#include <vector>
#include "multithreading/Tasks.h"

// Periodic noise primitives shared by application textures and the engine's slope fields.
namespace SFE::Render::NoiseSampling {
	constexpr float kTwoPi = 2.f * std::numbers::pi_v<float>;

	// Random numbers of our own (splitmix64): the same on every compiler and library, as the standard's distributions
	// are not.
	class Random {
	public:
		explicit Random(const uint64_t seed) : mState(seed * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull) {}

		uint64_t next() {
			uint64_t z = (mState += 0x9E3779B97F4A7C15ull);
			z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
			z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
			return z ^ (z >> 31);
		}
		// 0 to 1, 1 not included.
		double uniform() { return static_cast<double>(next() >> 11) * 0x1.0p-53; }
		// Normally distributed, mean 0, deviation 1 (Box-Muller).
		double normal() {
			const double u = 1.0 - uniform();
			return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * std::numbers::pi * uniform());
		}

	private:
		uint64_t mState;
	};

	inline int wrap(const int i, const int n) {
		const int m = i % n;
		return m < 0 ? m + n : m;
	}

	inline float quintic(const float t) {
		return t * t * t * (t * (t * 6.f - 15.f) + 10.f);
	}

	// A jittered point in each cell of a grid `n` cells a side that wraps, in 3D: Worley noise.
	struct Points3 {
		int n;
		std::vector<float> at; // x, y, z of a cell's point, the cells x fastest, then y, then z

		Points3(const int cells, const uint64_t seed) : n(cells), at(static_cast<size_t>(cells) * cells * cells * 3) {
			Random random(seed);
			for (auto& v : at) {
				v = static_cast<float>(random.uniform());
			}
		}

		// One less the distance, `scale` times what it is in cells, from (x, y, z), in cells, to the nearest point; 0..1.
		float near(const float x, const float y, const float z, const float scale = 1.f) const {
			const int cx = static_cast<int>(std::floor(x));
			const int cy = static_cast<int>(std::floor(y));
			const int cz = static_cast<int>(std::floor(z));
			float best = 1e9f;
			for (int dz = -1; dz <= 1; ++dz) {
				const size_t kz = static_cast<size_t>(wrap(cz + dz, n));
				for (int dy = -1; dy <= 1; ++dy) {
					const size_t ky = static_cast<size_t>(wrap(cy + dy, n));
					for (int dx = -1; dx <= 1; ++dx) {
						const size_t kx = static_cast<size_t>(wrap(cx + dx, n));
						const float* p = &at[((kz * n + ky) * n + kx) * 3];
						const float ex = static_cast<float>(cx + dx) + p[0] - x;
						const float ey = static_cast<float>(cy + dy) + p[1] - y;
						const float ez = static_cast<float>(cz + dz) + p[2] - z;
						best = (std::min)(best, ex * ex + ey * ey + ez * ez);
					}
				}
			}
			return 1.f - std::clamp(std::sqrt(best) * scale, 0.f, 1.f);
		}
	};

	// The same in 2D.
	struct Points2 {
		int n;
		std::vector<float> at; // x, y of a cell's point, the cells x fastest

		Points2(const int cells, const uint64_t seed) : n(cells), at(static_cast<size_t>(cells) * cells * 2) {
			Random random(seed);
			for (auto& v : at) {
				v = static_cast<float>(random.uniform());
			}
		}

		float near(const float x, const float y, const float scale = 1.f) const {
			const int cx = static_cast<int>(std::floor(x));
			const int cy = static_cast<int>(std::floor(y));
			float best = 1e9f;
			for (int dy = -1; dy <= 1; ++dy) {
				const size_t ky = static_cast<size_t>(wrap(cy + dy, n));
				for (int dx = -1; dx <= 1; ++dx) {
					const size_t kx = static_cast<size_t>(wrap(cx + dx, n));
					const float* p = &at[(ky * n + kx) * 2];
					const float ex = static_cast<float>(cx + dx) + p[0] - x;
					const float ey = static_cast<float>(cy + dy) + p[1] - y;
					best = (std::min)(best, ex * ex + ey * ey);
				}
			}
			return 1.f - std::clamp(std::sqrt(best) * scale, 0.f, 1.f);
		}
	};

	// A unit gradient at each corner of a grid `n` cells a side that wraps, in 3D: Perlin noise, about -1..1.
	struct Gradients3 {
		int n;
		std::vector<float> at;

		Gradients3(const int cells, const uint64_t seed) : n(cells), at(static_cast<size_t>(cells) * cells * cells * 3) {
			Random random(seed);
			for (size_t i = 0; i < at.size(); i += 3) {
				const double x = random.normal(), y = random.normal(), z = random.normal();
				const double length = (std::max)(std::sqrt(x * x + y * y + z * z), 1e-9);
				at[i] = static_cast<float>(x / length);
				at[i + 1] = static_cast<float>(y / length);
				at[i + 2] = static_cast<float>(z / length);
			}
		}

		// At (x, y, z) of the tile, 0..1.
		float noise(const float tx, const float ty, const float tz) const {
			const float x = tx * n, y = ty * n, z = tz * n;
			const int ix = static_cast<int>(std::floor(x)), iy = static_cast<int>(std::floor(y)), iz = static_cast<int>(std::floor(z));
			const float fx = x - ix, fy = y - iy, fz = z - iz;
			const float ux = quintic(fx), uy = quintic(fy), uz = quintic(fz);
			float total = 0.f;
			for (int corner = 0; corner < 8; ++corner) {
				const int cx = corner & 1, cy = (corner >> 1) & 1, cz = corner >> 2;
				const size_t k = ((static_cast<size_t>(wrap(iz + cz, n)) * n + wrap(iy + cy, n)) * n + wrap(ix + cx, n)) * 3;
				const float dot = at[k] * (fx - cx) + at[k + 1] * (fy - cy) + at[k + 2] * (fz - cz);
				total += (cx ? ux : 1.f - ux) * (cy ? uy : 1.f - uy) * (cz ? uz : 1.f - uz) * dot;
			}
			return total * 1.6f;
		}
	};

	struct Gradients2 {
		int n;
		std::vector<float> at;

		Gradients2(const int cells, const uint64_t seed) : n(cells), at(static_cast<size_t>(cells) * cells * 2) {
			Random random(seed);
			for (size_t i = 0; i < at.size(); i += 2) {
				const double x = random.normal(), y = random.normal();
				const double length = (std::max)(std::sqrt(x * x + y * y), 1e-9);
				at[i] = static_cast<float>(x / length);
				at[i + 1] = static_cast<float>(y / length);
			}
		}

		float noise(const float tx, const float ty) const {
			const float x = tx * n, y = ty * n;
			const int ix = static_cast<int>(std::floor(x)), iy = static_cast<int>(std::floor(y));
			const float fx = x - ix, fy = y - iy;
			const float ux = quintic(fx), uy = quintic(fy);
			float total = 0.f;
			for (int corner = 0; corner < 4; ++corner) {
				const int cx = corner & 1, cy = corner >> 1;
				const size_t k = (static_cast<size_t>(wrap(iy + cy, n)) * n + wrap(ix + cx, n)) * 2;
				const float dot = at[k] * (fx - cx) + at[k + 1] * (fy - cy);
				total += (cx ? ux : 1.f - ux) * (cy ? uy : 1.f - uy) * dot;
			}
			return total * 1.4f;
		}
	};

	// Three octaves of Worley, each of twice the cells of the one before, weighed 0.625, 0.25, 0.125: lumps on lumps.
	template <class Points>
	struct WorleySum {
		Points a, b, c;
		WorleySum(const int cells, const uint64_t seed) : a(cells, seed), b(cells * 2, seed + 1), c(cells * 4, seed + 2) {}

		float at(const float x, const float y, const float z) const requires std::is_same_v<Points, Points3> {
			return a.near(x * a.n, y * a.n, z * a.n) * 0.625f + b.near(x * b.n, y * b.n, z * b.n) * 0.25f
				+ c.near(x * c.n, y * c.n, z * c.n) * 0.125f;
		}
		float at(const float x, const float y) const requires std::is_same_v<Points, Points2> {
			return a.near(x * a.n, y * a.n) * 0.625f + b.near(x * b.n, y * b.n) * 0.25f + c.near(x * c.n, y * c.n) * 0.125f;
		}
	};

	// Octaves of Perlin, each of twice the cells of the one before, each 2^-0.85 of the one before.
	template <class Gradients>
	struct PerlinSum {
		std::vector<Gradients> octaves;
		PerlinSum(const int cells, const int count, const uint64_t seed) {
			for (int o = 0; o < count; ++o) {
				octaves.emplace_back(cells << o, seed + o);
			}
		}

		template <class... T>
		float at(const T... t) const {
			constexpr float kGain = 0.5548253f; // 2^-0.85
			float total = 0.f;
			float amplitude = 1.f;
			for (const auto& octave : octaves) {
				total += amplitude * octave.noise(t...);
				amplitude *= kGain;
			}
			return total;
		}
	};

	// Billowy Perlin dilated by Worley: round heaps that still run into one another.
	template <class Gradients, class Points>
	struct PerlinWorley {
		PerlinSum<Gradients> perlin;
		WorleySum<Points> worley;
		PerlinWorley(const int cells, const int octaves, const uint64_t seed) : perlin(cells, octaves, seed), worley(cells, seed + 50) {}

		template <class... T>
		float at(const T... t) const {
			const float billows = std::abs(std::clamp(perlin.at(t...), -1.f, 1.f));
			const float w = worley.at(t...);
			return w + billows * (1.f - w);
		}
	};

	// The value `percent` of the way through `values` sorted, between the two it falls between.
	inline float percentile(std::vector<float> values, const double percent) {
		const double place = percent / 100.0 * static_cast<double>(values.size() - 1);
		const size_t below = static_cast<size_t>(place);
		std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(below), values.end());
		const float low = values[below];
		if (below + 1 >= values.size()) {
			return low;
		}
		const float high = *std::min_element(values.begin() + static_cast<std::ptrdiff_t>(below) + 1, values.end());
		return low + (high - low) * static_cast<float>(place - static_cast<double>(below));
	}

	// Spread over the whole 0..1 by its `low` and `high` percentiles, the rest held to the ends.
	inline void stretch(std::vector<float>& values, const double low = 0.5, const double high = 99.5) {
		const float from = percentile(values, low);
		const float span = (std::max)(percentile(values, high) - from, 1e-6f);
		for (auto& v : values) {
			v = std::clamp((v - from) / span, 0.f, 1.f);
		}
	}

	inline uint8_t byte(const float v) {
		return static_cast<uint8_t>(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f);
	}

	// Four channels into RGBA8; an empty one is 1.
	inline std::vector<uint8_t> interleaved(const std::array<const std::vector<float>*, 4>& channels, const size_t count) {
		std::vector<uint8_t> texels(count * 4, 255);
		for (size_t c = 0; c < 4; ++c) {
			if (channels[c] && !channels[c]->empty()) {
				for (size_t i = 0; i < count; ++i) {
					texels[i * 4 + c] = byte((*channels[c])[i]);
				}
			}
		}
		return texels;
	}

	// f(x, y, z, i) for each texel of an `n`^3 tile at its centre, 0..1, i its index, a line of x to a piece of work.
	template <class F>
	void eachTexel3(const uint32_t n, F&& f) {
		Tasks::forEach(static_cast<size_t>(n) * n, [&](const size_t line) {
			const float z = (static_cast<float>(line / n) + 0.5f) / n;
			const float y = (static_cast<float>(line % n) + 0.5f) / n;
			for (uint32_t x = 0; x < n; ++x) {
				f((static_cast<float>(x) + 0.5f) / n, y, z, line * n + x);
			}
		}, 0, "Noise texture");
	}

	// f(x, y, i) for each texel of an `n`^2 tile, at its centre or (`corner`) its corner, 0..1, a row to a piece of work.
	template <class F>
	void eachTexel2(const uint32_t n, const bool corner, F&& f) {
		const float half = corner ? 0.f : 0.5f;
		Tasks::forEach(n, [&](const size_t row) {
			const float y = (static_cast<float>(row) + half) / n;
			for (uint32_t x = 0; x < n; ++x) {
				f((static_cast<float>(x) + half) / n, y, row * n + x);
			}
		}, 0, "Noise texture");
	}
}
