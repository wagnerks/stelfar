#include "VoxelModel.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>

#include "Material.h"
#include "Mesh.h"
#include "Vertex.h"
#include "VoxelGather.h"
#include "VoxelRays.h"
#include "assetsModule/TextureHandler.h"
#include "core/BinaryCache.h"
#include "core/ContentHash.h"
#include "core/FileSystem.h"
#include "multithreading/Tasks.h"
#include "renderModule/PictureMeasure.h"
#include "renderModule/VoxelRule.h"

namespace SFE {
	namespace VoxelGather {
		void add(Sum& s, const Piece& p) {
			const double w = p.weight;
			if (!(w > 0.0)) {
				return;
			}
			s.weight += w;
			s.sheet += std::max(p.sheet, 0.0);
			for (int c = 0; c < 3; ++c) {
				s.albedo[c] += w * p.albedo[c];
				s.point[c] += w * p.point[c];
			}
			s.occlusion += w * p.occlusion;
			s.roughness += w * p.roughness;
			s.metallic += w * p.metallic;
			s.height += w * p.height;
			const double a = std::clamp(static_cast<double>(p.agreement), 0.0, 1.0);
			const double nx = p.normal[0];
			const double ny = p.normal[1];
			const double nz = p.normal[2];
			if (!p.twoSided) {
				s.one[0] += w * a * nx;
				s.one[1] += w * a * ny;
				s.one[2] += w * a * nz;
				s.oneWeight += w;
			}
			else {
				s.twoWeight += w;
			}
			// Every piece as an axis that agrees with itself by `a`: that much of it along the normal, the rest spread every way.
			const double spread = (1.0 - a) / 3.0;
			s.tensor[0] += w * (a * nx * nx + spread);
			s.tensor[1] += w * (a * ny * ny + spread);
			s.tensor[2] += w * (a * nz * nz + spread);
			s.tensor[3] += w * a * nx * ny;
			s.tensor[4] += w * a * nx * nz;
			s.tensor[5] += w * a * ny * nz;
			addOwner(s, p.owner, w);
		}

		void addOwner(Sum& s, const uint64_t owner, const double w) {
			for (size_t k = 0; k < kOwners; ++k) {
				if (s.ownerWeights[k] > 0.0 && s.owners[k] == owner) {
					s.ownerWeights[k] += w;
					return;
				}
			}
			for (size_t k = 0; k < kOwners; ++k) {
				if (!(s.ownerWeights[k] > 0.0)) {
					s.owners[k] = owner;
					s.ownerWeights[k] = w;
					return;
				}
			}
			size_t lightest = 0;
			for (size_t k = 1; k < kOwners; ++k) {
				if (s.ownerWeights[k] < s.ownerWeights[lightest]) {
					lightest = k;
				}
			}
			if (w > s.ownerWeights[lightest]) {
				s.owners[lightest] = owner;
				s.ownerWeights[lightest] = w;
			}
		}

		void merge(Sum& into, const Sum& from) {
			into.weight += from.weight;
			into.sheet += from.sheet;
			for (int c = 0; c < 3; ++c) {
				into.albedo[c] += from.albedo[c];
				into.point[c] += from.point[c];
				into.one[c] += from.one[c];
			}
			into.occlusion += from.occlusion;
			into.roughness += from.roughness;
			into.metallic += from.metallic;
			into.height += from.height;
			into.oneWeight += from.oneWeight;
			for (int c = 0; c < 6; ++c) {
				into.tensor[c] += from.tensor[c];
			}
			into.twoWeight += from.twoWeight;
			for (size_t k = 0; k < kOwners; ++k) {
				if (from.ownerWeights[k] > 0.0) {
					addOwner(into, from.owners[k], from.ownerWeights[k]);
				}
			}
		}

		Grid::Grid(const uint32_t samples) : mSamples(std::clamp(samples, 1u, kMostSamples)) {}

		uint64_t Grid::keyOf(const int32_t i, const int32_t j, const int32_t k) {
			return (static_cast<uint64_t>(static_cast<uint32_t>(i)) & 0x1FFFFFull)
				| ((static_cast<uint64_t>(static_cast<uint32_t>(j)) & 0x1FFFFFull) << 21)
				| ((static_cast<uint64_t>(static_cast<uint32_t>(k)) & 0x1FFFFFull) << 42);
		}

		uint32_t Grid::at(const int32_t i, const int32_t j, const int32_t k) {
			const auto [it, made] = mIndex.try_emplace(keyOf(i, j, k), static_cast<uint32_t>(mSums.size()));
			if (made) {
				mPlace.push_back({ i, j, k });
				mThrough.resize(mThrough.size() + static_cast<size_t>(3) * mSamples * mSamples, 1.f);
				mSums.emplace_back();
			}
			return it->second;
		}

		void Grid::absorb(const Grid& other) {
			const uint32_t perVoxel = 3 * mSamples * mSamples;
			for (uint32_t v = 0; v < other.size(); ++v) {
				const auto& p = other.place(v);
				const uint32_t into = at(p[0], p[1], p[2]);
				float* to = &mThrough[static_cast<size_t>(into) * perVoxel];
				const float* from = &other.mThrough[static_cast<size_t>(v) * perVoxel];
				for (uint32_t s = 0; s < perVoxel; ++s) {
					to[s] *= from[s];
				}
				merge(mSums[into], other.mSums[v]);
			}
		}

		uint32_t Grid::find(const int32_t i, const int32_t j, const int32_t k) const {
			if (i < 0 || j < 0 || k < 0) {
				return kNone;
			}
			const auto it = mIndex.find(keyOf(i, j, k));
			return it == mIndex.end() ? kNone : it->second;
		}

		void clipToBox(const Polygon& in, const float lo[3], const float hi[3], Polygon& out) {
			Polygon a = in;
			Polygon b;
			for (int axis = 0; axis < 3; ++axis) {
				for (int side = 0; side < 2; ++side) {
					const float bound = side ? hi[axis] : lo[axis];
					const auto inside = [&](const float* q) { return side ? q[axis] < bound : q[axis] >= bound; };
					b.count = 0;
					for (size_t i = 0; i < a.count; ++i) {
						const float* p = a.p[i];
						const float* q = a.p[(i + 1) % a.count];
						const bool pIn = inside(p);
						if (pIn && b.count < Polygon::kMost) {
							std::memcpy(b.p[b.count++], p, sizeof(float) * 3);
						}
						if (pIn != inside(q) && b.count < Polygon::kMost) {
							const float t = (bound - p[axis]) / (q[axis] - p[axis]);
							for (int k = 0; k < 3; ++k) {
								b.p[b.count][k] = p[k] + (q[k] - p[k]) * t;
							}
							b.p[b.count++][axis] = bound;
						}
					}
					std::swap(a, b);
					if (a.count < 3) {
						out.count = 0;
						return;
					}
				}
			}
			out = a;
		}

		double areaOf(const Polygon& polygon, float middle[3]) {
			double total[3]{};
			for (size_t p = 1; p + 1 < polygon.count; ++p) {
				double e1[3];
				double e2[3];
				for (int k = 0; k < 3; ++k) {
					e1[k] = static_cast<double>(polygon.p[p][k]) - polygon.p[0][k];
					e2[k] = static_cast<double>(polygon.p[p + 1][k]) - polygon.p[0][k];
				}
				total[0] += e1[1] * e2[2] - e1[2] * e2[1];
				total[1] += e1[2] * e2[0] - e1[0] * e2[2];
				total[2] += e1[0] * e2[1] - e1[1] * e2[0];
			}
			const double twice = std::sqrt(total[0] * total[0] + total[1] * total[1] + total[2] * total[2]);
			if (polygon.count < 3 || !(twice > 0.0)) {
				for (int k = 0; k < 3; ++k) {
					middle[k] = polygon.count > 0 ? polygon.p[0][k] : 0.f;
				}
				return 0.0;
			}
			// Each triangle of the fan's middle, by its area along the polygon's normal.
			double sum[3]{};
			for (size_t p = 1; p + 1 < polygon.count; ++p) {
				double e1[3];
				double e2[3];
				for (int k = 0; k < 3; ++k) {
					e1[k] = static_cast<double>(polygon.p[p][k]) - polygon.p[0][k];
					e2[k] = static_cast<double>(polygon.p[p + 1][k]) - polygon.p[0][k];
				}
				const double c[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
				const double along = (c[0] * total[0] + c[1] * total[1] + c[2] * total[2]) / twice;
				for (int k = 0; k < 3; ++k) {
					sum[k] += along * (static_cast<double>(polygon.p[0][k]) + polygon.p[p][k] + polygon.p[p + 1][k]) / 3.0;
				}
			}
			for (int k = 0; k < 3; ++k) {
				middle[k] = static_cast<float>(sum[k] / twice);
			}
			return twice * 0.5;
		}

		namespace {
			constexpr float kHalfDiagonal = 0.8660254f;
			constexpr float kHeightStep = 0.25f;

			uint8_t unit255(const double v) {
				return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0));
			}

			// The largest eigenvector of a symmetric 3 x 3 matrix (xx, yy, zz, xy, xz, yz) that holds no negative one, by
			// powers from the axis it holds the most of: every run the same.
			void majorAxis(const double t[6], double out[3]) {
				const double m[3][3] = { { t[0], t[3], t[4] }, { t[3], t[1], t[5] }, { t[4], t[5], t[2] } };
				int start = 0;
				for (int c = 1; c < 3; ++c) {
					if (m[c][c] > m[start][start]) {
						start = c;
					}
				}
				double v[3] = { m[0][start], m[1][start], m[2][start] };
				for (int round = 0; round < 32; ++round) {
					const double length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
					if (!(length > 1e-300)) {
						v[0] = 0.0;
						v[1] = 1.0;
						v[2] = 0.0;
						break;
					}
					for (double& c : v) {
						c /= length;
					}
					double next[3];
					for (int r = 0; r < 3; ++r) {
						next[r] = m[r][0] * v[0] + m[r][1] * v[1] + m[r][2] * v[2];
					}
					std::memcpy(v, next, sizeof(v));
				}
				const double length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
				for (int c = 0; c < 3; ++c) {
					out[c] = length > 1e-300 ? v[c] / length : (c == 1 ? 1.0 : 0.0);
				}
				// One way along the axis of the two, the same every time: its largest component positive.
				int largest = 0;
				for (int c = 1; c < 3; ++c) {
					if (std::fabs(out[c]) > std::fabs(out[largest])) {
						largest = c;
					}
				}
				if (out[largest] < 0.0) {
					for (int c = 0; c < 3; ++c) {
						out[c] = -out[c];
					}
				}
			}

			// A sum's normal, how much its normals agree and whether it is seen from both sides: its one-sided normals' mean,
			// when they are most of it and agree no less than all its normals do as an axis; else that axis, seen from both
			// sides -- a sheet seen from both, or a thin body's two faces in one voxel, which is a sheet from afar.
			void normalOf(const Sum& s, double n[3], double& agreement, bool& twoSided) {
				double axis[3] = { 0.0, 1.0, 0.0 };
				double axisAgreement = 0.0;
				if (s.weight > 0.0) {
					double t[6];
					for (int c = 0; c < 6; ++c) {
						t[c] = s.tensor[c] / s.weight;
					}
					majorAxis(t, axis);
					const double along = axis[0] * (t[0] * axis[0] + t[3] * axis[1] + t[4] * axis[2])
						+ axis[1] * (t[3] * axis[0] + t[1] * axis[1] + t[5] * axis[2])
						+ axis[2] * (t[4] * axis[0] + t[5] * axis[1] + t[2] * axis[2]);
					// A third along every axis for normals every way, all of it along one for normals one way.
					axisAgreement = std::clamp((3.0 * along - 1.0) / 2.0, 0.0, 1.0);
				}
				if (s.oneWeight >= s.twoWeight && s.oneWeight > 0.0) {
					const double m[3] = { s.one[0] / s.oneWeight, s.one[1] / s.oneWeight, s.one[2] / s.oneWeight };
					const double length = std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
					if (length >= axisAgreement) {
						for (int c = 0; c < 3; ++c) {
							n[c] = length > 1e-9 ? m[c] / length : (c == 1 ? 1.0 : 0.0);
						}
						agreement = std::min(length, 1.0);
						twoSided = false;
						return;
					}
				}
				if (s.weight > 0.0) {
					std::memcpy(n, axis, sizeof(axis));
					agreement = axisAgreement;
					twoSided = true;
					return;
				}
				n[0] = 0.0;
				n[1] = 1.0;
				n[2] = 0.0;
				agreement = 0.0;
				twoSided = false;
			}

			uint64_t ownerOf(const Sum& s) {
				uint64_t best = 0;
				double bestWeight = -1.0;
				for (size_t k = 0; k < kOwners; ++k) {
					if (!(s.ownerWeights[k] > 0.0)) {
						continue;
					}
					if (s.ownerWeights[k] > bestWeight || (s.ownerWeights[k] == bestWeight && s.owners[k] < best)) {
						best = s.owners[k];
						bestWeight = s.ownerWeights[k];
					}
				}
				return best;
			}

			uint64_t spread3(const uint32_t v) {
				uint64_t x = v & 0xFFFFu;
				x = (x | (x << 32)) & 0x1F00000000FFFFull;
				x = (x | (x << 16)) & 0x1F0000FF0000FFull;
				x = (x | (x << 8)) & 0x100F00F00F00F00Full;
				x = (x | (x << 4)) & 0x10C30C30C30C30C3ull;
				x = (x | (x << 2)) & 0x1249249249249249ull;
				return x;
			}
		}

		// A voxel's plane (Voxel::plane): through the mean point of what it stands for (`mean`, from its centre in edges),
		// under its normal as kept, which is not quite `n`. Where the surface lies within the box all across it -- along the
		// plane's main axis it stays inside over the whole side across that axis: a wall at a face of the box, a floor along
		// one -- the kept plane does too, moved in as little as it takes: else, turned a little by the normal kept, a corner
		// of its piece leaves the box and the light through that corner gets by.
		static uint8_t planeOf(const double n[3], const double mean[3], const Voxel& voxel) {
			float kept[3];
			voxelNormal(voxel, kept[0], kept[1], kept[2]);
			double offset = mean[0] * kept[0] + mean[1] * kept[1] + mean[2] * kept[2];
			int a = 0;
			for (int k = 1; k < 3; ++k) {
				a = std::fabs(kept[k]) > std::fabs(kept[a]) ? k : a;
			}
			const int b = (a + 1) % 3;
			const int c = (a + 2) % 3;
			// How far along the main axis the plane is at the box's middle, and how far either way it goes over the side.
			const auto along = [&](const double m[3], const double at) { return at / m[a]; };
			const auto reach = [&](const double m[3]) { return 0.5 * (std::fabs(m[b]) + std::fabs(m[c])) / std::fabs(m[a]); };
			const double keptN[3] = { kept[0], kept[1], kept[2] };
			bool within = false;
			double lo = 0.0;
			double hi = 0.0;
			if (std::fabs(n[a]) > 1e-6) {
				const double trueOffset = mean[0] * n[0] + mean[1] * n[1] + mean[2] * n[2];
				within = std::fabs(along(n, trueOffset)) + reach(n) <= 0.5 + 1e-4 && reach(keptN) < 0.5;
				lo = -0.5 + reach(keptN);
				hi = 0.5 - reach(keptN);
			}
			if (within) {
				offset = std::clamp(along(keptN, offset), lo, hi) * keptN[a];
			}
			const auto byteOf = [](const double o) {
				return static_cast<int>(std::clamp(128l + std::lround(std::clamp(o / kHalfDiagonal, -1.0, 1.0) * 127.0), 1l, 255l));
			};
			int byte = byteOf(offset);
			// Kept to a step of 255, rounded into the box rather than out of it.
			while (within && byte != 128) {
				const double h = along(keptN, (byte - 128) / 127.0 * kHalfDiagonal);
				if (h >= lo - 1e-9 && h <= hi + 1e-9) {
					break;
				}
				byte += byte > 128 ? -1 : 1;
			}
			return static_cast<uint8_t>(byte);
		}

		// A voxel drawn as a sheet (sfe_voxel.glsl) is drawn as the piece of its plane in the box, as opaque as its covers
		// over that piece's area say. So a sheet's covers are made from its surfaces' area by the share of each that stops
		// light (`sheet`, in edges squared) over that piece's area -- whole where it is whole, however small its piece and
		// however its surface lies across the rays --, as the covers that piece stops, each by its plane's turn to the axis.
		// One whose normals do not agree as a sheet's keeps the covers its rays found.
		static void sheetCovers(const double sheet, Voxel& voxel) {
			using namespace Render::VoxelRule;
			if (!(sheet > 0.0) || static_cast<float>(voxel.spread & 127u) / 127.f < kSfeVoxelSheetAgreement) {
				return;
			}
			float n[3];
			voxelNormal(voxel, n[0], n[1], n[2]);
			const float area = sfeVoxelSheetArea(n[0], n[1], n[2], sfeVoxelPlaneOffset(voxel.plane));
			if (!(area > 1e-4f)) {
				return;
			}
			const double alpha = std::min(1.0, sheet / area);
			for (int axis = 0; axis < 3; ++axis) {
				voxel.cover[axis] = unit255(alpha * area * std::fabs(n[axis]));
			}
		}

		void finish(const Grid& grid, const float origin[3], const float edge, std::vector<Placed>& out) {
			const size_t count = grid.size();
			const uint32_t perAxis = grid.samples() * grid.samples();
			std::vector<std::array<uint8_t, 3>> covers(count);
			std::vector<uint8_t> stops(count, 0);
			std::vector<uint8_t> solid(count, 0);
			for (uint32_t v = 0; v < count; ++v) {
				bool any = false;
				bool all = true;
				for (uint32_t axis = 0; axis < 3; ++axis) {
					const float* through = grid.through(v, axis);
					double let = 0.0;
					for (uint32_t s = 0; s < perAxis; ++s) {
						let += through[s];
					}
					covers[v][axis] = unit255(1.0 - let / perAxis);
					any = any || covers[v][axis] > 0;
					all = all && covers[v][axis] == 255;
				}
				// Its surface stops light though no ray met it: a sheet's corner between the rays.
				stops[v] = any || grid.sum(v).sheet > 0.0;
				solid[v] = all;
			}
			static constexpr int kSteps[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
			const auto neighbour = [&](const uint32_t v, const int d) {
				const auto& p = grid.place(v);
				return grid.find(p[0] + kSteps[d][0], p[1] + kSteps[d][1], p[2] + kSteps[d][2]);
			};
			for (uint32_t v = 0; v < count; ++v) {
				if (!stops[v]) {
					continue;
				}
				bool hidden = true;
				for (int d = 0; d < 6 && hidden; ++d) {
					const uint32_t n = neighbour(v, d);
					hidden = n != Grid::kNone && solid[n];
				}
				if (hidden) {
					continue;
				}
				const Sum* look = &grid.sum(v);
				bool volume = false;
				if (!(look->weight > 0.0)) {
					uint32_t best = Grid::kNone;
					double bestWeight = 0.0;
					for (int d = 0; d < 6; ++d) {
						const uint32_t n = neighbour(v, d);
						if (n != Grid::kNone && grid.sum(n).weight > bestWeight) {
							best = n;
							bestWeight = grid.sum(n).weight;
						}
					}
					if (best == Grid::kNone) {
						continue;
					}
					look = &grid.sum(best);
					volume = true;
				}
				const Sum& s = *look;
				const auto& place = grid.place(v);
				Placed placed;
				placed.i = place[0];
				placed.j = place[1];
				placed.k = place[2];
				Voxel& voxel = placed.voxel;
				for (int axis = 0; axis < 3; ++axis) {
					voxel.cover[axis] = covers[v][axis];
				}
				const double w = s.weight;
				for (int c = 0; c < 3; ++c) {
					voxel.albedo[c] = voxelSrgb(static_cast<float>(s.albedo[c] / w));
				}
				voxel.occlusion = unit255(s.occlusion / w);
				const auto nibble = [](const double v) { return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0, 1.0) * 15.0)); };
				voxel.surface = static_cast<uint8_t>((nibble(s.roughness / w) << 4) | nibble(s.metallic / w));
				voxel.height = static_cast<uint8_t>(std::clamp(std::lround(s.height / w / kHeightStep), 0l, 255l));
				double n[3];
				double agreement = 0.0;
				bool twoSided = false;
				normalOf(s, n, agreement, twoSided);
				encodeVoxelNormal(static_cast<float>(n[0]), static_cast<float>(n[1]), static_cast<float>(n[2]), voxel.normal);
				if (volume) {
					voxel.spread = 0;
					voxel.plane = 128;
				}
				else {
					voxel.spread = static_cast<uint8_t>(std::lround(agreement * 127.0) | (twoSided ? 128 : 0));
					double mean[3];
					for (int c = 0; c < 3; ++c) {
						mean[c] = (s.point[c] / w - (origin[c] + (place[c] + 0.5) * edge)) / edge;
					}
					voxel.plane = planeOf(n, mean, voxel);
					sheetCovers(s.sheet / (static_cast<double>(edge) * edge), voxel);
				}
				if (voxel.cover[0] == 0 && voxel.cover[1] == 0 && voxel.cover[2] == 0) {
					continue;
				}
				const uint64_t owner = ownerOf(s);
				voxel.part = static_cast<uint8_t>(owner & 0xFFu);
				placed.source = static_cast<uint32_t>(owner >> 8);
				out.push_back(placed);
			}
		}

		void pack(std::vector<Placed>& placed, std::vector<VoxelBrick>& bricks, std::vector<Voxel>& voxels) {
			const auto mortonOf = [](const Placed& p) {
				return spread3(static_cast<uint32_t>(p.i) >> 2) | (spread3(static_cast<uint32_t>(p.j) >> 2) << 1) | (spread3(static_cast<uint32_t>(p.k) >> 2) << 2);
			};
			const auto bitOf = [](const Placed& p) { return static_cast<uint32_t>((p.i & 3) | ((p.j & 3) << 2) | ((p.k & 3) << 4)); };
			std::sort(placed.begin(), placed.end(), [&](const Placed& a, const Placed& b) {
				const uint64_t ma = mortonOf(a);
				const uint64_t mb = mortonOf(b);
				return ma != mb ? ma < mb : bitOf(a) < bitOf(b);
			});
			for (size_t first = 0; first < placed.size();) {
				size_t last = first + 1;
				const uint64_t morton = mortonOf(placed[first]);
				while (last < placed.size() && mortonOf(placed[last]) == morton) {
					++last;
				}
				VoxelBrick brick;
				brick.x = static_cast<int16_t>(placed[first].i >> 2);
				brick.y = static_cast<int16_t>(placed[first].j >> 2);
				brick.z = static_cast<int16_t>(placed[first].k >> 2);
				brick.count = static_cast<uint16_t>(last - first);
				brick.firstVoxel = static_cast<uint32_t>(voxels.size());
				for (size_t p = first; p < last; ++p) {
					const uint32_t bit = bitOf(placed[p]);
					brick.occupied[bit >> 5] |= 1u << (bit & 31u);
					voxels.push_back(placed[p].voxel);
				}
				bricks.push_back(brick);
				first = last;
			}
		}
	}

	namespace {
		// "SFVX": what the start of a model's voxels' cache file says it is.
		constexpr uint32_t kMagic = 0x58564653u;
		// The most levels made: a voxel of the finest no smaller than the model's size over 2^12.
		constexpr int kMostLevels = 13;
		// Slabs a level's voxels are gathered in side by side, along its longest axis.
		constexpr uint32_t kMostSlabs = 32;

		const std::array<float, 256>& linearTable() {
			static const std::array<float, 256> table = [] {
				std::array<float, 256> t{};
				for (int i = 0; i < 256; ++i) {
					const float c = static_cast<float>(i) / 255.f;
					t[i] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
				}
				return t;
			}();
			return table;
		}

		// How a material's texels stop light, as the G-buffer cuts them (sfe_gbuffer_surface.glsl): all of it; a cut-out's,
		// where its alpha reaches the cutoff; a dithered one's (a cutoff past 1), its alpha up to that share; glass, its
		// opacity times its alpha.
		enum class Stops : uint8_t { All, Cut, Share, Glass };

		struct Rule {
			Stops stops = Stops::All;
			float value = 1.f; // the cutoff, the share, or the opacity
			float of(const float alpha) const {
				switch (stops) {
				case Stops::Cut: return alpha >= value ? 1.f : 0.f;
				case Stops::Share: return std::min(alpha, value);
				case Stops::Glass: return std::clamp(value * alpha, 0.f, 1.f);
				default: return 1.f;
				}
			}
			bool operator<(const Rule& o) const { return std::tie(stops, value) < std::tie(o.stops, o.value); }
		};

		Rule ruleOf(const Material& m) {
			if (m.transparent) {
				return { Stops::Glass, m.opacity };
			}
			if (m.alphaCutout && m.alphaCutoff > 1.f) {
				return { Stops::Share, std::clamp(m.alphaCutoff - 1.f, 0.05f, 1.f) };
			}
			if (m.alphaCutout && m.alphaCutoff > 0.f) {
				return { Stops::Cut, m.alphaCutoff };
			}
			return {};
		}

		// A picture's texels' wrap: any coordinate to one inside.
		int wrapped(const int v, const int size) {
			const int r = v % size;
			return r < 0 ? r + size : r;
		}

		// A texture's colour and the light it stops at every size: the picture itself, then each level a 2 x 2 average of
		// the one before -- of how much each texel stops (Rule) and of its linear colour times that --, so a ray as wide as
		// a hundred texels takes the share of them that stops it and the colour of those.
		class Pyramid {
		public:
			Pyramid(const VoxelPicture& picture, const Rule rule) : mBase(picture), mRule(rule) {
				int width = picture.width;
				int height = picture.height;
				while (width > 1 || height > 1) {
					const int w = std::max(1, width / 2);
					const int h = std::max(1, height / 2);
					Level level{ w, h, std::vector<uint16_t>(static_cast<size_t>(w) * h * 4) };
					for (int y = 0; y < h; ++y) {
						for (int x = 0; x < w; ++x) {
							float sum[4]{};
							for (int dy = 0; dy < 2; ++dy) {
								for (int dx = 0; dx < 2; ++dx) {
									float t[4];
									texel(static_cast<int>(mLevels.size()), std::min(2 * x + dx, width - 1), std::min(2 * y + dy, height - 1), t);
									for (int c = 0; c < 4; ++c) {
										sum[c] += t[c];
									}
								}
							}
							for (int c = 0; c < 4; ++c) {
								level.texels[(static_cast<size_t>(y) * w + x) * 4 + c] = static_cast<uint16_t>(std::lround(std::clamp(sum[c] * 0.25f, 0.f, 1.f) * 65535.f));
							}
						}
					}
					mLevels.push_back(std::move(level));
					width = w;
					height = h;
				}
			}

			// At (u, v), wrapped, from the level whose texel is `texels` of the picture's across: how much of the light it
			// stops and its linear colour times that.
			void sample(const float u, const float v, const float texels, float out[4]) const {
				const int levels = static_cast<int>(mLevels.size());
				const int level = std::clamp(static_cast<int>(std::floor(std::log2(std::max(texels, 1.f)) + 0.5f)), 0, levels);
				const int w = level == 0 ? mBase.width : mLevels[level - 1].width;
				const int h = level == 0 ? mBase.height : mLevels[level - 1].height;
				const float x = (u - std::floor(u)) * w - 0.5f;
				const float y = (v - std::floor(v)) * h - 0.5f;
				const int x0 = static_cast<int>(std::floor(x));
				const int y0 = static_cast<int>(std::floor(y));
				const float fx = x - x0;
				const float fy = y - y0;
				float a[4], b[4], c[4], d[4];
				texel(level, wrapped(x0, w), wrapped(y0, h), a);
				texel(level, wrapped(x0 + 1, w), wrapped(y0, h), b);
				texel(level, wrapped(x0, w), wrapped(y0 + 1, h), c);
				texel(level, wrapped(x0 + 1, w), wrapped(y0 + 1, h), d);
				for (int k = 0; k < 4; ++k) {
					out[k] = (a[k] * (1.f - fx) + b[k] * fx) * (1.f - fy) + (c[k] * (1.f - fx) + d[k] * fx) * fy;
				}
			}

		private:
			struct Level {
				int width;
				int height;
				std::vector<uint16_t> texels; // 4 a texel: stops, stops * r, g, b (linear)
			};
			void texel(const int level, const int x, const int y, float out[4]) const {
				if (level == 0) {
					const uint8_t* p = &mBase.rgba[(static_cast<size_t>(y) * mBase.width + x) * 4];
					const float stops = mRule.of(p[3] / 255.f);
					const auto& lin = linearTable();
					out[0] = stops;
					out[1] = stops * lin[p[0]];
					out[2] = stops * lin[p[1]];
					out[3] = stops * lin[p[2]];
					return;
				}
				const uint16_t* p = &mLevels[level - 1].texels[(static_cast<size_t>(y) * mLevels[level - 1].width + x) * 4];
				for (int c = 0; c < 4; ++c) {
					out[c] = p[c] / 65535.f;
				}
			}
			const VoxelPicture& mBase;
			Rule mRule;
			std::vector<Level> mLevels;
		};

		// One channel of a picture at (u, v), wrapped, bilinear: 0..1.
		float channelAt(const VoxelPicture& picture, const uint8_t channel, const float u, const float v) {
			const int w = picture.width;
			const int h = picture.height;
			const float x = (u - std::floor(u)) * w - 0.5f;
			const float y = (v - std::floor(v)) * h - 0.5f;
			const int x0 = static_cast<int>(std::floor(x));
			const int y0 = static_cast<int>(std::floor(y));
			const float fx = x - x0;
			const float fy = y - y0;
			const auto at = [&](const int px, const int py) {
				return picture.rgba[(static_cast<size_t>(wrapped(py, h)) * w + wrapped(px, w)) * 4 + channel] / 255.f;
			};
			return (at(x0, y0) * (1.f - fx) + at(x0 + 1, y0) * fx) * (1.f - fy) + (at(x0, y0 + 1) * (1.f - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
		}

		// A map of one value the making reads besides the colour: its picture, its set of coordinates and its channel.
		struct Map {
			const VoxelPicture* picture = nullptr;
			uint32_t set = 0;
			uint8_t channel = 0;
		};

		// What a part's surface is: how it stops light and looks.
		struct Look {
			Rule rule;
			const Pyramid* albedo = nullptr;
			uint32_t albedoSet = 0;
			float base[3]{ 1.f, 1.f, 1.f };
			float roughness = 0.5f;
			float metallic = 0.f;
			Map occlusion;
			Map roughnessMap;
			Map metallicMap;
			bool twoSided = true;
			bool closed = false;  // bounds a body: filled inside
			bool inward = false;  // and its triangles face into it
		};

		struct Corner {
			float p[3];
			float uv[2][2]; // the first set (times the material's scale) and the second
			float n[3];
		};
		struct Triangle {
			Corner c[3];
			float lo[3];
			float hi[3];
			float facing[3]; // the unit normal its corners' order says
			float texels = 0.f; // of its colour's picture a metre of it
			uint32_t part = 0;
		};

		// A triangle's coordinates of `set` where its corners weigh `l`.
		void uvOf(const Triangle& tri, const float l[3], const uint32_t set, float& u, float& v) {
			u = l[0] * tri.c[0].uv[set][0] + l[1] * tri.c[1].uv[set][0] + l[2] * tri.c[2].uv[set][0];
			v = l[0] * tri.c[0].uv[set][1] + l[1] * tri.c[1].uv[set][1] + l[2] * tri.c[2].uv[set][1];
		}

		// How much of the light a triangle stops where its corners weigh `l`, and its colour there (linear), its colour's
		// picture taken over `texels` of it across.
		float stopsOf(const Triangle& tri, const Look& look, const float l[3], const float texels, float colour[3]) {
			float stops = look.rule.of(1.f);
			for (int k = 0; k < 3; ++k) {
				colour[k] = look.base[k];
			}
			if (look.albedo) {
				float u0;
				float v0;
				uvOf(tri, l, look.albedoSet, u0, v0);
				float sample[4];
				look.albedo->sample(u0, v0, texels, sample);
				stops = sample[0];
				if (stops > 1e-6f) {
					for (int k = 0; k < 3; ++k) {
						colour[k] *= sample[k + 1] / stops;
					}
				}
			}
			return std::min(stops, 1.f);
		}

		// A stretch of a ray inside a body: rays along `axis` at (u, w) on the grid's ray grid, voxels first..last along it.
		struct Inside {
			uint32_t axis;
			uint32_t u;
			uint32_t w;
			uint32_t first;
			uint32_t last;
		};

		struct LevelGrid {
			float edge = 0.f;
			float origin[3]{};
			uint32_t dims[3]{};
		};

		float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

		// Whether a part's triangles bound a body, closed edge to edge (by where their corners are), and whether they face
		// into it (its volume by their order negative).
		void bodyOf(const Mesh<Vertex3D>& mesh, bool& closed, bool& inward) {
			closed = false;
			inward = false;
			const auto keyOf = [](const Math::Vec3& p) {
				uint32_t bits[3];
				for (int c = 0; c < 3; ++c) {
					const float v = p[c] == 0.f ? 0.f : p[c];
					std::memcpy(&bits[c], &v, 4);
				}
				return std::tuple<uint32_t, uint32_t, uint32_t>(bits[0], bits[1], bits[2]);
			};
			std::map<std::tuple<uint32_t, uint32_t, uint32_t>, uint32_t> ids;
			std::vector<uint32_t> idOf(mesh.vertices.size());
			for (size_t v = 0; v < mesh.vertices.size(); ++v) {
				idOf[v] = ids.try_emplace(keyOf(mesh.vertices[v].position), static_cast<uint32_t>(ids.size())).first->second;
			}
			std::unordered_map<uint64_t, uint32_t> edges;
			double volume = 0.0;
			size_t triangles = 0;
			for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
				const uint32_t a = idOf[mesh.indices[t]];
				const uint32_t b = idOf[mesh.indices[t + 1]];
				const uint32_t c = idOf[mesh.indices[t + 2]];
				if (a == b || b == c || a == c) {
					continue;
				}
				++triangles;
				for (const auto& [from, to] : { std::pair{ a, b }, std::pair{ b, c }, std::pair{ c, a } }) {
					++edges[(static_cast<uint64_t>(from) << 32) | to];
				}
				const auto& p0 = mesh.vertices[mesh.indices[t]].position;
				const auto& p1 = mesh.vertices[mesh.indices[t + 1]].position;
				const auto& p2 = mesh.vertices[mesh.indices[t + 2]].position;
				volume += (static_cast<double>(p0.x) * (static_cast<double>(p1.y) * p2.z - static_cast<double>(p1.z) * p2.y)
					- static_cast<double>(p0.y) * (static_cast<double>(p1.x) * p2.z - static_cast<double>(p1.z) * p2.x)
					+ static_cast<double>(p0.z) * (static_cast<double>(p1.x) * p2.y - static_cast<double>(p1.y) * p2.x)) / 6.0;
			}
			if (triangles == 0) {
				return;
			}
			for (const auto& [edge, count] : edges) {
				const uint64_t back = (edge << 32) | (edge >> 32);
				const auto it = edges.find(back);
				if (count != 1 || it == edges.end() || it->second != 1) {
					return;
				}
			}
			closed = volume != 0.0;
			inward = volume < 0.0;
		}

		// A triangle's corners on the plane across `axis` (b, c the other two), turned counterclockwise: the order of its
		// corners, and twice its area there (0 for one seen edge on).
		struct Flat {
			float x[3];
			float y[3];
			int order[3];
			float area;
		};
		Flat flatOf(const Triangle& t, const uint32_t axis) {
			const uint32_t b = (axis + 1) % 3;
			const uint32_t c = (axis + 2) % 3;
			Flat f{};
			f.order[0] = 0;
			f.order[1] = 1;
			f.order[2] = 2;
			float area = (t.c[1].p[b] - t.c[0].p[b]) * (t.c[2].p[c] - t.c[0].p[c]) - (t.c[2].p[b] - t.c[0].p[b]) * (t.c[1].p[c] - t.c[0].p[c]);
			if (area < 0.f) {
				std::swap(f.order[1], f.order[2]);
				area = -area;
			}
			for (int k = 0; k < 3; ++k) {
				f.x[k] = t.c[f.order[k]].p[b];
				f.y[k] = t.c[f.order[k]].p[c];
			}
			f.area = area;
			return f;
		}

		// Every ray of the grid along `axis` (b, c the other two; rays (u, w) at the middles of squares `s` wide from
		// origin b, c) the triangle covers, u in [uLo, uHi] and w in [wLo, wHi]: hit(u, w, l0, l1, l2), l the weights of
		// its corners in their own order. A ray on an edge two triangles share is the one's whose edge runs down (or along
		// to the right): never both.
		template<class Hit>
		void raster(const Flat& f, const float originB, const float originC, const float s, int64_t uLo, int64_t uHi, int64_t wLo, int64_t wHi, Hit&& hit) {
			if (!(f.area > 0.f)) {
				return;
			}
			const float minX = std::min({ f.x[0], f.x[1], f.x[2] });
			const float maxX = std::max({ f.x[0], f.x[1], f.x[2] });
			const float minY = std::min({ f.y[0], f.y[1], f.y[2] });
			const float maxY = std::max({ f.y[0], f.y[1], f.y[2] });
			uLo = std::max(uLo, static_cast<int64_t>(std::ceil((minX - originB) / s - 0.5f)));
			uHi = std::min(uHi, static_cast<int64_t>(std::floor((maxX - originB) / s - 0.5f)));
			wLo = std::max(wLo, static_cast<int64_t>(std::ceil((minY - originC) / s - 0.5f)));
			wHi = std::min(wHi, static_cast<int64_t>(std::floor((maxY - originC) / s - 0.5f)));
			if (uLo > uHi || wLo > wHi) {
				return;
			}
			// Edge k runs from corner k+1 to k+2: inside it on the left of it.
			float dx[3];
			float dy[3];
			bool takesTies[3];
			for (int k = 0; k < 3; ++k) {
				const int from = (k + 1) % 3;
				const int to = (k + 2) % 3;
				dx[k] = f.x[to] - f.x[from];
				dy[k] = f.y[to] - f.y[from];
				takesTies[k] = dy[k] < 0.f || (dy[k] == 0.f && dx[k] > 0.f);
			}
			for (int64_t w = wLo; w <= wHi; ++w) {
				const float y = originC + (static_cast<float>(w) + 0.5f) * s;
				for (int64_t u = uLo; u <= uHi; ++u) {
					const float x = originB + (static_cast<float>(u) + 0.5f) * s;
					float e[3];
					bool inside = true;
					for (int k = 0; k < 3 && inside; ++k) {
						const int from = (k + 1) % 3;
						e[k] = dx[k] * (y - f.y[from]) - dy[k] * (x - f.x[from]);
						inside = e[k] > 0.f || (e[k] == 0.f && takesTies[k]);
					}
					if (!inside) {
						continue;
					}
					const float sum = e[0] + e[1] + e[2];
					if (!(sum > 0.f)) {
						continue;
					}
					hit(static_cast<uint32_t>(u), static_cast<uint32_t>(w), e[0] / sum, e[1] / sum, e[2] / sum);
				}
			}
		}

		uint32_t slabOf(const uint32_t index, const uint32_t dims, const uint32_t slabs) {
			return static_cast<uint32_t>(static_cast<uint64_t>(index) * slabs / dims);
		}
		uint32_t slabStart(const uint32_t slab, const uint32_t dims, const uint32_t slabs) {
			// The first index whose slab is `slab`: ceil(slab * dims / slabs).
			return static_cast<uint32_t>((static_cast<uint64_t>(slab) * dims + slabs - 1) / slabs);
		}

		uint32_t voxelAlong(const float t, const float origin, const float edge, const uint32_t dims) {
			const float v = std::floor((t - origin) / edge);
			if (!(v >= 0.f)) {
				return 0;
			}
			return std::min(static_cast<uint32_t>(std::min(v, 4.0e9f)), dims - 1);
		}

		// The voxels of one level, from every triangle.
		std::vector<VoxelGather::Placed> gatherLevel(const LevelGrid& g, const std::vector<Triangle>& triangles, const std::vector<Look>& looks, const uint32_t samples) {
			const uint32_t K = std::clamp(samples, 1u, VoxelGather::kMostSamples);
			const float s = g.edge / static_cast<float>(K);
			uint32_t longest = 0;
			for (uint32_t a = 1; a < 3; ++a) {
				if (g.dims[a] > g.dims[longest]) {
					longest = a;
				}
			}
			const uint32_t L = longest;
			const uint32_t slabs = std::min(g.dims[L], kMostSlabs);

			std::vector<std::vector<uint32_t>> bins(slabs);
			for (uint32_t t = 0; t < triangles.size(); ++t) {
				const uint32_t first = slabOf(voxelAlong(triangles[t].lo[L], g.origin[L], g.edge, g.dims[L]), g.dims[L], slabs);
				const uint32_t last = slabOf(voxelAlong(triangles[t].hi[L], g.origin[L], g.edge, g.dims[L]), g.dims[L], slabs);
				for (uint32_t slab = first; slab <= last; ++slab) {
					bins[slab].push_back(t);
				}
			}

			// Each closed part's insides along each axis, every ray's hits paired, in from out.
			std::vector<std::pair<uint32_t, uint32_t>> bodies; // part, axis
			for (uint32_t part = 0; part < looks.size(); ++part) {
				if (looks[part].closed) {
					for (uint32_t axis = 0; axis < 3; ++axis) {
						bodies.emplace_back(part, axis);
					}
				}
			}
			std::vector<std::vector<Inside>> insides(bodies.size());
			if (!bodies.empty()) {
				std::vector<std::vector<uint32_t>> byPart(looks.size());
				for (uint32_t t = 0; t < triangles.size(); ++t) {
					if (looks[triangles[t].part].closed) {
						byPart[triangles[t].part].push_back(t);
					}
				}
				Tasks::forEach(bodies.size(), [&](const size_t job) {
					const uint32_t part = bodies[job].first;
					const uint32_t axis = bodies[job].second;
					const uint32_t b = (axis + 1) % 3;
					const uint32_t c = (axis + 2) % 3;
					const uint64_t raysAcross = static_cast<uint64_t>(g.dims[b]) * K;
					struct Crossing {
						uint64_t ray;
						float t;
						bool in;
					};
					std::vector<Crossing> crossings;
					for (const uint32_t ti : byPart[part]) {
						const Triangle& tri = triangles[ti];
						const Flat f = flatOf(tri, axis);
						const bool in = (looks[part].inward ? -tri.facing[axis] : tri.facing[axis]) < 0.f;
						raster(f, g.origin[b], g.origin[c], s, 0, static_cast<int64_t>(g.dims[b]) * K - 1, 0, static_cast<int64_t>(g.dims[c]) * K - 1,
							[&](const uint32_t u, const uint32_t w, const float l0, const float l1, const float l2) {
								const float t = l0 * tri.c[f.order[0]].p[axis] + l1 * tri.c[f.order[1]].p[axis] + l2 * tri.c[f.order[2]].p[axis];
								crossings.push_back({ static_cast<uint64_t>(w) * raysAcross + u, t, in });
							});
					}
					std::sort(crossings.begin(), crossings.end(), [](const Crossing& x, const Crossing& y) {
						return x.ray != y.ray ? x.ray < y.ray : (x.t != y.t ? x.t < y.t : x.in > y.in);
					});
					auto& out = insides[job];
					for (size_t i = 0; i < crossings.size();) {
						size_t end = i;
						while (end < crossings.size() && crossings[end].ray == crossings[i].ray) {
							++end;
						}
						bool within = false;
						float from = 0.f;
						for (size_t k = i; k < end; ++k) {
							if (crossings[k].in && !within) {
								within = true;
								from = crossings[k].t;
							}
							else if (!crossings[k].in && within) {
								within = false;
								const uint32_t u = static_cast<uint32_t>(crossings[i].ray % raysAcross);
								const uint32_t w = static_cast<uint32_t>(crossings[i].ray / raysAcross);
								out.push_back({ axis, u, w, voxelAlong(from, g.origin[axis], g.edge, g.dims[axis]), voxelAlong(crossings[k].t, g.origin[axis], g.edge, g.dims[axis]) });
							}
						}
						i = end;
					}
				}, 1, "Voxels: bodies filled");
			}

			std::vector<VoxelGather::Grid> grids(slabs, VoxelGather::Grid(K));
			Tasks::forEach(slabs, [&](const size_t slab) {
				const uint32_t lo = slabStart(static_cast<uint32_t>(slab), g.dims[L], slabs);
				const uint32_t hi = slabStart(static_cast<uint32_t>(slab) + 1, g.dims[L], slabs); // not included
				VoxelGather::Grid& grid = grids[slab];
				for (const uint32_t ti : bins[slab]) {
					const Triangle& tri = triangles[ti];
					const Look& look = looks[tri.part];
					const auto uvAt = [&](const float l[3], const uint32_t set, float& u0, float& v0) { uvOf(tri, l, set, u0, v0); };
					const auto stopsAt = [&](const float l[3], const float texels, float colour[3]) { return stopsOf(tri, look, l, texels, colour); };

					// The light it stops: along each axis, every ray of the grid through it, in the voxel where it meets it.
					for (uint32_t axis = 0; axis < 3; ++axis) {
						const uint32_t b = (axis + 1) % 3;
						const uint32_t c = (axis + 2) % 3;
						int64_t uLo = 0;
						int64_t uHi = static_cast<int64_t>(g.dims[b]) * K - 1;
						int64_t wLo = 0;
						int64_t wHi = static_cast<int64_t>(g.dims[c]) * K - 1;
						if (b == L) {
							uLo = static_cast<int64_t>(lo) * K;
							uHi = static_cast<int64_t>(hi) * K - 1;
						}
						if (c == L) {
							wLo = static_cast<int64_t>(lo) * K;
							wHi = static_cast<int64_t>(hi) * K - 1;
						}
						const Flat f = flatOf(tri, axis);
						// The width of a ray on the triangle, in its colour's texels: wider on one seen aslant.
						const float across = s / std::sqrt(std::max(std::fabs(tri.facing[axis]), 0.05f)) * tri.texels;
						raster(f, g.origin[b], g.origin[c], s, uLo, uHi, wLo, wHi, [&](const uint32_t u, const uint32_t w, const float l0, const float l1, const float l2) {
							float l[3];
							l[f.order[0]] = l0;
							l[f.order[1]] = l1;
							l[f.order[2]] = l2;
							const float depth = l[0] * tri.c[0].p[axis] + l[1] * tri.c[1].p[axis] + l[2] * tri.c[2].p[axis];
							const uint32_t along = voxelAlong(depth, g.origin[axis], g.edge, g.dims[axis]);
							if (axis == L && (along < lo || along >= hi)) {
								return;
							}
							float colour[3];
							const float stops = stopsAt(l, across, colour);
							if (!(stops > 0.f)) {
								return;
							}
							int32_t place[3];
							place[axis] = static_cast<int32_t>(along);
							place[b] = static_cast<int32_t>(u / K);
							place[c] = static_cast<int32_t>(w / K);
							grid.through(grid.at(place[0], place[1], place[2]), axis)[(u % K) + K * (w % K)] *= 1.f - stops;
						});
					}

					// Its surface: the piece of it in each voxel it passes through, sampled about as finely as the rays go, each
					// sample by its share of the piece.
					int mainAxis = 0;
					for (int k = 1; k < 3; ++k) {
						mainAxis = std::fabs(tri.facing[k]) > std::fabs(tri.facing[mainAxis]) ? k : mainAxis;
					}
					const int mb = (mainAxis + 1) % 3;
					const int mc = (mainAxis + 2) % 3;
					const float x0 = tri.c[0].p[mb];
					const float y0 = tri.c[0].p[mc];
					const float x1 = tri.c[1].p[mb] - x0;
					const float y1 = tri.c[1].p[mc] - y0;
					const float x2 = tri.c[2].p[mb] - x0;
					const float y2 = tri.c[2].p[mc] - y0;
					const float det = x1 * y2 - x2 * y1;
					if (!(std::fabs(det) > 0.f)) {
						continue;
					}
					const double seen = std::fabs(tri.facing[0]) + std::fabs(tri.facing[1]) + std::fabs(tri.facing[2]);
					VoxelGather::Polygon polygon;
					polygon.count = 3;
					for (int k = 0; k < 3; ++k) {
						std::memcpy(polygon.p[k], tri.c[k].p, sizeof(float) * 3);
					}
					VoxelGather::eachClipped(polygon, g.origin, g.edge, g.dims, L, lo, hi,
						[&](const int32_t i, const int32_t j, const int32_t k, const VoxelGather::Polygon& piece, double, const float*) {
							VoxelGather::Sum& sum = grid.sum(grid.at(i, j, k));
							const auto sampleAt = [&](const float point[3], const double area) {
								// Its corners' weights there, across its main axis.
								const float px = point[mb] - x0;
								const float py = point[mc] - y0;
								float l[3];
								l[1] = std::max(0.f, (px * y2 - x2 * py) / det);
								l[2] = std::max(0.f, (x1 * py - px * y1) / det);
								l[0] = std::max(0.f, 1.f - l[1] - l[2]);
								const float total = l[0] + l[1] + l[2];
								for (float& weight : l) {
									weight /= total;
								}
								float colour[3];
								const float stops = stopsAt(l, static_cast<float>(std::sqrt(area)) * tri.texels, colour);
								if (!(stops > 0.f)) {
									return;
								}
								VoxelGather::Piece p;
								p.weight = stops * area * seen;
								p.sheet = stops * area;
								std::memcpy(p.albedo, colour, sizeof(colour));
								const auto mapAt = [&](const Map& map, const float fallback) {
									if (!map.picture) {
										return fallback;
									}
									float u0;
									float v0;
									uvAt(l, map.set, u0, v0);
									return channelAt(*map.picture, map.channel, u0, v0);
								};
								p.occlusion = mapAt(look.occlusion, 1.f);
								p.roughness = look.roughness * mapAt(look.roughnessMap, 1.f);
								p.metallic = look.metallic * mapAt(look.metallicMap, 1.f);
								p.height = point[1];
								std::memcpy(p.point, point, sizeof(p.point));
								float n[3];
								for (int c = 0; c < 3; ++c) {
									n[c] = l[0] * tri.c[0].n[c] + l[1] * tri.c[1].n[c] + l[2] * tri.c[2].n[c];
								}
								const float length = std::sqrt(dot3(n, n));
								for (int c = 0; c < 3; ++c) {
									p.normal[c] = length > 1e-12f ? n[c] / length : tri.facing[c];
								}
								p.agreement = 1.f;
								p.twoSided = look.twoSided;
								p.owner = std::min(tri.part, 255u);
								VoxelGather::add(sum, p);
							};
							// Each triangle of the piece's fan cut into m x m alike, a sample at each one's middle.
							for (size_t t = 1; t + 1 < piece.count; ++t) {
								const float* q0 = piece.p[0];
								float e1[3];
								float e2[3];
								for (int c = 0; c < 3; ++c) {
									e1[c] = piece.p[t][c] - q0[c];
									e2[c] = piece.p[t + 1][c] - q0[c];
								}
								const float cr[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
								const double area = 0.5 * std::sqrt(static_cast<double>(dot3(cr, cr)));
								if (!(area > 0.0)) {
									continue;
								}
								const int m = std::clamp(static_cast<int>(std::ceil(std::sqrt(area) / s)), 1, 16);
								const double each = area / (static_cast<double>(m) * m);
								for (int a = 0; a < m; ++a) {
									for (int b = 0; a + b < m; ++b) {
										for (int turned = 0; turned < 2; ++turned) {
											if (turned && a + b > m - 2) {
												continue;
											}
											const float third = turned ? 2.f / 3.f : 1.f / 3.f;
											const float fa = (static_cast<float>(a) + third) / static_cast<float>(m);
											const float fb = (static_cast<float>(b) + third) / static_cast<float>(m);
											float point[3];
											for (int c = 0; c < 3; ++c) {
												point[c] = q0[c] + e1[c] * fa + e2[c] * fb;
											}
											sampleAt(point, each);
										}
									}
								}
							}
						});
				}
				for (size_t job = 0; job < insides.size(); ++job) {
					for (const Inside& in : insides[job]) {
						const uint32_t b = (in.axis + 1) % 3;
						const uint32_t c = (in.axis + 2) % 3;
						const uint32_t vb = in.u / K;
						const uint32_t vc = in.w / K;
						if ((b == L && (vb < lo || vb >= hi)) || (c == L && (vc < lo || vc >= hi))) {
							continue;
						}
						uint32_t first = in.first;
						uint32_t last = in.last;
						if (in.axis == L) {
							first = std::max(first, lo);
							last = std::min(last, hi - 1);
						}
						for (uint32_t along = first; along <= last && along < g.dims[in.axis]; ++along) {
							int32_t place[3];
							place[in.axis] = static_cast<int32_t>(along);
							place[b] = static_cast<int32_t>(vb);
							place[c] = static_cast<int32_t>(vc);
							grid.through(grid.at(place[0], place[1], place[2]), in.axis)[(in.u % K) + K * (in.w % K)] = 0.f;
						}
					}
				}
			}, 1, "Voxels: a level's slabs");

			// Finished as one: a voxel's neighbours across a slab's side count as much as any.
			for (uint32_t slab = 1; slab < slabs; ++slab) {
				grids[0].absorb(grids[slab]);
				grids[slab] = VoxelGather::Grid(K);
			}
			std::vector<VoxelGather::Placed> all;
			VoxelGather::finish(grids[0], g.origin, g.edge, all);
			return all;
		}

		Map mapOf(const Material& material, const MaterialType type, const uint8_t channel, const std::map<std::string, std::unique_ptr<VoxelPicture>>& pictures) {
			Map map;
			const auto it = material.materialTextures.find(type);
			if (it == material.materialTextures.end() || it->second.path.empty()) {
				return map;
			}
			const auto picture = pictures.find(it->second.path);
			if (picture == pictures.end() || !picture->second) {
				return map;
			}
			map.picture = picture->second.get();
			map.set = it->second.uvSet == 1 ? 1u : 0u;
			map.channel = it->second.channels.count > 0 ? it->second.channels.from[0] : channel;
			return map;
		}

		// The triangles in a grid of cubic cells over their box, each cell listing those whose box (a hair larger) meets it:
		// what a ray is sent through, cell by cell, nearest first.
		struct TriangleGrid {
			double origin[3]{};
			double cell = 1.0;
			int dims[3]{ 1, 1, 1 };
			std::vector<uint32_t> first; // each cell's start in `list`, and one past the last cell's
			std::vector<uint32_t> list;
		};

		TriangleGrid triangleGridOf(const std::vector<Triangle>& triangles, const float lo[3], const float hi[3]) {
			TriangleGrid g;
			double longest = 0.0;
			for (int a = 0; a < 3; ++a) {
				longest = std::max(longest, static_cast<double>(hi[a]) - lo[a]);
			}
			// About two cells along the longest side for each cube root of the triangles: a few triangles a cell.
			const int along = std::clamp(static_cast<int>(std::lround(2.0 * std::cbrt(static_cast<double>(triangles.size())))), 1, 128);
			g.cell = std::max(longest, 1e-6) / along;
			for (int a = 0; a < 3; ++a) {
				g.origin[a] = lo[a];
				g.dims[a] = std::max(1, static_cast<int>(std::ceil((static_cast<double>(hi[a]) - lo[a]) / g.cell)));
			}
			const double hair = g.cell * 1e-4;
			const auto range = [&](const Triangle& t, int from[3], int to[3]) {
				for (int a = 0; a < 3; ++a) {
					from[a] = std::clamp(static_cast<int>(std::floor((t.lo[a] - hair - g.origin[a]) / g.cell)), 0, g.dims[a] - 1);
					to[a] = std::clamp(static_cast<int>(std::floor((t.hi[a] + hair - g.origin[a]) / g.cell)), 0, g.dims[a] - 1);
				}
			};
			const size_t cells = static_cast<size_t>(g.dims[0]) * g.dims[1] * g.dims[2];
			g.first.assign(cells + 1, 0);
			const auto each = [&](const auto& visit) {
				for (uint32_t t = 0; t < triangles.size(); ++t) {
					int from[3];
					int to[3];
					range(triangles[t], from, to);
					for (int k = from[2]; k <= to[2]; ++k) {
						for (int j = from[1]; j <= to[1]; ++j) {
							for (int i = from[0]; i <= to[0]; ++i) {
								visit(static_cast<size_t>(i) + static_cast<size_t>(g.dims[0]) * (static_cast<size_t>(j) + static_cast<size_t>(g.dims[1]) * k), t);
							}
						}
					}
				}
			};
			each([&](const size_t cell, uint32_t) { ++g.first[cell + 1]; });
			for (size_t c = 0; c < cells; ++c) {
				g.first[c + 1] += g.first[c];
			}
			g.list.resize(g.first[cells]);
			std::vector<uint32_t> filled(g.first.begin(), g.first.end() - 1);
			each([&](const size_t cell, const uint32_t t) { g.list[filled[cell]++] = t; });
			return g;
		}

		struct RayHit {
			double t;
			uint32_t triangle;
			float l1;
			float l2;
		};

		// What the triangles show of the ray from `o` along the unit `d`, `width` across: every one it meets, nearest first,
		// each stopping what its material does where it meets it -- its colour's picture read as wide as the ray is across
		// it -- of what the ones before let through. A one-sided part's triangle is not met from behind, as it is not drawn
		// from there. `hits` is room for a cell's.
		VoxelRays::Seen traceTriangles(const TriangleGrid& g, const std::vector<Triangle>& triangles, const std::vector<Look>& looks,
			const double o[3], const double d[3], const double width, std::vector<RayHit>& hits) {
			VoxelRays::Seen seen;
			double tIn = 0.0;
			double tOut = 1e300;
			for (int k = 0; k < 3; ++k) {
				const double lo = g.origin[k];
				const double hi = g.origin[k] + g.dims[k] * g.cell;
				if (std::fabs(d[k]) < 1e-15) {
					if (o[k] < lo || o[k] > hi) {
						return seen;
					}
					continue;
				}
				const double a = (lo - o[k]) / d[k];
				const double b = (hi - o[k]) / d[k];
				tIn = std::max(tIn, std::min(a, b));
				tOut = std::min(tOut, std::max(a, b));
			}
			if (!(tIn < tOut)) {
				return seen;
			}
			int cell[3];
			int step[3];
			double next[3];
			double delta[3];
			const double tMid = tIn + 1e-9 * g.cell;
			for (int k = 0; k < 3; ++k) {
				const double p = o[k] + d[k] * tMid;
				cell[k] = std::clamp(static_cast<int>(std::floor((p - g.origin[k]) / g.cell)), 0, g.dims[k] - 1);
				if (std::fabs(d[k]) < 1e-15) {
					step[k] = 0;
					next[k] = 1e300;
					delta[k] = 1e300;
					continue;
				}
				step[k] = d[k] > 0.0 ? 1 : -1;
				const double boundary = g.origin[k] + (cell[k] + (d[k] > 0.0 ? 1 : 0)) * g.cell;
				next[k] = (boundary - o[k]) / d[k];
				delta[k] = g.cell / std::fabs(d[k]);
			}
			// A hit counts in the cell whose stretch of the ray holds it: one met in two cells is met once.
			double from = 0.0;
			for (;;) {
				int axis = 0;
				if (next[1] < next[axis]) {
					axis = 1;
				}
				if (next[2] < next[axis]) {
					axis = 2;
				}
				const bool last = next[axis] > tOut;
				const double to = last ? 1e300 : next[axis];
				const size_t index = static_cast<size_t>(cell[0]) + static_cast<size_t>(g.dims[0]) * (static_cast<size_t>(cell[1]) + static_cast<size_t>(g.dims[1]) * cell[2]);
				hits.clear();
				for (uint32_t i = g.first[index]; i < g.first[index + 1]; ++i) {
					const uint32_t ti = g.list[i];
					const Triangle& tri = triangles[ti];
					const double facing = d[0] * tri.facing[0] + d[1] * tri.facing[1] + d[2] * tri.facing[2];
					if (!looks[tri.part].twoSided && facing > 0.0) {
						continue;
					}
					double e1[3];
					double e2[3];
					double tv[3];
					for (int k = 0; k < 3; ++k) {
						e1[k] = static_cast<double>(tri.c[1].p[k]) - tri.c[0].p[k];
						e2[k] = static_cast<double>(tri.c[2].p[k]) - tri.c[0].p[k];
						tv[k] = o[k] - tri.c[0].p[k];
					}
					const double pv[3] = { d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0] };
					const double det = e1[0] * pv[0] + e1[1] * pv[1] + e1[2] * pv[2];
					if (std::fabs(det) < 1e-30) {
						continue;
					}
					const double inv = 1.0 / det;
					const double u = (tv[0] * pv[0] + tv[1] * pv[1] + tv[2] * pv[2]) * inv;
					if (u < 0.0 || u > 1.0) {
						continue;
					}
					const double qv[3] = { tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2], tv[0] * e1[1] - tv[1] * e1[0] };
					const double v = (d[0] * qv[0] + d[1] * qv[1] + d[2] * qv[2]) * inv;
					if (v < 0.0 || u + v > 1.0) {
						continue;
					}
					const double t = (e2[0] * qv[0] + e2[1] * qv[1] + e2[2] * qv[2]) * inv;
					if (t >= from && t < to) {
						hits.push_back({ t, ti, static_cast<float>(u), static_cast<float>(v) });
					}
				}
				std::sort(hits.begin(), hits.end(), [](const RayHit& a, const RayHit& b) { return a.t != b.t ? a.t < b.t : a.triangle < b.triangle; });
				for (const RayHit& hit : hits) {
					const Triangle& tri = triangles[hit.triangle];
					const float l[3] = { 1.f - hit.l1 - hit.l2, hit.l1, hit.l2 };
					const double facing = std::fabs(d[0] * tri.facing[0] + d[1] * tri.facing[1] + d[2] * tri.facing[2]);
					const float across = static_cast<float>(width / std::sqrt(std::max(facing, 0.05)) * tri.texels);
					float colour[3];
					const double stops = stopsOf(tri, looks[tri.part], l, across, colour);
					if (!(stops > 0.0)) {
						continue;
					}
					for (int c = 0; c < 3; ++c) {
						seen.albedo[c] += seen.through * stops * colour[c];
					}
					seen.through *= 1.0 - stops;
					if (seen.through <= 1e-4) {
						seen.through = 0.0;
						return seen;
					}
				}
				if (last) {
					break;
				}
				from = to;
				cell[axis] += step[axis];
				if (cell[axis] < 0 || cell[axis] >= g.dims[axis]) {
					break;
				}
				next[axis] += delta[axis];
			}
			return seen;
		}

		// The ways a level is measured from: the 26 round a cube -- along its axes, its edges' diagonals and its corners'.
		std::vector<std::array<double, 3>> measureWays() {
			std::vector<std::array<double, 3>> ways;
			for (int z = -1; z <= 1; ++z) {
				for (int y = -1; y <= 1; ++y) {
					for (int x = -1; x <= 1; ++x) {
						if (x == 0 && y == 0 && z == 0) {
							continue;
						}
						const double length = std::sqrt(static_cast<double>(x * x + y * y + z * z));
						ways.push_back({ x / length, y / length, z / length });
					}
				}
			}
			return ways;
		}

		// The pictures of a level measured from, at most this many texels across: a texel half a voxel's edge, coarser for a
		// model so finely made that would be more.
		constexpr double kMeasureTexels = 256.0;
		// How far round the model's box its pictures reach: two of a level's voxels, past all its grid and its sheets hold.
		double measureMargin(const double edge) {
			return 2.0 * edge;
		}

		// What each of `count` levels from `first` strays from the triangles by (VoxelModel), in the model's units, the
		// pictures' texel the least it tells: the levels' pictures from every way at once.
		std::vector<float> straysOf(const VoxelModel& model, const uint32_t first, const uint32_t count, const std::vector<Triangle>& triangles,
			const std::vector<Look>& looks) {
			std::vector<float> strays(count, 0.f);
			if (count == 0 || triangles.empty()) {
				return strays;
			}
			const TriangleGrid grid = triangleGridOf(triangles, model.lo, model.hi);
			const auto ways = measureWays();
			std::vector<VoxelRays::Field> fields;
			std::vector<double> texels;
			for (uint32_t l = first; l < first + count; ++l) {
				fields.push_back(VoxelRays::fieldOf(model, l));
				// Half a voxel's edge, or as coarse as keeps the box and the margin round it (measureMargin) within the
				// pictures' most texels from every way: its diagonal no longer.
				double diagonal = 0.0;
				for (int a = 0; a < 3; ++a) {
					const double extent = static_cast<double>(model.hi[a]) - model.lo[a] + 2.0 * measureMargin(model.levels[l].edge);
					diagonal += extent * extent;
				}
				texels.push_back(std::max(model.levels[l].edge * 0.5, std::sqrt(diagonal) / kMeasureTexels));
			}
			std::vector<std::array<float, Render::PictureMeasure::kScales>> most(static_cast<size_t>(count) * ways.size());
			Tasks::forEach(most.size(), [&](const size_t job) {
				const size_t level = job / ways.size();
				const auto& d = ways[job % ways.size()];
				const double texel = texels[level];
				const double margin = measureMargin(model.levels[first + level].edge);
				// The picture's axes across the way, and the box's corners along them.
				const double helper[3] = { std::fabs(d[0]) < 0.9 ? 1.0 : 0.0, std::fabs(d[0]) < 0.9 ? 0.0 : 1.0, 0.0 };
				double u[3] = { d[1] * helper[2] - d[2] * helper[1], d[2] * helper[0] - d[0] * helper[2], d[0] * helper[1] - d[1] * helper[0] };
				const double ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
				for (double& x : u) {
					x /= ul;
				}
				const double v[3] = { d[1] * u[2] - d[2] * u[1], d[2] * u[0] - d[0] * u[2], d[0] * u[1] - d[1] * u[0] };
				double range[3][2] = { { 1e300, -1e300 }, { 1e300, -1e300 }, { 1e300, -1e300 } };
				for (int corner = 0; corner < 8; ++corner) {
					double p[3];
					for (int a = 0; a < 3; ++a) {
						p[a] = (corner >> a) & 1 ? model.hi[a] + margin : model.lo[a] - margin;
					}
					const double along[3] = { p[0] * u[0] + p[1] * u[1] + p[2] * u[2], p[0] * v[0] + p[1] * v[1] + p[2] * v[2], p[0] * d[0] + p[1] * d[1] + p[2] * d[2] };
					for (int a = 0; a < 3; ++a) {
						range[a][0] = std::min(range[a][0], along[a]);
						range[a][1] = std::max(range[a][1], along[a]);
					}
				}
				const int nu = std::max(1, static_cast<int>(std::ceil((range[0][1] - range[0][0]) / texel)));
				const int nv = std::max(1, static_cast<int>(std::ceil((range[1][1] - range[1][0]) / texel)));
				uint32_t side = 1;
				while (side < static_cast<uint32_t>(std::max(nu, nv))) {
					side *= 2;
				}
				std::vector<float> difference(static_cast<size_t>(side) * side * 4, 0.f);
				std::vector<RayHit> hits;
				for (int j = 0; j < nv; ++j) {
					for (int i = 0; i < nu; ++i) {
						double o[3];
						for (int a = 0; a < 3; ++a) {
							o[a] = u[a] * (range[0][0] + (i + 0.5) * texel) + v[a] * (range[1][0] + (j + 0.5) * texel) + d[a] * (range[2][0] - texel);
						}
						const VoxelRays::Seen drawn = VoxelRays::trace(fields[level], o, d.data());
						const VoxelRays::Seen truth = traceTriangles(grid, triangles, looks, o, d.data(), texel, hits);
						float* at = &difference[(static_cast<size_t>(j) * side + i) * 4];
						at[0] = static_cast<float>(truth.through - drawn.through);
						for (int c = 0; c < 3; ++c) {
							at[1 + c] = static_cast<float>(drawn.albedo[c] - truth.albedo[c]);
						}
					}
				}
				most[job] = {};
				Render::PictureMeasure::gather(difference, side, most[job]);
			}, 1, "Voxels: measured");
			const float share = Render::PictureMeasure::share();
			for (uint32_t level = 0; level < count; ++level) {
				std::array<float, Render::PictureMeasure::kScales> worst{};
				for (size_t way = 0; way < ways.size(); ++way) {
					for (uint32_t s = 0; s < Render::PictureMeasure::kScales; ++s) {
						worst[s] = std::max(worst[s], most[level * ways.size() + way][s]);
					}
				}
				const float measured = Render::PictureMeasure::straysBy(worst, static_cast<float>(texels[level]), share);
				strays[level] = std::isfinite(measured) ? measured : 3.0e38f;
			}
			return strays;
		}

		// Each level a copy is drawn at by itself measured against the triangles, as VoxelModel says, and every level's error
		// set: its edge, what it was measured to if more, no less than a finer level's.
		void measureLevels(VoxelModel& model, const std::vector<Triangle>& triangles, const std::vector<Look>& looks) {
			const uint32_t levels = static_cast<uint32_t>(model.levels.size());
			const uint32_t alone = std::min(model.alone, levels);
			const auto strays = straysOf(model, alone, levels - alone, triangles, looks);
			for (uint32_t l = 0; l < levels; ++l) {
				VoxelLevel& level = model.levels[l];
				level.error = std::max(level.edge, l > 0 ? model.levels[l - 1].error : 0.f);
				if (l >= alone) {
					level.error = std::max(level.error, std::min(strays[l - alone], 3.0e38f));
				}
			}
		}

		constexpr MaterialType kRead[] = { DIFFUSE, OCCLUSION, ROUGHNESS, METALLIC };
	}

	uint32_t VoxelModel::levelFor(const float edge, const float stretch) const {
		for (size_t k = levels.size(); k-- > 0;) {
			if (levels[k].edge * stretch <= edge) {
				return static_cast<uint32_t>(k);
			}
		}
		return 0;
	}

	VoxelTextures VoxelTextures::files() {
		VoxelTextures textures;
		textures.read = [](const std::string& path, VoxelPicture& picture) {
			int width = 0;
			int height = 0;
			auto pixels = ::AssetsModule::TextureHandler::readPixels(path, width, height);
			if (pixels.empty() || width <= 0 || height <= 0) {
				return false;
			}
			picture.width = width;
			picture.height = height;
			picture.rgba = std::move(pixels);
			return true;
		};
		textures.key = [](const std::string& path) {
			ContentHash h;
			std::string bytes;
			if (FileSystem::readFile(path, bytes)) {
				h.bytes(bytes.data(), bytes.size());
			}
			else {
				h.value(uint32_t{ 0x4E4F4E45u }); // a file not there, keyed by its name: one that comes later misses
				h.bytes(path.data(), path.size());
			}
			return h.result();
		};
		return textures;
	}

	namespace {
		// What the making reads of the parts: the pictures their materials name, each part's look, the triangles with the
		// corners' attributes each is read by, and their box. Made in place: the looks point into the pictures.
		struct Source {
			std::map<std::string, std::unique_ptr<VoxelPicture>> pictures;
			std::map<std::pair<const VoxelPicture*, Rule>, std::unique_ptr<Pyramid>> pyramids;
			std::vector<Look> looks;
			std::vector<Triangle> triangles;
			float lo[3] = { 3.0e38f, 3.0e38f, 3.0e38f };
			float hi[3] = { -3.0e38f, -3.0e38f, -3.0e38f };
		};

		void sourceOf(const std::span<const VoxelPart> parts, const VoxelTextures& textures, Source& source, VoxelModelStats& stats) {
			// The textures the parts' materials name, each read once.
			auto& pictures = source.pictures;
			for (const VoxelPart& part : parts) {
				if (!part.mesh || !part.material) {
					continue;
				}
				for (const MaterialType type : kRead) {
					const auto it = part.material->materialTextures.find(type);
					if (it != part.material->materialTextures.end() && !it->second.path.empty()) {
						pictures.try_emplace(it->second.path);
					}
				}
			}
			{
				std::vector<std::pair<const std::string*, std::unique_ptr<VoxelPicture>*>> toRead;
				for (auto& [path, picture] : pictures) {
					toRead.emplace_back(&path, &picture);
				}
				Tasks::forEach(toRead.size(), [&](const size_t i) {
					auto picture = std::make_unique<VoxelPicture>();
					if (textures.read && textures.read(*toRead[i].first, *picture) && picture->width > 0 && picture->height > 0
						&& picture->rgba.size() == static_cast<size_t>(picture->width) * picture->height * 4) {
						*toRead[i].second = std::move(picture);
					}
				}, 1, "Voxels: textures read");
				for (const auto& [path, picture] : pictures) {
					++(picture ? stats.pictures : stats.missingPictures);
				}
			}

			// Each part's look, its colour's picture as a pyramid for the way its material stops light.
			auto& pyramids = source.pyramids;
			auto& looks = source.looks;
			looks.assign(parts.size(), Look{});
			for (size_t p = 0; p < parts.size(); ++p) {
				const VoxelPart& part = parts[p];
				if (!part.mesh || !part.material) {
					continue;
				}
				const Material& m = *part.material;
				Look& look = looks[p];
				look.rule = ruleOf(m);
				for (int c = 0; c < 3; ++c) {
					look.base[c] = m.baseColor[c];
				}
				look.roughness = m.roughness;
				look.metallic = m.metallic;
				look.twoSided = !part.mesh->oneSided;
				if (const auto it = m.materialTextures.find(DIFFUSE); it != m.materialTextures.end() && !it->second.path.empty()) {
					const auto picture = pictures.find(it->second.path);
					if (picture != pictures.end() && picture->second) {
						pyramids.try_emplace({ picture->second.get(), look.rule });
						look.albedoSet = it->second.uvSet == 1 ? 1u : 0u;
					}
				}
				look.occlusion = mapOf(m, OCCLUSION, 0, pictures);
				look.roughnessMap = mapOf(m, ROUGHNESS, 1, pictures);
				look.metallicMap = mapOf(m, METALLIC, 2, pictures);
				bodyOf(*part.mesh, look.closed, look.inward);
				stats.closedParts += look.closed ? 1u : 0u;
			}
			{
				std::vector<std::pair<const std::pair<const VoxelPicture*, Rule>*, std::unique_ptr<Pyramid>*>> toMake;
				for (auto& [key, pyramid] : pyramids) {
					toMake.emplace_back(&key, &pyramid);
				}
				Tasks::forEach(toMake.size(), [&](const size_t i) {
					*toMake[i].second = std::make_unique<Pyramid>(*toMake[i].first->first, toMake[i].first->second);
				}, 1, "Voxels: pictures' levels");
			}
			for (size_t p = 0; p < parts.size(); ++p) {
				if (!parts[p].mesh || !parts[p].material) {
					continue;
				}
				const auto it = parts[p].material->materialTextures.find(DIFFUSE);
				if (it == parts[p].material->materialTextures.end() || it->second.path.empty()) {
					continue;
				}
				const auto picture = pictures.find(it->second.path);
				if (picture != pictures.end() && picture->second) {
					looks[p].albedo = pyramids.at({ picture->second.get(), looks[p].rule }).get();
				}
			}

			// The triangles, each with the corners' attributes it is read by.
			auto& triangles = source.triangles;
			float* lo = source.lo;
			float* hi = source.hi;
			for (size_t p = 0; p < parts.size(); ++p) {
				const VoxelPart& part = parts[p];
				if (!part.mesh || !part.material) {
					continue;
				}
				const Mesh<Vertex3D>& mesh = *part.mesh;
				const Material& m = *part.material;
				const VoxelPicture* colourPicture = nullptr;
				if (looks[p].albedo) {
					colourPicture = pictures.at(m.materialTextures.at(DIFFUSE).path).get();
				}
				for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
					Triangle tri;
					tri.part = static_cast<uint32_t>(p);
					bool bad = false;
					for (int k = 0; k < 3; ++k) {
						const uint32_t index = mesh.indices[t + k];
						if (index >= mesh.vertices.size()) {
							bad = true;
							break;
						}
						const Vertex3D& v = mesh.vertices[index];
						Corner& c = tri.c[k];
						for (int a = 0; a < 3; ++a) {
							c.p[a] = v.position[a];
							c.n[a] = v.normal[a];
						}
						c.uv[0][0] = v.texCoords.x * m.uvScale.x;
						c.uv[0][1] = v.texCoords.y * m.uvScale.y;
						c.uv[1][0] = v.texCoords1.x;
						c.uv[1][1] = v.texCoords1.y;
						for (int a = 0; a < 3; ++a) {
							bad = bad || !std::isfinite(c.p[a]);
						}
					}
					if (bad) {
						continue;
					}
					float e1[3];
					float e2[3];
					for (int a = 0; a < 3; ++a) {
						e1[a] = tri.c[1].p[a] - tri.c[0].p[a];
						e2[a] = tri.c[2].p[a] - tri.c[0].p[a];
					}
					const float cross[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
					const float doubled = std::sqrt(dot3(cross, cross));
					if (!(doubled > 0.f)) {
						continue;
					}
					for (int a = 0; a < 3; ++a) {
						tri.facing[a] = cross[a] / doubled;
						tri.lo[a] = std::min({ tri.c[0].p[a], tri.c[1].p[a], tri.c[2].p[a] });
						tri.hi[a] = std::max({ tri.c[0].p[a], tri.c[1].p[a], tri.c[2].p[a] });
						lo[a] = std::min(lo[a], tri.lo[a]);
						hi[a] = std::max(hi[a], tri.hi[a]);
					}
					if (colourPicture) {
						const uint32_t set = looks[p].albedoSet;
						const float du1 = tri.c[1].uv[set][0] - tri.c[0].uv[set][0];
						const float dv1 = tri.c[1].uv[set][1] - tri.c[0].uv[set][1];
						const float du2 = tri.c[2].uv[set][0] - tri.c[0].uv[set][0];
						const float dv2 = tri.c[2].uv[set][1] - tri.c[0].uv[set][1];
						const double uvArea = std::fabs(static_cast<double>(du1) * dv2 - static_cast<double>(du2) * dv1) * colourPicture->width * colourPicture->height;
						tri.texels = static_cast<float>(std::sqrt(uvArea / doubled));
					}
					triangles.push_back(tri);
				}
			}
		}
	}

	VoxelModel buildVoxelModel(const std::span<const VoxelPart> parts, const VoxelTextures& textures, const VoxelModelOptions& options) {
		const auto start = std::chrono::steady_clock::now();
		VoxelModel model;

		Source source;
		sourceOf(parts, textures, source, model.stats);
		const auto& triangles = source.triangles;
		const auto& looks = source.looks;
		const float* lo = source.lo;
		const float* hi = source.hi;
		model.stats.triangles = static_cast<uint32_t>(triangles.size());
		if (triangles.empty()) {
			model.stats.buildMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
			return model;
		}
		std::memcpy(model.lo, source.lo, sizeof(source.lo));
		std::memcpy(model.hi, source.hi, sizeof(source.hi));

		// Levels from about the model's size down, each made from the triangles: while their voxels cost no more than the
		// triangles do -- what a copy is drawn at by itself --, and on past that, for the scene's cells only, while the level
		// over is coarser than `finest`. None holds more than the most voxels.
		const double budget = options.triangles > 0 ? options.triangles : model.stats.triangles;
		const double cost = std::max(options.voxelCost, 1e-6f);
		float top = 0.f;
		for (int a = 0; a < 3; ++a) {
			top = std::max(top, hi[a] - lo[a]);
		}
		if (!(top > 0.f)) {
			top = 1e-4f;
		}
		std::vector<std::pair<LevelGrid, std::vector<VoxelGather::Placed>>> made;
		float edge = top;
		size_t before = 0;
		size_t alone = 0; // how many of the levels made, the coarsest first, a copy is drawn at by itself
		bool pastCost = false;
		for (int round = 0; round < kMostLevels; ++round) {
			const bool forCells = round > 0 && options.finest > 0.f && made.back().first.edge > options.finest;
			if (round > 0) {
				// A surface's voxels about four times as many at half the edge: one plainly past what it may hold is not made,
				// and one plainly past what it may cost is the cells' only -- so a copy is drawn by itself at the same levels
				// whether or not the cells want finer.
				const double expected = static_cast<double>(before) * 4.0;
				if (expected > options.mostVoxels * 2.0) {
					break;
				}
				if (pastCost || expected * cost > budget * 2.0) {
					if (!forCells) {
						break;
					}
					pastCost = true;
				}
			}
			LevelGrid g;
			g.edge = edge;
			for (int a = 0; a < 3; ++a) {
				g.origin[a] = lo[a];
				g.dims[a] = std::max(1u, static_cast<uint32_t>(std::ceil((hi[a] - lo[a]) / edge)));
			}
			auto placed = gatherLevel(g, triangles, looks, options.samples);
			if (round > 0) {
				if (placed.size() > options.mostVoxels) {
					break;
				}
				if (pastCost || static_cast<double>(placed.size()) * cost > budget) {
					if (!forCells) {
						break;
					}
					pastCost = true;
				}
			}
			before = placed.size();
			made.emplace_back(g, std::move(placed));
			alone += pastCost ? 0 : 1;
			edge *= 0.5f;
		}
		model.alone = static_cast<uint32_t>(made.size() - alone);
		for (size_t m = made.size(); m-- > 0;) {
			auto& [g, placed] = made[m];
			VoxelLevel level;
			level.edge = g.edge;
			std::memcpy(level.origin, g.origin, sizeof(level.origin));
			std::memcpy(level.dims, g.dims, sizeof(level.dims));
			level.firstBrick = static_cast<uint32_t>(model.bricks.size());
			level.firstVoxel = static_cast<uint32_t>(model.voxels.size());
			for (auto& p : placed) {
				p.voxel.source = 0;
			}
			VoxelGather::pack(placed, model.bricks, model.voxels);
			level.brickCount = static_cast<uint32_t>(model.bricks.size()) - level.firstBrick;
			level.voxelCount = static_cast<uint32_t>(model.voxels.size()) - level.firstVoxel;
			model.levels.push_back(level);
		}
		const auto measuring = std::chrono::steady_clock::now();
		measureLevels(model, triangles, looks);
		const auto end = std::chrono::steady_clock::now();
		model.stats.measureMs = std::chrono::duration<float, std::milli>(end - measuring).count();
		model.stats.buildMs = std::chrono::duration<float, std::milli>(end - start).count();
		return model;
	}

	float measureVoxelLevel(const VoxelModel& model, const uint32_t level, const std::span<const VoxelPart> parts, const VoxelTextures& textures) {
		if (level >= model.levels.size()) {
			return 0.f;
		}
		Source source;
		VoxelModelStats stats;
		sourceOf(parts, textures, source, stats);
		return straysOf(model, level, 1, source.triangles, source.looks).front();
	}

	uint64_t voxelModelKey(const std::span<const VoxelPart> parts, const VoxelTextures& textures, const VoxelModelOptions& options) {
		ContentHash h;
		h.value(VoxelModel::kVersion);
		h.value(Render::PictureMeasure::share());
		h.value(options.triangles);
		h.value(options.voxelCost);
		h.value(options.samples);
		h.value(options.mostVoxels);
		h.value(options.finest);
		h.value(static_cast<uint64_t>(parts.size()));
		for (const VoxelPart& part : parts) {
			if (!part.mesh || !part.material) {
				h.value(uint32_t{ 0 });
				continue;
			}
			const Mesh<Vertex3D>& mesh = *part.mesh;
			const Material& m = *part.material;
			h.vector(mesh.indices);
			h.value(static_cast<uint64_t>(mesh.vertices.size()));
			// A vertex's fields one by one, each of whole floats: no byte of padding keys it by chance.
			for (const auto& v : mesh.vertices) {
				h.value(v.position);
				h.value(v.texCoords);
				h.value(v.texCoords1);
				h.value(v.normal);
			}
			h.value(static_cast<uint32_t>(mesh.oneSided));
			h.value(static_cast<uint32_t>(m.transparent));
			h.value(static_cast<uint32_t>(m.alphaCutout));
			h.value(m.alphaCutoff);
			h.value(m.opacity);
			h.value(m.baseColor);
			h.value(m.roughness);
			h.value(m.metallic);
			h.value(m.uvScale);
			for (const MaterialType type : kRead) {
				const auto it = m.materialTextures.find(type);
				if (it == m.materialTextures.end() || it->second.path.empty()) {
					h.value(uint32_t{ 0 });
					continue;
				}
				h.value(uint32_t{ 1 });
				h.value(static_cast<uint32_t>(it->second.uvSet));
				h.value(it->second.channels.count);
				h.value(it->second.channels.from);
				h.value(textures.key ? textures.key(it->second.path) : uint64_t{ 0 });
			}
		}
		return h.result();
	}

	std::string voxelModelFile(const uint64_t key) {
		return BinaryCache::path("voxels", key);
	}

	namespace {
		uint64_t checkOf(const VoxelModel& model) {
			ContentHash h;
			h.value(model.lo);
			h.value(model.hi);
			h.value(model.alone);
			h.vector(model.levels);
			h.vector(model.bricks);
			h.vector(model.voxels);
			return h.result();
		}
	}

	bool writeVoxelModel(const std::string& path, const uint64_t key, const VoxelModel& model) {
		BinaryCache::Writer out(path);
		out.value(kMagic);
		out.value(VoxelModel::kVersion);
		out.value(key);
		out.value(model.lo);
		out.value(model.hi);
		out.value(model.stats);
		out.value(model.alone);
		out.vector(model.levels);
		out.vector(model.bricks);
		out.vector(model.voxels);
		out.value(checkOf(model));
		return out.commit();
	}

	bool readVoxelModel(const std::string& path, const uint64_t key, VoxelModel& model) {
		BinaryCache::Reader in(path);
		uint32_t magic = 0;
		uint32_t version = 0;
		uint64_t storedKey = 0;
		in.value(magic);
		in.value(version);
		in.value(storedKey);
		if (!in || magic != kMagic || version != VoxelModel::kVersion || storedKey != key) {
			return false;
		}
		in.value(model.lo);
		in.value(model.hi);
		in.value(model.stats);
		in.value(model.alone);
		in.vector(model.levels);
		in.vector(model.bricks);
		in.vector(model.voxels);
		uint64_t check = 0;
		in.value(check);
		return in && check == checkOf(model) && validateVoxelModel(model);
	}

	VoxelModel voxelModelOf(const std::span<const VoxelPart> parts, const VoxelTextures& textures, const VoxelModelOptions& options) {
		const uint64_t key = voxelModelKey(parts, textures, options);
		const std::string path = voxelModelFile(key);
		VoxelModel read;
		if (readVoxelModel(path, key, read)) {
			return read;
		}
		VoxelModel made = buildVoxelModel(parts, textures, options);
		writeVoxelModel(path, key, made);
		return made;
	}

	bool validateVoxelModel(const VoxelModel& model, std::string* why) {
		const auto fail = [why](const std::string& what) {
			if (why) {
				*why = what;
			}
			return false;
		};
		uint32_t bricksSeen = 0;
		uint32_t voxelsSeen = 0;
		for (size_t l = 0; l < model.levels.size(); ++l) {
			const VoxelLevel& level = model.levels[l];
			const std::string at = "level " + std::to_string(l);
			if (!(level.edge > 0.f) || !std::isfinite(level.edge)) {
				return fail(at + ": no edge");
			}
			if (l > 0 && level.edge != model.levels[l - 1].edge * 2.f) {
				return fail(at + ": not twice the edge of the one before");
			}
			if (!(level.error >= level.edge) || !std::isfinite(level.error) || (l > 0 && level.error < model.levels[l - 1].error)) {
				return fail(at + ": errs by less than its edge or the level before");
			}
			if (level.dims[0] == 0 || level.dims[1] == 0 || level.dims[2] == 0) {
				return fail(at + ": no voxels across");
			}
			if (level.firstBrick != bricksSeen || level.firstVoxel != voxelsSeen
				|| uint64_t{ level.firstBrick } + level.brickCount > model.bricks.size() || uint64_t{ level.firstVoxel } + level.voxelCount > model.voxels.size()) {
				return fail(at + ": its ranges are out of step");
			}
			uint32_t next = level.firstVoxel;
			for (uint32_t b = level.firstBrick; b < level.firstBrick + level.brickCount; ++b) {
				const VoxelBrick& brick = model.bricks[b];
				const uint32_t bits = static_cast<uint32_t>(std::popcount(brick.occupied[0]) + std::popcount(brick.occupied[1]));
				if (brick.count == 0 || bits != brick.count || brick.firstVoxel != next) {
					return fail(at + ", brick " + std::to_string(b) + ": its voxels are not as its bits say");
				}
				if (brick.x < 0 || brick.y < 0 || brick.z < 0 || static_cast<uint32_t>(brick.x) * 4 >= level.dims[0]
					|| static_cast<uint32_t>(brick.y) * 4 >= level.dims[1] || static_cast<uint32_t>(brick.z) * 4 >= level.dims[2]) {
					return fail(at + ", brick " + std::to_string(b) + ": outside its level");
				}
				for (uint32_t bit = 0; bit < 64; ++bit) {
					if (brick.occupied[bit >> 5] & (1u << (bit & 31u))) {
						int32_t i;
						int32_t j;
						int32_t k;
						voxelPlace(brick, bit, i, j, k);
						if (static_cast<uint32_t>(i) >= level.dims[0] || static_cast<uint32_t>(j) >= level.dims[1] || static_cast<uint32_t>(k) >= level.dims[2]) {
							return fail(at + ", brick " + std::to_string(b) + ": a voxel outside its level");
						}
					}
				}
				next += brick.count;
			}
			if (next != level.firstVoxel + level.voxelCount) {
				return fail(at + ": its bricks do not hold its voxels");
			}
			bricksSeen += level.brickCount;
			voxelsSeen += level.voxelCount;
		}
		if (bricksSeen != model.bricks.size() || voxelsSeen != model.voxels.size()) {
			return fail("bricks or voxels no level holds");
		}
		if (!model.levels.empty() && model.alone >= model.levels.size()) {
			return fail("no level a copy is drawn at by itself");
		}
		return true;
	}

	void voxelPlace(const VoxelBrick& brick, const uint32_t bit, int32_t& i, int32_t& j, int32_t& k) {
		i = brick.x * 4 + static_cast<int32_t>(bit & 3u);
		j = brick.y * 4 + static_cast<int32_t>((bit >> 2) & 3u);
		k = brick.z * 4 + static_cast<int32_t>(bit >> 4);
	}

	void voxelNormal(const Voxel& voxel, float& x, float& y, float& z) {
		float ox = std::max(static_cast<float>(voxel.normal[0]) - 128.f, -127.f) / 127.f;
		float oy = std::max(static_cast<float>(voxel.normal[1]) - 128.f, -127.f) / 127.f;
		float oz = 1.f - std::fabs(ox) - std::fabs(oy);
		if (oz < 0.f) {
			const float fx = (1.f - std::fabs(oy)) * (ox >= 0.f ? 1.f : -1.f);
			const float fy = (1.f - std::fabs(ox)) * (oy >= 0.f ? 1.f : -1.f);
			ox = fx;
			oy = fy;
		}
		const float length = std::sqrt(ox * ox + oy * oy + oz * oz);
		x = ox / length;
		y = oy / length;
		z = oz / length;
	}

	void encodeVoxelNormal(float x, float y, float z, uint8_t out[2]) {
		const float sum = std::fabs(x) + std::fabs(y) + std::fabs(z);
		if (!(sum > 0.f)) {
			x = 0.f;
			y = 1.f;
			z = 0.f;
		}
		else {
			x /= sum;
			y /= sum;
			z /= sum;
		}
		if (z < 0.f) {
			const float fx = (1.f - std::fabs(y)) * (x >= 0.f ? 1.f : -1.f);
			const float fy = (1.f - std::fabs(x)) * (y >= 0.f ? 1.f : -1.f);
			x = fx;
			y = fy;
		}
		out[0] = static_cast<uint8_t>(128 + std::lround(std::clamp(x, -1.f, 1.f) * 127.f));
		out[1] = static_cast<uint8_t>(128 + std::lround(std::clamp(y, -1.f, 1.f) * 127.f));
	}

	float voxelLinear(const uint8_t srgb) {
		return linearTable()[srgb];
	}

	uint8_t voxelSrgb(const float linear) {
		const float c = std::clamp(linear, 0.f, 1.f);
		const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f;
		return static_cast<uint8_t>(std::lround(std::clamp(s, 0.f, 1.f) * 255.f));
	}
}
