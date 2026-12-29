#include "SceneAggregates.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <utility>

#include "ClusterLodRule.h"
#include "SceneCullRule.h"
#include "VoxelRule.h"
#include "assetsModule/modelModule/VoxelGather.h"
#include "multithreading/Tasks.h"

namespace SFE::Render {
	namespace {
		// What an aggregate that does not stand in errs by: it never shows within any threshold.
		constexpr float kNever = 3.0e38f;
		constexpr uint16_t kManySources = 65535;
		// A cell whose box is this many times its voxels across on an axis is past what its voxels hold (a copy's box past
		// the world): its aggregate is not made.
		constexpr uint32_t kMostAcross = 4;

		// A copy under a cell, as its job holds it: in the cell itself (own), or in a cell under it.
		// The most a copy's transform stretches its model: the longest of its axes.
		float stretchOf(const Math::Mat4& transform) {
			float stretch = 0.f;
			for (int i = 0; i < 3; ++i) {
				const auto& column = transform[i];
				stretch = std::max(stretch, std::sqrt(column[0] * column[0] + column[1] * column[1] + column[2] * column[2]));
			}
			return stretch;
		}

		struct CellCopy {
			uint32_t object = 0;
			std::shared_ptr<const VoxelModel> voxels;
			Math::Mat4 transform{ 1.f };
			float reach = 0.f;
			uint32_t mask = 0;
			bool own = true;
		};

		void cross(const float a[3], const float b[3], float out[3]) {
			out[0] = a[1] * b[2] - a[2] * b[1];
			out[1] = a[2] * b[0] - a[0] * b[2];
			out[2] = a[0] * b[1] - a[1] * b[0];
		}

		// A source's voxels as boxes in the world, the same for all of a source's level: its own axes a voxel's edge long,
		// the outline each pair of its sides makes across each world axis (|that side's area vector . the axis|) and all of
		// it, half its extent along each world axis, and where its own normals go (the cofactors of its axes, turned back
		// where they mirror: a normal goes as the inverse transpose).
		struct Frame {
			float axes[3][3]{};    // [its own axis][world axis]
			float side[3][3]{};    // [world axis][its own axis]
			float outline[3]{};
			float half[3]{};
			float normals[3][3]{}; // [its own axis][world axis]
		};

		// `axes` the world vectors of the source's own unit axes (a model's turned and stretched by its copy), `edge` its voxels'.
		Frame frameOf(const float axes[3][3], const float edge) {
			Frame f;
			for (int i = 0; i < 3; ++i) {
				for (int k = 0; k < 3; ++k) {
					f.axes[i][k] = axes[i][k] * edge;
				}
			}
			float sides[3][3];
			cross(f.axes[1], f.axes[2], sides[0]);
			cross(f.axes[2], f.axes[0], sides[1]);
			cross(f.axes[0], f.axes[1], sides[2]);
			for (int w = 0; w < 3; ++w) {
				for (int i = 0; i < 3; ++i) {
					f.side[w][i] = std::fabs(sides[i][w]);
					f.outline[w] += f.side[w][i];
					f.half[w] += std::fabs(f.axes[i][w]) * 0.5f;
				}
			}
			float cof[3][3];
			cross(axes[1], axes[2], cof[0]);
			cross(axes[2], axes[0], cof[1]);
			cross(axes[0], axes[1], cof[2]);
			const float det = axes[0][0] * cof[0][0] + axes[0][1] * cof[0][1] + axes[0][2] * cof[0][2];
			const float sign = det < 0.f ? -1.f : 1.f;
			for (int i = 0; i < 3; ++i) {
				for (int k = 0; k < 3; ++k) {
					f.normals[i][k] = cof[i][k] * sign;
				}
			}
			return f;
		}

		// A source voxel as it is drawn (sfe_voxel.glsl): its covers along its own axes, its normal there, and whether it is a
		// sheet -- then its plane's offset from the centre in edges and how opaque the sheet is.
		struct Drawn {
			float cover[3]{};
			float normal[3]{};
			float agreement = 0.f;
			float offset = 0.f;
			bool sheet = false;
			float alpha = 0.f;
		};

		Drawn drawnOf(const Voxel& voxel) {
			using namespace VoxelRule;
			Drawn d;
			for (int k = 0; k < 3; ++k) {
				d.cover[k] = voxel.cover[k] / 255.f;
			}
			voxelNormal(voxel, d.normal[0], d.normal[1], d.normal[2]);
			d.agreement = static_cast<float>(voxel.spread & 127u) / 127.f;
			d.offset = sfeVoxelPlaneOffset(voxel.plane);
			d.sheet = sfeVoxelIsSheet(d.cover[0], d.cover[1], d.cover[2], d.normal[0], d.normal[1], d.normal[2], d.agreement);
			if (d.sheet) {
				d.alpha = sfeVoxelSheetAlpha(d.cover[0], d.cover[1], d.cover[2], d.normal[0], d.normal[1], d.normal[2], d.offset);
			}
			return d;
		}

		// The piece of a sheet voxel's plane inside its box, in the box's own frame (a unit box centred on 0), its corners in
		// order round it: up to six, where the plane crosses the box's edges.
		size_t sheetPiece(const Drawn& d, float out[6][3]) {
			float points[12][3];
			size_t count = 0;
			for (int a = 0; a < 3; ++a) {
				const int b = (a + 1) % 3;
				const int c = (a + 2) % 3;
				if (std::fabs(d.normal[a]) < 1e-7f) {
					continue;
				}
				for (int sb = 0; sb < 2; ++sb) {
					for (int sc = 0; sc < 2; ++sc) {
						const float yb = sb ? 0.5f : -0.5f;
						const float yc = sc ? 0.5f : -0.5f;
						const float x = (d.offset - d.normal[b] * yb - d.normal[c] * yc) / d.normal[a];
						if (x >= -0.5f && x <= 0.5f && count < 12) {
							points[count][a] = x;
							points[count][b] = yb;
							points[count][c] = yc;
							++count;
						}
					}
				}
			}
			if (count < 3) {
				return 0;
			}
			float mid[3]{};
			for (size_t p = 0; p < count; ++p) {
				for (int k = 0; k < 3; ++k) {
					mid[k] += points[p][k] / static_cast<float>(count);
				}
			}
			// Round the normal: by the angle in the plane from a line across it.
			float t1[3];
			const float helper[3] = { std::fabs(d.normal[0]) < 0.9f ? 1.f : 0.f, std::fabs(d.normal[0]) < 0.9f ? 0.f : 1.f, 0.f };
			cross(d.normal, helper, t1);
			float t2[3];
			cross(d.normal, t1, t2);
			std::array<std::pair<float, size_t>, 12> order;
			for (size_t p = 0; p < count; ++p) {
				float r[3];
				for (int k = 0; k < 3; ++k) {
					r[k] = points[p][k] - mid[k];
				}
				order[p] = { std::atan2(r[0] * t2[0] + r[1] * t2[1] + r[2] * t2[2], r[0] * t1[0] + r[1] * t1[1] + r[2] * t1[2]), p };
			}
			std::sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(count));
			// Corners met twice (where the plane runs through a corner of the box) once.
			size_t kept = 0;
			for (size_t p = 0; p < count && kept < 6; ++p) {
				const float* q = points[order[p].second];
				if (kept > 0 && std::fabs(q[0] - out[kept - 1][0]) + std::fabs(q[1] - out[kept - 1][1]) + std::fabs(q[2] - out[kept - 1][2]) < 1e-6f) {
					continue;
				}
				std::memcpy(out[kept++], q, sizeof(float) * 3);
			}
			while (kept > 1 && std::fabs(out[0][0] - out[kept - 1][0]) + std::fabs(out[0][1] - out[kept - 1][1]) + std::fabs(out[0][2] - out[kept - 1][2]) < 1e-6f) {
				--kept;
			}
			return kept >= 3 ? kept : 0;
		}

		// The aggregate's voxels as they are gathered.
		struct Target {
			explicit Target(const uint32_t samples) : grid(samples) {}
			VoxelGather::Grid grid;
			float origin[3]{};
			uint32_t dims[3]{};
			float edge = 0.f;
		};

		uint32_t indexAlong(const float t, const float origin, const float step, const uint32_t count) {
			const float v = std::floor((t - origin) / step);
			if (!(v >= 0.f)) {
				return 0;
			}
			return std::min(static_cast<uint32_t>(std::min(v, 4.0e9f)), count - 1);
		}

		// The squares of the target's voxels' sides across world axis w whose middles lie within [lo, hi] along the two
		// other axes: from, to (inclusive) along each; false when none.
		bool squaresWithin(const Target& t, const uint32_t w, const float lo[2], const float hi[2], int32_t from[2], int32_t to[2]) {
			const uint32_t K = t.grid.samples();
			const float q = t.edge / static_cast<float>(K);
			for (int a = 0; a < 2; ++a) {
				const uint32_t axis = (w + 1 + a) % 3;
				const int32_t count = static_cast<int32_t>(t.dims[axis] * K);
				from[a] = std::max(0, static_cast<int32_t>(std::ceil((lo[a] - t.origin[axis]) / q - 0.5f)));
				to[a] = std::min(count - 1, static_cast<int32_t>(std::floor((hi[a] - t.origin[axis]) / q - 0.5f)));
				if (from[a] > to[a]) {
					return false;
				}
			}
			return true;
		}

		// Lays a source voxel on the target's voxels as it is drawn: along each world axis, every square of the far voxel's
		// sides whose middle its drawing covers -- a sheet's piece of plane, or the box's outline -- lets through what it
		// does not stop, as opaque as the sheet, or as the box seen along that axis (sfeVoxelOpacity across its sides); in
		// the voxel the sheet lies in there, or the box's middle. So pieces of one wall meet with no square between them, as
		// they are drawn, and what is stopped is what is drawn. A sheet's piece of plane is added to each voxel it passes
		// through as the part of it inside, by its area (VoxelGather::eachClipped), however small; a box's look to each voxel
		// by what it stops there.
		void deposit(Target& t, const Frame& f, const float centre[3], const Drawn& d, VoxelGather::Piece piece) {
			const uint32_t K = t.grid.samples();
			const float q = t.edge / static_cast<float>(K);
			struct Touched {
				uint32_t voxel;
				double weight;
			};
			std::array<Touched, 48> touched{};
			size_t count = 0;
			const auto addTo = [&](const uint32_t voxel, const double weight) {
				for (size_t k = 0; k < count; ++k) {
					if (touched[k].voxel == voxel) {
						touched[k].weight += weight;
						return;
					}
				}
				if (count < touched.size()) {
					touched[count++] = { voxel, weight };
					return;
				}
				piece.weight = weight;
				VoxelGather::add(t.grid.sum(voxel), piece);
			};
			const auto stop = [&](const uint32_t w, const int32_t u, const int32_t v, const float depth, const float alpha) {
				const uint32_t b = (w + 1) % 3;
				const uint32_t c = (w + 2) % 3;
				int32_t place[3];
				place[w] = static_cast<int32_t>(indexAlong(depth, t.origin[w], t.edge, t.dims[w]));
				place[b] = u / static_cast<int32_t>(K);
				place[c] = v / static_cast<int32_t>(K);
				const uint32_t voxel = t.grid.at(place[0], place[1], place[2]);
				t.grid.through(voxel, w)[static_cast<uint32_t>(u) % K + K * (static_cast<uint32_t>(v) % K)] *= 1.f - alpha;
				return voxel;
			};

			if (d.sheet) {
				if (!(d.alpha > 0.f)) {
					return;
				}
				float own[6][3];
				const size_t corners = sheetPiece(d, own);
				if (corners == 0) {
					return;
				}
				float world[6][3];
				for (size_t p = 0; p < corners; ++p) {
					for (int k = 0; k < 3; ++k) {
						world[p][k] = centre[k] + f.axes[0][k] * own[p][0] + f.axes[1][k] * own[p][1] + f.axes[2][k] * own[p][2];
					}
				}
				float normal[3];
				for (int k = 0; k < 3; ++k) {
					normal[k] = f.normals[0][k] * d.normal[0] + f.normals[1][k] * d.normal[1] + f.normals[2][k] * d.normal[2];
				}
				for (uint32_t w = 0; w < 3; ++w) {
					const uint32_t b = (w + 1) % 3;
					const uint32_t c = (w + 2) % 3;
					float lo[2] = { world[0][b], world[0][c] };
					float hi[2] = { world[0][b], world[0][c] };
					float area = 0.f;
					for (size_t p = 0; p < corners; ++p) {
						const size_t n = (p + 1) % corners;
						lo[0] = std::min(lo[0], world[p][b]);
						hi[0] = std::max(hi[0], world[p][b]);
						lo[1] = std::min(lo[1], world[p][c]);
						hi[1] = std::max(hi[1], world[p][c]);
						area += world[p][b] * world[n][c] - world[n][b] * world[p][c];
					}
					int32_t from[2];
					int32_t to[2];
					if (std::fabs(area) <= 0.f || !squaresWithin(t, w, lo, hi, from, to)) {
						continue;
					}
					const float turn = area > 0.f ? 1.f : -1.f;
					for (int32_t v = from[1]; v <= to[1]; ++v) {
						const float y = t.origin[c] + (static_cast<float>(v) + 0.5f) * q;
						for (int32_t u = from[0]; u <= to[0]; ++u) {
							const float x = t.origin[b] + (static_cast<float>(u) + 0.5f) * q;
							bool inside = true;
							for (size_t p = 0; p < corners && inside; ++p) {
								const size_t n = (p + 1) % corners;
								const float side = (world[n][b] - world[p][b]) * (y - world[p][c]) - (world[n][c] - world[p][c]) * (x - world[p][b]);
								inside = side * turn >= 0.f;
							}
							if (!inside) {
								continue;
							}
							// Where along w the plane is there, within the box.
							float depth = centre[w];
							if (std::fabs(normal[w]) > 1e-12f) {
								depth = piece.point[w] - (normal[b] * (x - piece.point[b]) + normal[c] * (y - piece.point[c])) / normal[w];
								depth = std::clamp(depth, centre[w] - f.half[w], centre[w] + f.half[w]);
							}
							stop(w, u, v, depth, d.alpha);
						}
					}
				}
				VoxelGather::Polygon polygon;
				polygon.count = corners;
				std::memcpy(polygon.p, world, sizeof(float) * 3 * corners);
				const double seen = std::fabs(piece.normal[0]) + std::fabs(piece.normal[1]) + std::fabs(piece.normal[2]);
				VoxelGather::eachClipped(polygon, t.origin, t.edge, t.dims, 0, 0, t.dims[0],
					[&](const int32_t i, const int32_t j, const int32_t k, const VoxelGather::Polygon&, const double area, const float middle[3]) {
						VoxelGather::Piece p = piece;
						p.weight = area * d.alpha * seen;
						p.sheet = area * d.alpha;
						std::memcpy(p.point, middle, sizeof(p.point));
						VoxelGather::add(t.grid.sum(t.grid.at(i, j, k)), p);
					});
			}
			else {
				for (uint32_t w = 0; w < 3; ++w) {
					const float outline = f.outline[w];
					if (!(outline > 0.f)) {
						continue;
					}
					// Seen along w its box is the medium seen along w in its own frame: the inverse of its axes on w, which
					// is where its normals' frame takes w.
					const float alpha = VoxelRule::sfeVoxelOpacity(d.cover[0], d.cover[1], d.cover[2], f.normals[0][w], f.normals[1][w], f.normals[2][w]);
					if (!(alpha > 0.f)) {
						continue;
					}
					const uint32_t b = (w + 1) % 3;
					const uint32_t c = (w + 2) % 3;
					// The box's outline across w: the hexagon its three edges sweep, the band across each edge's direction
					// as wide as the three edges reach along it.
					float across[3][2];
					float reach[3];
					for (int i = 0; i < 3; ++i) {
						across[i][0] = -f.axes[i][c];
						across[i][1] = f.axes[i][b];
					}
					for (int i = 0; i < 3; ++i) {
						reach[i] = 0.f;
						for (int k = 0; k < 3; ++k) {
							reach[i] += std::fabs(across[i][0] * f.axes[k][b] + across[i][1] * f.axes[k][c]) * 0.5f;
						}
					}
					const float lo[2] = { centre[b] - f.half[b], centre[c] - f.half[c] };
					const float hi[2] = { centre[b] + f.half[b], centre[c] + f.half[c] };
					int32_t from[2];
					int32_t to[2];
					if (!squaresWithin(t, w, lo, hi, from, to)) {
						continue;
					}
					for (int32_t v = from[1]; v <= to[1]; ++v) {
						const float y = t.origin[c] + (static_cast<float>(v) + 0.5f) * q - centre[c];
						for (int32_t u = from[0]; u <= to[0]; ++u) {
							const float x = t.origin[b] + (static_cast<float>(u) + 0.5f) * q - centre[b];
							bool inside = true;
							for (int i = 0; i < 3 && inside; ++i) {
								if (across[i][0] != 0.f || across[i][1] != 0.f) {
									inside = std::fabs(across[i][0] * x + across[i][1] * y) <= reach[i];
								}
							}
							if (inside) {
								addTo(stop(w, u, v, centre[w], alpha), static_cast<double>(alpha) * q * q);
							}
						}
					}
				}
			}
			for (size_t k = 0; k < count; ++k) {
				piece.weight = touched[k].weight;
				VoxelGather::add(t.grid.sum(touched[k].voxel), piece);
			}
		}

		// A source voxel's surface, but for its weight: its colour, occlusion, roughness, metalness; its normal turned into
		// the world and how much its normals agree; where its surface lies; whose it is.
		VoxelGather::Piece pieceOf(const Voxel& voxel, const Drawn& d, const Frame& f, const float centre[3], const float height, const uint64_t owner) {
			VoxelGather::Piece piece;
			for (int c = 0; c < 3; ++c) {
				piece.albedo[c] = voxelLinear(voxel.albedo[c]);
			}
			piece.occlusion = voxel.occlusion / 255.f;
			piece.roughness = static_cast<float>(voxel.surface >> 4) / 15.f;
			piece.metallic = static_cast<float>(voxel.surface & 15u) / 15.f;
			float world[3];
			for (int k = 0; k < 3; ++k) {
				world[k] = f.normals[0][k] * d.normal[0] + f.normals[1][k] * d.normal[1] + f.normals[2][k] * d.normal[2];
			}
			const float length = std::sqrt(world[0] * world[0] + world[1] * world[1] + world[2] * world[2]);
			for (int k = 0; k < 3; ++k) {
				piece.normal[k] = length > 1e-20f ? world[k] / length : (k == 1 ? 1.f : 0.f);
			}
			piece.agreement = d.agreement;
			piece.twoSided = (voxel.spread & 128u) != 0;
			// Its surface's point: from the box's centre along its own normal, in edges, then into the world.
			for (int k = 0; k < 3; ++k) {
				piece.point[k] = centre[k] + (f.axes[0][k] * d.normal[0] + f.axes[1][k] * d.normal[1] + f.axes[2][k] * d.normal[2]) * d.offset;
			}
			piece.height = height;
			piece.owner = owner;
			return piece;
		}

		// Every voxel of a level, with its centre in the world: `place` the level's origin and edge, `axes` and `root` how
		// its frame sits in the world (unit axes and the origin).
		template<class Visit>
		void eachVoxel(const std::vector<VoxelBrick>& bricks, const uint32_t firstBrick, const uint32_t brickCount, const std::vector<Voxel>& voxels,
			const float origin[3], const float edge, const float axes[3][3], const float root[3], Visit&& visit) {
			for (uint32_t b = firstBrick; b < firstBrick + brickCount; ++b) {
				const VoxelBrick& brick = bricks[b];
				uint32_t index = brick.firstVoxel;
				for (uint32_t bit = 0; bit < 64; ++bit) {
					if (!(brick.occupied[bit >> 5] & (1u << (bit & 31u)))) {
						continue;
					}
					const Voxel& voxel = voxels[index++];
					int32_t place[3];
					voxelPlace(brick, bit, place[0], place[1], place[2]);
					float local[3];
					for (int k = 0; k < 3; ++k) {
						local[k] = origin[k] + (static_cast<float>(place[k]) + 0.5f) * edge;
					}
					float centre[3];
					for (int k = 0; k < 3; ++k) {
						centre[k] = axes[0][k] * local[0] + axes[1][k] * local[1] + axes[2][k] * local[2] + root[k];
					}
					visit(voxel, centre);
				}
			}
		}

		void depositCopy(Target& t, const CellCopy& copy, float& error) {
			const VoxelModel& model = *copy.voxels;
			float axes[3][3];
			float stretch = 0.f;
			for (int i = 0; i < 3; ++i) {
				for (int k = 0; k < 3; ++k) {
					axes[i][k] = copy.transform[i][k];
				}
				stretch = std::max(stretch, std::sqrt(axes[i][0] * axes[i][0] + axes[i][1] * axes[i][1] + axes[i][2] * axes[i][2]));
			}
			const float root[3] = { copy.transform[3][0], copy.transform[3][1], copy.transform[3][2] };
			const VoxelLevel& level = model.levels[model.levelFor(t.edge * 0.5f, stretch)];
			error = std::max(error, level.edge * stretch);
			const Frame f = frameOf(axes, level.edge);
			eachVoxel(model.bricks, level.firstBrick, level.brickCount, model.voxels, level.origin, level.edge, axes, root, [&](const Voxel& voxel, const float centre[3]) {
				const Drawn d = drawnOf(voxel);
				const uint64_t owner = (static_cast<uint64_t>(copy.object) << 8) | voxel.part;
				deposit(t, f, centre, d, pieceOf(voxel, d, f, centre, centre[1] - root[1], owner));
			});
		}
	}

	struct SceneAggregates::Job {
		uint32_t node = 0;
		float lo[3]{};
		float hi[3]{};
		float edge = 0.f;
		uint32_t samples = 4;
		uint32_t voxels = 64;
		std::vector<CellCopy> copies; // every copy under the cell
	};

	struct SceneAggregates::Building {
		uint32_t node = 0;
		uint64_t version = 0;
		Tasks::Future<std::shared_ptr<const CellAggregate>> result;
	};

	struct SceneAggregates::ModelBuilding {
		const VoxelModel* model = nullptr;
		Tasks::Future<std::shared_ptr<const VoxelModel>> result;
	};

	// The aggregate of a cell as its job holds it: Missing when it cannot stand in, else its voxels gathered from every copy
	// under it (by their objects), the same bytes for the same copies whatever came before.
	static std::shared_ptr<const CellAggregate> makeCellAggregate(const std::vector<CellCopy>& copiesIn, const float lo[3], const float hi[3], const float edge,
		const uint32_t samples, const uint32_t voxelsAcross) {
		const auto start = std::chrono::steady_clock::now();
		auto a = std::make_shared<CellAggregate>();
		a->edge = edge;
		a->kinds = ~0u;
		// Why it cannot stand in: its own copy's reason first, else that one under it cannot.
		bool below = false;
		for (const CellCopy& copy : copiesIn) {
			a->kinds &= copy.mask;
			++a->copies;
			const bool cannot = copy.reach > 0.f || !copy.voxels || !*copy.voxels;
			if (cannot && !copy.own) {
				below = true;
			}
			if (cannot && copy.own && a->missing == CellAggregate::Missing::None) {
				a->missing = copy.reach > 0.f ? CellAggregate::Missing::Reach : CellAggregate::Missing::Voxels;
			}
		}
		if (below && a->missing == CellAggregate::Missing::None) {
			a->missing = CellAggregate::Missing::Below;
		}
		for (int k = 0; k < 3 && a->missing == CellAggregate::Missing::None; ++k) {
			a->origin[k] = (std::floor(lo[k] / edge) - 1.f) * edge;
			const float across = std::ceil((hi[k] - a->origin[k]) / edge) + 1.f;
			if (!(across <= static_cast<float>(kMostAcross * voxelsAcross + 4))) {
				a->missing = CellAggregate::Missing::Voxels;
				break;
			}
			a->dims[k] = std::max(1u, static_cast<uint32_t>(across));
		}
		if (a->missing != CellAggregate::Missing::None) {
			a->error = kNever;
			return a;
		}

		Target t(samples);
		std::memcpy(t.origin, a->origin, sizeof(t.origin));
		std::memcpy(t.dims, a->dims, sizeof(t.dims));
		t.edge = edge;
		float error = edge;
		std::vector<const CellCopy*> copies;
		for (const CellCopy& copy : copiesIn) {
			copies.push_back(&copy);
		}
		std::sort(copies.begin(), copies.end(), [](const CellCopy* x, const CellCopy* y) { return x->object < y->object; });
		for (const CellCopy* copy : copies) {
			depositCopy(t, *copy, error);
		}
		std::vector<VoxelGather::Placed> placed;
		VoxelGather::finish(t.grid, t.origin, edge, placed);
		VoxelGather::pack(placed, a->bricks, a->voxels);
		// Each voxel's source by its place in the sources, as they are first met in the voxels' order.
		std::unordered_map<uint32_t, uint16_t> sourceIndex;
		for (size_t k = 0; k < placed.size(); ++k) {
			const uint32_t source = placed[k].source;
			uint16_t index = kManySources;
			if (source != UINT32_MAX) {
				const auto it = sourceIndex.find(source);
				if (it != sourceIndex.end()) {
					index = it->second;
				}
				else if (a->sources.size() < kManySources) {
					index = static_cast<uint16_t>(a->sources.size());
					sourceIndex.emplace(source, index);
					a->sources.push_back(source);
				}
			}
			a->voxels[k].source = index;
		}
		a->error = error;
		a->buildMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
		return a;
	}

	SceneAggregates::SceneAggregates(SceneTree& tree, PlaceOf placeOf, const SceneAggregateOptions& options)
		: mTree(tree), mOptions(options), mPlaceOf(std::move(placeOf)) {
		mOptions.voxels = std::max(1u, mOptions.voxels);
		mOptions.samples = std::clamp(mOptions.samples, 1u, VoxelGather::kMostSamples);
	}

	SceneAggregates::~SceneAggregates() {
		for (const auto& b : mBuilding) {
			b->result.wait();
		}
		for (const auto& b : mModelBuilding) {
			b->result.wait();
		}
	}

	float modelVoxelsForCells(const SceneTreeOptions& tree, const SceneAggregateOptions& options) {
		return tree.cell / static_cast<float>(std::max(1u, options.voxels)) * 0.5f;
	}

	float SceneAggregates::cellEdge(const uint32_t level) const {
		return std::ldexp(mTree.options().cell, static_cast<int>(level));
	}

	void SceneAggregates::grow() {
		const size_t count = mTree.nodes().size();
		if (mStates.size() < count) {
			mStates.resize(count);
			mStamp.resize(count, 0);
		}
	}

	void SceneAggregates::letGo(NodeState& state) {
		if (state.aggregate) {
			mBytes -= state.aggregate->bytes();
			state.aggregate.reset();
		}
	}

	void SceneAggregates::takeModel(const uint32_t object, const Voxels& voxels) {
		if (!voxels || !*voxels) {
			return;
		}
		mModelOf.take(object) = voxels.get();
		ModelState& model = mModels[voxels.get()];
		model.made = voxels;
		++model.copies;
		model.stretch = std::max(model.stretch, stretchOf(mPlaceOf(object)));
	}

	void SceneAggregates::dropModel(const uint32_t object) {
		const auto* of = mModelOf.find(object);
		if (!of) {
			return;
		}
		const auto it = mModels.find(*of);
		mModelOf.erase(object);
		if (it == mModels.end() || --it->second.copies > 0) {
			return;
		}
		if (it->second.building) {
			it->second.stretch = 0.f;
		}
		else {
			mModels.erase(it);
		}
	}

	const VoxelModel* SceneAggregates::voxelsOf(const uint32_t object) const {
		const auto* of = mModelOf.find(object);
		return of ? *of : nullptr;
	}

	SceneAggregates::Voxels SceneAggregates::cellVoxelsOf(const uint32_t object) const {
		const auto it = mModels.find(voxelsOf(object));
		return it == mModels.end() ? nullptr : it->second.finer ? it->second.finer : it->second.made;
	}

	bool SceneAggregates::wantsFiner(const ModelState& model) const {
		if (model.building || model.copies == 0 || !model.made->finer || model.made->levels.empty()) {
			return false;
		}
		// What the finest cells take of a copy: voxels of half theirs, at its stretch.
		const float floor = modelVoxelsForCells(mTree.options(), mOptions);
		const VoxelModel& have = model.finer ? *model.finer : *model.made;
		if (have.levels.front().edge * model.stretch <= floor * 1.0001f) {
			return false;
		}
		return model.asked == 0.f || floor / model.stretch < model.asked;
	}

	std::shared_ptr<const VoxelModel> SceneAggregates::cellVoxelsOf(const std::shared_ptr<const VoxelModel>& voxels) const {
		const auto it = voxels ? mModels.find(voxels.get()) : mModels.end();
		return it != mModels.end() && it->second.finer ? it->second.finer : voxels;
	}

	void SceneAggregates::touch(uint32_t node) {
		while (node != SceneTree::kNone) {
			grow();
			if (mStamp[node] == mBatch) {
				return;
			}
			mStamp[node] = mBatch;
			NodeState& state = mStates[node];
			++state.version;
			changed(node);
			// What it held is of what was under it before: never drawn again.
			letGo(state);
			node = mTree.parentOf(node);
		}
	}

	void SceneAggregates::set(const std::span<const uint32_t> objects, const std::span<const SceneTree::Item> items, const std::span<const Voxels> voxels) {
		const size_t count = std::min({ objects.size(), items.size(), voxels.size() });
		++mBatch;
		for (size_t i = 0; i < count; ++i) {
			touch(mTree.nodeOf(objects[i]));
		}
		mTree.set(objects.first(count), items.first(count));
		for (size_t i = 0; i < count; ++i) {
			if (objects[i] != SceneTree::kNone) {
				// Its model counted out as it was and in as it is.
				dropModel(objects[i]);
				takeModel(objects[i], voxels[i]);
			}
		}
		// A batch of its own: a cell freed by the change may be the very slot the tree gives a new cell, whose cells over it
		// are then to be marked too.
		++mBatch;
		for (size_t i = 0; i < count; ++i) {
			touch(mTree.nodeOf(objects[i]));
		}
		grow();
	}

	void SceneAggregates::remove(const std::span<const uint32_t> objects) {
		++mBatch;
		for (const uint32_t object : objects) {
			touch(mTree.nodeOf(object));
		}
		mTree.remove(objects);
		for (const uint32_t object : objects) {
			dropModel(object);
		}
		grow();
	}

	void SceneAggregates::clear() {
		for (const auto& b : mBuilding) {
			b->result.wait();
		}
		for (const auto& b : mModelBuilding) {
			b->result.wait();
		}
		mBuilding.clear();
		mModelBuilding.clear();
		mModels.clear();
		mTree.clear();
		mModelOf.clear();
		mStates.clear();
		mStamp.clear();
		mWanted.clear();
		mBytes = 0;
		mChanged.clear();
		mCleared = true;
	}

	SceneAggregates::Known SceneAggregates::knownOf(const uint32_t node) const {
		if (node >= mStates.size()) {
			return {};
		}
		const NodeState& state = mStates[node];
		if (state.measured != state.version) {
			return {};
		}
		return { true, state.error, state.kinds, state.stands };
	}

	std::vector<uint32_t> SceneAggregates::takeChanged() {
		std::vector<uint32_t> changed = std::exchange(mChanged, {});
		std::sort(changed.begin(), changed.end());
		changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
		mCleared = false;
		return changed;
	}

	bool SceneAggregates::current(const uint32_t node) const {
		if (node >= mStates.size() || node >= mTree.nodes().size() || mTree.nodes()[node].level == SceneTree::kNone) {
			return false;
		}
		const NodeState& state = mStates[node];
		return state.aggregate && state.built == state.version;
	}

	const CellAggregate* SceneAggregates::aggregateOf(const uint32_t node) const {
		return current(node) ? mStates[node].aggregate.get() : nullptr;
	}

	std::shared_ptr<const CellAggregate> SceneAggregates::heldOf(const uint32_t node) const {
		return current(node) ? mStates[node].aggregate : nullptr;
	}

	size_t SceneAggregates::waiting() const {
		size_t count = 0;
		for (const Wanted& w : mWanted) {
			if (w.node < mTree.nodes().size() && mTree.nodes()[w.node].level != SceneTree::kNone && !current(w.node)) {
				++count;
			}
		}
		return count;
	}

	void SceneAggregates::frame(const std::span<const uint32_t> drawn, const std::span<const Wanted> wanted) {
		++mFrame;
		grow();
		for (const uint32_t node : drawn) {
			if (node < mStates.size()) {
				mStates[node].drawn = mFrame;
			}
		}
		// Each cell once, at its nearest; the nearest first.
		mWanted.assign(wanted.begin(), wanted.end());
		std::sort(mWanted.begin(), mWanted.end(), [](const Wanted& a, const Wanted& b) { return a.node != b.node ? a.node < b.node : a.depth < b.depth; });
		mWanted.erase(std::unique(mWanted.begin(), mWanted.end(), [](const Wanted& a, const Wanted& b) { return a.node == b.node; }), mWanted.end());
		std::sort(mWanted.begin(), mWanted.end(), [](const Wanted& a, const Wanted& b) { return a.depth != b.depth ? a.depth < b.depth : a.node < b.node; });
		keepToBudget();
	}

	void SceneAggregates::wantAll() {
		mWanted.clear();
		const auto& nodes = mTree.nodes();
		for (uint32_t node = 0; node < nodes.size(); ++node) {
			if (nodes[node].level != SceneTree::kNone) {
				mWanted.push_back({ node, static_cast<float>(nodes[node].level) });
			}
		}
		std::stable_sort(mWanted.begin(), mWanted.end(), [](const Wanted& a, const Wanted& b) { return a.depth < b.depth; });
	}

	void SceneAggregates::keepToBudget() {
		if (mOptions.budget == 0 || mBytes <= mOptions.budget) {
			return;
		}
		std::vector<uint32_t> held;
		for (uint32_t node = 0; node < mStates.size(); ++node) {
			if (mStates[node].aggregate && mStates[node].drawn < mFrame) {
				held.push_back(node);
			}
		}
		// Drawn longest ago first; of those drawn as long ago, the largest.
		std::sort(held.begin(), held.end(), [this](const uint32_t a, const uint32_t b) {
			const NodeState& x = mStates[a];
			const NodeState& y = mStates[b];
			if (x.drawn != y.drawn) {
				return x.drawn < y.drawn;
			}
			const size_t bx = x.aggregate->bytes();
			const size_t by = y.aggregate->bytes();
			return bx != by ? bx > by : a < b;
		});
		for (const uint32_t node : held) {
			if (mBytes <= mOptions.budget) {
				break;
			}
			letGo(mStates[node]);
			changed(node);
		}
	}

	void SceneAggregates::start(const size_t most) {
		grow();
		// The models wanted finer first; no cell is made while one is, as it would be made again once that is in.
		for (auto& [key, model] : mModels) {
			if (!wantsFiner(model)) {
				continue;
			}
			model.asked = modelVoxelsForCells(mTree.options(), mOptions) / model.stretch;
			model.building = true;
			auto building = std::make_unique<ModelBuilding>();
			building->model = key;
			building->result = Tasks::async([made = model.made, finest = model.asked]() { return made->finer(finest); }, Tasks::Priority::Background,
				"Scene: a model's voxels finer for the cells");
			mModelBuilding.push_back(std::move(building));
		}
		if (!mModelBuilding.empty()) {
			return;
		}
		const auto& nodes = mTree.nodes();
		size_t launched = 0;
		for (const Wanted& w : mWanted) {
			if (launched >= most) {
				break;
			}
			const uint32_t node = w.node;
			if (node >= nodes.size() || nodes[node].level == SceneTree::kNone || current(node) || mStates[node].building) {
				continue;
			}
			NodeState& state = mStates[node];
			const SfeTreeNode& record = nodes[node];
			auto job = std::make_shared<Job>();
			job->node = node;
			std::memcpy(job->lo, &record.lo, sizeof(job->lo));
			std::memcpy(job->hi, &record.hi, sizeof(job->hi));
			job->edge = cellEdge(record.level) / static_cast<float>(mOptions.voxels);
			job->samples = mOptions.samples;
			job->voxels = mOptions.voxels;
			// Every copy under it, its own and its cells': each is laid once, from its own voxels, never from a cell's
			// aggregate under it -- voxels made of voxels lose a little more at every level.
			std::vector<uint32_t> stack{ node };
			while (!stack.empty()) {
				const uint32_t n = stack.back();
				stack.pop_back();
				const SfeTreeNode& r = nodes[n];
				for (uint32_t slot = r.firstItem; slot < r.firstItem + r.itemCount; ++slot) {
					const uint32_t object = mTree.items()[slot].object;
					const auto item = mTree.itemOf(object);
					job->copies.push_back({ object, cellVoxelsOf(object), mPlaceOf(object), item.reach, item.mask, n == node });
				}
				for (const uint32_t child : r.children) {
					if (child != SceneTree::kNone) {
						stack.push_back(child);
					}
				}
			}
			state.building = true;
			auto building = std::make_unique<Building>();
			building->node = node;
			building->version = state.version;
			building->result = Tasks::async([job]() { return makeCellAggregate(job->copies, job->lo, job->hi, job->edge, job->samples, job->voxels); },
				Tasks::Priority::Background, "Scene: a cell's aggregate");
			mBuilding.push_back(std::move(building));
			++launched;
		}
	}

	size_t SceneAggregates::collect() {
		// The models made finer: the cells over their copies let go of, to be made again with them.
		std::vector<const VoxelModel*> finer;
		std::vector<std::unique_ptr<ModelBuilding>> modelsLeft;
		for (auto& b : mModelBuilding) {
			if (b->result.valid() && !b->result.ready()) {
				modelsLeft.push_back(std::move(b));
				continue;
			}
			const bool taken = b->result.valid();
			auto made = taken ? b->result.get() : nullptr;
			const auto it = mModels.find(b->model);
			if (it == mModels.end()) {
				continue;
			}
			ModelState& model = it->second;
			model.building = false;
			if (!taken) {
				// The workers did not take it (they were stopping): asked again while wanted.
				model.asked = 0.f;
			}
			const VoxelModel& have = model.finer ? *model.finer : *model.made;
			if (made && *made && made->levels.front().edge < have.levels.front().edge) {
				model.finer = std::move(made);
				finer.push_back(b->model);
			}
			if (model.copies == 0) {
				mModels.erase(it);
			}
		}
		mModelBuilding = std::move(modelsLeft);
		if (!finer.empty()) {
			++mBatch;
			mModelOf.each([&](const uint32_t object, const VoxelModel* voxels) {
				if (std::find(finer.begin(), finer.end(), voxels) != finer.end()) {
					touch(mTree.nodeOf(object));
				}
			});
		}

		size_t installed = 0;
		std::vector<std::unique_ptr<Building>> left;
		for (auto& b : mBuilding) {
			if (b->result.valid() && !b->result.ready()) {
				left.push_back(std::move(b));
				continue;
			}
			// One the workers did not take (they were stopping) is made again while it is wanted.
			auto made = b->result.valid() ? b->result.get() : nullptr;
			grow();
			NodeState& state = mStates[b->node];
			state.building = false;
			const bool alive = mTree.nodes()[b->node].level != SceneTree::kNone;
			if (made && alive && state.version == b->version) {
				letGo(state);
				mBytes += made->bytes();
				state.measured = state.version;
				state.error = made->error;
				state.kinds = made->kinds;
				state.stands = made->stands();
				state.aggregate = std::move(made);
				changed(b->node);
				state.built = state.version;
				state.drawn = mFrame; // as if drawn: not let go of before a view has had it
				++installed;
			}
		}
		mBuilding = std::move(left);
		keepToBudget();
		return installed;
	}

	size_t SceneAggregates::build() {
		size_t made = 0;
		for (;;) {
			start();
			if (mBuilding.empty() && mModelBuilding.empty()) {
				break;
			}
			// None taken at all is the workers stopping, when nothing is made; a making thrown away (its cell changed while it
			// was made) is made again on the next round, as are the cells over a model made finer.
			size_t taken = 0;
			for (const auto& b : mModelBuilding) {
				b->result.wait();
				taken += b->result.valid() ? 1 : 0;
			}
			for (const auto& b : mBuilding) {
				b->result.wait();
				taken += b->result.valid() ? 1 : 0;
			}
			made += collect();
			if (taken == 0) {
				break;
			}
		}
		return made;
	}

	void SceneAggregates::walk(const View& view, std::vector<uint32_t>& copies, std::vector<uint32_t>& cells, std::vector<Wanted>* wanted, WalkStats* stats) const {
		using namespace SceneCullRule;
		WalkStats counted;
		const auto& nodes = mTree.nodes();
		const auto& items = mTree.items();
		const auto pixelsOf = [&view](const float error, const float depth) {
			return ClusterLodRule::sfeClusterPixels(error, depth, view.pixelsPerUnit, view.perspective ? 1u : 0u, view.nearPlane);
		};
		// Each cell with whether one over it is wanted: only the first on each way down is.
		std::vector<std::pair<uint32_t, bool>> stack;
		for (auto root = mTree.roots().rbegin(); root != mTree.roots().rend(); ++root) {
			stack.push_back({ *root, false });
		}
		while (!stack.empty()) {
			const auto [node, wantedOver] = stack.back();
			stack.pop_back();
			++counted.nodes;
			const SfeTreeNode& record = nodes[node];
			if (!SceneTree::cellTaken(view.cull, record)) {
				continue;
			}
			++counted.nodesTaken;
			const float depth = sfeSceneNearestDepth(sfeSceneMid(record.lo[0], record.hi[0]), sfeSceneMid(record.lo[1], record.hi[1]), sfeSceneMid(record.lo[2], record.hi[2]),
				sfeSceneHalf(record.lo[0], record.hi[0]), sfeSceneHalf(record.lo[1], record.hi[1]), sfeSceneHalf(record.lo[2], record.hi[2]),
				view.eye.x, view.eye.y, view.eye.z, view.forward.x, view.forward.y, view.forward.z);
			const CellAggregate* a = aggregateOf(node);
			const float largest = pixelsOf(record.largest, depth);
			if (a && a->stands() && sfeSceneStandsIn(pixelsOf(a->error, depth), view.threshold, a->kinds, view.cull.mask, largest, view.copyPixels)) {
				cells.push_back(node);
				++counted.cells;
				continue;
			}
			bool wants = false;
			const Known known = knownOf(node);
			// One known not to stand in is not made again to find that out once more.
			if (!a && !wantedOver && wanted && (!known.known || known.stands)) {
				// As it is known to err: by what it erred by when last made as it is now, else by its voxels' edge, the least
				// it can; its kinds, unknown, as those of anything under it.
				const float error = known.known ? known.error : cellEdge(record.level) / static_cast<float>(mOptions.voxels);
				const uint32_t kinds = known.known ? known.kinds : record.mask;
				if (sfeSceneStandsIn(pixelsOf(error, depth), view.threshold, kinds, view.cull.mask, largest, view.copyPixels)) {
					wanted->push_back({ node, depth });
					++counted.wanted;
					wants = true;
				}
			}
			for (uint32_t slot = record.firstItem; slot < record.firstItem + record.itemCount; ++slot) {
				++counted.items;
				const uint32_t object = items[slot].object;
				if (SceneTree::takes(view.cull, mTree.itemOf(object))) {
					++counted.itemsTaken;
					copies.push_back(object);
				}
			}
			for (int c = 7; c >= 0; --c) {
				if (record.children[c] != SceneTree::kNone) {
					stack.push_back({ record.children[c], wantedOver || wants });
				}
			}
		}
		if (stats) {
			*stats = counted;
		}
	}

	uint32_t SceneAggregates::levelOf(const View& view, const uint32_t object) const {
		const auto* voxels = voxelsOf(object);
		if (!voxels) {
			return 0;
		}
		const VoxelModel& model = *voxels;
		const uint32_t levels = static_cast<uint32_t>(model.levels.size());
		if (levels == 0) {
			return 0;
		}
		const uint32_t alone = std::min(model.alone, levels - 1);
		return alone + VoxelRule::sfeVoxelLevel(pixelsOf(view, object, model.levels[alone].edge), view.threshold, levels - alone);
	}

	float SceneAggregates::pixelsOf(const View& view, const uint32_t object, const float length) const {
		if (!mTree.contains(object)) {
			return 0.f;
		}
		const float stretch = stretchOf(mPlaceOf(object));
		using namespace SceneCullRule;
		const auto item = mTree.itemOf(object);
		const auto& lo = item.lo;
		const auto& hi = item.hi;
		const float depth = sfeSceneNearestDepth(sfeSceneMid(lo.x, hi.x), sfeSceneMid(lo.y, hi.y), sfeSceneMid(lo.z, hi.z), sfeSceneHalf(lo.x, hi.x), sfeSceneHalf(lo.y, hi.y),
			sfeSceneHalf(lo.z, hi.z), view.eye.x, view.eye.y, view.eye.z, view.forward.x, view.forward.y, view.forward.z);
		return ClusterLodRule::sfeClusterPixels(length * stretch, depth, view.pixelsPerUnit, view.perspective ? 1u : 0u, view.nearPlane);
	}

	bool SceneAggregates::validate(std::string* why) const {
		const auto fail = [why](const std::string& what) {
			if (why) {
				*why = what;
			}
			return false;
		};
		const auto& nodes = mTree.nodes();
		const auto& items = mTree.items();
		const bool pastBudget = mOptions.budget > 0 && mBytes > mOptions.budget;
		size_t held = 0;
		for (uint32_t node = 0; node < mStates.size(); ++node) {
			const NodeState& state = mStates[node];
			const bool alive = node < nodes.size() && nodes[node].level != SceneTree::kNone;
			const std::string at = "cell " + std::to_string(node);
			if (state.aggregate) {
				held += state.aggregate->bytes();
				if (!alive) {
					return fail(at + ": let go of, and keeps an aggregate");
				}
				if (state.built != state.version) {
					return fail(at + ": keeps an aggregate of what was under it before");
				}
				if (pastBudget && state.drawn < mFrame) {
					return fail(at + ": kept past the budget, and neither drawn nor made in the last frame");
				}
			}
			if (!alive || !current(node)) {
				continue;
			}
			const CellAggregate& a = *state.aggregate;
			if (state.measured != state.version || state.error != a.error || state.kinds != a.kinds || state.stands != a.stands()) {
				return fail(at + ": does not know what its aggregate errs by");
			}
			// Every copy under it.
			uint32_t copies = 0;
			uint32_t kinds = ~0u;
			bool reach = false;
			bool none = false;
			std::vector<uint32_t> stack{ node };
			while (!stack.empty()) {
				const uint32_t n = stack.back();
				stack.pop_back();
				const SfeTreeNode& record = nodes[n];
				for (uint32_t slot = record.firstItem; slot < record.firstItem + record.itemCount; ++slot) {
					const auto item = mTree.itemOf(items[slot].object);
					++copies;
					kinds &= item.mask;
					reach = reach || item.reach > 0.f;
					none = none || !voxelsOf(items[slot].object);
				}
				for (const uint32_t child : record.children) {
					if (child != SceneTree::kNone) {
						stack.push_back(child);
					}
				}
			}
			if (a.copies != copies || a.kinds != kinds) {
				return fail(at + ": its aggregate does not stand for what is under it (" + std::to_string(a.copies) + " copies, " + std::to_string(copies) + " there)");
			}
			if (a.stands() && (reach || none)) {
				return fail(at + ": stands in for a copy drawn within a reach, or one with no voxels");
			}
			if (!a.stands()) {
				if (a.error != kNever) {
					return fail(at + ": does not stand in, and shows within a threshold");
				}
				continue;
			}
			if (!(a.error >= a.edge) || !(a.error < kNever)) {
				return fail(at + ": errs by less than its voxels");
			}
			for (const uint32_t child : nodes[node].children) {
				const CellAggregate* below = child == SceneTree::kNone ? nullptr : aggregateOf(child);
				if (below && (!below->stands() || below->error > a.error)) {
					return fail(at + ": a cell under it does not stand in, or errs by more");
				}
			}
		}
		if (held != mBytes) {
			return fail("what the aggregates hold is counted as " + std::to_string(mBytes) + " bytes, not " + std::to_string(held));
		}
		// Every model the copies are of counted, with as many copies as are of it; none kept with none but while it is made.
		std::unordered_map<const VoxelModel*, size_t> counted;
		bool strange = false;
		mModelOf.each([&](const uint32_t object, const VoxelModel* voxels) {
			++counted[voxels];
			strange = strange || !mTree.contains(object);
		});
		if (strange) {
			return fail("a model kept of a copy that is not in the tree");
		}
		for (const auto& [model, state] : mModels) {
			const auto it = counted.find(model);
			const size_t copies = it == counted.end() ? 0 : it->second;
			if (copies != state.copies || (copies == 0 && !state.building)) {
				return fail("a model counted with " + std::to_string(state.copies) + " copies, " + std::to_string(copies) + " of it there");
			}
			if (state.finer && state.finer->levels.front().edge >= state.made->levels.front().edge) {
				return fail("a model made finer no finer than it was");
			}
		}
		for (const auto& [model, copies] : counted) {
			if (!mModels.contains(model)) {
				return fail("a model " + std::to_string(copies) + " copies are of not counted");
			}
		}
		return true;
	}
}
