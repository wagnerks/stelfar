#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "VoxelModel.h"

// How voxels are gathered while they are made: a model's from its triangles (VoxelModel.cpp) and a cell's aggregate from
// the voxels of what is under it (renderModule/SceneAggregates.cpp) the same way, so both are drawn by one rule.
namespace SFE::VoxelGather {
	// Rays along an axis through a voxel's side, at most this many by this many.
	constexpr uint32_t kMostSamples = 8;
	// The owners a voxel keeps count of while it is gathered; past them the lightest gives way.
	constexpr uint32_t kOwners = 4;

	// What a voxel is made of while it is made, summed piece by piece: the surface in it, each piece cut to its box. Each
	// piece by its weight (the light it stops, square metres of it seen along the axes together): its colour in linear
	// light, occlusion, roughness, metalness, height above its root, where it lies, its normals -- those of a surface seen
	// from one side summed, each by how much it agrees with itself, and every piece's as an axis, in a matrix of their outer
	// products (a sheet seen from both its sides, or a body's two faces a voxel holds both of) -- and whose it is. And the
	// area of its surfaces by the share of each that stops light (square metres): how opaque it is as a sheet, however small
	// its piece -- what rays through it are needed for is the light a box of it lets through (Grid::through).
	struct Sum {
		double weight = 0.0;
		double sheet = 0.0;
		double albedo[3]{};
		double occlusion = 0.0;
		double roughness = 0.0;
		double metallic = 0.0;
		double height = 0.0;
		double point[3]{};
		double one[3]{};
		double oneWeight = 0.0;
		double tensor[6]{}; // xx, yy, zz, xy, xz, yz: every piece's
		double twoWeight = 0.0;
		std::array<uint64_t, kOwners> owners{};      // source << 8 | part
		std::array<double, kOwners> ownerWeights{};  // 0 where none
	};

	// A piece of surface added to a sum: `weight` as above, `sheet` its area by the share of it that stops light (0 for what
	// is not a surface but a box's medium), colour in linear light, occlusion, roughness and metalness of 1, height above its
	// root in metres, where it is, its unit normal and how much the normals it stands for agree (1 for one triangle's),
	// whether it is seen from both its sides, and whose it is (source << 8 | part).
	struct Piece {
		double weight = 0.0;
		double sheet = 0.0;
		float albedo[3]{};
		float occlusion = 1.f;
		float roughness = 0.5f;
		float metallic = 0.f;
		float height = 0.f;
		float point[3]{};
		float normal[3]{ 0.f, 1.f, 0.f };
		float agreement = 1.f;
		bool twoSided = false;
		uint64_t owner = 0;
	};
	void add(Sum& sum, const Piece& piece);
	// One owner's weight added: kept with the others when there is room, in the lightest's place when it outweighs it.
	void addOwner(Sum& sum, uint64_t owner, double weight);
	// Another sum of the same voxel added in.
	void merge(Sum& into, const Sum& from);

	// The voxels of one grid as they are gathered, each made where something first falls in it: per voxel and axis, the
	// light let through each of its rays' squares (samples by samples, 1 to start), and its sum.
	class Grid {
	public:
		static constexpr uint32_t kNone = UINT32_MAX;
		explicit Grid(uint32_t samples);

		uint32_t samples() const { return mSamples; }
		size_t size() const { return mSums.size(); }
		// The voxel at (i, j, k), each 0 .. 2^21 - 1, made when not there.
		uint32_t at(int32_t i, int32_t j, int32_t k);
		uint32_t find(int32_t i, int32_t j, int32_t k) const;
		// Every voxel of `other`, of the same samples, taken in: one not here added, one here the two together (the light
		// each lets through, both).
		void absorb(const Grid& other);
		const std::array<int32_t, 3>& place(uint32_t voxel) const { return mPlace[voxel]; }
		float* through(uint32_t voxel, uint32_t axis) { return &mThrough[(static_cast<size_t>(voxel) * 3 + axis) * mSamples * mSamples]; }
		const float* through(uint32_t voxel, uint32_t axis) const { return &mThrough[(static_cast<size_t>(voxel) * 3 + axis) * mSamples * mSamples]; }
		Sum& sum(uint32_t voxel) { return mSums[voxel]; }
		const Sum& sum(uint32_t voxel) const { return mSums[voxel]; }

	private:
		static uint64_t keyOf(int32_t i, int32_t j, int32_t k);
		uint32_t mSamples;
		std::unordered_map<uint64_t, uint32_t> mIndex;
		std::vector<std::array<int32_t, 3>> mPlace;
		std::vector<float> mThrough;
		std::vector<Sum> mSums;
	};

	// A flat convex polygon, its corners in order round it: a triangle or a sheet's piece of plane (up to six), and either
	// as a box cuts it, a corner more at most for each of its six sides.
	struct Polygon {
		static constexpr size_t kMost = 12;
		float p[kMost][3]{};
		size_t count = 0;
	};
	// The part of a polygon inside the box from `lo` to `hi`, its low sides in and its high sides out, so a polygon on a
	// side two boxes share is in one of them: `out`, fewer than three corners when none of it is.
	void clipToBox(const Polygon& in, const float lo[3], const float hi[3], Polygon& out);
	// A polygon's area and its middle (the mean of its points).
	double areaOf(const Polygon& polygon, float middle[3]);

	// Every voxel of a grid a polygon passes through, with the piece of it inside: visit(i, j, k, piece, area, middle) --
	// the piece, its area and middle in the world. `origin` the low corner of voxel (0, 0, 0), `edge` a voxel's, `dims`
	// how many; along `axis` only those in [from, to). Column by column across the polygon's main axis, in the grid's own
	// units, so a polygon at a slant costs what it covers, and one on a side two voxels share is in exactly one of them;
	// the first and last voxels along each axis take what is past them, as a ray's hit there is taken (a body's face on
	// the grid's far side).
	template<class Visit>
	void eachClipped(const Polygon& polygon, const float origin[3], const float edge, const uint32_t dims[3], const uint32_t axis, const uint32_t from,
		const uint32_t to, Visit&& visit) {
		if (polygon.count < 3 || !(edge > 0.f)) {
			return;
		}
		Polygon local;
		local.count = polygon.count;
		for (size_t p = 0; p < polygon.count; ++p) {
			for (int k = 0; k < 3; ++k) {
				local.p[p][k] = (polygon.p[p][k] - origin[k]) / edge;
			}
		}
		double normal[3]{};
		for (size_t p = 1; p + 1 < local.count; ++p) {
			const double e1[3] = { local.p[p][0] - local.p[0][0], local.p[p][1] - local.p[0][1], local.p[p][2] - local.p[0][2] };
			const double e2[3] = { local.p[p + 1][0] - local.p[0][0], local.p[p + 1][1] - local.p[0][1], local.p[p + 1][2] - local.p[0][2] };
			normal[0] += e1[1] * e2[2] - e1[2] * e2[1];
			normal[1] += e1[2] * e2[0] - e1[0] * e2[2];
			normal[2] += e1[0] * e2[1] - e1[1] * e2[0];
		}
		int a = 0;
		for (int k = 1; k < 3; ++k) {
			a = std::fabs(normal[k]) > std::fabs(normal[a]) ? k : a;
		}
		if (!(std::fabs(normal[a]) > 0.0)) {
			return;
		}
		const int b = (a + 1) % 3;
		const int c = (a + 2) % 3;
		int32_t low[3];
		int32_t high[3];
		for (int k = 0; k < 3; ++k) {
			float lo = local.p[0][k];
			float hi = local.p[0][k];
			for (size_t p = 1; p < local.count; ++p) {
				lo = std::min(lo, local.p[p][k]);
				hi = std::max(hi, local.p[p][k]);
			}
			const float last = static_cast<float>(dims[k]) - 1.f;
			low[k] = static_cast<int32_t>(std::clamp(std::floor(lo), 0.f, last));
			high[k] = static_cast<int32_t>(std::clamp(std::floor(hi), 0.f, last));
			if (static_cast<uint32_t>(k) == axis) {
				low[k] = std::max(low[k], static_cast<int32_t>(from));
				high[k] = std::min(high[k], static_cast<int32_t>(to) - 1);
			}
			if (low[k] > high[k]) {
				return;
			}
		}
		// The plane along its main axis over a column's square: its least and most, and the voxel past either when it is
		// within a hair of its side; the box's own sides say which voxel a piece is in.
		const double d = normal[0] * local.p[0][0] + normal[1] * local.p[0][1] + normal[2] * local.p[0][2];
		int32_t place[3];
		for (place[c] = low[c]; place[c] <= high[c]; ++place[c]) {
			for (place[b] = low[b]; place[b] <= high[b]; ++place[b]) {
				double least = 3.0e38;
				double most = -3.0e38;
				for (int corner = 0; corner < 4; ++corner) {
					const double xb = static_cast<double>(place[b] + (corner & 1));
					const double xc = static_cast<double>(place[c] + (corner >> 1));
					const double xa = (d - normal[b] * xb - normal[c] * xc) / normal[a];
					least = std::min(least, xa);
					most = std::max(most, xa);
				}
				const double end = static_cast<double>(dims[a]) - 1.0;
				const int32_t first = std::max(low[a], static_cast<int32_t>(std::clamp(std::floor(least - 1e-4), 0.0, end)));
				const int32_t last = std::min(high[a], static_cast<int32_t>(std::clamp(std::floor(most + 1e-4), 0.0, end)));
				for (place[a] = first; place[a] <= last; ++place[a]) {
					float lo[3];
					float hi[3];
					for (int k = 0; k < 3; ++k) {
						lo[k] = place[k] == 0 ? -3.0e38f : static_cast<float>(place[k]);
						hi[k] = static_cast<uint32_t>(place[k]) + 1 >= dims[k] ? 3.0e38f : static_cast<float>(place[k] + 1);
					}
					Polygon piece;
					clipToBox(local, lo, hi, piece);
					if (piece.count < 3) {
						continue;
					}
					float middle[3];
					const double area = areaOf(piece, middle);
					if (!(area > 0.0)) {
						continue;
					}
					for (size_t p = 0; p < piece.count; ++p) {
						for (int k = 0; k < 3; ++k) {
							piece.p[p][k] = origin[k] + piece.p[p][k] * edge;
						}
					}
					for (int k = 0; k < 3; ++k) {
						middle[k] = origin[k] + middle[k] * edge;
					}
					visit(place[0], place[1], place[2], piece, area * static_cast<double>(edge) * edge, middle);
				}
			}
		}
	}

	// A voxel as it is drawn, at its place, with the source most of it is of (its owner's high bits).
	struct Placed {
		int32_t i = 0;
		int32_t j = 0;
		int32_t k = 0;
		uint32_t source = 0;
		Voxel voxel;
	};

	// The grid's voxels as they are drawn, appended to `out`; `origin` the low corner of voxel (0, 0, 0) and `edge` a
	// voxel's edge, for where each one's surface lies. Its covers are what its rays let through, its look its sum's. Left
	// out: a voxel that stops nothing (every cover under half a 255th), and one with every neighbour of its six there and
	// stopping all light every way, which nothing sees. A voxel with no surface of its own -- the inside of a body, filled
	// -- takes the look of the heaviest of its six neighbours that has one, as a volume (its normals every way), and is left
	// out when none has: deeper inside than one voxel, hidden by the voxels round it.
	void finish(const Grid& grid, const float origin[3], float edge, std::vector<Placed>& out);

	// Placed voxels into bricks of 4 x 4 x 4, the bricks in order along a Morton curve through their places and each one's
	// voxels in order of their bits: appended to `bricks` and `voxels` (each brick's firstVoxel an index into `voxels`).
	// Every place is to be 0 .. 2^17 - 1 on each axis. `placed` is sorted so.
	void pack(std::vector<Placed>& placed, std::vector<VoxelBrick>& bricks, std::vector<Voxel>& voxels);
}
