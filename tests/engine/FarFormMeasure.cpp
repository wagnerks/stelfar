#include "FarFormMeasure.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "VoxelRays.h"
#include "assetsModule/modelModule/TriangleRays.h"
#include "mathModule/Forward.h"
#include "mathModule/Vector.h"
#include "mathModule/VectorOperations.h"
#include "multithreading/Tasks.h"
#include "renderModule/ImpostorRule.h"

namespace SFE::FarFormMeasure {
	using namespace Render::PictureMeasure;

	namespace {
		// The ways a level is measured from: the 26 round a cube -- along its axes, its edges' diagonals and its corners'.
		std::vector<std::array<double, 3>> voxelWays() {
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

		// A level's pictures at most this many texels across: a texel half a voxel's edge, coarser for a model so finely made
		// that would be more.
		constexpr double kVoxelTexels = 256.0;
		// How far round the model's box its pictures reach: two of a level's voxels, past all its grid and its sheets hold.
		double voxelMargin(const double edge) {
			return 2.0 * edge;
		}
	}

	Level voxelLevel(const VoxelModel& model, const uint32_t level, const std::span<const VoxelPart> parts, const VoxelTextures& textures) {
		if (level >= model.levels.size()) {
			return {};
		}
		const auto triangles = TriangleRays::trianglesOf(parts, textures);
		const VoxelRays::Field field = VoxelRays::fieldOf(model, level);
		const auto ways = voxelWays();
		const double edge = model.levels[level].edge;
		const double margin = voxelMargin(edge);
		// Half a voxel's edge, or as coarse as keeps the box and the margin round it within the pictures' most texels from
		// every way: its diagonal no longer.
		double diagonal = 0.0;
		for (int a = 0; a < 3; ++a) {
			const double extent = static_cast<double>(model.hi[a]) - model.lo[a] + 2.0 * margin;
			diagonal += extent * extent;
		}
		const double texel = (std::max)(edge * 0.5, std::sqrt(diagonal) / kVoxelTexels);
		std::vector<std::array<float, kScales>> most(ways.size());
		Tasks::forEach(ways.size(), [&](const size_t way) {
			const auto& d = ways[way];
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
					range[a][0] = (std::min)(range[a][0], along[a]);
					range[a][1] = (std::max)(range[a][1], along[a]);
				}
			}
			const int nu = (std::max)(1, static_cast<int>(std::ceil((range[0][1] - range[0][0]) / texel)));
			const int nv = (std::max)(1, static_cast<int>(std::ceil((range[1][1] - range[1][0]) / texel)));
			uint32_t side = 1;
			while (side < static_cast<uint32_t>((std::max)(nu, nv))) {
				side *= 2;
			}
			std::vector<float> difference(static_cast<size_t>(side) * side * 4, 0.f);
			for (int j = 0; j < nv; ++j) {
				for (int i = 0; i < nu; ++i) {
					double o[3];
					for (int a = 0; a < 3; ++a) {
						o[a] = u[a] * (range[0][0] + (i + 0.5) * texel) + v[a] * (range[1][0] + (j + 0.5) * texel) + d[a] * (range[2][0] - texel);
					}
					const VoxelRays::Seen drawn = VoxelRays::trace(field, o, d.data());
					const TriangleRays::Seen truth = TriangleRays::trace(*triangles, o, d.data(), texel);
					float* at = &difference[(static_cast<size_t>(j) * side + i) * 4];
					at[0] = static_cast<float>(truth.through - drawn.through);
					for (int c = 0; c < 3; ++c) {
						at[1 + c] = static_cast<float>(drawn.albedo[c] - truth.albedo[c]);
					}
				}
			}
			most[way] = {};
			gather(difference, side, most[way]);
		}, 1, "Far forms: a voxel level measured");
		std::array<float, kScales> worst{};
		for (const auto& m : most) {
			for (uint32_t s = 0; s < kScales; ++s) {
				worst[s] = (std::max)(worst[s], m[s]);
			}
		}
		const float measured = straysBy(worst, static_cast<float>(texel), share());
		return { std::isfinite(measured) ? measured : 3.0e38f, static_cast<float>(texel) };
	}

	// The impostor drawn as impostor.fs draws it: sfe_impostor_hit.glsl, the very text, over the engine's vectors.
	namespace Drawn {
		using namespace Render::ImpostorRule;
		using vec2 = Math::Vec2;
		using vec3 = Math::Vec3;
		using vec4 = Math::Vec4;
		using uvec4 = Math::Vector<uint32_t, 4>;
		using Math::dot;
		struct bvec2 {
			bool x;
			bool y;
		};
		inline bvec2 lessThan(const vec2 a, const vec2 b) { return { a.x < b.x, a.y < b.y }; }
		inline bvec2 greaterThan(const vec2 a, const vec2 b) { return { a.x > b.x, a.y > b.y }; }
		inline bvec2 lessThanEqual(const vec2 a, const vec2 b) { return { a.x <= b.x, a.y <= b.y }; }
		inline bvec2 greaterThanEqual(const vec2 a, const vec2 b) { return { a.x >= b.x, a.y >= b.y }; }
		inline bool all(const bvec2 v) { return v.x && v.y; }
		inline bool any(const bvec2 v) { return v.x || v.y; }
		template <size_t N>
		Math::Vector<float, N> operator*(const float s, const Math::Vector<float, N>& v) {
			return v * s;
		}

		// A bake's texels along a side: twice the finest frame's, as SceneImpostors' bake makes them.
		constexpr uint32_t kSide = 2u * kSfeImpostorTexels;

		// The frames as the bake makes them, kSide x kSide texels each, rows one after another: the colour -- the albedo
		// times the cover, and the cover -- and the shape -- no normal, and the depth towards the frame's eye as 0..1, times
		// the cover.
		struct Frames {
			std::vector<vec4> colour;
			std::vector<vec4> shape;
		};
		thread_local const Frames* tFrames = nullptr;

		// A frame read as its texels lie between texels, none past its edge.
		vec4 read(const std::vector<vec4>& texels, const uint frame, const vec2 uv) {
			const float tx = uv.x * static_cast<float>(kSide) - 0.5f;
			const float ty = uv.y * static_cast<float>(kSide) - 0.5f;
			const float fx0 = std::floor(tx);
			const float fy0 = std::floor(ty);
			const float ax = tx - fx0;
			const float ay = ty - fy0;
			const auto clampTo = [](const float v) { return static_cast<size_t>(std::clamp(static_cast<int>(v), 0, static_cast<int>(kSide) - 1)); };
			const size_t x0 = clampTo(fx0);
			const size_t x1 = clampTo(fx0 + 1.f);
			const size_t y0 = clampTo(fy0);
			const size_t y1 = clampTo(fy0 + 1.f);
			const size_t base = size_t{ frame } * kSide * kSide;
			const vec4 a = texels[base + y0 * kSide + x0] * (1.f - ax) + texels[base + y0 * kSide + x1] * ax;
			const vec4 b = texels[base + y1 * kSide + x0] * (1.f - ax) + texels[base + y1 * kSide + x1] * ax;
			return a * (1.f - ay) + b * ay;
		}
		vec4 sfeImpostorReadColour(const uint frame, const vec2 uv) {
			return read(tFrames->colour, frame, uv);
		}
		vec4 sfeImpostorReadShape(const uint frame, const vec2 uv) {
			return read(tFrames->shape, frame, uv);
		}

#include "../../bin/shaders/sfe_impostor_hit.glsl"
	}

	Impostor impostor(const std::span<const VoxelPart> parts, const VoxelTextures& textures, const bool hemi, const bool atFrames) {
		using namespace Drawn;
		Impostor out;
		const auto triangles = TriangleRays::trianglesOf(parts, textures);
		float lo[3];
		float hi[3];
		TriangleRays::boxOf(*triangles, lo, hi);
		double centre[3];
		double radius = 0.0;
		for (int a = 0; a < 3; ++a) {
			centre[a] = (static_cast<double>(lo[a]) + hi[a]) * 0.5;
			radius += (static_cast<double>(hi[a]) - lo[a]) * (static_cast<double>(hi[a]) - lo[a]);
		}
		radius = std::sqrt(radius) * 0.5;
		if (!(radius > 0.0)) {
			return out;
		}
		out.radius = static_cast<float>(radius);
		const double texel = 2.0 * radius / kSide;
		out.texel = static_cast<float>(texel);
		// A ray across the picture from way `D`, at (x, y) of it -- -1..1 of the radius along R and U --, from past the sphere.
		const auto seen = [&](const vec3& D, const vec3& R, const vec3& U, const float x, const float y) {
			double o[3];
			double d[3];
			for (int a = 0; a < 3; ++a) {
				o[a] = centre[a] + radius * (static_cast<double>(R[a]) * x + static_cast<double>(U[a]) * y + static_cast<double>(D[a]) * 1.001);
				d[a] = -static_cast<double>(D[a]);
			}
			return TriangleRays::trace(*triangles, o, d, texel);
		};
		const auto axesOf = [hemi](const float u, const float v, vec3& D, vec3& R, vec3& U) {
			sfeImpostorDecode(u, v, hemi, D.x, D.y, D.z);
			sfeImpostorAxes(D.x, D.y, D.z, R.x, R.y, R.z, U.x, U.y, U.z);
		};
		const auto at = [](const uint32_t i) { return (static_cast<float>(i) + 0.5f) / static_cast<float>(kSide) * 2.f - 1.f; };

		// The frames, as the bake makes them.
		constexpr uint32_t kFrames = kSfeImpostorFrames * kSfeImpostorFrames;
		Frames frames;
		frames.colour.assign(size_t{ kFrames } * kSide * kSide, vec4(0.f));
		frames.shape.assign(size_t{ kFrames } * kSide * kSide, vec4(0.f));
		Tasks::forEach(kFrames, [&](const size_t f) {
			vec3 D;
			vec3 R;
			vec3 U;
			axesOf(sfeImpostorFramePlace(static_cast<uint>(f % kSfeImpostorFrames)), sfeImpostorFramePlace(static_cast<uint>(f / kSfeImpostorFrames)), D, R, U);
			for (uint32_t y = 0; y < kSide; ++y) {
				for (uint32_t x = 0; x < kSide; ++x) {
					const TriangleRays::Seen s = seen(D, R, U, at(x), at(y));
					const float cover = static_cast<float>(1.0 - s.through);
					const size_t i = (f * kSide + y) * kSide + x;
					frames.colour[i] = vec4(static_cast<float>(s.albedo[0]), static_cast<float>(s.albedo[1]), static_cast<float>(s.albedo[2]), cover);
					// The depth from the centre along D, a share of the radius: 1.001 less how far along the ray, each by what it stops.
					const float depth = static_cast<float>(cover * (1.001 * 0.5 + 0.5) - 0.5 * s.along / radius);
					frames.shape[i] = vec4(0.f, 0.f, 0.f, depth);
				}
			}
		}, 1, "Far forms: an impostor's frames made");

		// The ways it is measured from, each the impostor's picture against the triangles'.
		const uint32_t along = atFrames ? kSfeImpostorFrames : kSfeImpostorFrames - 1u;
		const uint32_t ways = along * along;
		std::vector<std::array<float, kScales>> most(ways);
		Tasks::forEach(ways, [&](const size_t way) {
			tFrames = &frames;
			const uint i = static_cast<uint>(way % along);
			const uint j = static_cast<uint>(way / along);
			const float u = atFrames ? sfeImpostorFramePlace(i) : sfeImpostorTestPlace(i);
			const float v = atFrames ? sfeImpostorFramePlace(j) : sfeImpostorTestPlace(j);
			vec3 D;
			vec3 R;
			vec3 U;
			axesOf(u, v, D, R, U);
			uint f0 = 0;
			uint f1 = 0;
			uint f2 = 0;
			float w0 = 0.f;
			float w1 = 0.f;
			float w2 = 0.f;
			sfeImpostorFramesAt(u, v, f0, f1, f2, w0, w1, w2);
			const uvec4 fs(f0, f1, f2, 0u);
			const vec4 ws(w0, w1, w2, 0.f);
			std::vector<float> difference(size_t{ kSide } * kSide * 4, 0.f);
			for (uint32_t y = 0; y < kSide; ++y) {
				for (uint32_t x = 0; x < kSide; ++x) {
					const vec3 from = R * at(x) + U * at(y) + D;
					const SfeImpostorHit hit = sfeImpostorHit(from, -D, fs, ws, hemi, 1.f);
					const TriangleRays::Seen truth = seen(D, R, U, at(x), at(y));
					float* t = &difference[(size_t{ y } * kSide + x) * 4];
					t[0] = hit.covered - static_cast<float>(1.0 - truth.through);
					for (int c = 0; c < 3; ++c) {
						t[1 + c] = hit.albedo[c] - static_cast<float>(truth.albedo[c]);
					}
				}
			}
			most[way] = {};
			gather(difference, kSide, most[way]);
			tFrames = nullptr;
		}, 1, "Far forms: an impostor measured");
		for (const auto& m : most) {
			for (uint32_t s = 0; s < kScales; ++s) {
				out.most[s] = (std::max)(out.most[s], m[s]);
			}
		}
		out.strays = straysBy(out.most, out.texel, share());
		return out;
	}
}
