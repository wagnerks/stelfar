#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mathModule/Forward.h"
#include "mathModule/Vector.h"

namespace SFE::Render {
	// A picture laid on whatever lies inside a box. The box's space is the one of the set it is in (Decals.h): a model as
	// it rests, so that a decal stays on the part it lies on as the part turns, or the world.
	struct Decal {
		Math::Vec3 at{ 0.f, 0.f, 0.f };     // the box's middle
		Math::Vec3 normal{ 0.f, 1.f, 0.f }; // the way the surface it lies on faces; it is thrown against this
		Math::Vec3 up{ 0.f, 0.f, 1.f };     // the top of the picture, squared against the normal
		float halfWidth = 0.5f;
		float halfHeight = 0.5f;
		float halfDepth = 0.05f;            // how far off the surface it may be and still lie on it
		uint32_t picture = 0;               // its layer of the pictures
		Math::Vec3 tint{ 1.f, 1.f, 1.f };   // linear, times the picture
		float strength = 1.f;               // times the picture's alpha
		float roughness = -1.f;             // what it makes the surface; under 0 leaves the surface's
		float metallic = -1.f;              // the same
		float relief = 0.f;                 // how far the picture's alpha tilts the normal: over 0 stands up, under 0 is cut in
		float sharp = 0.f;                  // 1 takes the alpha to a clean edge however close it is seen
		// How much of the surface's own relief (its normal map) it covers, 0 none to 1 all: a layer laid over it, such as a
		// rough patch of other bark over a smooth bark's grooves, which would otherwise show through it as lines.
		float cover = 0.f;
	};

	// As std430 lays out SfeDecal (sfe_decals.glsl).
	struct GpuDecal {
		float rows[3][4]; // the set's space to the box's, -1..1 across it
		float tint[4];    // a: strength
		float params[4];  // picture, roughness, metallic, relief
		float more[4];    // sharp, cover
	};
	static_assert(sizeof(GpuDecal) == 96, "must match the std430 SfeDecal (sfe_decals.glsl)");

	namespace DecalDetail {
		struct V { float x, y, z; };
		inline V of(const Math::Vec3& a) { return { a.x, a.y, a.z }; }
		inline float dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
		inline V cross(V a, V b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
		inline V unit(V a, V otherwise) {
			const float l = std::sqrt(dot(a, a));
			return l > 1e-6f ? V{ a.x / l, a.y / l, a.z / l } : otherwise;
		}
		struct Axes { V u, v, n; };
		// Seen against its normal the picture's u goes right and its v up, not mirrored.
		inline Axes axes(const Decal& d) {
			const V n = unit(of(d.normal), { 0.f, 1.f, 0.f });
			V u = cross(of(d.up), n);
			if (dot(u, u) < 1e-8f) {
				u = cross(std::abs(n.y) < 0.9f ? V{ 0.f, 1.f, 0.f } : V{ 0.f, 0.f, 1.f }, n); // the top along the normal: any across it
			}
			u = unit(u, { 1.f, 0.f, 0.f });
			return { u, cross(n, u), n };
		}
		inline void row(float out[4], V axis, float half, V at) {
			const float h = (std::max)(half, 1e-4f);
			out[0] = axis.x / h;
			out[1] = axis.y / h;
			out[2] = axis.z / h;
			out[3] = -dot(axis, at) / h;
		}
	}

	inline GpuDecal gpuDecal(const Decal& d) {
		const auto a = DecalDetail::axes(d);
		const auto at = DecalDetail::of(d.at);
		GpuDecal g{};
		DecalDetail::row(g.rows[0], a.u, d.halfWidth, at);
		DecalDetail::row(g.rows[1], a.v, d.halfHeight, at);
		DecalDetail::row(g.rows[2], a.n, d.halfDepth, at);
		g.tint[0] = d.tint.x;
		g.tint[1] = d.tint.y;
		g.tint[2] = d.tint.z;
		g.tint[3] = d.strength;
		g.params[0] = static_cast<float>(d.picture);
		g.params[1] = d.roughness;
		g.params[2] = d.metallic;
		g.params[3] = d.relief;
		g.more[0] = d.sharp;
		g.more[1] = d.cover;
		return g;
	}

	// What the shaders read: every set's decals and, for each set, a grid over them saying which decals reach each cell,
	// so that a pixel tries only the few that can lie on it however many its model wears.
	//   grid[0]              the number of sets
	//   grid[set]            where that set's header is, sets counted from 1
	//   header               the grid's low corner (three floats), cells a metre (float), its cells along x, y, z, where its cells are
	//   cell                 how many decals (high 8 bits) and where their record numbers are in `grid` (low 24), x, then y, then z
	// A set without decals has a header of zeros.
	struct DecalStreams {
		std::vector<uint32_t> grid;
		std::vector<GpuDecal> records;
	};

	inline constexpr uint32_t kDecalHeader = 8;
	inline constexpr uint32_t kMaxDecalsInCell = 24; // the latest laid: they lie on top
	inline constexpr uint32_t kMaxDecalCells = 1u << 18;

	inline float decalBits(uint32_t v) { float f; std::memcpy(&f, &v, sizeof f); return f; }
	inline uint32_t decalBits(float v) { uint32_t u; std::memcpy(&u, &v, sizeof u); return u; }

	inline DecalStreams buildDecalStreams(const std::vector<const std::vector<Decal>*>& sets) {
		using namespace DecalDetail;
		DecalStreams out;
		out.grid.assign(1 + sets.size(), 0u);
		out.grid[0] = static_cast<uint32_t>(sets.size());
		for (size_t s = 0; s < sets.size(); ++s) {
			const auto head = static_cast<uint32_t>(out.grid.size());
			out.grid[s + 1] = head;
			out.grid.resize(head + kDecalHeader, 0u);
			const auto& decals = *sets[s];
			if (decals.empty()) {
				continue;
			}
			struct Bounds { float low[3], high[3]; };
			std::vector<Bounds> bounds(decals.size());
			std::vector<float> sizes(decals.size());
			float low[3] = { 1e30f, 1e30f, 1e30f }, high[3] = { -1e30f, -1e30f, -1e30f };
			for (size_t i = 0; i < decals.size(); ++i) {
				const auto& d = decals[i];
				const auto a = axes(d);
				const float reach[3] = {
					std::abs(a.u.x) * d.halfWidth + std::abs(a.v.x) * d.halfHeight + std::abs(a.n.x) * d.halfDepth,
					std::abs(a.u.y) * d.halfWidth + std::abs(a.v.y) * d.halfHeight + std::abs(a.n.y) * d.halfDepth,
					std::abs(a.u.z) * d.halfWidth + std::abs(a.v.z) * d.halfHeight + std::abs(a.n.z) * d.halfDepth };
				const float middle[3] = { d.at.x, d.at.y, d.at.z };
				for (int k = 0; k < 3; ++k) {
					bounds[i].low[k] = middle[k] - reach[k];
					bounds[i].high[k] = middle[k] + reach[k];
					low[k] = (std::min)(low[k], bounds[i].low[k]);
					high[k] = (std::max)(high[k], bounds[i].high[k]);
				}
				sizes[i] = (std::max)(d.halfWidth, d.halfHeight) * 2.f;
				out.records.push_back(gpuDecal(d));
			}
			std::nth_element(sizes.begin(), sizes.begin() + sizes.size() / 2, sizes.end());
			float edge = (std::max)(sizes[sizes.size() / 2] * 2.f, 0.01f); // a cell about twice a usual decal: each reaches few
			uint32_t dims[3] = { 1u, 1u, 1u };
			for (;;) {
				uint64_t cells = 1;
				for (int k = 0; k < 3; ++k) {
					dims[k] = (std::max)(1u, static_cast<uint32_t>(std::ceil((high[k] - low[k]) / edge)));
					cells *= dims[k];
				}
				if (cells <= kMaxDecalCells) {
					break;
				}
				edge *= 1.25f;
			}
			const float perMetre = 1.f / edge;
			const uint32_t total = dims[0] * dims[1] * dims[2];
			std::vector<std::vector<uint32_t>> lists(total);
			const auto first = static_cast<uint32_t>(out.records.size() - decals.size());
			for (size_t i = 0; i < decals.size(); ++i) {
				uint32_t from[3], to[3];
				for (int k = 0; k < 3; ++k) {
					from[k] = (std::min)(dims[k] - 1u, static_cast<uint32_t>((std::max)(0.f, (bounds[i].low[k] - low[k]) * perMetre)));
					to[k] = (std::min)(dims[k] - 1u, static_cast<uint32_t>((std::max)(0.f, (bounds[i].high[k] - low[k]) * perMetre)));
				}
				for (uint32_t z = from[2]; z <= to[2]; ++z) {
					for (uint32_t y = from[1]; y <= to[1]; ++y) {
						for (uint32_t x = from[0]; x <= to[0]; ++x) {
							lists[x + dims[0] * (y + dims[1] * z)].push_back(first + static_cast<uint32_t>(i));
						}
					}
				}
			}
			out.grid[head] = decalBits(low[0]);
			out.grid[head + 1] = decalBits(low[1]);
			out.grid[head + 2] = decalBits(low[2]);
			out.grid[head + 3] = decalBits(perMetre);
			out.grid[head + 4] = dims[0];
			out.grid[head + 5] = dims[1];
			out.grid[head + 6] = dims[2];
			const auto table = static_cast<uint32_t>(out.grid.size());
			out.grid[head + 7] = table;
			out.grid.resize(table + total, 0u);
			for (uint32_t c = 0; c < total; ++c) {
				const auto& list = lists[c];
				if (list.empty()) {
					continue;
				}
				const auto kept = (std::min)(static_cast<uint32_t>(list.size()), kMaxDecalsInCell);
				const auto where = static_cast<uint32_t>(out.grid.size());
				out.grid[table + c] = (kept << 24u) | where;
				out.grid.insert(out.grid.end(), list.end() - kept, list.end());
			}
		}
		return out;
	}

	// The records a point of a set may lie under, as sfeDecals (sfe_decals.glsl) finds them.
	inline std::vector<uint32_t> decalsNear(const DecalStreams& s, uint32_t set, const Math::Vec3& p) {
		if (s.grid.empty() || set == 0u || set > s.grid[0]) {
			return {};
		}
		const uint32_t head = s.grid[set];
		const uint32_t nx = s.grid[head + 4], ny = s.grid[head + 5], nz = s.grid[head + 6];
		if (nx == 0u) {
			return {};
		}
		const float perMetre = decalBits(s.grid[head + 3]);
		const int x = static_cast<int>(std::floor((p.x - decalBits(s.grid[head])) * perMetre));
		const int y = static_cast<int>(std::floor((p.y - decalBits(s.grid[head + 1])) * perMetre));
		const int z = static_cast<int>(std::floor((p.z - decalBits(s.grid[head + 2])) * perMetre));
		if (x < 0 || y < 0 || z < 0 || x >= static_cast<int>(nx) || y >= static_cast<int>(ny) || z >= static_cast<int>(nz)) {
			return {};
		}
		const uint32_t cell = s.grid[s.grid[head + 7] + static_cast<uint32_t>(x) + nx * (static_cast<uint32_t>(y) + ny * static_cast<uint32_t>(z))];
		const uint32_t count = cell >> 24u, where = cell & 0x00FFFFFFu;
		return count ? std::vector<uint32_t>(s.grid.begin() + where, s.grid.begin() + where + count) : std::vector<uint32_t>{};
	}
}
