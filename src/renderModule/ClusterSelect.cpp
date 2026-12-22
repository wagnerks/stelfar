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

		// A bone of the copy's pose, the mesh's rest space to the posed one: the identity for a vertex no bone moves.
		Math::Mat4 boneOf(const ClusterView& view, const uint32_t bone) {
			return bone == ClusterMesh::kNoBone || bone >= view.pose->size() ? Math::Mat4{ 1.f } : (*view.pose)[bone];
		}
		bool posed(const ClusterMesh& c, const ClusterView& view) {
			return view.pose && c.skinned;
		}

		// Where a sphere of the mesh is seen from the eye for its detail: its nearest point's depth, and the most a unit of
		// it is stretched -- placed by the copy, and for a skinned one where the nearest of the bones of `bones` carries it,
		// stretched by the most stretched of them (cluster_walk.cs's sfeClusterPosedPixels).
		struct Seen {
			float depth = 0.f;
			float stretch = 1.f;
		};
		Seen seen(const ClusterMesh& c, const ClusterSphere& s, const ClusterBones& bones, const ClusterView& view, const float stretch) {
			const Math::Vec4 rest(s.centre[0], s.centre[1], s.centre[2], 1.f);
			if (!posed(c, view)) {
				const Math::Vec3 centre(view.model * rest);
				return { Math::length(centre - view.eye) - s.radius * stretch, stretch };
			}
			Seen out{ ClusterMesh::kNever, stretch };
			for (uint32_t k = 0; k < bones.count; ++k) {
				const Math::Mat4 bone = boneOf(view, c.bones[bones.first + k]);
				const float by = stretch * stretchOf(bone);
				const Math::Vec3 centre(view.model * (bone * rest));
				out.depth = (std::min)(out.depth, Math::length(centre - view.eye) - s.radius * by);
				out.stretch = (std::max)(out.stretch, by);
			}
			return out;
		}

		// A sphere round where a sphere of the mesh lies in the world, for culling: placed by the copy, and for a skinned one
		// round every place the bones of `bones` carry it, and as far again as those places spread (sfeClusterPosedSphere).
		Placed place(const ClusterMesh& c, const ClusterSphere& s, const ClusterBones& bones, const ClusterView& view, const float stretch) {
			const Math::Vec4 rest(s.centre[0], s.centre[1], s.centre[2], 1.f);
			if (!posed(c, view) || bones.count == 0) {
				return { Math::Vec3(view.model * rest), s.radius * stretch };
			}
			Math::Vec3 sum{ 0.f };
			for (uint32_t k = 0; k < bones.count; ++k) {
				sum += Math::Vec3(view.model * (boneOf(view, c.bones[bones.first + k]) * rest));
			}
			const Math::Vec3 mean = sum / static_cast<float>(bones.count);
			float reach = 0.f;
			float spread = 0.f;
			for (uint32_t k = 0; k < bones.count; ++k) {
				const Math::Mat4 bone = boneOf(view, c.bones[bones.first + k]);
				const float apart = Math::length(Math::Vec3(view.model * (bone * rest)) - mean);
				spread = (std::max)(spread, apart);
				reach = (std::max)(reach, apart + s.radius * stretch * stretchOf(bone));
			}
			return { mean, reach + spread };
		}

		float pixels(const float error, const ClusterMesh& c, const ClusterSphere& sphere, const ClusterBones& bones, const ClusterView& view,
			const float stretch) {
			if (error <= 0.f || error >= ClusterMesh::kNever) {
				return error <= 0.f ? 0.f : ClusterMesh::kNever;
			}
			const Seen at = seen(c, sphere, bones, view, stretch);
			return ClusterLodRule::sfeClusterViewPixels(error * at.stretch, at.depth, view.pixelsPerUnit, view.nearPlane, view.bias,
				view.texelsPerMetre);
		}

		bool outside(const ClusterMesh& c, const ClusterSphere& sphere, const ClusterBones& bones, const ClusterView& view, const float stretch) {
			if (!view.frustum) {
				return false;
			}
			const Placed at = place(c, sphere, bones, view, stretch);
			for (const auto face : FrustumModule::kFrustumFaces) {
				if ((view.frustum->*face).getSignedDistanceToPlan(at.centre) < -at.radius) {
					return true;
				}
			}
			return false;
		}

		// A group's error and what it has lost as pixels: none for no group as the group a cluster was made by, kNever for
		// none as the one that replaces it.
		struct Shown {
			float error = 0.f;
			float lost = 0.f;
		};
		Shown shown(const ClusterMesh& c, const uint32_t group, const bool replacing, const ClusterView& view, const float stretch) {
			if (group == ClusterMesh::kNoGroup) {
				return replacing ? Shown{ ClusterMesh::kNever, ClusterMesh::kNever } : Shown{};
			}
			const ClusterGroup& g = c.groups[group];
			return { pixels(g.error, c, g.lodBounds, g.bones, view, stretch), pixels(g.lost, c, g.lodBounds, g.bones, view, stretch) };
		}

		bool drawn(const ClusterMesh& c, const uint32_t id, const ClusterView& view, const float stretch) {
			const Cluster& cluster = c.clusters[id];
			const Shown self = shown(c, cluster.self, false, view, stretch);
			const Shown parent = shown(c, cluster.parent, true, view, stretch);
			return ClusterLodRule::sfeClusterDrawn(self.error, self.lost, parent.error, parent.lost, view.threshold, view.lostThreshold)
				&& !outside(c, cluster.bounds, cluster.bones, view, stretch);
		}
	}

	Math::Vec4 clusterWorldSphere(const ClusterMesh& clusters, const uint32_t cluster, const ClusterView& view) {
		const Cluster& c = clusters.clusters[cluster];
		const Placed at = place(clusters, c.bounds, c.bones, view, stretchOf(view.model));
		return { at.centre[0], at.centre[1], at.centre[2], at.radius };
	}

	Math::Vec4 clusterNodeWorldSphere(const ClusterMesh& clusters, const uint32_t node, const ClusterView& view) {
		const ClusterNode& n = clusters.nodes[node];
		const Placed at = place(clusters, n.bounds, n.bones, view, stretchOf(view.model));
		return { at.centre[0], at.centre[1], at.centre[2], at.radius };
	}

	float clusterGroupPixels(const ClusterMesh& clusters, const uint32_t group, const ClusterView& view) {
		if (group == ClusterMesh::kNoGroup) {
			return 0.f;
		}
		const ClusterGroup& g = clusters.groups[group];
		return pixels(g.error, clusters, g.lodBounds, g.bones, view, stretchOf(view.model));
	}

	float clusterGroupLostPixels(const ClusterMesh& clusters, const uint32_t group, const ClusterView& view) {
		if (group == ClusterMesh::kNoGroup) {
			return 0.f;
		}
		const ClusterGroup& g = clusters.groups[group];
		return pixels(g.lost, clusters, g.lodBounds, g.bones, view, stretchOf(view.model));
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
			if (outside(clusters, node.bounds, node.bones, view, stretch)
				|| !ClusterLodRule::sfeClusterNodeNeeded(pixels(node.parentError, clusters, node.lodBounds, node.lodBones, view, stretch),
					pixels(node.parentLost, clusters, node.lodBounds, node.lodBones, view, stretch), view.threshold, view.lostThreshold)) {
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
