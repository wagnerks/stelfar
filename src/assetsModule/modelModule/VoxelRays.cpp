#include "assetsModule/modelModule/VoxelRays.h"

#include <algorithm>
#include <bit>
#include <cmath>

#include "renderModule/VoxelRule.h"

namespace SFE::VoxelRays {
	const Voxel* Field::at(const int i, const int j, const int k) const {
		if (i < 0 || j < 0 || k < 0 || i >= dims[0] || j >= dims[1] || k >= dims[2]) {
			return nullptr;
		}
		const int32_t b = brickAt[static_cast<size_t>(i >> 2) + static_cast<size_t>(bricks[0]) * (static_cast<size_t>(j >> 2)
			+ static_cast<size_t>(bricks[1]) * static_cast<size_t>(k >> 2))];
		if (b < 0) {
			return nullptr;
		}
		const VoxelBrick& brick = brickList[static_cast<size_t>(b)];
		const uint32_t bit = static_cast<uint32_t>((i & 3) + 4 * (j & 3) + 16 * (k & 3));
		const uint32_t word = bit >> 5;
		const uint32_t mask = 1u << (bit & 31u);
		if (!(brick.occupied[word] & mask)) {
			return nullptr;
		}
		const uint32_t before = static_cast<uint32_t>(std::popcount(word == 0 ? brick.occupied[0] & (mask - 1u) : brick.occupied[0]))
			+ (word == 1 ? static_cast<uint32_t>(std::popcount(brick.occupied[1] & (mask - 1u))) : 0u);
		return &(*voxels)[brick.firstVoxel + before];
	}

	Field fieldOf(const std::vector<VoxelBrick>& bricks, const uint32_t firstBrick, const uint32_t brickCount, const std::vector<Voxel>& voxels,
		const float origin[3], const float edge, const uint32_t dims[3]) {
		Field f;
		for (int k = 0; k < 3; ++k) {
			f.origin[k] = origin[k];
			f.dims[k] = static_cast<int>(dims[k]);
			f.bricks[k] = (f.dims[k] + 3) / 4;
		}
		f.edge = edge;
		f.voxels = &voxels;
		f.brickAt.assign(static_cast<size_t>(f.bricks[0]) * f.bricks[1] * f.bricks[2], -1);
		for (uint32_t b = firstBrick; b < firstBrick + brickCount; ++b) {
			const VoxelBrick& brick = bricks[b];
			if (brick.x < 0 || brick.y < 0 || brick.z < 0 || brick.x >= f.bricks[0] || brick.y >= f.bricks[1] || brick.z >= f.bricks[2]) {
				continue;
			}
			f.brickAt[static_cast<size_t>(brick.x) + static_cast<size_t>(f.bricks[0]) * (static_cast<size_t>(brick.y) + static_cast<size_t>(f.bricks[1]) * brick.z)] =
				static_cast<int32_t>(f.brickList.size());
			f.brickList.push_back(brick);
		}
		return f;
	}

	Field fieldOf(const VoxelModel& model, const uint32_t level) {
		const VoxelLevel& l = model.levels[level];
		return fieldOf(model.bricks, l.firstBrick, l.brickCount, model.voxels, l.origin, l.edge, l.dims);
	}

	double voxelThrough(const Voxel& voxel, const double o[3], const double d[3]) {
		using namespace Render::VoxelRule;
		const float c[3] = { voxel.cover[0] / 255.f, voxel.cover[1] / 255.f, voxel.cover[2] / 255.f };
		float n[3];
		voxelNormal(voxel, n[0], n[1], n[2]);
		const float agreement = static_cast<float>(voxel.spread & 127u) / 127.f;
		if (sfeVoxelIsSheet(c[0], c[1], c[2], n[0], n[1], n[2], agreement)) {
			const float offset = sfeVoxelPlaneOffset(voxel.plane);
			const double nd = n[0] * d[0] + n[1] * d[1] + n[2] * d[2];
			if (std::fabs(nd) < 1e-12) {
				return 1.0;
			}
			const double t = (offset - (n[0] * o[0] + n[1] * o[1] + n[2] * o[2])) / nd;
			if (!sfeVoxelSheetHolds(static_cast<float>(o[0] + t * d[0]), static_cast<float>(o[1] + t * d[1]), static_cast<float>(o[2] + t * d[2]))) {
				return 1.0;
			}
			return 1.0 - sfeVoxelSheetAlpha(c[0], c[1], c[2], n[0], n[1], n[2], offset);
		}
		return 1.0 - sfeVoxelOpacity(c[0], c[1], c[2], static_cast<float>(d[0]), static_cast<float>(d[1]), static_cast<float>(d[2]));
	}

	Seen trace(const Field& f, const double o[3], const double d[3]) {
		Seen seen;
		double tIn = 0.0;
		double tOut = 1e300;
		for (int k = 0; k < 3; ++k) {
			const double lo = f.origin[k];
			const double hi = f.origin[k] + f.dims[k] * f.edge;
			if (std::fabs(d[k]) < 1e-15) {
				if (o[k] < lo || o[k] > hi) {
					return seen;
				}
				continue;
			}
			const double a = (lo - o[k]) / d[k];
			const double b = (hi - o[k]) / d[k];
			tIn = (std::max)(tIn, (std::min)(a, b));
			tOut = (std::min)(tOut, (std::max)(a, b));
		}
		if (!(tIn < tOut)) {
			return seen;
		}
		int cell[3];
		int step[3];
		double next[3];
		double delta[3];
		const double tMid = tIn + 1e-9 * f.edge;
		for (int k = 0; k < 3; ++k) {
			const double p = o[k] + d[k] * tMid;
			cell[k] = std::clamp(static_cast<int>(std::floor((p - f.origin[k]) / f.edge)), 0, f.dims[k] - 1);
			if (std::fabs(d[k]) < 1e-15) {
				step[k] = 0;
				next[k] = 1e300;
				delta[k] = 1e300;
				continue;
			}
			step[k] = d[k] > 0.0 ? 1 : -1;
			const double boundary = f.origin[k] + (cell[k] + (d[k] > 0.0 ? 1 : 0)) * f.edge;
			next[k] = (boundary - o[k]) / d[k];
			delta[k] = f.edge / std::fabs(d[k]);
		}
		for (;;) {
			if (const Voxel* voxel = f.at(cell[0], cell[1], cell[2])) {
				double local[3];
				for (int k = 0; k < 3; ++k) {
					local[k] = (o[k] - (f.origin[k] + (cell[k] + 0.5) * f.edge)) / f.edge;
				}
				const double through = voxelThrough(*voxel, local, d);
				const double stopped = seen.through * (1.0 - through);
				for (int c = 0; c < 3; ++c) {
					seen.albedo[c] += stopped * voxelLinear(voxel->albedo[c]);
				}
				seen.through *= through;
				if (seen.through <= 0.0) {
					seen.through = 0.0;
					return seen;
				}
			}
			int axis = 0;
			if (next[1] < next[axis]) {
				axis = 1;
			}
			if (next[2] < next[axis]) {
				axis = 2;
			}
			if (next[axis] > tOut) {
				break;
			}
			cell[axis] += step[axis];
			if (cell[axis] < 0 || cell[axis] >= f.dims[axis]) {
				break;
			}
			next[axis] += delta[axis];
		}
		return seen;
	}

	double through(const Field& field, const double o[3], const double d[3]) {
		return trace(field, o, d).through;
	}
}
