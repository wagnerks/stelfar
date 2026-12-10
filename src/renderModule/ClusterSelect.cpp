#include "ClusterSelect.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "ClusterLodRule.h"
#include "assetsModule/modelModule/BoundingVolume.h"

namespace SFE::Render {
	namespace {
		// The instance's largest stretch: what an error, a radius, is at most in the world.
		float stretchOf(const Math::Mat4& m) {
			return (std::max)({ Math::length(Math::Vec3(m[0])), Math::length(Math::Vec3(m[1])), Math::length(Math::Vec3(m[2])) });
		}

		struct Placed {
			Math::Vec3 centre;
			float radius = 0.f;
		};
		Placed place(const ClusterSphere& s, const ClusterView& view, const float stretch) {
			const Math::Vec4 centre = view.model * Math::Vec4(s.centre[0], s.centre[1], s.centre[2], 1.f);
			return { Math::Vec3(centre), s.radius * stretch };
		}

		float pixels(const float error, const ClusterSphere& sphere, const ClusterView& view, const float stretch) {
			if (error <= 0.f || error >= ClusterMesh::kNever) {
				return error <= 0.f ? 0.f : ClusterMesh::kNever;
			}
			const Placed at = place(sphere, view, stretch);
			const float depth = Math::dot(at.centre - view.eye, view.forward) - at.radius;
			return ClusterLodRule::sfeClusterPixels(error * stretch, depth, view.pixelsPerUnit, view.perspective ? 1u : 0u, view.nearPlane);
		}

		bool outside(const ClusterSphere& sphere, const ClusterView& view, const float stretch) {
			if (!view.frustum) {
				return false;
			}
			const Placed at = place(sphere, view, stretch);
			for (const auto face : FrustumModule::kFrustumFaces) {
				if ((view.frustum->*face).getSignedDistanceToPlan(at.centre) < -at.radius) {
					return true;
				}
			}
			return false;
		}

		float selfPixels(const ClusterMesh& c, const Cluster& cluster, const ClusterView& view, const float stretch) {
			if (cluster.self == ClusterMesh::kNoGroup) {
				return 0.f;
			}
			const ClusterGroup& group = c.groups[cluster.self];
			return pixels(group.error, group.lodBounds, view, stretch);
		}

		float parentPixels(const ClusterMesh& c, const Cluster& cluster, const ClusterView& view, const float stretch) {
			if (cluster.parent == ClusterMesh::kNoGroup) {
				return ClusterMesh::kNever;
			}
			const ClusterGroup& group = c.groups[cluster.parent];
			return pixels(group.error, group.lodBounds, view, stretch);
		}

		bool drawn(const ClusterMesh& c, const uint32_t id, const ClusterView& view, const float stretch) {
			const Cluster& cluster = c.clusters[id];
			return ClusterLodRule::sfeClusterDrawn(selfPixels(c, cluster, view, stretch), parentPixels(c, cluster, view, stretch), view.threshold)
				&& !outside(cluster.bounds, view, stretch);
		}
	}

	float clusterGroupPixels(const ClusterMesh& clusters, const uint32_t group, const ClusterView& view) {
		if (group == ClusterMesh::kNoGroup) {
			return 0.f;
		}
		const ClusterGroup& g = clusters.groups[group];
		return pixels(g.error, g.lodBounds, view, stretchOf(view.model));
	}

	std::vector<uint32_t> selectClusters(const ClusterMesh& clusters, const ClusterView& view) {
		std::vector<uint32_t> out;
		if (!clusters) {
			return out;
		}
		const float stretch = stretchOf(view.model);
		for (uint32_t i = 0; i < clusters.clusters.size(); ++i) {
			if (drawn(clusters, i, view, stretch)) {
				out.push_back(i);
			}
		}
		return out;
	}

	std::vector<uint32_t> walkClusters(const ClusterMesh& clusters, const ClusterView& view) {
		std::vector<uint32_t> out;
		if (!clusters) {
			return out;
		}
		const float stretch = stretchOf(view.model);
		std::vector<uint32_t> stack{ 0 };
		while (!stack.empty()) {
			const ClusterNode& node = clusters.nodes[stack.back()];
			stack.pop_back();
			if (outside(node.bounds, view, stretch)
				|| !ClusterLodRule::sfeClusterNodeNeeded(pixels(node.parentError, node.lodBounds, view, stretch), view.threshold)) {
				continue;
			}
			for (uint32_t k = node.first; k < node.first + node.count; ++k) {
				if (!node.leaf) {
					stack.push_back(k);
				}
				else if (drawn(clusters, k, view, stretch)) {
					out.push_back(k);
				}
			}
		}
		std::sort(out.begin(), out.end());
		return out;
	}
}
