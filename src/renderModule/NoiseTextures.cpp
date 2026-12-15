#include "NoiseTextures.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <type_traits>

#include "assetsModule/AssetsManager.h"
#include "assetsModule/TextureHandler.h"
#include "core/Engine.h"
#include "multithreading/Tasks.h"

namespace SFE::Render::NoiseTextures {
	namespace {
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

		int wrap(const int i, const int n) {
			const int m = i % n;
			return m < 0 ? m + n : m;
		}

		float quintic(const float t) {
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
		float percentile(std::vector<float> values, const double percent) {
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
		void stretch(std::vector<float>& values, const double low = 0.5, const double high = 99.5) {
			const float from = percentile(values, low);
			const float span = (std::max)(percentile(values, high) - from, 1e-6f);
			for (auto& v : values) {
				v = std::clamp((v - from) / span, 0.f, 1.f);
			}
		}

		uint8_t byte(const float v) {
			return static_cast<uint8_t>(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f);
		}

		// Four channels into RGBA8; an empty one is 1.
		std::vector<uint8_t> interleaved(const std::array<const std::vector<float>*, 4>& channels, const size_t count) {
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

	std::vector<uint8_t> cloudShape() {
		constexpr uint32_t n = kCloudShapeSide;
		const PerlinWorley<Gradients3, Points3> heaps(4, 5, 11);
		const WorleySum<Points3> big(4, 21), middle(8, 31), small(16, 41);
		const size_t count = static_cast<size_t>(n) * n * n;
		std::array<std::vector<float>, 4> c;
		for (auto& channel : c) {
			channel.resize(count);
		}
		eachTexel3(n, [&](const float x, const float y, const float z, const size_t i) {
			c[0][i] = heaps.at(x, y, z);
			c[1][i] = big.at(x, y, z);
			c[2][i] = middle.at(x, y, z);
			c[3][i] = small.at(x, y, z);
		});
		for (auto& channel : c) {
			stretch(channel);
		}
		return interleaved({ &c[0], &c[1], &c[2], &c[3] }, count);
	}

	std::vector<uint8_t> cloudDetail() {
		constexpr uint32_t n = kCloudDetailSide;
		const WorleySum<Points3> big(2, 61), middle(4, 71), small(8, 81);
		const size_t count = static_cast<size_t>(n) * n * n;
		std::array<std::vector<float>, 3> c;
		for (auto& channel : c) {
			channel.resize(count);
		}
		eachTexel3(n, [&](const float x, const float y, const float z, const size_t i) {
			c[0][i] = big.at(x, y, z);
			c[1][i] = middle.at(x, y, z);
			c[2][i] = small.at(x, y, z);
		});
		for (auto& channel : c) {
			stretch(channel);
		}
		return interleaved({ &c[0], &c[1], &c[2], nullptr }, count);
	}

	std::vector<uint8_t> cloudWeather() {
		constexpr uint32_t n = kCloudWeatherSide;
		const PerlinWorley<Gradients2, Points2> cover(4, 6, 101), finer(12, 4, 301);
		const PerlinSum<Gradients2> kind(2, 4, 201);
		const size_t count = static_cast<size_t>(n) * n;
		std::array<std::vector<float>, 3> c;
		for (auto& channel : c) {
			channel.resize(count);
		}
		eachTexel2(n, false, [&](const float x, const float y, const size_t i) {
			c[0][i] = cover.at(x, y);
			c[1][i] = kind.at(x, y) * 0.5f + 0.5f;
			c[2][i] = finer.at(x, y);
		});
		for (auto& channel : c) {
			stretch(channel);
		}
		return interleaved({ &c[0], &c[1], &c[2], nullptr }, count);
	}

	namespace {
		// Value noise: a random value at each corner of a grid `n` cells a side that wraps, eased between (quintic).
		struct Values2 {
			int n;
			std::vector<float> at;
			Values2(const int cells, Random& random) : n(cells), at(static_cast<size_t>(cells) * cells) {
				for (auto& v : at) {
					v = static_cast<float>(random.uniform());
				}
			}

			float noise(const float tx, const float ty) const {
				const float x = tx * n, y = ty * n;
				const int ix = static_cast<int>(std::floor(x)), iy = static_cast<int>(std::floor(y));
				const float ux = quintic(x - ix), uy = quintic(y - iy);
				const size_t x0 = static_cast<size_t>(wrap(ix, n)), x1 = static_cast<size_t>(wrap(ix + 1, n));
				const size_t y0 = static_cast<size_t>(wrap(iy, n)) * n, y1 = static_cast<size_t>(wrap(iy + 1, n)) * n;
				const float top = at[y0 + x0] + (at[y0 + x1] - at[y0 + x0]) * ux;
				const float bottom = at[y1 + x0] + (at[y1 + x1] - at[y1 + x0]) * ux;
				return top + (bottom - top) * uy;
			}
		};

		// Round domes on a wrapping grid, one over each point, nothing between them: what a cumulus is heaped of.
		float dome(const Points2& points, const float x, const float y) {
			return std::pow(points.near(x * points.n, y * points.n, 1.35f), 0.65f);
		}

		// Each value made the share of all of them below it: every value from 0 to 1 then covers the same share of the
		// tile, so a threshold on it reads directly as how much of the tile is past it. By a fine histogram, the values
		// that fall in one bin taken as their middle rank.
		void flatten(std::vector<float>& values) {
			constexpr size_t kBins = size_t{ 1 } << 20;
			const auto [least, most] = std::minmax_element(values.begin(), values.end());
			const float from = *least;
			const float scale = static_cast<float>(kBins - 1) / (std::max)(*most - from, 1e-9f);
			std::vector<uint32_t> bins(kBins + 1, 0);
			for (const float v : values) {
				++bins[static_cast<size_t>((v - from) * scale)];
			}
			// Each bin's middle rank: those below it, and half of the rest of its own.
			std::vector<float> rank(kBins);
			double below = 0.0;
			const double last = static_cast<double>(values.size() - 1);
			for (size_t b = 0; b < kBins; ++b) {
				rank[b] = static_cast<float>((below + (bins[b] ? (bins[b] - 1) * 0.5 : 0.0)) / last);
				below += bins[b];
			}
			for (auto& v : values) {
				v = rank[static_cast<size_t>((v - from) * scale)];
			}
		}

		// The billows' solid: a wrapping volume of round lumps on lumps, the cauliflower a heaped cloud is, `kSolidSide`^2
		// a slice, `kSolidSlices` of them; laid out as sfeBillow reads it, each slice with a texel of its far side round it,
		// kSolidRow to a row, into the alpha of a `side`^2 tile.
		constexpr int kSolidSide = 126;
		constexpr int kSolidSlices = 128;
		constexpr int kSolidRow = 16;

		void billowSolid(std::vector<float>& alpha, const uint32_t side) {
			const Points3 big(4, 1013), middle(9, 1019), small(18, 1031);
			const size_t slice = static_cast<size_t>(kSolidSide) * kSolidSide;
			std::vector<float> solid(slice * kSolidSlices);
			Tasks::forEach(static_cast<size_t>(kSolidSlices) * kSolidSide, [&](const size_t line) {
				const float z = static_cast<float>(line / kSolidSide) / kSolidSlices;
				const float y = static_cast<float>(line % kSolidSide) / kSolidSide;
				for (int i = 0; i < kSolidSide; ++i) {
					const float x = static_cast<float>(i) / kSolidSide;
					solid[line * kSolidSide + static_cast<size_t>(i)] =
						big.near(x * big.n, y * big.n, z * big.n, 1.25f) * 0.625f
						+ middle.near(x * middle.n, y * middle.n, z * middle.n, 1.25f) * 0.25f
						+ small.near(x * small.n, y * small.n, z * small.n, 1.25f) * 0.125f;
				}
			}, 0, "Noise texture");
			stretch(solid, 1.0, 99.0);
			constexpr int tile = kSolidSide + 2;
			for (int k = 0; k < kSolidSlices; ++k) {
				const size_t left = static_cast<size_t>(k % kSolidRow) * tile;
				const size_t top = static_cast<size_t>(k / kSolidRow) * tile;
				for (int y = 0; y < tile; ++y) {
					const size_t from = static_cast<size_t>(k) * slice + static_cast<size_t>(wrap(y - 1, kSolidSide)) * kSolidSide;
					for (int x = 0; x < tile; ++x) {
						alpha[(top + static_cast<size_t>(y)) * side + left + static_cast<size_t>(x)] = solid[from + static_cast<size_t>(wrap(x - 1, kSolidSide))];
					}
				}
			}
		}
	}

	std::vector<uint8_t> cloudLayer() {
		constexpr uint32_t n = kCloudLayerSide;
		const size_t count = static_cast<size_t>(n) * n;
		// Where the clouds are: five octaves of value noise, four cells a tile the coarsest.
		Random random(20260917);
		std::vector<Values2> where;
		for (int o = 0; o < 5; ++o) {
			where.emplace_back(4 << o, random);
		}
		// The heap: domes over domes, coarse to fine, its cauliflower edge; and a finer curl over them.
		const Points2 lumps[] = { { 14, 2011 }, { 32, 2017 }, { 68, 2027 } };
		const Points2 curl[] = { { 120, 2029 }, { 210, 2039 } };

		std::array<std::vector<float>, 4> c;
		for (auto& channel : c) {
			channel.resize(count);
		}
		eachTexel2(n, true, [&](const float x, const float y, const size_t i) {
			float value = 0.f;
			float amplitude = 0.5f;
			float norm = 0.f;
			for (const auto& octave : where) {
				value += octave.noise(x, y) * amplitude;
				norm += amplitude;
				amplitude *= 0.5f;
			}
			c[0][i] = value / norm;
			c[1][i] = dome(lumps[0], x, y) * 0.5f + dome(lumps[1], x, y) * 0.32f + dome(lumps[2], x, y) * 0.18f;
			c[2][i] = dome(curl[0], x, y) * 0.6f + dome(curl[1], x, y) * 0.4f;
			c[3][i] = 1.f;
		});
		flatten(c[0]);
		// The lumps over the whole 0..1; where and the curl as they are: the shader's threshold of how much sky is under
		// cloud is written against them.
		const auto [least, most] = std::minmax_element(c[1].begin(), c[1].end());
		const float from = *least;
		const float span = (std::max)(*most - from, 1e-6f);
		for (auto& v : c[1]) {
			v = (v - from) / span;
		}
		billowSolid(c[3], n);
		return interleaved({ &c[0], &c[1], &c[2], &c[3] }, count);
	}

	std::vector<uint8_t> waterRipple() {
		constexpr uint32_t n = kWaterRippleSide;
		// Metres a tile; ripples from a hand's breadth down to a centimetre or two, what is left when the drawn waves fade.
		constexpr double kSide = 4.0;
		constexpr double kLongest = 0.5;
		constexpr double kShortest = 0.03;
		constexpr int kWaves = 220;
		struct Wave {
			float kx, kz, amplitude, phase;
		};
		std::vector<Wave> waves;
		Random random(6112026);
		for (int w = 0; w < kWaves; ++w) {
			const double length = std::exp(std::log(kShortest) + random.uniform() * (std::log(kLongest) - std::log(kShortest)));
			const double angle = random.uniform() * 2.0 * std::numbers::pi;
			const double steepness = 0.05 * (0.6 + 0.8 * random.uniform());
			const double phase = random.uniform() * 2.0 * std::numbers::pi;
			// Whole waves to a tile, both ways: anything else leaves a seam.
			const long cycles = (std::max)(1l, std::lround(kSide / length));
			const long nx = std::lround(static_cast<double>(cycles) * std::cos(angle));
			const long nz = std::lround(static_cast<double>(cycles) * std::sin(angle));
			if (nx == 0 && nz == 0) {
				continue;
			}
			const double kx = 2.0 * std::numbers::pi * static_cast<double>(nx) / kSide;
			const double kz = 2.0 * std::numbers::pi * static_cast<double>(nz) / kSide;
			// The same steepness at every size, so the slope each wave adds does not depend on how long it is.
			waves.push_back({ static_cast<float>(kx), static_cast<float>(kz), static_cast<float>(steepness / std::hypot(kx, kz)),
				static_cast<float>(phase) });
		}
		// cos(kx x + kz z + phase) as cos(kx x) cos(kz z + phase) - sin(kx x) sin(kz z + phase): the x half once a column.
		std::vector<float> across(waves.size() * n * 2);
		for (size_t w = 0; w < waves.size(); ++w) {
			for (uint32_t i = 0; i < n; ++i) {
				const double a = static_cast<double>(waves[w].kx) * kSide * i / n;
				across[(w * n + i) * 2] = static_cast<float>(std::cos(a));
				across[(w * n + i) * 2 + 1] = static_cast<float>(std::sin(a));
			}
		}
		const size_t count = static_cast<size_t>(n) * n;
		std::vector<float> slopeX(count, 0.f), slopeZ(count, 0.f);
		Tasks::forEach(n, [&](const size_t row) {
			for (size_t w = 0; w < waves.size(); ++w) {
				const auto& wave = waves[w];
				const double b = static_cast<double>(wave.kz) * kSide * static_cast<double>(row) / n + wave.phase;
				const float cb = static_cast<float>(std::cos(b)) * wave.amplitude;
				const float sb = static_cast<float>(std::sin(b)) * wave.amplitude;
				const float* x = &across[w * n * 2];
				float* sx = &slopeX[row * n];
				float* sz = &slopeZ[row * n];
				for (uint32_t i = 0; i < n; ++i) {
					const float common = x[i * 2] * cb - x[i * 2 + 1] * sb;
					sx[i] += wave.kx * common;
					sz[i] += wave.kz * common;
				}
			}
		}, 0, "Noise texture");
		// The steepest slope the map holds, at the 99.5th percentile of either: the shader scales it back to what the
		// waves it left out would have had.
		std::vector<float> steep;
		steep.reserve(count * 2);
		for (size_t i = 0; i < count; ++i) {
			steep.push_back(std::abs(slopeX[i]));
			steep.push_back(std::abs(slopeZ[i]));
		}
		const float scale = 1.f / (std::max)(percentile(std::move(steep), 99.5), 1e-6f);
		for (size_t i = 0; i < count; ++i) {
			slopeX[i] = std::clamp(slopeX[i] * scale, -1.f, 1.f) * 0.5f + 0.5f;
			slopeZ[i] = std::clamp(slopeZ[i] * scale, -1.f, 1.f) * 0.5f + 0.5f;
		}
		return interleaved({ &slopeX, &slopeZ, nullptr, nullptr }, count);
	}

	::AssetsModule::Texture& texture2D(const char* name, const uint32_t side, std::vector<uint8_t> (*make)()) {
		static std::mutex making;
		std::lock_guard lock(making);
		auto* assets = ::AssetsModule::AssetsManager::instance();
		if (auto* texture = assets->getAsset<::AssetsModule::Texture>(name)) {
			return *texture;
		}
		auto texels = std::make_shared<const std::vector<uint8_t>>(make());
		auto* texture = assets->createAsset<::AssetsModule::Texture>(name);
		::AssetsModule::TextureHandler::madeBy(*texture, [side, texels](::AssetsModule::Texture& made) {
			auto* rhi = Engine::instance()->rhi();
			TextureDesc desc;
			desc.width = side;
			desc.height = side;
			desc.format = TextureFormat::RGBA8;
			desc.dimension = TextureDimension::Tex2D;
			desc.mipLevels = mipLevelsFor(side, side);
			desc.debugName = "Noise textures";
			const auto chain = ::AssetsModule::TextureHandler::buildMipChain(texels->data(), static_cast<int>(side), static_cast<int>(side));
			std::vector<const void*> levels{ texels->data() };
			for (const auto& level : chain) {
				levels.push_back(level.data());
			}
			made.texture = rhi->createTextureLevels(desc, levels);
			SamplerDesc sampler;
			sampler.minFilter = FilterMode::LinearMipmapLinear;
			sampler.magFilter = FilterMode::Linear;
			sampler.addressU = AddressMode::Repeat;
			sampler.addressV = AddressMode::Repeat;
			sampler.addressW = AddressMode::Repeat;
			sampler.maxAnisotropy = 16.f;
			made.sampler = rhi->createSampler(sampler);
			made.width = static_cast<int>(side);
			made.height = static_cast<int>(side);
			made.format = TextureFormat::RGBA8;
		});
		return *texture;
	}
}
