#include "ClusterMesh.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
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
		// A group errs, and has lost, at least this much more than any group under it. Its sphere holds theirs, so with no
		// less an error it never shows as fewer pixels -- but a view measures in floats, and at an error no larger, two
		// spheres one round the other may round either way far off: a group passing where one under it does not, a part of
		// the mesh drawn twice or not at all. A share well over a float's rounding, and under anything an eye tells.
		constexpr float kGrows = 1.f + 1.f / 1024.f;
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
			float selfLost = 0.f;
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
			// The most its members had lost; what it took out of the mesh is added once the round is done (buildClusterMesh).
			float lost = 0.f;
			std::vector<int> pieces; // the pieces of its members' triangles, ascending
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
			const auto meshVertices = mesh.vertices.read();
			Positions out;
			out.xyz.resize(mesh.vertices.size() * 3);
			for (size_t v = 0; v < mesh.vertices.size(); ++v) {
				for (int a = 0; a < 3; ++a) {
					// By its bits, so no fast arithmetic folds it away.
					uint32_t bits = 0;
					std::memcpy(&bits, &meshVertices[v].position[a], sizeof(bits));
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

		// The mesh's loose pieces (MeshLod.h's kLoosePiecesLeast), by place: each place's piece and each piece's triangles
		// in the mesh as it is; for a mesh of that many or more, each one's widths and the widest few, which are never
		// dropped. A piece wholly in a group -- all the mesh has left of it among the group's members -- may be dropped there
		// whole (simplifyGroup), its kept places with it; a group with only a part of it never takes that part out: a kept place holds a piece's shape where another mesh meets it, so the two
		// stay together while both are drawn, not the piece itself, which goes as any other by its width.
		struct LoosePieces {
			std::vector<int> ofPlace;         // by a place's own id (placesOf), -1 for one of no triangle
			std::vector<uint32_t> firstIndex; // each piece's run of `indices`, and one past the last
			Indices indices;                  // the triangles, piece after piece
			std::vector<PieceWidth> width;    // each piece's; none for a mesh of fewer pieces
			std::vector<uint8_t> kept;        // of such a mesh, the widest few
			size_t count() const { return firstIndex.size() - 1; }
			bool drops() const { return !width.empty(); }
		};

		PieceWidth measurePiece(const LoosePieces& loose, const Positions& positions, const size_t piece) {
			std::vector<std::array<float, 3>> corners;
			corners.reserve(loose.firstIndex[piece + 1] - loose.firstIndex[piece]);
			for (uint32_t k = loose.firstIndex[piece]; k < loose.firstIndex[piece + 1]; ++k) {
				const float* p = positions.at(loose.indices[k]);
				corners.push_back({ p[0], p[1], p[2] });
			}
			return pieceWidth(corners);
		}

		// A piece's widths: kept for a mesh that drops pieces, worked out for one gone from another.
		PieceWidth widthOf(const LoosePieces& loose, const Positions& positions, const size_t piece) {
			return loose.drops() ? loose.width[piece] : measurePiece(loose, positions, piece);
		}

		LoosePieces findLoose(const Positions& positions, const Indices& indices, const std::vector<unsigned int>& place) {
			LoosePieces out;
			std::vector<unsigned int> root(place.size());
			for (unsigned int v = 0; v < root.size(); ++v) {
				root[v] = v;
			}
			const auto find = [&](unsigned int v) {
				while (root[v] != v) {
					root[v] = root[root[v]];
					v = root[v];
				}
				return v;
			};
			for (size_t t = 0; t < indices.size(); t += 3) {
				const unsigned int a = find(place[indices[t]]);
				root[find(place[indices[t + 1]])] = a;
				root[find(place[indices[t + 2]])] = a;
			}
			std::vector<int> pieceOfRoot(place.size(), -1);
			std::vector<int> pieceOfTriangle(indices.size() / 3);
			out.ofPlace.assign(place.size(), -1);
			std::vector<uint32_t> count;
			for (size_t t = 0; t < indices.size(); t += 3) {
				int& piece = pieceOfRoot[find(place[indices[t]])];
				if (piece < 0) {
					piece = static_cast<int>(count.size());
					count.push_back(0);
				}
				count[static_cast<size_t>(piece)] += 3;
				pieceOfTriangle[t / 3] = piece;
				for (int k = 0; k < 3; ++k) {
					out.ofPlace[place[indices[t + k]]] = piece;
				}
			}
			out.firstIndex.assign(count.size() + 1, 0);
			for (size_t p = 0; p < count.size(); ++p) {
				out.firstIndex[p + 1] = out.firstIndex[p] + count[p];
			}
			out.indices.resize(indices.size());
			std::vector<uint32_t> at(out.firstIndex.begin(), out.firstIndex.end() - 1);
			for (size_t t = 0; t < indices.size(); t += 3) {
				uint32_t& to = at[static_cast<size_t>(pieceOfTriangle[t / 3])];
				for (int k = 0; k < 3; ++k) {
					out.indices[to++] = indices[t + k];
				}
			}
			if (count.size() >= kLoosePiecesLeast) {
				std::vector<PieceWidth> widths(count.size());
				Tasks::forEach(count.size(), [&](const size_t p) { widths[p] = measurePiece(out, positions, p); }, 16, "Cluster loose pieces");
				out.width = std::move(widths);
				std::vector<uint32_t> order(count.size());
				for (uint32_t p = 0; p < order.size(); ++p) {
					order[p] = p;
				}
				std::partial_sort(order.begin(), order.begin() + kLoosePiecesKept, order.end(), [&](const uint32_t a, const uint32_t b) {
					return out.width[a].width > out.width[b].width || (out.width[a].width == out.width[b].width && a < b);
				});
				out.kept.assign(count.size(), 0);
				for (size_t k = 0; k < kLoosePiecesKept; ++k) {
					out.kept[order[k]] = 1;
				}
			}
			return out;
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
		// farthest so far is measured against all of them. Only the vertices `counted` says: one of a loose piece gone whole
		// strays by the piece's width (pieceWidth), not by how far off the nearest piece left lies.
		template <class Counted>
		float strayed(const Positions& positions, const Indices& before, const Indices& after, const Counted& counted) {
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
				if (!kept(v) && counted(v)) {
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
		//
		// A mesh of loose pieces may get there straying less by dropping its narrowest pieces than by collapsing them, as
		// its levels of detail do (buildMeshLods): a piece the simplifier cannot collapse any further it shortens instead,
		// and strays by its length, where dropping it strays by its width (pieceWidth). So of the pieces that may go -- wholly
		// in the group, not the mesh's widest few -- the group drops those narrower than the least `narrowest` for which that
		// and collapsing the rest within it gets to half, when that strays less than collapsing alone, or collapsing alone
		// does not get there. A piece gone -- dropped, or collapsed to nothing -- strays by its width where it went, whatever
		// is left round it, and that from the mesh as it is: a piece goes once, so its width is not grown from what its
		// group's members strayed, as what a simplification moves is. Such a mesh's group of pieces none held nor the mesh's widest may leave nothing: a twig on its
		// own, gone whole where its width no longer shows, replaced by no cluster. `locked` is by vertex, what the simplifier
		// leaves where it is; `leftOfPiece` by loose piece, its triangles the mesh has left this round, in every group.
		Simplified simplifyGroup(const Positions& positions, const std::vector<Piece>& pieces, const std::vector<uint32_t>& members,
			const std::vector<unsigned int>& place, const std::vector<uint8_t>& locked, const std::vector<uint32_t>& leftOfPiece,
			const LoosePieces& loose, const SimplifyAttributes& attributes, const ClusterMeshOptions& options, const bool cones) {
			Simplified out;
			Indices merged;
			for (const uint32_t m : members) {
				merged.insert(merged.end(), pieces[m].indices.begin(), pieces[m].indices.end());
			}
			const size_t target = static_cast<size_t>(static_cast<float>(merged.size() / 3) * kHalf) * 3;
			std::vector<ClusterSphere> selves;
			selves.reserve(members.size());
			float geometric = 0.f;
			float appearance = 0.f;
			float below = 0.f;
			float lost = 0.f;
			for (const uint32_t m : members) {
				selves.push_back(pieces[m].self);
				geometric = (std::max)(geometric, pieces[m].selfGeometric);
				appearance = (std::max)(appearance, pieces[m].selfAppearance);
				below = (std::max)(below, pieces[m].selfError);
				lost = (std::max)(lost, pieces[m].selfLost);
			}
			// `from` collapsed toward the target, straying by no more than `limit`, how far it did in `error`, the vertices
			// `held` marks where they are. Copies of a vertex a seam keeps apart are told apart by the simplifier, so it may
			// leave a triangle between two of them: it covers nothing, and goes as the mesh's own such triangles went.
			const auto collapse = [&](const Indices& from, const float limit, float& error, const std::vector<uint8_t>& lock) {
				Indices simplified(from.size());
				error = 0.f;
				simplified.resize(meshopt_simplifyWithAttributes(simplified.data(), from.data(), from.size(), positions.data(),
					positions.count(), Positions::kStride, attributes.data, attributes.stride, attributes.weights, attributes.count,
					lock.data(), target, limit, meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute, &error));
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
				return simplified;
			};
			float error = 0.f;
			float limit = std::numeric_limits<float>::max();
			Indices simplified = collapse(merged, limit, error, locked);
			// What the simplification taken started from: the group's triangles, or those it kept of them.
			Indices before;
			const Indices* from = &merged;

			// The group's pieces, ascending, each triangle's among them, and those held: the group has only a part of what the
			// mesh has left of them (leftOfPiece), the rest in other groups or in parts its own no longer touch.
			const size_t triangles = merged.size() / 3;
			std::vector<int> present(triangles);
			for (size_t t = 0; t < triangles; ++t) {
				present[t] = loose.ofPlace[place[merged[3 * t]]];
			}
			std::vector<uint32_t> localOf(triangles);
			{
				std::vector<int> sorted = present;
				std::sort(sorted.begin(), sorted.end());
				sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
				for (size_t t = 0; t < triangles; ++t) {
					localOf[t] = static_cast<uint32_t>(std::lower_bound(sorted.begin(), sorted.end(), present[t]) - sorted.begin());
				}
				present = std::move(sorted);
			}
			std::vector<uint32_t> here(present.size(), 0);
			for (size_t t = 0; t < triangles; ++t) {
				++here[localOf[t]];
			}
			std::vector<uint8_t> held(present.size(), 0);
			for (size_t i = 0; i < present.size(); ++i) {
				held[i] = here[i] < leftOfPiece[static_cast<size_t>(present[i])] ? 1 : 0;
			}
			// Of the group's own pieces, those `after` has none of left -- each by its place among `present` -- and the widest
			// of them, as wide as it is in the mesh.
			const auto localPiece = [&](const unsigned int v) {
				return static_cast<size_t>(std::lower_bound(present.begin(), present.end(), loose.ofPlace[place[v]]) - present.begin());
			};
			struct Gone {
				std::vector<uint8_t> piece;
				float widest = 0.f;
			};
			const auto goneOf = [&](const Indices& after) {
				Gone gone;
				gone.piece.assign(present.size(), 1);
				for (size_t t = 0; t < after.size(); t += 3) {
					gone.piece[localPiece(after[t])] = 0;
				}
				for (size_t i = 0; i < present.size(); ++i) {
					gone.piece[i] = gone.piece[i] && !held[i];
					if (gone.piece[i]) {
						gone.widest = (std::max)(gone.widest, widthOf(loose, positions, static_cast<size_t>(present[i])).width);
					}
				}
				return gone;
			};
			// How far the group strays, `start` simplified to `after` with the simplifier's `err`: what the simplification
			// moved of the pieces left on top of what its members had, or the widest piece gone, and the simplifier's own on
			// top of theirs.
			const auto movedBy = [&](const Indices& start, const Indices& after) {
				const Gone gone = goneOf(after);
				const auto counted = [&](const unsigned int v) { return !gone.piece[localPiece(v)]; };
				return (std::max)(geometric + strayed(positions, start, after, counted), gone.widest);
			};
			const auto strays = [&](const Indices& start, const Indices& after, const float err) {
				return (std::max)(movedBy(start, after), appearance + err);
			};

			if (loose.drops()) {
				// The widths of the pieces that may go, ascending: candidate k drops those narrower than the k-th, the last
				// all of them, and collapses the rest within that width.
				std::vector<float> widths;
				for (size_t i = 0; i < present.size(); ++i) {
					const auto piece = static_cast<size_t>(present[i]);
					if (!held[i] && !loose.kept[piece]) {
						widths.push_back(loose.width[piece].width);
					}
				}
				std::sort(widths.begin(), widths.end());
				widths.erase(std::unique(widths.begin(), widths.end()), widths.end());
				if (!widths.empty()) {
					struct Mixed {
						Indices kept;
						Indices out;
						float error = 0.f;
						float limit = 0.f;
					};
					const auto mixed = [&](const size_t candidate) {
						Mixed m;
						const bool all = candidate >= widths.size();
						const float narrowest = all ? std::numeric_limits<float>::max() : widths[candidate];
						m.kept.reserve(merged.size());
						for (size_t t = 0; t < triangles; ++t) {
							const uint32_t i = localOf[t];
							const auto piece = static_cast<size_t>(present[i]);
							const float width = loose.width[piece].width;
							if (held[i] || loose.kept[piece] || (!all && width >= narrowest)) {
								m.kept.insert(m.kept.end(), { merged[3 * t], merged[3 * t + 1], merged[3 * t + 2] });
							}
						}
						m.limit = narrowest;
						m.out = collapse(m.kept, narrowest, m.error, locked);
						return m;
					};
					Mixed best = mixed(widths.size());
					if (best.out.size() <= target) {
						// The least candidate that still gets there, between `fails` and `reaches`.
						std::ptrdiff_t fails = -1;
						std::ptrdiff_t reaches = static_cast<std::ptrdiff_t>(widths.size());
						while (reaches - fails > 1) {
							const std::ptrdiff_t mid = (fails + reaches) / 2;
							Mixed m = mixed(static_cast<size_t>(mid));
							if (m.out.size() <= target) {
								reaches = mid;
								best = std::move(m);
							}
							else {
								fails = mid;
							}
						}
						const bool better = simplified.size() > target || strays(best.kept, best.out, best.error) < strays(merged, simplified, error);
						if (better) {
							simplified = std::move(best.out);
							error = best.error;
							limit = best.limit;
							before = std::move(best.kept);
							from = &before;
						}
					}
					else if (best.out.size() < simplified.size()) {
						// Neither gets there: the one with fewer.
						simplified = std::move(best.out);
						error = best.error;
						limit = best.limit;
						before = std::move(best.kept);
						from = &before;
					}
				}
			}

			// A piece goes whole, in the group that has all the mesh has left of it: where the simplification took the last of
			// a held piece's part out of the group, the rest of the piece would be drawn without it (a twig's tip hanging in the
			// air with its base gone), so the group is simplified again with that part where it is, until none goes.
			for (std::vector<uint8_t> lock;;) {
				std::vector<uint8_t> left(present.size(), 0);
				for (size_t t = 0; t < simplified.size(); t += 3) {
					left[localPiece(simplified[t])] = 1;
				}
				bool more = false;
				for (size_t t = 0; t < from->size(); t += 3) {
					const size_t i = localPiece((*from)[t]);
					if (held[i] && !left[i]) {
						if (lock.empty()) {
							lock = locked;
						}
						for (size_t k = 0; k < 3; ++k) {
							more = more || !lock[(*from)[t + k]];
							lock[(*from)[t + k]] = 1;
						}
					}
				}
				if (!more) {
					break;
				}
				simplified = collapse(*from, limit, error, lock);
			}

			bool anyHeld = false;
			bool anyKept = false;
			for (size_t i = 0; i < present.size(); ++i) {
				anyHeld = anyHeld || held[i];
				anyKept = anyKept || (loose.drops() && loose.kept[static_cast<size_t>(present[i])]);
			}
			const bool vanishes = simplified.empty() && loose.drops() && !anyHeld && !anyKept;
			if ((simplified.empty() && !vanishes) || static_cast<float>(simplified.size()) > static_cast<float>(merged.size()) * kStuckAbove
				|| !std::isfinite(error)) {
				return out;
			}
			out.stuck = false;
			out.lodBounds = enclose(selves);
			out.geometric = movedBy(*from, simplified);
			out.pieces = std::move(present);
			out.appearance = appearance + error;
			out.error = (std::max)({ out.geometric, out.appearance, below * kGrows });
			out.lost = lost * kGrows;
			if (!simplified.empty()) {
				out.outputs = cut(positions, simplified, options, cones);
			}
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
			float parentLost = 0.f;
		};

		// Each part of a skinned mesh given its bones (ClusterMesh's "A skinned mesh", ClusterBones): a cluster those its
		// vertices hang from (by a weight above none; kNoBone for a vertex none moves), a group its members' and their own
		// groups' -- the groups made in order, so a member's own is done before the one it goes into --, a node its clusters'
		// and their parents' groups', or its children's. Each run kept once.
		void giveBones(ClusterMesh& c, const Mesh<Vertex3D>& mesh) {
			const auto meshVertices = mesh.vertices.read();
			std::map<std::vector<uint32_t>, ClusterBones> runs;
			const auto runOf = [&](std::vector<uint32_t>& set) {
				std::sort(set.begin(), set.end());
				set.erase(std::unique(set.begin(), set.end()), set.end());
				const auto [it, fresh] = runs.try_emplace(set);
				if (fresh) {
					it->second = { static_cast<uint32_t>(c.bones.size()), static_cast<uint32_t>(set.size()) };
					c.bones.insert(c.bones.end(), set.begin(), set.end());
				}
				return it->second;
			};
			const auto add = [&](std::vector<uint32_t>& into, const ClusterBones run) {
				into.insert(into.end(), c.bones.begin() + run.first, c.bones.begin() + run.first + run.count);
			};
			std::vector<uint32_t> set;
			for (auto& cluster : c.clusters) {
				set.clear();
				for (uint32_t k = 0; k < cluster.vertexCount; ++k) {
					const Vertex3D& v = meshVertices[c.vertices[cluster.firstVertex + k]];
					bool moved = false;
					for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
						if (v.boneIDs[i] >= 0 && v.weights[i] > 0.f) {
							set.push_back(static_cast<uint32_t>(v.boneIDs[i]));
							moved = true;
						}
					}
					if (!moved) {
						set.push_back(ClusterMesh::kNoBone);
					}
				}
				cluster.bones = runOf(set);
			}
			for (auto& group : c.groups) {
				set.clear();
				for (uint32_t k = 0; k < group.memberCount; ++k) {
					const Cluster& member = c.clusters[c.members[group.firstMember + k]];
					add(set, member.bones);
					if (member.self != ClusterMesh::kNoGroup) {
						add(set, c.groups[member.self].bones);
					}
				}
				group.bones = runOf(set);
			}
			// The nodes from the last: every node's children lie after it.
			std::vector<uint32_t> lod;
			for (size_t n = c.nodes.size(); n-- > 0;) {
				auto& node = c.nodes[n];
				set.clear();
				lod.clear();
				for (uint32_t k = node.first; k < node.first + node.count; ++k) {
					if (node.leaf) {
						const Cluster& cluster = c.clusters[k];
						add(set, cluster.bones);
						if (cluster.parent != ClusterMesh::kNoGroup) {
							add(lod, c.groups[cluster.parent].bones);
						}
					}
					else {
						add(set, c.nodes[k].bones);
						add(lod, c.nodes[k].lodBones);
					}
				}
				node.bones = runOf(set);
				node.lodBones = runOf(lod);
			}
		}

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
					node.parentLost = leaf.parentLost;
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
				float parentLost = 0.f;
				for (uint32_t c = first; c < first + count; ++c) {
					bounds.push_back(nodes[c].bounds);
					lodBounds.push_back(nodes[c].lodBounds);
					parentError = (std::max)(parentError, nodes[c].parentError);
					parentLost = (std::max)(parentLost, nodes[c].parentLost);
				}
				ClusterNode node;
				node.bounds = enclose(bounds);
				node.lodBounds = enclose(lodBounds);
				node.parentError = parentError;
				node.parentLost = parentLost;
				node.first = first;
				node.count = count;
				node.leaf = 0;
				nodes[slot] = node;
			}
		};
	}

	ClusterMesh buildClusterMesh(const Mesh<Vertex3D>& mesh, const ClusterMeshOptions& options) {
		const auto meshVertices = mesh.vertices.read();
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
			const auto& p = meshVertices[v].position;
			if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) {
				return finish(ClusterMeshKind::Invalid, "vertex " + std::to_string(v) + " is at no place");
			}
		}
		if (!options.kept.empty() && options.kept.size() != mesh.vertices.size()) {
			return finish(ClusterMeshKind::Invalid, "the kept vertices are not one a vertex of the mesh");
		}
		for (const auto& v : meshVertices) {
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
		const LoosePieces loose = findLoose(positions, indices, place);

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
		std::vector<uint8_t> between(mesh.vertices.size());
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
			for (size_t p = 0; p < mesh.vertices.size(); ++p) {
				between[p] = groupOfPlace[p] == -2 ? 1 : 0;
			}
			for (size_t v = 0; v < mesh.vertices.size(); ++v) {
				locked[v] = (keptPlace[place[v]] || between[place[v]]) ? 1 : 0;
			}

			std::vector<Simplified> made(parts.size());
			// How much of each loose piece the mesh has left this round: a group holds a piece wholly only with all of it.
			std::vector<uint32_t> leftOfPiece(loose.count(), 0);
			for (const auto& part : parts) {
				for (const uint32_t m : part) {
					for (size_t t = 0; t < pieces[m].indices.size(); t += 3) {
						++leftOfPiece[static_cast<size_t>(loose.ofPlace[place[pieces[m].indices[t]]])];
					}
				}
			}
			Tasks::forEach(parts.size(), [&](const size_t g) { made[g] = simplifyGroup(positions, pieces, parts[g], place, locked, leftOfPiece, loose, attributes, options, mesh.oneSided); },
				1, "Cluster groups");

			// What the groups have lost: the widest stroke of the pieces the round took out of the mesh -- of its clusters
			// none left in what it made or left stuck -- in every group that had some of it, grown from their members' own.
			// A piece goes in the one group that has all of it, dropped whole or collapsed to nothing.
			{
				std::vector<uint8_t> left(loose.count(), 0);
				const auto mark = [&](const Indices& triangles) {
					for (size_t t = 0; t < triangles.size(); t += 3) {
						left[static_cast<size_t>(loose.ofPlace[place[triangles[t]]])] = 1;
					}
				};
				for (size_t g = 0; g < parts.size(); ++g) {
					if (made[g].stuck) {
						for (const uint32_t member : parts[g]) {
							mark(pieces[member].indices);
						}
					}
					else {
						for (const auto& output : made[g].outputs) {
							mark(output);
						}
					}
				}
				std::vector<float> goneLost(left.size(), -1.f);
				for (auto& m : made) {
					if (m.stuck) {
						continue;
					}
					for (const int piece : m.pieces) {
						const auto p = static_cast<size_t>(piece);
						if (left[p]) {
							continue;
						}
						if (goneLost[p] < 0.f) {
							goneLost[p] = widthOf(loose, positions, p).lost;
							++result.stats.piecesGone;
						}
						m.lost = (std::max)(m.lost, goneLost[p]);
					}
				}
			}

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
				group.lost = m.lost;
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
					piece.selfLost = m.lost;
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
			leaf.parentLost = groups[g].lost;
			leaves.push_back(std::move(leaf));
		}
		std::vector<uint32_t> roots;
		for (uint32_t p = 0; p < pieces.size(); ++p) {
			if (pieces[p].parentGroup == ClusterMesh::kNoGroup) {
				roots.push_back(p);
				result.stats.rootTriangles += static_cast<uint32_t>(pieces[p].indices.size() / 3);
			}
		}
		// None where the groups took the last of the mesh out: every piece of it went where its width no longer shows.
		std::vector<std::vector<uint32_t>> rootChunks;
		if (!roots.empty()) {
			chunk(roots, pieces, options.groupSize, rootChunks);
		}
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
			leaf.parentLost = ClusterMesh::kNever;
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
				const auto& p = meshVertices[result.vertices[cluster.firstVertex + k]].position;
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
		if (result.skinned) {
			giveBones(result, mesh);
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
