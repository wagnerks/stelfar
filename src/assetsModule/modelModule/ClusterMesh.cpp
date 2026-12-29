#include "ClusterMesh.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#include "core/BinaryCache.h"
#include "core/ContentHash.h"

namespace SFE {
	namespace {
		// "SFCM": what the start of a clustered mesh's cache file says it is.
		constexpr uint32_t kMagic = 0x4D434653u;
		// How much a sphere may fall short of holding another and still count as holding it, of its radius: the spare
		// buildClusterMesh gives (kSpare) and then some, against rounding.
		constexpr float kHoldSlack = 1e-4f;

		using Hasher = ContentHash;

		uint64_t checkOf(const ClusterMesh& c) {
			Hasher h;
			h.value(static_cast<uint32_t>(c.kind));
			h.bytes(c.why.data(), c.why.size());
			h.value(static_cast<uint32_t>(c.oneSided));
			h.value(static_cast<uint32_t>(c.skinned));
			h.value(c.stats);
			h.vector(c.clusters);
			h.vector(c.groups);
			h.vector(c.members);
			h.vector(c.outputs);
			h.vector(c.nodes);
			h.vector(c.vertices);
			h.vector(c.triangles);
			h.vector(c.bones);
			return h.result();
		}

		bool finite(const ClusterSphere& s) {
			return std::isfinite(s.centre[0]) && std::isfinite(s.centre[1]) && std::isfinite(s.centre[2]) && std::isfinite(s.radius) && s.radius >= 0.f;
		}

		// Whether `outer` holds `inner` whole, but for the slack.
		bool holds(const ClusterSphere& outer, const ClusterSphere& inner) {
			const float d[3] = { outer.centre[0] - inner.centre[0], outer.centre[1] - inner.centre[1], outer.centre[2] - inner.centre[2] };
			const float distance = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
			return distance + inner.radius <= outer.radius * (1.f + kHoldSlack) + 1e-6f;
		}

		// Whether a run of a skinned mesh's bones lies inside them, sorted, each bone once.
		bool runFits(const ClusterMesh& c, const ClusterBones& run) {
			if (uint64_t{ run.first } + run.count > c.bones.size()) {
				return false;
			}
			for (uint32_t k = 1; k < run.count; ++k) {
				if (!(c.bones[run.first + k - 1] < c.bones[run.first + k])) {
					return false;
				}
			}
			return true;
		}

		// Whether every bone of `inner` is in `outer` (both runs that fit).
		bool runHolds(const ClusterMesh& c, const ClusterBones& outer, const ClusterBones& inner) {
			return std::includes(c.bones.begin() + outer.first, c.bones.begin() + outer.first + outer.count, c.bones.begin() + inner.first,
				c.bones.begin() + inner.first + inner.count);
		}
	}

	bool validateClusterMesh(const ClusterMesh& c, const size_t sourceVertices, std::string* why) {
		const auto fail = [&](std::string text) {
			if (why) {
				*why = std::move(text);
			}
			return false;
		};
		const bool empty = c.clusters.empty() && c.groups.empty() && c.members.empty() && c.outputs.empty() && c.nodes.empty()
			&& c.vertices.empty() && c.triangles.empty();
		if (c.kind != ClusterMeshKind::Clustered) {
			return empty ? true : fail("a mesh drawn whole holds clusters");
		}
		if (c.clusters.empty() || c.nodes.empty() || c.groups.empty()) {
			return fail("a clustered mesh without clusters, groups or nodes");
		}
		const size_t clusterCount = c.clusters.size();
		const size_t groupCount = c.groups.size();
		const auto none = ClusterMesh::kNoGroup;

		for (size_t i = 0; i < clusterCount; ++i) {
			const Cluster& cl = c.clusters[i];
			const std::string at = "cluster " + std::to_string(i);
			if (cl.vertexCount == 0 || cl.vertexCount > 256 || uint64_t{ cl.firstVertex } + cl.vertexCount > c.vertices.size()) {
				return fail(at + ": its vertices are out of range");
			}
			if (cl.triangleCount == 0 || (uint64_t{ cl.firstTriangle } + cl.triangleCount) * 3 > c.triangles.size()) {
				return fail(at + ": its triangles are out of range");
			}
			for (uint32_t k = 0; k < cl.vertexCount; ++k) {
				if (c.vertices[cl.firstVertex + k] >= sourceVertices) {
					return fail(at + ": a vertex past the mesh's");
				}
			}
			for (uint64_t k = uint64_t{ cl.firstTriangle } * 3; k < (uint64_t{ cl.firstTriangle } + cl.triangleCount) * 3; ++k) {
				if (c.triangles[k] >= cl.vertexCount) {
					return fail(at + ": a corner past its vertices");
				}
			}
			if ((cl.self != none && cl.self >= groupCount) || (cl.parent != none && cl.parent >= groupCount)) {
				return fail(at + ": a group past the groups");
			}
			if ((cl.self == none) != (cl.level == 0)) {
				return fail(at + ": its level says otherwise than its group");
			}
			if (!finite(cl.bounds) || !std::isfinite(cl.coneCutoff)) {
				return fail(at + ": its bounds are not finite");
			}
			for (int a = 0; a < 3; ++a) {
				if (!(cl.boxMin[a] <= cl.boxMax[a])) {
					return fail(at + ": its box is turned inside out");
				}
			}
		}

		std::vector<uint8_t> asMember(clusterCount, 0);
		std::vector<uint8_t> asOutput(clusterCount, 0);
		for (size_t g = 0; g < groupCount; ++g) {
			const ClusterGroup& group = c.groups[g];
			const std::string at = "group " + std::to_string(g);
			// No outputs: a group that took the last of its pieces out of the mesh (ClusterGroup).
			if (group.memberCount == 0 || uint64_t{ group.firstMember } + group.memberCount > c.members.size()
				|| uint64_t{ group.firstOutput } + group.outputCount > c.outputs.size()) {
				return fail(at + ": its members or outputs are out of range");
			}
			if (!finite(group.lodBounds) || !std::isfinite(group.error) || group.error < 0.f
				|| group.error < group.geometric || group.error < group.appearance) {
				return fail(at + ": its error is not the most of its parts");
			}
			if (!std::isfinite(group.lost) || group.lost < 0.f) {
				return fail(at + ": what it has lost is not finite");
			}
			for (uint32_t k = 0; k < group.memberCount; ++k) {
				const uint32_t m = c.members[group.firstMember + k];
				if (m >= clusterCount || c.clusters[m].parent != g) {
					return fail(at + ": a member it does not replace");
				}
				++asMember[m];
				const Cluster& member = c.clusters[m];
				const float below = member.self == none ? 0.f : c.groups[member.self].error;
				const float lostBelow = member.self == none ? 0.f : c.groups[member.self].lost;
				const ClusterSphere& sphere = member.self == none ? member.bounds : c.groups[member.self].lodBounds;
				if (below > group.error) {
					return fail(at + ": errs less than a group under it");
				}
				if (lostBelow > group.lost) {
					return fail(at + ": has lost less than a group under it");
				}
				if (!holds(group.lodBounds, sphere)) {
					return fail(at + ": its sphere does not hold a member's own");
				}
			}
			for (uint32_t k = 0; k < group.outputCount; ++k) {
				const uint32_t o = c.outputs[group.firstOutput + k];
				if (o >= clusterCount || c.clusters[o].self != g) {
					return fail(at + ": an output it did not make");
				}
				++asOutput[o];
			}
		}
		for (size_t i = 0; i < clusterCount; ++i) {
			const Cluster& cl = c.clusters[i];
			if (asMember[i] != (cl.parent != none ? 1 : 0) || asOutput[i] != (cl.self != none ? 1 : 0)) {
				return fail("cluster " + std::to_string(i) + ": not in one group as member and one as output");
			}
		}

		// The walk: every node's children after it, so it holds no loop, and every cluster in one leaf.
		std::vector<uint8_t> inLeaf(clusterCount, 0);
		for (size_t n = 0; n < c.nodes.size(); ++n) {
			const ClusterNode& node = c.nodes[n];
			const std::string at = "node " + std::to_string(n);
			if (!finite(node.bounds) || !finite(node.lodBounds) || !(node.parentError >= 0.f) || !(node.parentLost >= 0.f)) {
				return fail(at + ": its spheres or error are not finite");
			}
			if (node.leaf) {
				if (node.count == 0 || uint64_t{ node.first } + node.count > clusterCount) {
					return fail(at + ": its clusters are out of range");
				}
				for (uint32_t k = node.first; k < node.first + node.count; ++k) {
					++inLeaf[k];
					const Cluster& cl = c.clusters[k];
					if (!holds(node.bounds, cl.bounds)) {
						return fail(at + ": does not hold a cluster's bounds");
					}
					const float parentError = cl.parent == none ? ClusterMesh::kNever : c.groups[cl.parent].error;
					const float parentLost = cl.parent == none ? ClusterMesh::kNever : c.groups[cl.parent].lost;
					if (parentError > node.parentError || parentLost > node.parentLost
						|| (cl.parent != none && !holds(node.lodBounds, c.groups[cl.parent].lodBounds))) {
						return fail(at + ": does not hold a cluster's replacement");
					}
				}
				continue;
			}
			if (node.count == 0 || node.first <= n || uint64_t{ node.first } + node.count > c.nodes.size()) {
				return fail(at + ": its children are out of range");
			}
			for (uint32_t k = node.first; k < node.first + node.count; ++k) {
				const ClusterNode& child = c.nodes[k];
				if (!holds(node.bounds, child.bounds) || !holds(node.lodBounds, child.lodBounds) || child.parentError > node.parentError
					|| child.parentLost > node.parentLost) {
					return fail(at + ": does not hold a child");
				}
			}
		}
		for (size_t i = 0; i < clusterCount; ++i) {
			if (inLeaf[i] != 1) {
				return fail("cluster " + std::to_string(i) + ": not in one leaf");
			}
		}

		// A skinned mesh's bones: a group's holding what it was made of, a node's what is below it, so no posed sphere is
		// nearer than one above it (ClusterMesh's "A skinned mesh"). A rigid mesh names none.
		if (!c.skinned) {
			const auto none = [](const ClusterBones& run) { return run.count == 0; };
			const bool named = !c.bones.empty() || !std::all_of(c.clusters.begin(), c.clusters.end(), [&](const Cluster& cl) { return none(cl.bones); })
				|| !std::all_of(c.groups.begin(), c.groups.end(), [&](const ClusterGroup& g) { return none(g.bones); })
				|| !std::all_of(c.nodes.begin(), c.nodes.end(), [&](const ClusterNode& n) { return none(n.bones) && none(n.lodBones); });
			return named ? fail("a rigid mesh names bones") : true;
		}
		for (size_t i = 0; i < clusterCount; ++i) {
			if (!runFits(c, c.clusters[i].bones) || c.clusters[i].bones.count == 0) {
				return fail("cluster " + std::to_string(i) + ": its bones are out of range");
			}
		}
		for (size_t g = 0; g < groupCount; ++g) {
			const ClusterGroup& group = c.groups[g];
			if (!runFits(c, group.bones)) {
				return fail("group " + std::to_string(g) + ": its bones are out of range");
			}
			for (uint32_t k = 0; k < group.memberCount; ++k) {
				const Cluster& member = c.clusters[c.members[group.firstMember + k]];
				if (!runHolds(c, group.bones, member.bones) || (member.self != none && !runHolds(c, group.bones, c.groups[member.self].bones))) {
					return fail("group " + std::to_string(g) + ": its bones do not hold a member's");
				}
			}
		}
		for (size_t n = 0; n < c.nodes.size(); ++n) {
			const ClusterNode& node = c.nodes[n];
			const std::string at = "node " + std::to_string(n);
			if (!runFits(c, node.bones) || !runFits(c, node.lodBones)) {
				return fail(at + ": its bones are out of range");
			}
			for (uint32_t k = node.first; k < node.first + node.count; ++k) {
				if (node.leaf) {
					const Cluster& cl = c.clusters[k];
					if (!runHolds(c, node.bones, cl.bones) || (cl.parent != none && !runHolds(c, node.lodBones, c.groups[cl.parent].bones))) {
						return fail(at + ": its bones do not hold a cluster's");
					}
				}
				else if (!runHolds(c, node.bones, c.nodes[k].bones) || !runHolds(c, node.lodBones, c.nodes[k].lodBones)) {
					return fail(at + ": its bones do not hold a child's");
				}
			}
		}
		return true;
	}

	uint64_t clusterMeshKey(const Mesh<Vertex3D>& mesh, const ClusterMeshOptions& options) {
		const auto meshVertices = mesh.vertices.read();
		Hasher h;
		h.value(ClusterMesh::kVersion);
		h.value(options.maxTriangles);
		h.value(options.maxVertices);
		h.value(options.groupSize);
		h.value(options.minTriangles);
		h.vector(options.kept);
		h.value(static_cast<uint32_t>(mesh.oneSided));
		h.vector(mesh.indices);
		h.value(mesh.vertices.size());
		// A vertex's fields one by one, each of whole floats and ints: no byte of padding keys it by chance.
		for (const auto& v : meshVertices) {
			h.value(v.position);
			h.value(v.texCoords);
			h.value(v.normal);
			h.value(v.boneIDs);
			h.value(v.weights);
		}
		return h.result();
	}

	std::string clusterMeshFile(const uint64_t key) {
		return BinaryCache::path("clusters", key);
	}

	bool writeClusterMesh(const std::string& path, const uint64_t key, const ClusterMesh& c) {
		BinaryCache::Writer out(path);
		out.value(kMagic);
		out.value(ClusterMesh::kVersion);
		out.value(key);
		out.value(static_cast<uint32_t>(c.kind));
		out.text(c.why);
		out.value(static_cast<uint32_t>(c.oneSided));
		out.value(static_cast<uint32_t>(c.skinned));
		out.value(c.stats);
		out.vector(c.clusters);
		out.vector(c.groups);
		out.vector(c.members);
		out.vector(c.outputs);
		out.vector(c.nodes);
		out.vector(c.vertices);
		out.vector(c.triangles);
		out.vector(c.bones);
		out.value(checkOf(c));
		return out.commit();
	}

	bool readClusterMesh(const std::string& path, const uint64_t key, const size_t sourceVertices, ClusterMesh& c) {
		BinaryCache::Reader in(path);
		uint32_t magic = 0;
		uint32_t version = 0;
		uint64_t storedKey = 0;
		in.value(magic);
		in.value(version);
		in.value(storedKey);
		if (!in || magic != kMagic || version != ClusterMesh::kVersion || storedKey != key) {
			return false;
		}
		uint32_t kind = 0;
		uint32_t oneSided = 0;
		uint32_t skinned = 0;
		in.value(kind);
		in.text(c.why);
		in.value(oneSided);
		in.value(skinned);
		in.value(c.stats);
		in.vector(c.clusters);
		in.vector(c.groups);
		in.vector(c.members);
		in.vector(c.outputs);
		in.vector(c.nodes);
		in.vector(c.vertices);
		in.vector(c.triangles);
		in.vector(c.bones);
		uint64_t check = 0;
		in.value(check);
		if (!in || kind > static_cast<uint32_t>(ClusterMeshKind::Invalid)) {
			return false;
		}
		c.kind = static_cast<ClusterMeshKind>(kind);
		c.oneSided = oneSided != 0;
		c.skinned = skinned != 0;
		return check == checkOf(c) && validateClusterMesh(c, sourceVertices);
	}

	ClusterMesh clusterMeshOf(const Mesh<Vertex3D>& mesh, const ClusterMeshOptions& options) {
		// A mesh too small to cut, known from its count alone, is not worth a file.
		if (mesh.indices.size() / 3 < options.minTriangles) {
			return buildClusterMesh(mesh, options);
		}
		const uint64_t key = clusterMeshKey(mesh, options);
		const std::string path = clusterMeshFile(key);
		ClusterMesh read;
		if (readClusterMesh(path, key, mesh.vertices.size(), read)) {
			return read;
		}
		ClusterMesh made = buildClusterMesh(mesh, options);
		// What is wrong with a mesh is found again at once; the rest is kept, a mesh that does not simplify included.
		if (made.kind != ClusterMeshKind::Invalid) {
			writeClusterMesh(path, key, made);
		}
		return made;
	}
}
