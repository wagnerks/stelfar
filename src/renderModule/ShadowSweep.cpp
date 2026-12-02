#include "renderModule/ShadowSweep.h"

#include <cmath>

namespace SFE::Render {
	std::vector<FrustumModule::Plane> grazedPlanes(const FrustumModule::Frustum& frustum, const Math::Vec3& travel) {
		using FrustumModule::Plane;
		const auto corner = [](const Plane& a, const Plane& b, const Plane& c) {
			const auto bc = Math::cross(b.normal, c.normal);
			const auto ca = Math::cross(c.normal, a.normal);
			const auto ab = Math::cross(a.normal, b.normal);
			const float det = Math::dot(a.normal, bc);
			return (bc * -a.distance + ca * -b.distance + ab * -c.distance) / (std::abs(det) > 1e-12f ? det : 1e-12f);
		};
		const Plane* sides[4] = { &frustum.leftFace, &frustum.rightFace, &frustum.bottomFace, &frustum.topFace };
		const Plane* ends[2] = { &frustum.nearFace, &frustum.farFace };
		// Each edge: its two faces, and the two that end it.
		struct Edge { const Plane* a; const Plane* b; const Plane* from; const Plane* to; };
		std::vector<Edge> edges;
		for (int x = 0; x < 2; ++x) {
			for (int y = 2; y < 4; ++y) {
				edges.push_back({ sides[x], sides[y], ends[0], ends[1] });
			}
		}
		for (const auto* end : ends) {
			edges.push_back({ sides[0], end, sides[2], sides[3] });
			edges.push_back({ sides[1], end, sides[2], sides[3] });
			edges.push_back({ sides[2], end, sides[0], sides[1] });
			edges.push_back({ sides[3], end, sides[0], sides[1] });
		}
		Math::Vec3 middle{ 0.f, 0.f, 0.f };
		for (const auto* end : ends) {
			for (int x = 0; x < 2; ++x) {
				for (int y = 2; y < 4; ++y) {
					middle += corner(*sides[x], *sides[y], *end) * 0.125f;
				}
			}
		}
		std::vector<Plane> planes;
		for (const auto& edge : edges) {
			if ((Math::dot(edge.a->normal, travel) > 0.f) == (Math::dot(edge.b->normal, travel) > 0.f)) {
				continue;
			}
			const auto p0 = corner(*edge.a, *edge.b, *edge.from);
			const auto p1 = corner(*edge.a, *edge.b, *edge.to);
			auto normal = Math::cross(p1 - p0, travel);
			const float length = Math::length(normal);
			if (length < 1e-6f) {
				continue;
			}
			normal = normal / length;
			if (Math::dot(normal, middle - p0) < 0.f) {
				normal = normal * -1.f;
			}
			Plane plane;
			plane.normal = normal;
			plane.distance = -Math::dot(normal, p0);
			planes.push_back(plane);
		}
		return planes;
	}
}
