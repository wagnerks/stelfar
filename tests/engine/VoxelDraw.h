#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

#include "assetsModule/modelModule/VoxelModel.h"
#include "assetsModule/modelModule/VoxelRays.h"
#include "renderModule/VoxelRule.h"

// Voxels drawn as the GPU draws them (sfe_voxel.glsl): rays sent through a level's grid by the engine's VoxelRays, each
// voxel it crosses stopping what the rule says -- a sheet's piece of plane where the ray meets it inside the box (grown by
// the plane's reach), else the box as seen along the ray --;
// and the same rays through triangles, each hit stopping what its material does there. The light a bundle of parallel rays
// loses to each is what a far view sees of the two, compared by the tests of the voxels and of the scene's aggregates.
namespace SFE::VoxelDraw {
	// The voxels' rays are the engine's own (VoxelRays): what the voxels are measured by against their triangles.
	using VoxelRays::Field;
	using VoxelRays::fieldOf;
	using VoxelRays::voxelThrough;
	using VoxelRays::through;

	// A triangle in the world as it stops light: opaque, or by its texture's alpha past a cutoff at the point hit.
	struct Triangle {
		double p[3][3]{};
		double uv[3][2]{};
		const VoxelPicture* alpha = nullptr;
		double cutoff = 0.5;
	};

	inline bool stopsAt(const Triangle& t, const double u, const double v) {
		if (!t.alpha) {
			return true;
		}
		const double s = t.uv[0][0] * (1.0 - u - v) + t.uv[1][0] * u + t.uv[2][0] * v;
		const double r = t.uv[0][1] * (1.0 - u - v) + t.uv[1][1] * u + t.uv[2][1] * v;
		const int w = t.alpha->width;
		const int h = t.alpha->height;
		int x = static_cast<int>(std::floor((s - std::floor(s)) * w));
		int y = static_cast<int>(std::floor((r - std::floor(r)) * h));
		x = std::clamp(x, 0, w - 1);
		y = std::clamp(y, 0, h - 1);
		return t.alpha->rgba[(static_cast<size_t>(y) * w + x) * 4 + 3] >= t.cutoff * 255.0;
	}

	// What the triangles let through of the ray from `o` along `d`: every one it meets, either side.
	inline double throughTriangles(const std::vector<Triangle>& triangles, const double o[3], const double d[3]) {
		for (const Triangle& t : triangles) {
			double e1[3];
			double e2[3];
			for (int k = 0; k < 3; ++k) {
				e1[k] = t.p[1][k] - t.p[0][k];
				e2[k] = t.p[2][k] - t.p[0][k];
			}
			const double pv[3] = { d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0] };
			const double det = e1[0] * pv[0] + e1[1] * pv[1] + e1[2] * pv[2];
			if (std::fabs(det) < 1e-18) {
				continue;
			}
			const double inv = 1.0 / det;
			const double tv[3] = { o[0] - t.p[0][0], o[1] - t.p[0][1], o[2] - t.p[0][2] };
			const double u = (tv[0] * pv[0] + tv[1] * pv[1] + tv[2] * pv[2]) * inv;
			if (u < 0.0 || u > 1.0) {
				continue;
			}
			const double qv[3] = { tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2], tv[0] * e1[1] - tv[1] * e1[0] };
			const double v = (d[0] * qv[0] + d[1] * qv[1] + d[2] * qv[2]) * inv;
			if (v < 0.0 || u + v > 1.0) {
				continue;
			}
			const double along = (e2[0] * qv[0] + e2[1] * qv[1] + e2[2] * qv[2]) * inv;
			if (along > 0.0 && stopsAt(t, u, v)) {
				return 0.0;
			}
		}
		return 1.0;
	}

	// Parallel rays along the unit `d` over everything in the box [lo, hi], `step` apart across it, starting before it.
	struct Bundle {
		double d[3]{};
		double u[3]{};
		double v[3]{};
		double start[3]{}; // the first ray's start
		double step = 0.0;
		int nu = 0;
		int nv = 0;
		double width() const { return nu * step; }
		double height() const { return nv * step; }
	};

	inline Bundle bundleOf(const double lo[3], const double hi[3], const double d[3], const double step) {
		Bundle b;
		const double length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
		for (int k = 0; k < 3; ++k) {
			b.d[k] = d[k] / length;
		}
		const double helper[3] = { std::fabs(b.d[0]) < 0.9 ? 1.0 : 0.0, std::fabs(b.d[0]) < 0.9 ? 0.0 : 1.0, 0.0 };
		b.u[0] = b.d[1] * helper[2] - b.d[2] * helper[1];
		b.u[1] = b.d[2] * helper[0] - b.d[0] * helper[2];
		b.u[2] = b.d[0] * helper[1] - b.d[1] * helper[0];
		const double ul = std::sqrt(b.u[0] * b.u[0] + b.u[1] * b.u[1] + b.u[2] * b.u[2]);
		for (double& x : b.u) {
			x /= ul;
		}
		b.v[0] = b.d[1] * b.u[2] - b.d[2] * b.u[1];
		b.v[1] = b.d[2] * b.u[0] - b.d[0] * b.u[2];
		b.v[2] = b.d[0] * b.u[1] - b.d[1] * b.u[0];
		double range[3][2] = { { 1e300, -1e300 }, { 1e300, -1e300 }, { 1e300, -1e300 } };
		for (int corner = 0; corner < 8; ++corner) {
			const double p[3] = { corner & 1 ? hi[0] : lo[0], corner & 2 ? hi[1] : lo[1], corner & 4 ? hi[2] : lo[2] };
			const double along[3] = { p[0] * b.u[0] + p[1] * b.u[1] + p[2] * b.u[2], p[0] * b.v[0] + p[1] * b.v[1] + p[2] * b.v[2],
				p[0] * b.d[0] + p[1] * b.d[1] + p[2] * b.d[2] };
			for (int a = 0; a < 3; ++a) {
				range[a][0] = (std::min)(range[a][0], along[a]);
				range[a][1] = (std::max)(range[a][1], along[a]);
			}
		}
		b.step = step;
		b.nu = (std::max)(1, static_cast<int>(std::ceil((range[0][1] - range[0][0]) / step)) + 2);
		b.nv = (std::max)(1, static_cast<int>(std::ceil((range[1][1] - range[1][0]) / step)) + 2);
		for (int k = 0; k < 3; ++k) {
			b.start[k] = b.u[k] * (range[0][0] - step * 0.5) + b.v[k] * (range[1][0] - step * 0.5) + b.d[k] * (range[2][0] - 1.0);
		}
		return b;
	}

	// The light the bundle loses: each ray's share stopped times the area it stands for.
	inline double stopped(const Bundle& b, const std::function<double(const double o[3], const double d[3])>& through) {
		double sum = 0.0;
		for (int j = 0; j < b.nv; ++j) {
			for (int i = 0; i < b.nu; ++i) {
				double o[3];
				for (int k = 0; k < 3; ++k) {
					o[k] = b.start[k] + b.u[k] * (i + 0.5) * b.step + b.v[k] * (j + 0.5) * b.step;
				}
				sum += 1.0 - through(o, b.d);
			}
		}
		return sum * b.step * b.step;
	}

	// Directions all round, as a spiral over the sphere, and the three axes.
	inline std::vector<std::array<double, 3>> directions(const int count) {
		std::vector<std::array<double, 3>> out = { { 1.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 }, { 0.0, 0.0, 1.0 } };
		const double golden = 3.14159265358979 * (3.0 - std::sqrt(5.0));
		for (int i = 0; i < count; ++i) {
			const double y = 1.0 - (i + 0.5) / count * 2.0;
			const double r = std::sqrt((std::max)(0.0, 1.0 - y * y));
			out.push_back({ std::cos(golden * i) * r, y, std::sin(golden * i) * r });
		}
		return out;
	}

	// The most a normal is turned by being kept in a voxel's two bytes, in radians: over directions all round.
	inline double normalStep() {
		static const double step = [] {
			double most = 0.0;
			for (const auto& d : directions(20000)) {
				Voxel v;
				encodeVoxelNormal(static_cast<float>(d[0]), static_cast<float>(d[1]), static_cast<float>(d[2]), v.normal);
				float n[3];
				voxelNormal(v, n[0], n[1], n[2]);
				most = (std::max)(most, std::acos((std::min)(1.0, n[0] * d[0] + n[1] * d[1] + n[2] * d[2])));
			}
			return most;
		}();
		return step;
	}

	// What normals kept in two bytes may turn the outline of `triangles` by, seen along the unit `d`: each one's area by
	// the step and by how far it is from facing d (a surface seen edge-on shows all its turn).
	inline double turnedBy(const std::vector<Triangle>& triangles, const double d[3]) {
		double sum = 0.0;
		for (const auto& t : triangles) {
			double e1[3];
			double e2[3];
			for (int k = 0; k < 3; ++k) {
				e1[k] = t.p[1][k] - t.p[0][k];
				e2[k] = t.p[2][k] - t.p[0][k];
			}
			const double c[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
			const double doubled = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
			if (!(doubled > 0.0)) {
				continue;
			}
			const double facing = (c[0] * d[0] + c[1] * d[1] + c[2] * d[2]) / doubled;
			sum += 0.5 * doubled * normalStep() * std::sqrt((std::max)(0.0, 1.0 - facing * facing));
		}
		return sum;
	}
}
