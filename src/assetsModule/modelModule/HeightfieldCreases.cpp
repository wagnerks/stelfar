#include "HeightfieldCreases.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <execution>
#include <numeric>
#include <string>

#include "core/BinaryCache.h"
#include "core/Params.h"

namespace AssetsModule {
	namespace {
		// The slope's turn across a crease (a difference of gradients, a slope) from which its samples are moved onto it at
		// all, and at which they are moved all the way: a road's edge onto its shoulder turns by some 0.3-0.5, a cut
		// bank's top and foot by 1-3, a wall's by more; the forest's hills turn by under 0.1 a cell.
		float& creaseFrom() {
			static float& value = SFE::Params::value("Heightfield", "crease from", 0.3f,
				{ .help = "How far a heightfield's slope turns along a line (a bank's top, a road's edge) before its vertices are put on it", .min = 0.05f, .max = 2.f });
			return value;
		}
		float& creaseFull() {
			static float& value = SFE::Params::value("Heightfield", "crease full", 0.6f,
				{ .help = "How far a heightfield's slope turns along a line for its vertices to be put all the way on it", .min = 0.05f, .max = 3.f });
			return value;
		}
		// The share of how far the cells by a crease are drawn off the ground that its vertices put on it must take away
		// for them to stay there.
		float& creaseGain() {
			static float& value = SFE::Params::value("Heightfield", "crease gain", 0.1f,
				{ .help = "The share by which a crease's vertices put on it must bring its cells nearer the ground to stay there", .min = 0.f, .max = 0.9f });
			return value;
		}

		// A point on a crease, the way the crease runs there (of length 1) and how far the slope turns across it.
		struct Kink {
			float x = 0.f;
			float z = 0.f;
			float dx = 0.f;
			float dz = 0.f;
			float turn = 0.f;
		};

		float smooth01(const float from, const float to, const float v) {
			const float t = std::clamp((v - from) / (to - from), 0.f, 1.f);
			return t * t * (3.f - 2.f * t);
		}

		// Twice the signed area of p, q, r on the ground (x, z): below 0 for the grid's own winding (a, c, b).
		float area2(const float px, const float pz, const float qx, const float qz, const float rx, const float rz) {
			return (qx - px) * (rz - pz) - (qz - pz) * (rx - px);
		}
	}

	uint64_t heightfieldCreasesVersion() {
		// Raise kVersion when the way they are found changes.
		constexpr int kVersion = 5;
		return SFE::BinaryCache::hash("creases:" + std::to_string(kVersion) + ":" + std::to_string(creaseFrom()) + ":" + std::to_string(creaseFull())
			+ ":" + std::to_string(creaseGain()) + ":" + std::to_string(kCreaseReach));
	}

	HeightfieldCreases heightfieldCreases(const std::vector<float>& heights, const int n, const float size, const HeightAt& heightAt) {
		HeightfieldCreases out;
		if (n < 3 || heights.size() < static_cast<size_t>(n) * static_cast<size_t>(n) || !heightAt || size <= 0.f) {
			return out;
		}
		const float step = size / static_cast<float>(n - 1);
		const float half = size * 0.5f;
		const float from = (std::max)(creaseFrom(), 1e-3f);
		const float full = (std::max)(creaseFull(), from + 1e-3f);
		const auto at = [&](const int i, const int j) { return static_cast<size_t>(j) * static_cast<size_t>(n) + static_cast<size_t>(i); };
		const auto height = [&](const int i, const int j) { return heights[at(std::clamp(i, 0, n - 1), std::clamp(j, 0, n - 1))]; };
		std::vector<int> rows(n);
		std::iota(rows.begin(), rows.end(), 0);

		// Samples by which the slope turns, by the samples alone (a crease between two turns them by its turn between them,
		// so the larger by half of it at the least), and those beside them: the edges looked along.
		std::vector<uint8_t> turning(static_cast<size_t>(n) * n, 0);
		std::for_each(std::execution::par, rows.begin(), rows.end(), [&](const int j) {
			for (int i = 0; i < n; ++i) {
				const float h = height(i, j);
				const float alongX = i > 0 && i < n - 1 ? std::fabs(height(i + 1, j) - 2.f * h + height(i - 1, j)) / step : 0.f;
				const float alongZ = j > 0 && j < n - 1 ? std::fabs(height(i, j + 1) - 2.f * h + height(i, j - 1)) / step : 0.f;
				turning[at(i, j)] = (std::max)(alongX, alongZ) > 0.5f * from ? 1 : 0;
			}
		});
		std::vector<uint8_t> near(turning.size(), 0);
		std::for_each(std::execution::par, rows.begin(), rows.end(), [&](const int j) {
			for (int i = 0; i < n; ++i) {
				for (int b = (std::max)(j - 1, 0); b <= (std::min)(j + 1, n - 1) && !near[at(i, j)]; ++b) {
					for (int a = (std::max)(i - 1, 0); a <= (std::min)(i + 1, n - 1); ++a) {
						if (turning[at(a, b)]) {
							near[at(i, j)] = 1;
							break;
						}
					}
				}
			}
		});

		// Along an edge from (x, z) a step the way (ex, ez): where the slope over half a step before and after turns most,
		// at kSub points along it; there, the meeting of the lines its two sides lie on (the ground a quarter and a half
		// step before it, and after), and the crease's way, square to how its gradients a quarter step either side differ.
		constexpr int kSub = 8;
		constexpr int kHalfSub = kSub / 2;
		const float sub = step / static_cast<float>(kSub);
		const auto gradient = [&](const float x, const float z, float& gx, float& gz) {
			const float d = step / 16.f;
			gx = (heightAt(x + d, z) - heightAt(x - d, z)) / (2.f * d);
			gz = (heightAt(x, z + d) - heightAt(x, z - d)) / (2.f * d);
		};
		const auto kinkAlong = [&](const float x, const float z, const float ex, const float ez, Kink& kink) {
			std::array<float, kSub + 1 + 2 * kHalfSub> g{};
			for (int k = 0; k < static_cast<int>(g.size()); ++k) {
				const float t = static_cast<float>(k - kHalfSub) * sub;
				g[static_cast<size_t>(k)] = heightAt(x + ex * t, z + ez * t);
			}
			int best = -1;
			float most = 0.f;
			const float span = static_cast<float>(kHalfSub) * sub;
			for (int k = 0; k <= kSub; ++k) {
				const float before = (g[k + kHalfSub] - g[k]) / span;
				const float after = (g[k + 2 * kHalfSub] - g[k + kHalfSub]) / span;
				if (std::fabs(after - before) > most) {
					most = std::fabs(after - before);
					best = k;
				}
			}
			if (best < 0 || most < 0.5f * from) {
				return false;
			}
			// g[best + kHalfSub] is at t = best * sub; the sides' lines through the points half and a quarter step off it.
			const float t0 = static_cast<float>(best - kHalfSub) * sub;
			const float t1 = static_cast<float>(best - kHalfSub / 2) * sub;
			const float t2 = static_cast<float>(best + kHalfSub / 2) * sub;
			const float t3 = static_cast<float>(best + kHalfSub) * sub;
			const float g0 = g[best];
			const float g1 = g[best + kHalfSub / 2];
			const float g2 = g[best + kHalfSub + kHalfSub / 2];
			const float g3 = g[best + 2 * kHalfSub];
			const float left = (g1 - g0) / (t1 - t0);
			const float right = (g3 - g2) / (t3 - t2);
			if (std::fabs(right - left) < 1e-4f) {
				return false;
			}
			// Where the two sides' lines meet; a kink only if that is where the turn was found (within a quarter step of it):
			// a step up within a few centimetres (two kinks at once, its sides level both) or ground bending away from its
			// sides' lines meets them far off, and held to the window's edge it was a crease a quarter step from a sample
			// that no ground has.
			const float t = (g2 - g0 + left * t0 - right * t2) / (left - right);
			if (t < t1 || t > t2 || t < 0.f || t > step) {
				return false;
			}
			kink.x = x + ex * t;
			kink.z = z + ez * t;
			float ax = 0.f;
			float az = 0.f;
			float bx = 0.f;
			float bz = 0.f;
			gradient(kink.x - ex * 0.25f * step, kink.z - ez * 0.25f * step, ax, az);
			gradient(kink.x + ex * 0.25f * step, kink.z + ez * 0.25f * step, bx, bz);
			const float jx = bx - ax;
			const float jz = bz - az;
			kink.turn = std::sqrt(jx * jx + jz * jz);
			if (kink.turn < 0.5f * from) {
				return false;
			}
			kink.dx = -jz / kink.turn;
			kink.dz = jx / kink.turn;
			return true;
		};

		// Every edge's crease, if it has one: those along x by row, those along z by the row they start on.
		std::vector<std::vector<std::pair<size_t, Kink>>> alongX(n);
		std::vector<std::vector<std::pair<size_t, Kink>>> alongZ(n);
		std::for_each(std::execution::par, rows.begin(), rows.end(), [&](const int j) {
			const float z = -half + static_cast<float>(j) * step;
			for (int i = 0; i < n; ++i) {
				const float x = -half + static_cast<float>(i) * step;
				Kink kink;
				if (i < n - 1 && (near[at(i, j)] || near[at(i + 1, j)]) && kinkAlong(x, z, 1.f, 0.f, kink)) {
					alongX[j].push_back({ static_cast<size_t>(j) * (n - 1) + i, kink });
				}
				if (j < n - 1 && (near[at(i, j)] || near[at(i, j + 1)]) && kinkAlong(x, z, 0.f, 1.f, kink)) {
					alongZ[j].push_back({ static_cast<size_t>(j) * n + i, kink });
				}
			}
		});
		std::vector<Kink> kinks;
		std::vector<int32_t> xKink(static_cast<size_t>(n - 1) * n, -1);
		std::vector<int32_t> zKink(static_cast<size_t>(n) * (n - 1), -1);
		for (int j = 0; j < n; ++j) {
			for (const auto& [edge, kink] : alongX[j]) {
				xKink[edge] = static_cast<int32_t>(kinks.size());
				kinks.push_back(kink);
			}
			for (const auto& [edge, kink] : alongZ[j]) {
				zKink[edge] = static_cast<int32_t>(kinks.size());
				kinks.push_back(kink);
			}
		}
		if (kinks.empty()) {
			return out;
		}

		// Each sample onto the nearest crease line found on the edges of the four cells round it, or the meeting of two.
		std::vector<float> shifts(3 * static_cast<size_t>(n) * n, 0.f);
		std::vector<uint8_t> moved(static_cast<size_t>(n) * n, 0);
		// The crease lines (kinks) each moved sample was put on: one, or the two it was put where they meet.
		std::vector<int32_t> lineOf(2 * static_cast<size_t>(n) * n, -1);
		std::for_each(std::execution::par, rows.begin(), rows.end(), [&](const int j) {
			const float vz = -half + static_cast<float>(j) * step;
			for (int i = 0; i < n; ++i) {
				if (!near[at(i, j)]) {
					continue;
				}
				const float vx = -half + static_cast<float>(i) * step;
				struct Onto {
					float distance = 1e9f;
					float x = 0.f;
					float z = 0.f;
					const Kink* kink = nullptr;
				};
				std::array<Onto, 12> found{};
				int count = 0;
				const auto consider = [&](const int32_t index) {
					if (index < 0) {
						return;
					}
					const auto& kink = kinks[static_cast<size_t>(index)];
					const float along = (vx - kink.x) * kink.dx + (vz - kink.z) * kink.dz;
					if (std::fabs(along) > step) {
						return;
					}
					Onto onto{ 0.f, kink.x + kink.dx * along, kink.z + kink.dz * along, &kink };
					onto.distance = std::hypot(vx - onto.x, vz - onto.z);
					// Within reach, or on an edge of its own no further than its middle: a crease nearly along the grid
					// crossing a row at a cell's middle is half a cell from both its ends, and is the nearer one's.
					if (onto.distance > kCreaseReach * step && std::hypot(vx - kink.x, vz - kink.z) > 0.5001f * step) {
						return;
					}
					if (count < static_cast<int>(found.size())) {
						found[static_cast<size_t>(count++)] = onto;
					}
				};
				for (int b = j - 1; b <= j + 1; ++b) {
					for (int a = i - 1; a <= i; ++a) {
						if (a >= 0 && a < n - 1 && b >= 0 && b < n) {
							consider(xKink[static_cast<size_t>(b) * (n - 1) + a]);
						}
					}
				}
				for (int b = j - 1; b <= j; ++b) {
					for (int a = i - 1; a <= i + 1; ++a) {
						if (a >= 0 && a < n && b >= 0 && b < n - 1) {
							consider(zKink[static_cast<size_t>(b) * n + a]);
						}
					}
				}
				if (count == 0) {
					continue;
				}
				const Onto* first = &found[0];
				for (int c = 1; c < count; ++c) {
					first = found[static_cast<size_t>(c)].distance < first->distance ? &found[static_cast<size_t>(c)] : first;
				}
				float tx = first->x;
				float tz = first->z;
				float turn = first->kink->turn;
				int32_t secondLine = -1;
				// Two creases turned well apart (a corner): where the nearest's line meets the nearest crossing it, if that
				// is near enough. (The nearest besides it was often itself, found again on the next edge along it.)
				const auto& p = *first->kink;
				const Onto* second = nullptr;
				float crossing = 0.f;
				for (int c = 0; c < count; ++c) {
					const auto& q = *found[static_cast<size_t>(c)].kink;
					const float cross = p.dx * q.dz - p.dz * q.dx;
					if (std::fabs(cross) > 0.5f && (!second || found[static_cast<size_t>(c)].distance < second->distance)) {
						second = &found[static_cast<size_t>(c)];
						crossing = cross;
					}
				}
				if (second) {
					const auto& q = *second->kink;
					const float s = ((q.x - p.x) * q.dz - (q.z - p.z) * q.dx) / crossing;
					const float mx = p.x + p.dx * s;
					const float mz = p.z + p.dz * s;
					if (std::hypot(mx - vx, mz - vz) <= 1.4f * kCreaseReach * step) {
						tx = mx;
						tz = mz;
						turn = (std::min)(turn, q.turn);
						secondLine = static_cast<int32_t>(second->kink - kinks.data());
					}
				}
				const float share = smooth01(from, full, turn);
				if (share <= 0.f) {
					continue;
				}
				tx = vx + (tx - vx) * share;
				tz = vz + (tz - vz) * share;
				auto* shift = &shifts[3 * at(i, j)];
				shift[0] = tx - vx;
				shift[1] = heightAt(tx, tz) - height(i, j);
				shift[2] = tz - vz;
				moved[at(i, j)] = 1;
				lineOf[2 * at(i, j)] = static_cast<int32_t>(first->kink - kinks.data());
				lineOf[2 * at(i, j) + 1] = secondLine;
			}
		});

		// Moved samples by the crease they were put on: those beside each other (by a side or a corner) put on one line
		// -- two kinks running within 15 degrees of each other's way and a tenth of a cell of each other's line, so a wall's
		// top and its foot a hand apart are two -- are one crease's, and a sample put where two meet joins their creases.
		std::vector<int32_t> creaseOf(moved.size(), -1);
		size_t creases = 0;
		{
			std::vector<size_t> parent(moved.size());
			std::iota(parent.begin(), parent.end(), size_t{ 0 });
			const auto root = [&](size_t k) {
				while (parent[k] != k) {
					parent[k] = parent[parent[k]];
					k = parent[k];
				}
				return k;
			};
			const auto join = [&](const size_t a, const size_t b) {
				const size_t ra = root(a);
				const size_t rb = root(b);
				if (ra != rb) {
					parent[(std::max)(ra, rb)] = (std::min)(ra, rb);
				}
			};
			const auto sameLine = [&](const int32_t a, const int32_t b) {
				if (a < 0 || b < 0) {
					return false;
				}
				if (a == b) {
					return true;
				}
				const auto& p = kinks[static_cast<size_t>(a)];
				const auto& q = kinks[static_cast<size_t>(b)];
				if (std::fabs(p.dx * q.dz - p.dz * q.dx) > 0.26f) {
					return false;
				}
				const float offQ = std::fabs((q.x - p.x) * p.dz - (q.z - p.z) * p.dx);
				const float offP = std::fabs((p.x - q.x) * q.dz - (p.z - q.z) * q.dx);
				return (std::max)(offQ, offP) < 0.1f * step;
			};
			for (int j = 0; j < n; ++j) {
				for (int i = 0; i < n; ++i) {
					const size_t k = at(i, j);
					if (!moved[k]) {
						continue;
					}
					for (const auto& [a, b] : { std::pair{ i + 1, j }, std::pair{ i - 1, j + 1 }, std::pair{ i, j + 1 }, std::pair{ i + 1, j + 1 } }) {
						if (a < 0 || a >= n || b >= n || !moved[at(a, b)]) {
							continue;
						}
						const size_t m = at(a, b);
						bool same = false;
						for (int u = 0; u < 2 && !same; ++u) {
							for (int w = 0; w < 2 && !same; ++w) {
								same = sameLine(lineOf[2 * k + u], lineOf[2 * m + w]);
							}
						}
						if (same) {
							join(k, m);
						}
					}
				}
			}
			std::vector<int32_t> number(moved.size(), -1);
			for (size_t k = 0; k < moved.size(); ++k) {
				if (!moved[k]) {
					continue;
				}
				const size_t r = root(k);
				if (number[r] < 0) {
					number[r] = static_cast<int32_t>(creases++);
				}
				creaseOf[k] = number[r];
			}
		}

		// A cell's corners where they are drawn; the samples of crease `still` (if any) as if they were not moved.
		const auto cornerBut = [&](const int i, const int j, float& x, float& y, float& z, const int32_t still) {
			const size_t k = at(i, j);
			const auto* shift = &shifts[3 * k];
			const bool stays = still >= 0 && creaseOf[k] == still;
			x = -half + static_cast<float>(i) * step + (stays ? 0.f : shift[0]);
			y = height(i, j) + (stays ? 0.f : shift[1]);
			z = -half + static_cast<float>(j) * step + (stays ? 0.f : shift[2]);
		};
		const auto corner = [&](const int i, const int j, float& x, float& y, float& z) { cornerBut(i, j, x, y, z, -1); };
		const float least = 1e-3f * step * step;
		constexpr float kOff = 1e30f;
		// How far the cell whose first corner is (i, j) is drawn off the maker's heights, split from +x to +z (`bc`) and
		// across (`ad`): the mean of |drawn - truth| at 25 points over it, where its corners are drawn, times its area; kOff
		// for a split that turns a triangle over or to a line.
		const auto cellOff = [&](const int i, const int j, float& bc, float& ad, const int32_t still) {
			std::array<float, 4> px{};
			std::array<float, 4> py{};
			std::array<float, 4> pz{};
			cornerBut(i, j, px[0], py[0], pz[0], still);
			cornerBut(i + 1, j, px[1], py[1], pz[1], still);
			cornerBut(i, j + 1, px[2], py[2], pz[2], still);
			cornerBut(i + 1, j + 1, px[3], py[3], pz[3], still);
			const auto turn = [&](const int p, const int q, const int r) { return area2(px[p], pz[p], px[q], pz[q], px[r], pz[r]); };
			const bool wholeBC = turn(0, 2, 1) < -least && turn(1, 2, 3) < -least;
			const bool wholeAD = turn(0, 2, 3) < -least && turn(0, 3, 1) < -least;
			bc = kOff;
			ad = kOff;
			if (!wholeBC && !wholeAD) {
				return;
			}
			// The height at (x, z) on the triangle p, q, r (corner numbers), if it lies on it.
			const auto onTriangle = [&](const int p, const int q, const int r, const float x, const float z, float& y) {
				const float whole = turn(p, q, r);
				const float wp = area2(x, z, px[q], pz[q], px[r], pz[r]) / whole;
				const float wq = area2(px[p], pz[p], x, z, px[r], pz[r]) / whole;
				const float wr = 1.f - wp - wq;
				if (wp < -1e-4f || wq < -1e-4f || wr < -1e-4f) {
					return false;
				}
				y = wp * py[p] + wq * py[q] + wr * py[r];
				return true;
			};
			float offBC = 0.f;
			float offAD = 0.f;
			for (const float u : { 0.1f, 0.3f, 0.5f, 0.7f, 0.9f }) {
				for (const float v : { 0.1f, 0.3f, 0.5f, 0.7f, 0.9f }) {
					const float x = (px[0] * (1.f - u) + px[1] * u) * (1.f - v) + (px[2] * (1.f - u) + px[3] * u) * v;
					const float z = (pz[0] * (1.f - u) + pz[1] * u) * (1.f - v) + (pz[2] * (1.f - u) + pz[3] * u) * v;
					const float truth = heightAt(x, z);
					float y = 0.f;
					if (wholeBC && (onTriangle(0, 2, 1, x, z, y) || onTriangle(1, 2, 3, x, z, y))) {
						offBC += std::fabs(y - truth);
					}
					if (wholeAD && (onTriangle(0, 2, 3, x, z, y) || onTriangle(0, 3, 1, x, z, y))) {
						offAD += std::fabs(y - truth);
					}
				}
			}
			const float area = 0.5f * std::fabs(area2(px[0], pz[0], px[1], pz[1], px[3], pz[3]) + area2(px[0], pz[0], px[3], pz[3], px[2], pz[2]));
			bc = wholeBC ? offBC / 25.f * area : kOff;
			ad = wholeAD ? offAD / 25.f * area : kOff;
		};

		// Whether the cell at (i, j) is whole split from +x to +z (b-c) and split across (a-d): none of its triangles turned
		// over or gone to a line.
		const auto splits = [&](const int i, const int j, bool& bc, bool& ad) {
			float ax, ay, az, bx, by, bz, cx, cy, cz, dx, dy, dz;
			corner(i, j, ax, ay, az);
			corner(i + 1, j, bx, by, bz);
			corner(i, j + 1, cx, cy, cz);
			corner(i + 1, j + 1, dx, dy, dz);
			bc = area2(ax, az, cx, cz, bx, bz) < -least && area2(bx, bz, cx, cz, dx, dz) < -least;
			ad = area2(ax, az, cx, cz, dx, dz) < -least && area2(ax, az, dx, dz, bx, bz) < -least;
		};
		const auto putBack = [&](const size_t k) {
			std::fill_n(&shifts[3 * k], 3, 0.f);
			moved[k] = 0;
			creaseOf[k] = -1;
		};
		// Should a cell have no whole split, the sample moved furthest of its corners stays where it is: before the creases
		// are judged (one turned-over cell would put a whole bank's back) and after.
		const auto unfold = [&]() {
			for (int pass = 0; pass < 4; ++pass) {
				bool undone = false;
				for (int j = 0; j < n - 1; ++j) {
					for (int i = 0; i < n - 1; ++i) {
						if (!(moved[at(i, j)] || moved[at(i + 1, j)] || moved[at(i, j + 1)] || moved[at(i + 1, j + 1)])) {
							continue;
						}
						bool bc = false;
						bool ad = false;
						splits(i, j, bc, ad);
						if (bc || ad) {
							continue;
						}
						size_t furthest = 0;
						float most = -1.f;
						for (const auto& [a, b] : { std::pair{ i, j }, std::pair{ i + 1, j }, std::pair{ i, j + 1 }, std::pair{ i + 1, j + 1 } }) {
							const auto* shift = &shifts[3 * at(a, b)];
							const float length = std::hypot(shift[0], shift[2]);
							if (moved[at(a, b)] && length > most) {
								most = length;
								furthest = at(a, b);
							}
						}
						if (most >= 0.f) {
							putBack(furthest);
							undone = true;
						}
					}
				}
				if (!undone) {
					break;
				}
			}
		};
		unfold();

		// A crease's samples stay on it only where they bring the cells round them, all together, nearer the maker's
		// heights by Params Heightfield "crease gain" of how far off they were drawn off it, the other creases as they
		// stand; else all are put back together, until no crease fails. Judged by its samples one by one, a crease was put
		// on in pieces: every other sample along a wall's top, those near its ends but not the rest -- notches and teeth
		// where the grid drew a straight edge. A crease along the grid's rows, drawn straight by the grid, is moved by part
		// of a cell for little; slantwise, drawn in steps, for most of how far off it was.
		const double keep = 1.0 - static_cast<double>(creaseGain());
		std::vector<uint8_t> standing(creases, 1);
		for (int round = 0; round < 16 && creases > 0; ++round) {
			// Each standing crease with each cell by its samples, once.
			std::vector<std::pair<int32_t, size_t>> pairs;
			for (int j = 0; j < n; ++j) {
				for (int i = 0; i < n; ++i) {
					const int32_t c = creaseOf[at(i, j)];
					if (c < 0) {
						continue;
					}
					for (int b = j - 1; b <= j; ++b) {
						for (int a = i - 1; a <= i; ++a) {
							if (a >= 0 && b >= 0 && a < n - 1 && b < n - 1) {
								pairs.push_back({ c, static_cast<size_t>(b) * (n - 1) + a });
							}
						}
					}
				}
			}
			std::sort(pairs.begin(), pairs.end());
			pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
			std::vector<double> on(pairs.size(), 0.0);
			std::vector<double> off(pairs.size(), 0.0);
			std::vector<size_t> order(pairs.size());
			std::iota(order.begin(), order.end(), size_t{ 0 });
			std::for_each(std::execution::par, order.begin(), order.end(), [&](const size_t p) {
				const int i = static_cast<int>(pairs[p].second % static_cast<size_t>(n - 1));
				const int j = static_cast<int>(pairs[p].second / static_cast<size_t>(n - 1));
				float bc = 0.f;
				float ad = 0.f;
				cellOff(i, j, bc, ad, -1);
				on[p] = (std::min)(bc, ad);
				cellOff(i, j, bc, ad, pairs[p].first);
				off[p] = (std::min)(bc, ad);
			});
			std::vector<double> onOf(creases, 0.0);
			std::vector<double> offOf(creases, 0.0);
			for (size_t p = 0; p < pairs.size(); ++p) {
				onOf[static_cast<size_t>(pairs[p].first)] += on[p];
				offOf[static_cast<size_t>(pairs[p].first)] += off[p];
			}
			std::vector<uint8_t> fails(creases, 0);
			bool any = false;
			for (size_t c = 0; c < creases; ++c) {
				fails[c] = standing[c] && !(onOf[c] < keep * offOf[c]) ? 1 : 0;
				any = any || fails[c];
			}
			if (!any) {
				break;
			}
			for (size_t k = 0; k < moved.size(); ++k) {
				if (creaseOf[k] >= 0 && fails[static_cast<size_t>(creaseOf[k])]) {
					putBack(k);
				}
			}
			for (size_t c = 0; c < creases; ++c) {
				standing[c] = standing[c] && !fails[c];
			}
		}
		unfold();

		// Each cell by a crease split along the diagonal nearer the maker's heights inside it.
		std::vector<uint8_t> diagonals(static_cast<size_t>(n - 1) * (n - 1), 0);
		std::vector<int> cellRows(n - 1);
		std::iota(cellRows.begin(), cellRows.end(), 0);
		std::for_each(std::execution::par, cellRows.begin(), cellRows.end(), [&](const int j) {
			for (int i = 0; i < n - 1; ++i) {
				const bool creased = moved[at(i, j)] || moved[at(i + 1, j)] || moved[at(i, j + 1)] || moved[at(i + 1, j + 1)]
					|| xKink[static_cast<size_t>(j) * (n - 1) + i] >= 0 || xKink[static_cast<size_t>(j + 1) * (n - 1) + i] >= 0
					|| zKink[static_cast<size_t>(j) * n + i] >= 0 || zKink[static_cast<size_t>(j) * n + i + 1] >= 0;
				if (!creased) {
					continue;
				}
				float bc = 0.f;
				float ad = 0.f;
				cellOff(i, j, bc, ad, -1);
				diagonals[static_cast<size_t>(j) * (n - 1) + i] = ad < bc * 0.999f - 1e-7f ? 1 : 0;
			}
		});

		out.moved = static_cast<size_t>(std::count(moved.begin(), moved.end(), uint8_t{ 1 }));
		const bool split = std::any_of(diagonals.begin(), diagonals.end(), [](const uint8_t d) { return d != 0; });
		if (out.moved > 0 || split) {
			out.shifts = std::move(shifts);
			out.diagonals = std::move(diagonals);
		}
		return out;
	}
}
