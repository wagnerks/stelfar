#include "ClusterMesh.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <meshoptimizer.h>

#include "MeshLod.h"
#include "multithreading/Tasks.h"

namespace SFE {
	namespace {
		using Indices = std::vector<unsigned int>;

		// A group aims for this share of its triangles: each round about halves the mesh, so a view a step further off draws
		// the next round's clusters, each about as many pixels across as the last.
		constexpr float kHalf = 0.5f;
		// Simplified to more than this share of its triangles, a group is stuck: what it would make is hardly any coarser
		// for a step up the graph. Its clusters are tried again in the next round, grouped with others round them.
		constexpr float kStuckAbove = 0.85f;
		// A round that makes fewer new triangles than this share of those stuck in it ends the graph: what is left would
		// spend round after round on a few groups while most of the mesh waits stuck.
		constexpr float kGoOnAbove = 1.f / 3.f;
		// No mesh needs more rounds: each halves it, and 2^40 triangles is no mesh.
		constexpr uint32_t kMostRounds = 40;
		// The clusters of a one-sided mesh are cut keeping their normals near each other, so more of them are wholly seen
		// from behind and culled by their cone.
		constexpr float kConeWeight = 0.25f;
		// How much larger than its neighbours a cluster may grow to hold a piece that would otherwise be left as a cluster
		// of its own (meshopt_buildMeshletsFlex).
		constexpr float kSplitFactor = 2.f;
		// Children of a node of the walk.
		constexpr size_t kBranch = 4;
		// A sphere made to hold others holds them with this much to spare, its radius's share: the views measure a group and
		// the groups under it each by its own sphere, moved into the world by its own sums, and the spare keeps the one
		// holding the others nearer the eye however those sums round.
		constexpr float kSpare = 1e-5f;

		// A cluster while the graph is made.
		struct Piece {
			Indices indices; // three a triangle, the mesh's vertex ids
			ClusterSphere bounds;
			// Its own group's lodBounds and errors; for a cluster of the mesh as it is, its own bounds and none.
			ClusterSphere self;
			float selfError = 0.f;
			float selfGeometric = 0.f;
			float selfAppearance = 0.f;
			uint32_t selfGroup = ClusterMesh::kNoGroup;
			uint32_t parentGroup = ClusterMesh::kNoGroup;
			uint32_t level = 0;
		};

		// What a group's simplification made.
		struct Simplified {
			bool stuck = true;
			ClusterSphere lodBounds;
			float error = 0.f;
			float geometric = 0.f;
			float appearance = 0.f;
			std::vector<Indices> outputs;
		};

		float distance3(const float* a, const float* b) {
			const float d[3] = { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
			return std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
		}

		// The mesh's positions, three floats a vertex, each -0 made +0: meshoptimizer tells places apart by their bits, and
		// a mirrored part's -0 is the very place of the +0 beside it. Every place, seam and border the graph is made by is
		// found on these, by meshoptimizer and by this file alike.
		struct Positions {
			static constexpr size_t kStride = sizeof(float) * 3;
			std::vector<float> xyz;
			const float* data() const { return xyz.data(); }
			size_t count() const { return xyz.size() / 3; }
			const float* at(const unsigned int v) const { return &xyz[size_t{ v } * 3]; }
		};

		Positions positionsOf(const Mesh<Vertex3D>& mesh) {
			Positions out;
			out.xyz.resize(mesh.vertices.size() * 3);
			for (size_t v = 0; v < mesh.vertices.size(); ++v) {
				for (int a = 0; a < 3; ++a) {
					// By its bits, so no fast arithmetic folds it away.
					uint32_t bits = 0;
					std::memcpy(&bits, &mesh.vertices[v].position[a], sizeof(bits));
					bits = (bits & 0x7fffffffu) == 0 ? 0u : bits;
					std::memcpy(&out.xyz[v * 3 + a], &bits, sizeof(bits));
				}
			}
			return out;
		}

		// The smallest sphere meshoptimizer finds round the spheres, grown to hold each of them whole and a little more.
		ClusterSphere enclose(const std::vector<ClusterSphere>& spheres) {
			ClusterSphere out;
			if (spheres.empty()) {
				return out;
			}
			const meshopt_Bounds b = meshopt_computeSphereBounds(&spheres[0].centre[0], spheres.size(), sizeof(ClusterSphere),
				&spheres[0].radius, sizeof(ClusterSphere));
			for (int a = 0; a < 3; ++a) {
				out.centre[a] = b.center[a];
			}
			float radius = b.radius;
			for (const auto& s : spheres) {
				radius = (std::max)(radius, distance3(out.centre, s.centre) + s.radius);
			}
			out.radius = radius * (1.f + kSpare) + std::numeric_limits<float>::min();
			return out;
		}

		ClusterSphere boundsOf(const Positions& positions, const Indices& indices) {
			const meshopt_Bounds b = meshopt_computeClusterBounds(indices.data(), indices.size(), positions.data(), positions.count(),
				Positions::kStride);
			ClusterSphere out;
			for (int a = 0; a < 3; ++a) {
				out.centre[a] = b.center[a];
			}
			out.radius = b.radius;
			return out;
		}

		// For each vertex one vertex id of those at its place, the same for all of them: the place's own id. The copies
		// a seam keeps apart -- the same corner with two texture coordinates, or two normals at a hard edge -- are one
		// place, and it is places that touch, are shared by groups and lie on a border.
		std::vector<unsigned int> placesOf(const Positions& positions) {
			const size_t count = positions.count();
			std::vector<unsigned int> compact(count);
			const meshopt_Stream position{ positions.data(), Positions::kStride, Positions::kStride };
			meshopt_generateVertexRemapMulti(compact.data(), nullptr, count, count, &position, 1);
			std::vector<unsigned int> first(count, UINT32_MAX);
			std::vector<unsigned int> place(count);
			for (unsigned int v = 0; v < count; ++v) {
				auto& at = first[compact[v]];
				if (at == UINT32_MAX) {
					at = v;
				}
				place[v] = at;
			}
			return place;
		}

		// The edges of the mesh's open border, by place: an edge walked once, twice the same way, or more than twice.
		std::vector<std::pair<unsigned int, unsigned int>> openBorder(const Indices& indices, const std::vector<unsigned int>& place) {
			struct Edge {
				uint64_t key; // the lower place high, the higher low
				int way;      // +1 walked from the lower, -1 from the higher
			};
			std::vector<Edge> edges;
			edges.reserve(indices.size());
			for (size_t t = 0; t < indices.size(); t += 3) {
				for (int k = 0; k < 3; ++k) {
					const unsigned int a = place[indices[t + k]];
					const unsigned int b = place[indices[t + (k + 1) % 3]];
					edges.push_back({ (uint64_t{ (std::min)(a, b) } << 32) | (std::max)(a, b), a < b ? 1 : -1 });
				}
			}
			std::sort(edges.begin(), edges.end(), [](const Edge& x, const Edge& y) { return x.key < y.key; });
			std::vector<std::pair<unsigned int, unsigned int>> border;
			for (size_t i = 0; i < edges.size();) {
				size_t j = i;
				int ways = 0;
				while (j < edges.size() && edges[j].key == edges[i].key) {
					ways += edges[j++].way;
				}
				if (j - i != 2 || ways != 0) {
					border.emplace_back(static_cast<unsigned int>(edges[i].key >> 32), static_cast<unsigned int>(edges[i].key & 0xffffffffu));
				}
				i = j;
			}
			return border;
		}

		// The triangles cut into clusters near each other and in one piece where they can be, each its triangles as the
		// mesh's vertex ids, in the order the GPU takes best.
		std::vector<Indices> cut(const Positions& positions, const Indices& indices, const ClusterMeshOptions& options, const bool cones) {
			const size_t least = (std::max)(size_t{ 4 }, static_cast<size_t>(options.maxTriangles / 3) & ~size_t{ 3 });
			const size_t bound = meshopt_buildMeshletsBound(indices.size(), options.maxVertices, least);
			std::vector<meshopt_Meshlet> meshlets(bound);
			std::vector<unsigned int> meshletVertices(bound * options.maxVertices);
			std::vector<unsigned char> meshletTriangles(bound * options.maxTriangles * 3);
			meshlets.resize(meshopt_buildMeshletsFlex(meshlets.data(), meshletVertices.data(), meshletTriangles.data(), indices.data(),
				indices.size(), positions.data(), positions.count(), Positions::kStride, options.maxVertices, least,
				options.maxTriangles, cones ? kConeWeight : 0.f, kSplitFactor));
			std::vector<Indices> out(meshlets.size());
			for (size_t i = 0; i < meshlets.size(); ++i) {
				const auto& m = meshlets[i];
				meshopt_optimizeMeshlet(&meshletVertices[m.vertex_offset], &meshletTriangles[m.triangle_offset], m.triangle_count, m.vertex_count);
				out[i].resize(size_t{ m.triangle_count } * 3);
				for (size_t k = 0; k < out[i].size(); ++k) {
					out[i][k] = meshletVertices[m.vertex_offset + meshletTriangles[m.triangle_offset + k]];
				}
			}
			return out;
		}

		// The clusters waiting, `pending`, put in groups of about `size` that share vertices or lie near each other.
		std::vector<std::vector<uint32_t>> partition(const Positions& positions, const std::vector<Piece>& pieces,
			const std::vector<uint32_t>& pending, const std::vector<unsigned int>& place, const uint32_t size) {
			std::vector<unsigned int> indices;
			std::vector<unsigned int> counts(pending.size());
			for (size_t i = 0; i < pending.size(); ++i) {
				const auto& piece = pieces[pending[i]].indices;
				counts[i] = static_cast<unsigned int>(piece.size());
				for (const unsigned int v : piece) {
					indices.push_back(place[v]);
				}
			}
			std::vector<unsigned int> partOf(pending.size());
			const size_t parts = meshopt_partitionClusters(partOf.data(), indices.data(), indices.size(), counts.data(), counts.size(),
				positions.data(), positions.count(), Positions::kStride, size);
			std::vector<std::vector<uint32_t>> out(parts);
			for (size_t i = 0; i < pending.size(); ++i) {
				out[partOf[i]].push_back(pending[i]);
			}
			std::erase_if(out, [](const std::vector<uint32_t>& part) { return part.empty(); });
			return out;
		}

		// The point of triangle abc nearest p, its distance from p (Ericson, Real-Time Collision Detection, 5.1.5).
		float distanceToTriangle(const float* p, const float* a, const float* b, const float* c) {
			const auto sub = [](const float* x, const float* y, float* out) {
				for (int i = 0; i < 3; ++i) {
					out[i] = x[i] - y[i];
				}
			};
			const auto dot = [](const float* x, const float* y) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; };
			float ab[3], ac[3], ap[3];
			sub(b, a, ab);
			sub(c, a, ac);
			sub(p, a, ap);
			const float d1 = dot(ab, ap);
			const float d2 = dot(ac, ap);
			if (d1 <= 0.f && d2 <= 0.f) {
				return distance3(p, a);
			}
			float bp[3];
			sub(p, b, bp);
			const float d3 = dot(ab, bp);
			const float d4 = dot(ac, bp);
			if (d3 >= 0.f && d4 <= d3) {
				return distance3(p, b);
			}
			const auto at = [&](const float s, const float t) {
				const float q[3] = { a[0] + s * ab[0] + t * ac[0], a[1] + s * ab[1] + t * ac[1], a[2] + s * ab[2] + t * ac[2] };
				return distance3(p, q);
			};
			const float vc = d1 * d4 - d3 * d2;
			if (vc <= 0.f && d1 >= 0.f && d3 <= 0.f) {
				return at(d1 / (d1 - d3), 0.f);
			}
			float cp[3];
			sub(p, c, cp);
			const float d5 = dot(ab, cp);
			const float d6 = dot(ac, cp);
			if (d6 >= 0.f && d5 <= d6) {
				return distance3(p, c);
			}
			const float vb = d5 * d2 - d1 * d6;
			if (vb <= 0.f && d2 >= 0.f && d6 <= 0.f) {
				return at(0.f, d2 / (d2 - d6));
			}
			const float va = d3 * d6 - d5 * d4;
			if (va <= 0.f && (d4 - d3) >= 0.f && (d5 - d6) >= 0.f) {
				const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
				const float q[3] = { b[0] + w * (c[0] - b[0]), b[1] + w * (c[1] - b[1]), b[2] + w * (c[2] - b[2]) };
				return distance3(p, q);
			}
			const float denom = va + vb + vc;
			if (!(std::abs(denom) > 0.f)) {
				return (std::min)({ distance3(p, a), distance3(p, b), distance3(p, c) });
			}
			return at(vb / denom, vc / denom);
		}

		// How far the surface moved when `before` was simplified to `after`: the farthest any vertex `before` had and `after`
		// has not lies from what `after` is. The vertices kept lie on it. A dropped vertex is first measured against the
		// triangles of `after` round the vertices it had edges to, where it went; only one that is farther from those than the
		// farthest so far is measured against all of them.
		float strayed(const Positions& positions, const Indices& before, const Indices& after) {
			if (after.empty()) {
				return 0.f;
			}
			std::vector<std::pair<unsigned int, unsigned int>> trianglesOf; // vertex, triangle of `after`
			trianglesOf.reserve(after.size());
			for (size_t t = 0; t < after.size(); t += 3) {
				for (int k = 0; k < 3; ++k) {
					trianglesOf.push_back({ after[t + k], static_cast<unsigned int>(t / 3) });
				}
			}
			std::sort(trianglesOf.begin(), trianglesOf.end());
			std::vector<std::pair<unsigned int, unsigned int>> ring; // vertex, a vertex it had an edge to in `before`
			ring.reserve(before.size() * 2);
			for (size_t t = 0; t < before.size(); t += 3) {
				for (int k = 0; k < 3; ++k) {
					ring.push_back({ before[t + k], before[t + (k + 1) % 3] });
					ring.push_back({ before[t + k], before[t + (k + 2) % 3] });
				}
			}
			std::sort(ring.begin(), ring.end());
			ring.erase(std::unique(ring.begin(), ring.end()), ring.end());

			const auto position = [&](const unsigned int v) { return positions.at(v); };
			const auto distanceTo = [&](const unsigned int v, const unsigned int triangle) {
				const size_t t = size_t{ triangle } * 3;
				return distanceToTriangle(position(v), position(after[t]), position(after[t + 1]), position(after[t + 2]));
			};
			const auto kept = [&](const unsigned int v) {
				const auto it = std::lower_bound(trianglesOf.begin(), trianglesOf.end(), std::make_pair(v, 0u));
				return it != trianglesOf.end() && it->first == v;
			};

			float farthest = 0.f;
			for (size_t i = 0; i < ring.size();) {
				const unsigned int v = ring[i].first;
				size_t end = i;
				while (end < ring.size() && ring[end].first == v) {
					++end;
				}
				if (!kept(v)) {
					float nearest = std::numeric_limits<float>::max();
					for (size_t n = i; n < end; ++n) {
						const unsigned int neighbour = ring[n].second;
						auto it = std::lower_bound(trianglesOf.begin(), trianglesOf.end(), std::make_pair(neighbour, 0u));
						for (; it != trianglesOf.end() && it->first == neighbour; ++it) {
							nearest = (std::min)(nearest, distanceTo(v, it->second));
						}
					}
					if (nearest > farthest) {
						for (unsigned int t = 0; t < after.size() / 3 && nearest > farthest; ++t) {
							nearest = (std::min)(nearest, distanceTo(v, t));
						}
						farthest = (std::max)(farthest, nearest);
					}
				}
				i = end;
			}
			return farthest;
		}

		// One group simplified to about half, its stand-in's sphere and errors grown from its members' own, and cut into
		// clusters again; stuck when it does not get below kStuckAbove of its triangles.
		Simplified simplifyGroup(const Positions& positions, const std::vector<Piece>& pieces, const std::vector<uint32_t>& members,
			const std::vector<unsigned int>& place, const std::vector<uint8_t>& locked, const SimplifyAttributes& attributes,
			const ClusterMeshOptions& options, const bool cones) {
			Simplified out;
			Indices merged;
			for (const uint32_t m : members) {
				merged.insert(merged.end(), pieces[m].indices.begin(), pieces[m].indices.end());
			}
			const size_t target = static_cast<size_t>(static_cast<float>(merged.size() / 3) * kHalf) * 3;
			Indices simplified(merged.size());
			float error = 0.f;
			simplified.resize(meshopt_simplifyWithAttributes(simplified.data(), merged.data(), merged.size(), positions.data(),
				positions.count(), Positions::kStride, attributes.data, attributes.stride, attributes.weights, attributes.count,
				locked.data(), target, std::numeric_limits<float>::max(), meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute, &error));
			// Copies of a vertex a seam keeps apart are told apart by the simplifier, so it may leave a triangle between two
			// of them: it covers nothing, and goes as the mesh's own such triangles went.
			size_t kept = 0;
			for (size_t t = 0; t < simplified.size(); t += 3) {
				const unsigned int a = simplified[t];
				const unsigned int b = simplified[t + 1];
				const unsigned int c = simplified[t + 2];
				if (place[a] != place[b] && place[b] != place[c] && place[a] != place[c]) {
					simplified[kept++] = a;
					simplified[kept++] = b;
					simplified[kept++] = c;
				}
			}
			simplified.resize(kept);
			if (simplified.empty() || static_cast<float>(simplified.size()) > static_cast<float>(merged.size()) * kStuckAbove
				|| !std::isfinite(error)) {
				return out;
			}
			std::vector<ClusterSphere> selves;
			selves.reserve(members.size());
			float geometric = 0.f;
			float appearance = 0.f;
			for (const uint32_t m : members) {
				selves.push_back(pieces[m].self);
				geometric = (std::max)(geometric, pieces[m].selfGeometric);
				appearance = (std::max)(appearance, pieces[m].selfAppearance);
			}
			out.stuck = false;
			out.lodBounds = enclose(selves);
			out.geometric = geometric + strayed(positions, merged, simplified);
			out.appearance = appearance + error;
			out.error = (std::max)(out.geometric, out.appearance);
			out.outputs = cut(positions, simplified, options, cones);
			return out;
		}

		// Clusters that nothing replaces, put in leaves of up to `size` near each other: halves along the longest side of
		// their centres' box until each is small enough.
		void chunk(std::span<uint32_t> ids, const std::vector<Piece>& pieces, const uint32_t size, std::vector<std::vector<uint32_t>>& out) {
			if (ids.size() <= size) {
				out.emplace_back(ids.begin(), ids.end());
				return;
			}
			float lo[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
			float hi[3] = { std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
			for (const uint32_t id : ids) {
				for (int a = 0; a < 3; ++a) {
					lo[a] = (std::min)(lo[a], pieces[id].bounds.centre[a]);
					hi[a] = (std::max)(hi[a], pieces[id].bounds.centre[a]);
				}
			}
			const int axis = (hi[0] - lo[0] >= hi[1] - lo[1] && hi[0] - lo[0] >= hi[2] - lo[2]) ? 0 : (hi[1] - lo[1] >= hi[2] - lo[2] ? 1 : 2);
			const size_t half = ids.size() / 2;
			std::nth_element(ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(half), ids.end(), [&](const uint32_t a, const uint32_t b) {
				return pieces[a].bounds.centre[axis] < pieces[b].bounds.centre[axis] || (pieces[a].bounds.centre[axis] == pieces[b].bounds.centre[axis] && a < b);
			});
			chunk(ids.subspan(0, half), pieces, size, out);
			chunk(ids.subspan(half), pieces, size, out);
		}

		// A leaf of the walk while its tree is made: the clusters a group replaces, or a few roots.
		struct Leaf {
			std::vector<uint32_t> pieces;
			uint32_t tier = 0; // the level of the group that replaces them; roots after every level
			ClusterSphere bounds;
			ClusterSphere lodBounds;
			float parentError = 0.f;
		};

		struct TreeMaker {
			std::vector<Leaf>& leaves;
			std::vector<ClusterNode>& nodes;

			// The node at `slot` made over `ids` (leaves): a leaf's own node for one, else up to kBranch children, each over a
			// run of them along the longest side of their centres' box, made after one another so they lie side by side.
			void fill(const uint32_t slot, std::span<uint32_t> ids) {
				if (ids.size() == 1) {
					const Leaf& leaf = leaves[ids[0]];
					ClusterNode node;
					node.bounds = leaf.bounds;
					node.lodBounds = leaf.lodBounds;
					node.parentError = leaf.parentError;
					node.first = ids[0]; // the leaf's id until the clusters are numbered
					node.leaf = 1;
					nodes[slot] = node;
					return;
				}
				float lo[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
				float hi[3] = { std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
				for (const uint32_t id : ids) {
					for (int a = 0; a < 3; ++a) {
						lo[a] = (std::min)(lo[a], leaves[id].bounds.centre[a]);
						hi[a] = (std::max)(hi[a], leaves[id].bounds.centre[a]);
					}
				}
				const int axis = (hi[0] - lo[0] >= hi[1] - lo[1] && hi[0] - lo[0] >= hi[2] - lo[2]) ? 0 : (hi[1] - lo[1] >= hi[2] - lo[2] ? 1 : 2);
				std::sort(ids.begin(), ids.end(), [&](const uint32_t a, const uint32_t b) {
					return leaves[a].bounds.centre[axis] < leaves[b].bounds.centre[axis] || (leaves[a].bounds.centre[axis] == leaves[b].bounds.centre[axis] && a < b);
				});
				const size_t children = (std::min)(kBranch, ids.size());
				const auto first = static_cast<uint32_t>(nodes.size());
				nodes.resize(nodes.size() + children);
				for (size_t c = 0; c < children; ++c) {
					const size_t from = ids.size() * c / children;
					const size_t to = ids.size() * (c + 1) / children;
					fill(first + static_cast<uint32_t>(c), ids.subspan(from, to - from));
				}
				close(slot, first, static_cast<uint32_t>(children));
			}

			// An inner node at `slot` over its children, its spheres holding theirs.
			void close(const uint32_t slot, const uint32_t first, const uint32_t count) {
				std::vector<ClusterSphere> bounds;
				std::vector<ClusterSphere> lodBounds;
				float parentError = 0.f;
				for (uint32_t c = first; c < first + count; ++c) {
					bounds.push_back(nodes[c].bounds);
					lodBounds.push_back(nodes[c].lodBounds);
					parentError = (std::max)(parentError, nodes[c].parentError);
				}
				ClusterNode node;
				node.bounds = enclose(bounds);
				node.lodBounds = enclose(lodBounds);
				node.parentError = parentError;
				node.first = first;
				node.count = count;
				node.leaf = 0;
				nodes[slot] = node;
			}
		};
	}

	ClusterMesh buildClusterMesh(const Mesh<Vertex3D>& mesh, const ClusterMeshOptions& options) {
		const auto start = std::chrono::steady_clock::now();
		ClusterMesh result;
		result.oneSided = mesh.oneSided;
		const auto finish = [&](const ClusterMeshKind kind, std::string why = {}) {
			result.kind = kind;
			result.why = std::move(why);
			result.stats.buildMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
			return std::move(result);
		};

		if (options.maxTriangles < 4 || options.maxTriangles > 512 || options.maxTriangles % 4 != 0 || options.maxVertices < 3
			|| options.maxVertices > 256 || options.groupSize < 2) {
			return finish(ClusterMeshKind::Invalid, "options out of range: up to 512 triangles a multiple of 4, 3 to 256 vertices, groups of 2 or more");
		}
		if (mesh.indices.size() % 3 != 0) {
			return finish(ClusterMeshKind::Invalid, "the indices are not a whole number of triangles");
		}
		for (size_t i = 0; i < mesh.indices.size(); ++i) {
			if (mesh.indices[i] >= mesh.vertices.size()) {
				return finish(ClusterMeshKind::Invalid, "index " + std::to_string(i) + " is past the vertices");
			}
		}
		for (size_t v = 0; v < mesh.vertices.size(); ++v) {
			const auto& p = mesh.vertices[v].position;
			if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) {
				return finish(ClusterMeshKind::Invalid, "vertex " + std::to_string(v) + " is at no place");
			}
		}
		if (!options.kept.empty() && options.kept.size() != mesh.vertices.size()) {
			return finish(ClusterMeshKind::Invalid, "the kept vertices are not one a vertex of the mesh");
		}
		for (const auto& v : mesh.vertices) {
			for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
				result.skinned = result.skinned || (v.boneIDs[i] >= 0 && v.weights[i] > 0.f);
			}
		}

		// Triangles with two corners at one place cover nothing: left out.
		const Positions positions = positionsOf(mesh);
		const std::vector<unsigned int> place = positions.count() ? placesOf(positions) : std::vector<unsigned int>{};
		Indices indices;
		indices.reserve(mesh.indices.size());
		for (size_t t = 0; t < mesh.indices.size(); t += 3) {
			const unsigned int a = mesh.indices[t];
			const unsigned int b = mesh.indices[t + 1];
			const unsigned int c = mesh.indices[t + 2];
			if (place[a] == place[b] || place[b] == place[c] || place[a] == place[c]) {
				++result.stats.dropped;
				continue;
			}
			indices.insert(indices.end(), { a, b, c });
		}
		result.stats.triangles = static_cast<uint32_t>(indices.size() / 3);
		if (result.stats.triangles < options.minTriangles || result.stats.triangles == 0) {
			return finish(ClusterMeshKind::TooSmall);
		}

		// What stays where it is at every level, by place, so the copies of a vertex a seam keeps apart stay together.
		std::vector<uint8_t> keptPlace(mesh.vertices.size(), 0);
		const auto border = openBorder(indices, place);
		if (options.kept.empty()) {
			for (const auto [a, b] : border) {
				keptPlace[a] = keptPlace[b] = 1;
			}
		}
		else {
			for (size_t v = 0; v < mesh.vertices.size(); ++v) {
				if (options.kept[v]) {
					keptPlace[place[v]] = 1;
				}
			}
			// And a kept place's neighbours along the open border: a vertex held where it is is still dropped when every
			// triangle round it folds, as its free neighbours there are pulled together, and a hole opens where another
			// part meets it. With both neighbours held the last triangle round it can never fold, so it is drawn at every
			// level, and the border edges between kept places with it, as they are.
			std::vector<uint8_t> neighbours = keptPlace;
			for (const auto [a, b] : border) {
				if (keptPlace[a] || keptPlace[b]) {
					neighbours[a] = neighbours[b] = 1;
				}
			}
			keptPlace = std::move(neighbours);
		}
		const SimplifyAttributes attributes = simplifyAttributes(mesh);

		std::vector<Piece> pieces;
		for (auto& cluster : cut(positions, indices, options, mesh.oneSided)) {
			Piece piece;
			piece.indices = std::move(cluster);
			piece.bounds = boundsOf(positions, piece.indices);
			piece.self = piece.bounds;
			pieces.push_back(std::move(piece));
		}
		result.stats.clusters = static_cast<uint32_t>(pieces.size());

		std::vector<ClusterGroup> groups;
		std::vector<std::vector<uint32_t>> groupMembers;
		std::vector<std::vector<uint32_t>> groupOutputs;
		std::vector<uint32_t> pending(pieces.size());
		for (uint32_t i = 0; i < pending.size(); ++i) {
			pending[i] = i;
		}
		std::vector<int> groupOfPlace(mesh.vertices.size());
		std::vector<uint8_t> locked(mesh.vertices.size());
		uint32_t round = 0;
		while (pending.size() > 1 && round < kMostRounds) {
			const auto parts = partition(positions, pieces, pending, place, options.groupSize);

			// A place in more than one group stays where it is, and so does every place kept.
			std::fill(groupOfPlace.begin(), groupOfPlace.end(), -1);
			for (size_t g = 0; g < parts.size(); ++g) {
				for (const uint32_t m : parts[g]) {
					for (const unsigned int v : pieces[m].indices) {
						int& of = groupOfPlace[place[v]];
						of = (of == -1 || of == static_cast<int>(g)) ? static_cast<int>(g) : -2;
					}
				}
			}
			for (size_t v = 0; v < mesh.vertices.size(); ++v) {
				locked[v] = (keptPlace[place[v]] || groupOfPlace[place[v]] == -2) ? 1 : 0;
			}

			std::vector<Simplified> made(parts.size());
			Tasks::forEach(parts.size(), [&](const size_t g) { made[g] = simplifyGroup(positions, pieces, parts[g], place, locked, attributes, options, mesh.oneSided); },
				1, "Cluster groups");

			pending.clear();
			std::vector<uint32_t> retry;
			size_t newTriangles = 0;
			size_t stuckTriangles = 0;
			bool any = false;
			for (size_t g = 0; g < parts.size(); ++g) {
				auto& m = made[g];
				if (m.stuck) {
					++result.stats.stuckGroups;
					for (const uint32_t member : parts[g]) {
						stuckTriangles += pieces[member].indices.size() / 3;
						retry.push_back(member);
					}
					continue;
				}
				any = true;
				const auto id = static_cast<uint32_t>(groups.size());
				ClusterGroup group;
				group.lodBounds = m.lodBounds;
				group.error = m.error;
				group.geometric = m.geometric;
				group.appearance = m.appearance;
				group.level = round;
				groups.push_back(group);
				uint32_t level = 0;
				for (const uint32_t member : parts[g]) {
					pieces[member].parentGroup = id;
					level = (std::max)(level, pieces[member].level + 1);
				}
				groupMembers.push_back(parts[g]);
				groupOutputs.emplace_back();
				for (auto& output : m.outputs) {
					Piece piece;
					piece.indices = std::move(output);
					piece.bounds = boundsOf(positions, piece.indices);
					piece.self = m.lodBounds;
					piece.selfError = m.error;
					piece.selfGeometric = m.geometric;
					piece.selfAppearance = m.appearance;
					piece.selfGroup = id;
					piece.level = level;
					newTriangles += piece.indices.size() / 3;
					groupOutputs.back().push_back(static_cast<uint32_t>(pieces.size()));
					pending.push_back(static_cast<uint32_t>(pieces.size()));
					pieces.push_back(std::move(piece));
				}
			}
			if (!any) {
				break;
			}
			++round;
			if (static_cast<float>(newTriangles) < static_cast<float>(stuckTriangles) * kGoOnAbove) {
				break;
			}
			pending.insert(pending.end(), retry.begin(), retry.end());
		}
		result.stats.levels = round;
		if (groups.empty()) {
			return finish(ClusterMeshKind::NoGain);
		}

		// The leaves: what each group replaces, and the roots a few at a time; the tree under the root one per tier.
		std::vector<Leaf> leaves;
		for (uint32_t g = 0; g < groups.size(); ++g) {
			Leaf leaf;
			leaf.pieces = groupMembers[g];
			leaf.tier = groups[g].level;
			std::vector<ClusterSphere> bounds;
			for (const uint32_t p : leaf.pieces) {
				bounds.push_back(pieces[p].bounds);
			}
			leaf.bounds = enclose(bounds);
			leaf.lodBounds = groups[g].lodBounds;
			leaf.parentError = groups[g].error;
			leaves.push_back(std::move(leaf));
		}
		std::vector<uint32_t> roots;
		for (uint32_t p = 0; p < pieces.size(); ++p) {
			if (pieces[p].parentGroup == ClusterMesh::kNoGroup) {
				roots.push_back(p);
				result.stats.rootTriangles += static_cast<uint32_t>(pieces[p].indices.size() / 3);
			}
		}
		std::vector<std::vector<uint32_t>> rootChunks;
		chunk(roots, pieces, options.groupSize, rootChunks);
		for (auto& chunked : rootChunks) {
			Leaf leaf;
			leaf.pieces = std::move(chunked);
			leaf.tier = round; // after every group's level
			std::vector<ClusterSphere> bounds;
			for (const uint32_t p : leaf.pieces) {
				bounds.push_back(pieces[p].bounds);
			}
			leaf.bounds = enclose(bounds);
			leaf.lodBounds = leaf.bounds;
			leaf.parentError = ClusterMesh::kNever;
			leaves.push_back(std::move(leaf));
		}
		std::vector<std::vector<uint32_t>> tiers(round + 1);
		for (uint32_t l = 0; l < leaves.size(); ++l) {
			tiers[leaves[l].tier].push_back(l);
		}
		std::erase_if(tiers, [](const std::vector<uint32_t>& tier) { return tier.empty(); });

		auto& nodes = result.nodes;
		nodes.resize(1 + tiers.size());
		TreeMaker maker{ leaves, nodes };
		for (size_t t = 0; t < tiers.size(); ++t) {
			maker.fill(static_cast<uint32_t>(1 + t), tiers[t]);
		}
		maker.close(0, 1, static_cast<uint32_t>(tiers.size()));

		// The clusters numbered as the walk meets the leaves, each leaf's a run.
		std::vector<uint32_t> idOf(pieces.size(), UINT32_MAX);
		std::vector<uint32_t> order;
		order.reserve(pieces.size());
		std::vector<uint32_t> stack{ 0 };
		while (!stack.empty()) {
			const uint32_t n = stack.back();
			stack.pop_back();
			auto& node = nodes[n];
			if (node.leaf) {
				const Leaf& leaf = leaves[node.first];
				node.first = static_cast<uint32_t>(order.size());
				node.count = static_cast<uint32_t>(leaf.pieces.size());
				for (const uint32_t p : leaf.pieces) {
					idOf[p] = static_cast<uint32_t>(order.size());
					order.push_back(p);
				}
				continue;
			}
			for (uint32_t c = node.first + node.count; c-- > node.first;) {
				stack.push_back(c);
			}
		}

		result.clusters.resize(order.size());
		for (uint32_t id = 0; id < order.size(); ++id) {
			const Piece& piece = pieces[order[id]];
			Cluster& cluster = result.clusters[id];
			cluster.bounds = piece.bounds;
			cluster.self = piece.selfGroup;
			cluster.parent = piece.parentGroup;
			cluster.level = piece.level;

			// Its own vertices in the order its triangles first take them, and the corners among those.
			cluster.firstVertex = static_cast<uint32_t>(result.vertices.size());
			cluster.firstTriangle = static_cast<uint32_t>(result.triangles.size() / 3);
			cluster.triangleCount = static_cast<uint32_t>(piece.indices.size() / 3);
			for (const unsigned int v : piece.indices) {
				const auto own = std::span(result.vertices).subspan(cluster.firstVertex);
				const auto at = std::find(own.begin(), own.end(), v);
				if (at == own.end()) {
					result.triangles.push_back(static_cast<uint8_t>(own.size()));
					result.vertices.push_back(v);
				}
				else {
					result.triangles.push_back(static_cast<uint8_t>(at - own.begin()));
				}
			}
			cluster.vertexCount = static_cast<uint32_t>(result.vertices.size()) - cluster.firstVertex;

			float lo[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
			float hi[3] = { std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
			for (uint32_t k = 0; k < cluster.vertexCount; ++k) {
				const auto& p = mesh.vertices[result.vertices[cluster.firstVertex + k]].position;
				for (int a = 0; a < 3; ++a) {
					lo[a] = (std::min)(lo[a], p[a]);
					hi[a] = (std::max)(hi[a], p[a]);
				}
			}
			for (int a = 0; a < 3; ++a) {
				cluster.boxMin[a] = lo[a];
				cluster.boxMax[a] = hi[a];
			}
			if (mesh.oneSided) {
				const meshopt_Bounds b = meshopt_computeClusterBounds(piece.indices.data(), piece.indices.size(), positions.data(),
					positions.count(), Positions::kStride);
				for (int a = 0; a < 3; ++a) {
					cluster.coneAxis[a] = b.cone_axis[a];
				}
				cluster.coneCutoff = b.cone_cutoff;
			}
		}

		result.groups = std::move(groups);
		for (uint32_t g = 0; g < result.groups.size(); ++g) {
			auto& group = result.groups[g];
			const auto put = [&](const std::vector<uint32_t>& of, std::vector<uint32_t>& into, uint32_t& first, uint32_t& count) {
				first = static_cast<uint32_t>(into.size());
				count = static_cast<uint32_t>(of.size());
				for (const uint32_t p : of) {
					into.push_back(idOf[p]);
				}
				std::sort(into.begin() + first, into.end());
			};
			put(groupMembers[g], result.members, group.firstMember, group.memberCount);
			put(groupOutputs[g], result.outputs, group.firstOutput, group.outputCount);
		}
		return finish(ClusterMeshKind::Clustered);
	}

	std::vector<std::vector<uint8_t>> sharedVertices(const std::vector<Mesh<Vertex3D>*>& meshes) {
		// A place by its bits, -0 made +0 (Positions): the same for every mesh that has a vertex there.
		struct Place {
			uint32_t x = 0, y = 0, z = 0;
			bool operator==(const Place&) const = default;
		};
		struct PlaceHash {
			size_t operator()(const Place& p) const {
				uint64_t h = p.x * 0x9E3779B97F4A7C15ull;
				h = (h ^ (h >> 29)) + p.y * 0xC2B2AE3D27D4EB4Full;
				h = (h ^ (h >> 31)) + p.z * 0x165667B19E3779F9ull;
				return static_cast<size_t>(h ^ (h >> 32));
			}
		};
		std::vector<Positions> positions(meshes.size());
		Tasks::forEach(meshes.size(), [&](const size_t m) { positions[m] = positionsOf(*meshes[m]); }, 1, "Model cluster places");
		const auto placeOf = [&](const size_t m, const size_t v) {
			Place p;
			std::memcpy(&p, positions[m].at(static_cast<unsigned int>(v)), sizeof(p));
			return p;
		};

		// Each place and the one mesh it is in, or kShared for more than one.
		constexpr uint32_t kShared = UINT32_MAX;
		size_t total = 0;
		for (const auto* mesh : meshes) {
			total += mesh->vertices.size();
		}
		std::unordered_map<Place, uint32_t, PlaceHash> owner;
		owner.reserve(total);
		for (uint32_t m = 0; m < meshes.size(); ++m) {
			for (size_t v = 0; v < positions[m].count(); ++v) {
				const auto [it, fresh] = owner.try_emplace(placeOf(m, v), m);
				if (!fresh && it->second != m) {
					it->second = kShared;
				}
			}
		}
		std::vector<std::vector<uint8_t>> shared(meshes.size());
		for (size_t m = 0; m < meshes.size(); ++m) {
			shared[m].resize(positions[m].count());
			for (size_t v = 0; v < shared[m].size(); ++v) {
				shared[m][v] = owner.find(placeOf(m, v))->second == kShared ? 1 : 0;
			}
		}
		return shared;
	}

	void buildModelClusters(const std::vector<Mesh<Vertex3D>*>& meshes, const ClusterMeshOptions& options) {
		auto shared = sharedVertices(meshes);
		Tasks::forEach(meshes.size(), [&](const size_t m) {
			ClusterMeshOptions own = options;
			own.kept = std::move(shared[m]);
			meshes[m]->clusters = std::make_shared<const ClusterMesh>(clusterMeshOf(*meshes[m], own));
		}, 1, "Model clusters");
	}
}
