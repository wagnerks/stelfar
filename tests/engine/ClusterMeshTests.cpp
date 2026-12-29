#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/modelModule/ClusterMesh.h"
#include "assetsModule/modelModule/MeshLod.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "core/FileSystem.h"
#include "core/Params.h"
#include "mathModule/Utils.h"
#include "renderModule/ClusterLodRule.h"
#include "renderModule/ClusterSelect.h"
#include "rhi/SpirvCompiler.h"

// A clustered mesh (ClusterMesh) holds together as a graph, and every view draws the whole mesh once from it, with no crack:
// whatever the distance, direction, field of view, lines, threshold, scale or projection, the clusters drawn cover the
// mesh's surface once (their shares of it add up to the whole), the edge of what they draw is the mesh's own edge (no edge
// where the mesh has none), and the walk down the nodes finds the very clusters the rule picks one by one. Seams, hard
// edges, the borders between sections of a model and bones keep it whole; what cannot be cut is said so; the cache gives
// back what it was given and nothing it was not; the rule's text is GLSL as well as C++.
namespace SFE::ClusterMeshTests {
	using Render::ClusterView;

	constexpr float kPi = 3.14159265f;

	Vertex3D vertexAt(const float x, const float y, const float z, const float u = 0.f, const float v = 0.f) {
		Vertex3D out;
		out.position = { x, y, z };
		out.texCoords = { u, v };
		out.normal = { 0.f, 1.f, 0.f };
		return out;
	}

	// A sheet of n x n squares, `size` across, in the xz plane at height y, facing up.
	Mesh<Vertex3D> sheet(const int n, const float size = 10.f, const float y = 0.f, const float x0 = 0.f, const int columns = -1) {
		const int nx = columns < 0 ? n : columns;
		Mesh<Vertex3D> mesh;
		const float step = size / static_cast<float>(n);
		for (int j = 0; j <= n; ++j) {
			for (int i = 0; i <= nx; ++i) {
				// A gentle bump, so a simplification has something to lose.
				const float x = x0 + static_cast<float>(i) * step;
				const float z = static_cast<float>(j) * step;
				const float h = y + 0.4f * std::sin(x * 0.7f) * std::cos(z * 0.5f);
				mesh.vertices.edit().push_back(vertexAt(x, h, z, x / size, z / size));
			}
		}
		const auto at = [&](const int i, const int j) { return static_cast<unsigned>(j * (nx + 1) + i); };
		for (int j = 0; j < n; ++j) {
			for (int i = 0; i < nx; ++i) {
				mesh.indices.insert(mesh.indices.end(), { at(i, j), at(i, j + 1), at(i + 1, j + 1), at(i, j), at(i + 1, j + 1), at(i + 1, j) });
			}
		}
		return mesh;
	}

	// A closed ball facing out, its texture's seam down one side (a column of vertices twice, u 0 and 1) and a vertex of
	// each pole for each column: copies the seam and the poles keep apart at one place.
	Mesh<Vertex3D> ball(const int rings, const int columns, const float radius = 3.f) {
		Mesh<Vertex3D> mesh;
		const auto point = [&](const int ring, const int column) {
			const float theta = kPi * static_cast<float>(ring) / static_cast<float>(rings);
			const float phi = 2.f * kPi * static_cast<float>(column % columns) / static_cast<float>(columns);
			// The poles where they are: sin(pi) in floats is not 0, and its copies would not meet.
			const float across = (ring == 0 || ring == rings) ? 0.f : std::sin(theta);
			const float up = ring == 0 ? 1.f : (ring == rings ? -1.f : std::cos(theta));
			Vertex3D v = vertexAt(radius * across * std::cos(phi), radius * up, -radius * across * std::sin(phi),
				static_cast<float>(column) / static_cast<float>(columns), static_cast<float>(ring) / static_cast<float>(rings));
			v.normal = { v.position[0] / radius, v.position[1] / radius, v.position[2] / radius };
			return v;
		};
		for (int ring = 0; ring <= rings; ++ring) {
			for (int column = 0; column <= columns; ++column) {
				mesh.vertices.edit().push_back(point(ring, column));
			}
		}
		const auto at = [&](const int ring, const int column) { return static_cast<unsigned>(ring * (columns + 1) + column); };
		for (int ring = 0; ring < rings; ++ring) {
			for (int column = 0; column < columns; ++column) {
				if (ring > 0) {
					mesh.indices.insert(mesh.indices.end(), { at(ring, column), at(ring + 1, column), at(ring, column + 1) });
				}
				if (ring + 1 < rings) {
					mesh.indices.insert(mesh.indices.end(), { at(ring, column + 1), at(ring + 1, column), at(ring + 1, column + 1) });
				}
			}
		}
		return mesh;
	}

	// A cube of side 4, each face an n x n sheet of its own vertices: closed by place, every edge of it a hard one.
	Mesh<Vertex3D> boxOfFaces(const int n) {
		Mesh<Vertex3D> mesh;
		const float h = 2.f;
		// Each face: its normal axis and sign, and two axes along it, turned so it faces out.
		const int faces[6][4] = { { 0, 1, 1, 2 }, { 0, -1, 2, 1 }, { 1, 1, 2, 0 }, { 1, -1, 0, 2 }, { 2, 1, 0, 1 }, { 2, -1, 1, 0 } };
		for (const auto& f : faces) {
			const auto first = static_cast<unsigned>(mesh.vertices.size());
			for (int j = 0; j <= n; ++j) {
				for (int i = 0; i <= n; ++i) {
					float p[3];
					p[f[0]] = h * static_cast<float>(f[1]);
					p[f[2]] = -h + 2.f * h * static_cast<float>(i) / static_cast<float>(n);
					p[f[3]] = -h + 2.f * h * static_cast<float>(j) / static_cast<float>(n);
					Vertex3D v = vertexAt(p[0], p[1], p[2], static_cast<float>(i) / static_cast<float>(n), static_cast<float>(j) / static_cast<float>(n));
					v.normal = { 0.f, 0.f, 0.f };
					v.normal[f[0]] = static_cast<float>(f[1]);
					mesh.vertices.edit().push_back(v);
				}
			}
			const auto at = [&](const int i, const int j) { return first + static_cast<unsigned>(j * (n + 1) + i); };
			for (int j = 0; j < n; ++j) {
				for (int i = 0; i < n; ++i) {
					mesh.indices.insert(mesh.indices.end(), { at(i, j), at(i + 1, j), at(i + 1, j + 1), at(i, j), at(i + 1, j + 1), at(i, j + 1) });
				}
			}
		}
		return mesh;
	}

	// Loose cards: quads of two triangles each, none touching another.
	Mesh<Vertex3D> cards(const int count) {
		Mesh<Vertex3D> mesh;
		for (int c = 0; c < count; ++c) {
			const float x = static_cast<float>(c % 25);
			const float z = static_cast<float>(c / 25);
			const auto first = static_cast<unsigned>(mesh.vertices.size());
			mesh.vertices.edit().push_back(vertexAt(x, 0.f, z));
			mesh.vertices.edit().push_back(vertexAt(x + 0.5f, 0.f, z));
			mesh.vertices.edit().push_back(vertexAt(x + 0.5f, 0.5f, z + 0.1f));
			mesh.vertices.edit().push_back(vertexAt(x, 0.5f, z + 0.1f));
			mesh.indices.insert(mesh.indices.end(), { first, first + 1, first + 2, first, first + 2, first + 3 });
		}
		return mesh;
	}

	// A crown of loose pieces as a model makes it (nothing kept, ClusterMeshOptions::kept all zero): `cardCount` open cards,
	// each a square a twentieth to a half across, a metre apart; and `twigCount` twigs, each a closed box 0.8 long and 0.02
	// to 0.1 thick -- strokes (MeshLod.h's pieceWidth) -- in rows past the cards. Each piece its own vertices, in order:
	// the cards' four each, then the twigs' eight.
	struct Crown {
		Mesh<Vertex3D> mesh;
		std::vector<float> width;      // each piece's: a card's side, a twig's thickness
		std::vector<uint32_t> first;   // each piece's first vertex, and one past the last
		uint32_t cards = 0;
		uint32_t pieceOf(const unsigned v) const {
			return static_cast<uint32_t>(std::upper_bound(first.begin(), first.end(), v) - first.begin()) - 1;
		}
	};
	Crown crown(const int cardCount, const int twigCount) {
		Crown out;
		auto& mesh = out.mesh;
		for (int c = 0; c < cardCount; ++c) {
			const float side = 0.05f + 0.45f * static_cast<float>((c * 37) % cardCount) / static_cast<float>(cardCount);
			const float x = static_cast<float>(c % 25);
			const float z = static_cast<float>(c / 25);
			const auto first = static_cast<unsigned>(mesh.vertices.size());
			out.first.push_back(first);
			out.width.push_back(side);
			mesh.vertices.edit().push_back(vertexAt(x, 0.f, z));
			mesh.vertices.edit().push_back(vertexAt(x + side, 0.f, z));
			mesh.vertices.edit().push_back(vertexAt(x + side, side, z));
			mesh.vertices.edit().push_back(vertexAt(x, side, z));
			mesh.indices.insert(mesh.indices.end(), { first, first + 1, first + 2, first, first + 2, first + 3 });
		}
		out.cards = static_cast<uint32_t>(cardCount);
		const float rows = std::ceil(static_cast<float>(cardCount) / 25.f) + 2.f;
		for (int t = 0; t < twigCount; ++t) {
			const float thick = 0.02f + 0.08f * static_cast<float>((t * 7) % twigCount) / static_cast<float>(twigCount);
			const float x = static_cast<float>(t % 25);
			const float z = rows + static_cast<float>(t / 25);
			const auto first = static_cast<unsigned>(mesh.vertices.size());
			out.first.push_back(first);
			out.width.push_back(thick);
			for (int corner = 0; corner < 8; ++corner) {
				mesh.vertices.edit().push_back(vertexAt(x + ((corner & 1) ? 0.8f : 0.f), (corner & 2) ? thick : 0.f, z + ((corner & 4) ? thick : 0.f)));
			}
			// The box's six faces, two triangles each, facing out.
			const unsigned faces[6][4] = { { 0, 2, 3, 1 }, { 4, 5, 7, 6 }, { 0, 1, 5, 4 }, { 2, 6, 7, 3 }, { 0, 4, 6, 2 }, { 1, 3, 7, 5 } };
			for (const auto& f : faces) {
				mesh.indices.insert(mesh.indices.end(), { first + f[0], first + f[1], first + f[2], first + f[0], first + f[2], first + f[3] });
			}
		}
		out.first.push_back(static_cast<uint32_t>(mesh.vertices.size()));
		return out;
	}

	// Every vertex's place: the first vertex at its position.
	std::vector<unsigned> placesOf(const Mesh<Vertex3D>& mesh) {
		std::map<std::tuple<float, float, float>, unsigned> first;
		std::vector<unsigned> out(mesh.vertices.size());
		for (unsigned v = 0; v < mesh.vertices.size(); ++v) {
			const auto& p = mesh.vertices.read()[v].position;
			out[v] = first.emplace(std::make_tuple(p[0], p[1], p[2]), v).first->second;
		}
		return out;
	}

	using Triangles = std::vector<unsigned>; // three a triangle, the mesh's vertex ids

	// Each place's loose piece: places joined by a triangle are one piece. A triangle with two corners at one place covers
	// nothing and joins nothing: the graph leaves it out (ClusterMeshStats::dropped), and a piece hung on another by one alone
	// goes on its own.
	std::vector<unsigned> piecesOf(const Mesh<Vertex3D>& mesh, const std::vector<unsigned>& place) {
		std::vector<unsigned> parent(mesh.vertices.size());
		for (unsigned p = 0; p < parent.size(); ++p) {
			parent[p] = p;
		}
		const auto root = [&](unsigned p) {
			while (parent[p] != p) {
				p = parent[p] = parent[parent[p]];
			}
			return p;
		};
		for (size_t t = 0; t < mesh.indices.size(); t += 3) {
			const unsigned p0 = place[mesh.indices[t]];
			const unsigned p1 = place[mesh.indices[t + 1]];
			const unsigned p2 = place[mesh.indices[t + 2]];
			if (p0 == p1 || p1 == p2 || p0 == p2) {
				continue;
			}
			unsigned a = root(p0);
			for (size_t k = 1; k < 3; ++k) {
				const unsigned b = root(place[mesh.indices[t + k]]);
				if (a != b) {
					parent[(std::max)(a, b)] = (std::min)(a, b);
					a = (std::min)(a, b);
				}
			}
		}
		for (unsigned p = 0; p < parent.size(); ++p) {
			parent[p] = root(p);
		}
		return parent;
	}

	Triangles trianglesOf(const ClusterMesh& c, const std::vector<uint32_t>& ids) {
		Triangles out;
		for (const uint32_t id : ids) {
			const Cluster& cl = c.clusters[id];
			for (uint32_t k = 0; k < cl.triangleCount * 3; ++k) {
				out.push_back(c.vertices[cl.firstVertex + c.triangles[size_t{ cl.firstTriangle } * 3 + k]]);
			}
		}
		return out;
	}

	// The edge of a surface by place: each edge walked one way more than the other, how many more, the lower place first.
	std::map<std::pair<unsigned, unsigned>, int> edgeOf(const Triangles& triangles, const std::vector<unsigned>& place) {
		std::map<std::pair<unsigned, unsigned>, int> net;
		for (size_t t = 0; t + 2 < triangles.size(); t += 3) {
			for (int k = 0; k < 3; ++k) {
				const unsigned a = place[triangles[t + k]];
				const unsigned b = place[triangles[t + (k + 1) % 3]];
				net[{ (std::min)(a, b), (std::max)(a, b) }] += a < b ? 1 : -1;
			}
		}
		std::erase_if(net, [](const auto& e) { return e.second == 0; });
		return net;
	}

	// The mesh's triangles that cover anything: those with two corners at one place are left out, as buildClusterMesh
	// leaves them out.
	Triangles coveringOf(const Mesh<Vertex3D>& mesh, const std::vector<unsigned>& place) {
		Triangles out;
		for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
			const unsigned a = place[mesh.indices[t]];
			const unsigned b = place[mesh.indices[t + 1]];
			const unsigned c = place[mesh.indices[t + 2]];
			if (a != b && b != c && a != c) {
				out.insert(out.end(), { mesh.indices[t], mesh.indices[t + 1], mesh.indices[t + 2] });
			}
		}
		return out;
	}

	// Where two edges of surfaces differ, a few of them, each by where its ends are.
	std::string edgesApart(const Mesh<Vertex3D>& mesh, const std::map<std::pair<unsigned, unsigned>, int>& want,
		const std::map<std::pair<unsigned, unsigned>, int>& got) {
		std::set<std::pair<unsigned, unsigned>> keys;
		for (const auto& [e, n] : want) {
			keys.insert(e);
		}
		for (const auto& [e, n] : got) {
			keys.insert(e);
		}
		std::string out;
		size_t shown = 0;
		size_t apart = 0;
		for (const auto& e : keys) {
			const auto w = want.find(e);
			const auto g = got.find(e);
			const int a = w == want.end() ? 0 : w->second;
			const int b = g == got.end() ? 0 : g->second;
			if (a == b) {
				continue;
			}
			++apart;
			if (shown++ < 8) {
				const auto& p = mesh.vertices.read()[e.first].position;
				const auto& q = mesh.vertices.read()[e.second].position;
				char line[256];
				std::snprintf(line, sizeof(line), "\n  %u (%g %g %g) - %u (%g %g %g): the mesh's %d, drawn %d", e.first, p[0], p[1], p[2],
					e.second, q[0], q[1], q[2], a, b);
				out += line;
			}
		}
		return std::to_string(apart) + " edges apart" + out;
	}

	double areaOf(const Mesh<Vertex3D>& mesh, const Triangles& triangles) {
		double area = 0.0;
		for (size_t t = 0; t + 2 < triangles.size(); t += 3) {
			const auto& a = mesh.vertices.read()[triangles[t]].position;
			const auto& b = mesh.vertices.read()[triangles[t + 1]].position;
			const auto& c = mesh.vertices.read()[triangles[t + 2]].position;
			const double u[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
			const double v[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
			const double x = u[1] * v[2] - u[2] * v[1];
			const double y = u[2] * v[0] - u[0] * v[2];
			const double z = u[0] * v[1] - u[1] * v[0];
			area += 0.5 * std::sqrt(x * x + y * y + z * z);
		}
		return area;
	}

	// Each cluster's share of the mesh: a cluster of the mesh as it is the area it covers, and a group's outputs share what
	// its members held by their own areas; a group with none (a loose piece taken out whole) keeps what they held as gone.
	// Clusters drawn that cover the mesh once add up to the whole with the groups gone in the view; a part drawn twice or
	// left out does not.
	struct Shares {
		std::vector<double> cluster;
		std::vector<double> gone; // by group
		double whole = 0.0;
	};
	Shares sharesOf(const ClusterMesh& c, const Mesh<Vertex3D>& mesh) {
		Shares out;
		auto& share = out.cluster;
		share.assign(c.clusters.size(), 0.0);
		out.gone.assign(c.groups.size(), 0.0);
		for (uint32_t i = 0; i < c.clusters.size(); ++i) {
			if (c.clusters[i].self == ClusterMesh::kNoGroup) {
				share[i] = areaOf(mesh, trianglesOf(c, { i }));
				out.whole += share[i];
			}
		}
		// A group's members are made by groups before it.
		for (const auto& g : c.groups) {
			double held = 0.0;
			for (uint32_t k = 0; k < g.memberCount; ++k) {
				held += share[c.members[g.firstMember + k]];
			}
			if (g.outputCount == 0) {
				out.gone[static_cast<size_t>(&g - c.groups.data())] = held;
			}
			double area = 0.0;
			std::vector<double> own(g.outputCount);
			for (uint32_t k = 0; k < g.outputCount; ++k) {
				own[k] = (std::max)(areaOf(mesh, trianglesOf(c, { c.outputs[g.firstOutput + k] })), 1e-12);
				area += own[k];
			}
			for (uint32_t k = 0; k < g.outputCount; ++k) {
				share[c.outputs[g.firstOutput + k]] = held * own[k] / area;
			}
		}
		return out;
	}

	// The share of the mesh a view's clusters cover, and the groups with no outputs that pass in it, gone: 1 for a cut that
	// covers the mesh once.
	double coverOf(const ClusterMesh& c, const Shares& shares, const std::vector<uint32_t>& chosen, const ClusterView& view) {
		double covered = 0.0;
		for (const uint32_t i : chosen) {
			covered += shares.cluster[i];
		}
		for (uint32_t g = 0; g < c.groups.size(); ++g) {
			if (c.groups[g].outputCount == 0 && Render::ClusterLodRule::sfeClusterPasses(Render::clusterGroupPixels(c, g, view),
					Render::clusterGroupLostPixels(c, g, view), view.threshold, view.lostThreshold)) {
				covered += shares.gone[g];
			}
		}
		return covered / shares.whole;
	}

	struct Checked {
		size_t views = 0;
		size_t fewestTriangles = SIZE_MAX;
		size_t mostTriangles = 0;
	};

	// What the edge of a cut must be. Made with the mesh's whole open border kept (keptPlace empty): the mesh's own, all
	// round. Made with only some places kept: the mesh's own wherever both ends of an edge of it are kept, and nowhere off
	// the mesh's open border -- the rest of that border may be simplified, but nothing inside opens.
	// A loose piece gone whole takes its edges with it, kept or not: the rule holds for the pieces drawn.
	struct EdgeRule {
		std::map<std::pair<unsigned, unsigned>, int> edge; // the mesh's own
		std::vector<uint8_t> keptPlace;                    // by place
		std::set<unsigned> border;                         // the places on the mesh's open border
		std::vector<unsigned> piece;                       // by place, its loose piece
	};

	// One view's cut checked: the walk finds what the rule picks, what is drawn covers the mesh once, its edge is as the
	// rule says, and no group shows its error as less than one under it. False, said why, at the first that does not hold.
	bool checkCut(const ClusterMesh& c, const Mesh<Vertex3D>& mesh, const std::vector<unsigned>& place, const Shares& share,
		const EdgeRule& rule, const ClusterView& view, Checked& checked, const std::string& said) {
		const auto chosen = Render::selectClusters(c, view);
		if (chosen != Render::walkClusters(c, view)) {
			ADD_FAILURE() << said << ": the walk finds other clusters than the rule";
			return false;
		}
		const double covered = coverOf(c, share, chosen, view);
		if (std::abs(covered - 1.0) > 1e-6) {
			ADD_FAILURE() << said << ": the mesh is not covered once but " << covered << " times";
			return false;
		}
		const auto triangles = trianglesOf(c, chosen);
		const auto drawnEdge = edgeOf(triangles, place);
		std::set<unsigned> drawnPieces;
		for (const unsigned v : triangles) {
			drawnPieces.insert(rule.piece[place[v]]);
		}
		std::map<std::pair<unsigned, unsigned>, int> edge;
		for (const auto& [e, n] : rule.edge) {
			if (drawnPieces.contains(rule.piece[e.first])) {
				edge.emplace(e, n);
			}
		}
		if (rule.keptPlace.empty() && drawnEdge != edge) {
			// The first edge apart: how much of its piece is drawn, and whether its ends are, by any triangle.
			std::string first;
			for (const auto& [e, n] : edge) {
				const auto at = drawnEdge.find(e);
				if (at != drawnEdge.end() && at->second == n) {
					continue;
				}
				const unsigned piece = rule.piece[e.first];
				size_t whole = 0;
				for (size_t t = 0; t < mesh.indices.size(); t += 3) {
					whole += rule.piece[place[mesh.indices[t]]] == piece ? 1 : 0;
				}
				size_t drawnOf = 0;
				bool ends[2] = { false, false };
				for (size_t t = 0; t < triangles.size(); t += 3) {
					drawnOf += rule.piece[place[triangles[t]]] == piece ? 1 : 0;
					for (size_t k = 0; k < 3; ++k) {
						ends[0] = ends[0] || place[triangles[t + k]] == e.first;
						ends[1] = ends[1] || place[triangles[t + k]] == e.second;
					}
				}
				first = "; its piece's triangles drawn " + std::to_string(drawnOf) + " of " + std::to_string(whole) + ", its ends drawn "
					+ std::to_string(ends[0]) + " " + std::to_string(ends[1]);
				break;
			}
			ADD_FAILURE() << said << ": what is drawn has an edge the mesh has not" << first << ", " << edgesApart(mesh, edge, drawnEdge);
			return false;
		}
		if (!rule.keptPlace.empty()) {
			for (const auto& [e, n] : drawnEdge) {
				if (!rule.border.contains(e.first) || !rule.border.contains(e.second)) {
					ADD_FAILURE() << said << ": what is drawn opens inside, " << edgesApart(mesh, rule.edge, drawnEdge);
					return false;
				}
			}
			for (const auto& [e, n] : edge) {
				const auto at = drawnEdge.find(e);
				if (rule.keptPlace[e.first] && rule.keptPlace[e.second] && (at == drawnEdge.end() || at->second != n)) {
					// Whether its ends are drawn at all, by any triangle: a piece gone whole, or an edge redrawn.
					std::set<unsigned> drawnPlaces;
					for (const unsigned v : triangles) {
						drawnPlaces.insert(place[v]);
					}
					ADD_FAILURE() << said << ": the edge kept " << e.first << " - " << e.second << " is not drawn as it is; its ends drawn: "
						<< drawnPlaces.contains(e.first) << " " << drawnPlaces.contains(e.second) << "; " << edgesApart(mesh, rule.edge, drawnEdge);
					return false;
				}
			}
		}
		for (const auto& g : c.groups) {
			const auto id = static_cast<uint32_t>(&g - c.groups.data());
			const float pixels = Render::clusterGroupPixels(c, id, view);
			const float lost = Render::clusterGroupLostPixels(c, id, view);
			for (uint32_t k = 0; k < g.memberCount; ++k) {
				const uint32_t below = c.clusters[c.members[g.firstMember + k]].self;
				if (Render::clusterGroupPixels(c, below, view) > pixels || Render::clusterGroupLostPixels(c, below, view) > lost) {
					ADD_FAILURE() << said << ": a group shows as less than one under it";
					return false;
				}
			}
		}
		++checked.views;
		checked.fewestTriangles = (std::min)(checked.fewestTriangles, triangles.size() / 3);
		checked.mostTriangles = (std::max)(checked.mostTriangles, triangles.size() / 3);
		return true;
	}

	// The mesh's bounds: centre and radius.
	std::pair<Math::Vec3, float> extentOf(const Mesh<Vertex3D>& mesh) {
		Math::Vec3 lo{ 1e30f, 1e30f, 1e30f };
		Math::Vec3 hi{ -1e30f, -1e30f, -1e30f };
		for (const auto& v : mesh.vertices.read()) {
			for (int a = 0; a < 3; ++a) {
				lo[a] = (std::min)(lo[a], v.position[a]);
				hi[a] = (std::max)(hi[a], v.position[a]);
			}
		}
		const Math::Vec3 centre = (lo + hi) * 0.5f;
		return { centre, Math::length(hi - centre) };
	}

	// A camera at `eye`: the rule measures by the distance, so where it looks does not matter.
	ClusterView camera(const Math::Vec3& eye, const float fovDegrees, const float lines, const float threshold) {
		ClusterView view;
		view.eye = eye;
		view.pixelsPerUnit = Render::clusterPixelsPerUnit(1.f / std::tan(fovDegrees * kPi / 360.f), lines);
		view.nearPlane = 0.05f;
		view.threshold = threshold;
		return view;
	}

	// A shadow map's view where the camera asks for everything (its near plane past the mesh): the map's texels alone decide.
	ClusterView shadowMap(const float texelsPerMetre) {
		ClusterView view;
		view.nearPlane = 1e30f;
		view.texelsPerMetre = texelsPerMetre;
		return view;
	}

	// Views from all round at every distance from inside the mesh to far past it, at two fields of view, two screens and
	// two thresholds, and a shadow map's at a run of resolutions: every one's cut checked. `kept`: the vertices the
	// graph was made keeping (ClusterMeshOptions::kept); empty, the mesh's whole open border. `pose`: a skinned mesh's
	// bones, every view of a copy in that pose (ClusterView::pose).
	Checked sweep(const ClusterMesh& c, const Mesh<Vertex3D>& mesh, const std::string& name, const std::vector<uint8_t>& kept = {},
		const std::vector<Math::Mat4>* pose = nullptr) {
		const auto place = placesOf(mesh);
		const auto share = sharesOf(c, mesh);
		EdgeRule edge;
		edge.edge = edgeOf(coveringOf(mesh, place), place);
		edge.piece = piecesOf(mesh, place);
		if (!kept.empty()) {
			edge.keptPlace.assign(mesh.vertices.size(), 0);
			for (size_t v = 0; v < kept.size(); ++v) {
				edge.keptPlace[place[v]] = edge.keptPlace[place[v]] || kept[v];
			}
			for (const auto& [e, n] : edge.edge) {
				edge.border.insert(e.first);
				edge.border.insert(e.second);
			}
		}
		const auto [centre, radius] = extentOf(mesh);
		const Math::Vec3 ways[] = { { 1.f, 0.f, 0.f }, { -1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f }, { 0.f, -1.f, 0.f }, { 0.f, 0.f, 1.f },
			{ 0.577f, 0.577f, -0.577f } };
		Checked checked;
		for (const float distance : { 0.2f, 0.9f, 1.5f, 3.f, 6.f, 12.f, 25.f, 50.f, 100.f, 400.f, 2000.f, 1e5f }) {
			for (const auto& way : ways) {
				for (const float fov : { 30.f, 90.f }) {
					for (const float lines : { 1080.f, 2160.f }) {
						for (const float threshold : { 1.f, 4.f }) {
							auto view = camera(centre + way * (distance * radius), fov, lines, threshold);
							view.pose = pose;
							const bool held = checkCut(c, mesh, place, share, edge, view, checked, name + " at " + std::to_string(distance) + " radii, fov "
								+ std::to_string(fov) + ", " + std::to_string(lines) + " lines, threshold " + std::to_string(threshold));
							if (!held) {
								return checked;
							}
						}
					}
				}
			}
		}
		for (const float pixelsPerUnit : { 0.01f, 0.1f, 1.f, 10.f, 100.f, 1e4f }) {
			auto view = shadowMap(pixelsPerUnit);
			view.pose = pose;
			const bool held = checkCut(c, mesh, place, share, edge, view, checked,
				name + " shadow map at " + std::to_string(pixelsPerUnit) + " texels a unit");
			if (!held) {
				return checked;
			}
		}
		return checked;
	}

	void expectValid(const ClusterMesh& c, const Mesh<Vertex3D>& mesh) {
		std::string why;
		EXPECT_TRUE(validateClusterMesh(c, mesh.vertices.size(), &why)) << why;
	}

	// A sheet's graph holds together, ends in a few clusters, and every view draws it whole and once.
	TEST(ClusterMesh, ASheetIsDrawnWholeAndOnceFromEveryView) {
		const auto mesh = sheet(64);
		const auto c = buildClusterMesh(mesh);
		ASSERT_EQ(c.kind, ClusterMeshKind::Clustered);
		expectValid(c, mesh);
		EXPECT_EQ(c.stats.triangles, 64u * 64u * 2u);
		EXPECT_GE(c.stats.levels, 3u);
		// Its border is kept whole at every level: 256 edges round it hold the coarsest to about as many triangles.
		EXPECT_LT(c.stats.rootTriangles, c.stats.triangles / 6) << c.stats.rootTriangles;
		const auto checked = sweep(c, mesh, "sheet");
		EXPECT_EQ(checked.fewestTriangles, c.stats.rootTriangles);
		EXPECT_EQ(checked.mostTriangles, c.stats.triangles);
	}

	// A closed ball with its texture's seam and poles: no view opens it.
	TEST(ClusterMesh, ASeamAndPolesDoNotOpen) {
		auto mesh = ball(48, 96);
		markOneSided(mesh);
		EXPECT_TRUE(mesh.oneSided);
		const auto c = buildClusterMesh(mesh);
		ASSERT_EQ(c.kind, ClusterMeshKind::Clustered);
		expectValid(c, mesh);
		EXPECT_TRUE(c.oneSided);
		EXPECT_LT(c.stats.rootTriangles, c.stats.triangles / 8) << c.stats.rootTriangles;
		sweep(c, mesh, "ball");
		// A one-sided mesh's clusters carry their normals' cones.
		size_t coned = 0;
		for (const auto& cl : c.clusters) {
			coned += cl.coneCutoff <= 1.f ? 1 : 0;
		}
		EXPECT_GT(coned, c.clusters.size() / 2);
	}

	// A box whose every face has vertices of its own: closed by place, its hard edges never open.
	TEST(ClusterMesh, HardEdgesDoNotOpen) {
		const auto mesh = boxOfFaces(24);
		const auto c = buildClusterMesh(mesh);
		ASSERT_EQ(c.kind, ClusterMeshKind::Clustered);
		expectValid(c, mesh);
		sweep(c, mesh, "box");
	}

	// Two sections of a model meeting along a line, each its own mesh and graph: whatever either is drawn at, the edge of
	// what each draws runs along the line by the very same edges.
	// The edges a mesh's cut draws along the line x = 5, by where along it each starts and ends.
	std::set<std::pair<float, float>> lineOf(const ClusterMesh& c, const Mesh<Vertex3D>& mesh, const ClusterView& view) {
		std::set<std::pair<float, float>> line;
		for (const auto& [e, n] : edgeOf(trianglesOf(c, Render::selectClusters(c, view)), placesOf(mesh))) {
			const auto& p = mesh.vertices.read()[e.first].position;
			const auto& q = mesh.vertices.read()[e.second].position;
			if (p[0] == 5.f && q[0] == 5.f) {
				line.insert({ (std::min)(p[2], q[2]), (std::max)(p[2], q[2]) });
			}
		}
		return line;
	}

	// Each drawn at its own distance from far off to near, two meshes meet along the same edges of the line x = 5.
	void expectMeetAlongTheLine(const ClusterMesh& a, const Mesh<Vertex3D>& left, const ClusterMesh& b, const Mesh<Vertex3D>& right) {
		for (const float near : { 1.f, 8.f, 30.f, 200.f, 5000.f }) {
			for (const float far : { 1.f, 8.f, 30.f, 200.f, 5000.f }) {
				const auto va = camera({ 2.5f, near, 5.f }, 60.f, 1080.f, 1.f);
				const auto vb = camera({ 7.5f, far, 5.f }, 60.f, 1080.f, 1.f);
				const auto line = lineOf(a, left, va);
				EXPECT_EQ(line.size(), 64u) << near << " and " << far;
				EXPECT_EQ(line, lineOf(b, right, vb)) << near << " and " << far;
			}
		}
	}

	TEST(ClusterMesh, SectionsMeetAtEveryDetail) {
		const auto left = sheet(64, 10.f, 0.f, 0.f, 32);
		const auto right = sheet(64, 10.f, 0.f, 5.f, 32);
		const auto a = buildClusterMesh(left);
		const auto b = buildClusterMesh(right);
		ASSERT_TRUE(a && b);
		expectMeetAlongTheLine(a, left, b, right);
	}

	// Two parts of one model meeting along a line, given their clusters together: the line is all they keep, so they
	// meet along its very edges whatever either is drawn at, while the rest of their borders is let go -- coarser than
	// each made alone, and no view opens either inside.
	TEST(ClusterMesh, PartsOfAModelKeepOnlyWhereTheyMeet) {
		auto left = sheet(64, 10.f, 0.f, 0.f, 32);
		auto right = sheet(64, 10.f, 0.f, 5.f, 32);
		const auto shared = sharedVertices({ &left, &right });
		ASSERT_EQ(shared.size(), 2u);
		for (size_t v = 0; v < left.vertices.size(); ++v) {
			EXPECT_EQ(shared[0][v] != 0, left.vertices.read()[v].position[0] == 5.f) << v;
			EXPECT_EQ(shared[1][v] != 0, right.vertices.read()[v].position[0] == 5.f) << v;
		}
		ClusterMeshOptions leftOptions;
		leftOptions.kept = shared[0];
		ClusterMeshOptions rightOptions;
		rightOptions.kept = shared[1];
		const auto a = buildClusterMesh(left, leftOptions);
		const auto b = buildClusterMesh(right, rightOptions);
		ASSERT_TRUE(a && b);
		expectValid(a, left);
		EXPECT_LT(a.stats.rootTriangles, buildClusterMesh(left).stats.rootTriangles);
		expectMeetAlongTheLine(a, left, b, right);
		sweep(a, left, "left part", shared[0]);
		sweep(b, right, "right part", shared[1]);

		// Made together through the cache: the same graphs, put on the meshes.
		const auto keyA = clusterMeshKey(left, leftOptions);
		const auto keyB = clusterMeshKey(right, rightOptions);
		std::filesystem::remove(clusterMeshFile(keyA));
		std::filesystem::remove(clusterMeshFile(keyB));
		buildModelClusters({ &left, &right });
		ASSERT_TRUE(left.clusters && right.clusters);
		EXPECT_EQ(left.clusters->clusters.size(), a.clusters.size());
		EXPECT_EQ(right.clusters->stats.rootTriangles, b.stats.rootTriangles);
		std::filesystem::remove(clusterMeshFile(keyA));
		std::filesystem::remove(clusterMeshFile(keyB));
	}

	// A place is where a vertex is, whatever the sign of a zero: -0 in one part and +0 in another meet.
	TEST(ClusterMesh, MinusZeroIsThePlaceOfZero) {
		Mesh<Vertex3D> one;
		one.vertices.edit() = { vertexAt(-0.f, 0.f, -0.f), vertexAt(1.f, 0.f, 0.f), vertexAt(0.f, 0.f, 1.f) };
		one.indices = { 0, 1, 2 };
		Mesh<Vertex3D> other;
		other.vertices.edit() = { vertexAt(0.f, -0.f, 0.f), vertexAt(-1.f, 0.f, 0.f), vertexAt(0.f, 0.f, -1.f) };
		other.indices = { 0, 2, 1 };
		const auto shared = sharedVertices({ &one, &other });
		EXPECT_EQ(shared[0], (std::vector<uint8_t>{ 1, 0, 0 }));
		EXPECT_EQ(shared[1], (std::vector<uint8_t>{ 1, 0, 0 }));
	}

	// A model's meshes get their clusters as it loads when the engine is told to make them, and none when it is not. Each
	// read from its file anew (reload), whatever another test loaded it with before.
	TEST(ClusterMesh, TheLoaderGivesAModelsMeshesClustersWhenAsked) {
		bool& wanted = Params::value("Geometry", "clusters", false);
		const bool was = wanted;
		wanted = false;
		auto* plain = AssetsModule::ModelLoader::instance()->reload("../tests/data/models/churn/churn.dae");
		wanted = true;
		auto* clustered = AssetsModule::ModelLoader::instance()->reload("../tests/data/models/churn/churn.fbx");
		wanted = was;
		ASSERT_TRUE(plain && clustered);
		for (const auto* part : plain->getLODs()->front().meshes) {
			EXPECT_FALSE(part->mesh.clusters) << part->nodeName;
		}
		size_t cut = 0;
		for (const auto* part : clustered->getLODs()->front().meshes) {
			ASSERT_TRUE(part->mesh.clusters) << part->nodeName;
			std::string why;
			EXPECT_TRUE(validateClusterMesh(*part->mesh.clusters, part->mesh.vertices.size(), &why)) << part->nodeName << ": " << why;
			cut += *part->mesh.clusters ? 1 : 0;
		}
		EXPECT_GT(cut, 0u);
	}

	// Told which vertices to keep, a mesh lets the rest of its border go: the coarsest is coarser, and still no view draws
	// an edge inside it.
	TEST(ClusterMesh, ABorderNotKeptIsSimplifiedWithoutOpeningInside) {
		const auto mesh = sheet(64);
		ClusterMeshOptions free;
		free.kept.assign(mesh.vertices.size(), 0);
		const auto kept = buildClusterMesh(mesh);
		const auto c = buildClusterMesh(mesh, free);
		ASSERT_TRUE(kept && c);
		expectValid(c, mesh);
		EXPECT_LT(c.stats.rootTriangles, kept.stats.rootTriangles);
		const auto place = placesOf(mesh);
		std::set<unsigned> border;
		for (const auto& [e, n] : edgeOf(Triangles(mesh.indices.begin(), mesh.indices.end()), place)) {
			border.insert(e.first);
			border.insert(e.second);
		}
		const auto share = sharesOf(c, mesh);
		const auto [centre, radius] = extentOf(mesh);
		for (const float distance : { 0.5f, 2.f, 8.f, 30.f, 200.f, 1e5f }) {
			const auto view = camera(centre + Math::Vec3{ 0.f, distance * radius, 0.f }, 60.f, 1080.f, 1.f);
			const auto chosen = Render::selectClusters(c, view);
			EXPECT_EQ(chosen, Render::walkClusters(c, view));
			for (const auto& [e, n] : edgeOf(trianglesOf(c, chosen), place)) {
				EXPECT_TRUE(border.contains(e.first) && border.contains(e.second)) << "an edge inside the sheet at " << distance;
			}
			EXPECT_NEAR(coverOf(c, share, chosen, view), 1.0, 1e-6);
		}
	}

	// A skinned sheet whose two halves hang from two bones: clustered whole, its bounds those of its rest pose.
	TEST(ClusterMesh, ASkinnedMeshIsClusteredWhole) {
		auto mesh = sheet(48);
		for (auto& v : mesh.vertices.edit()) {
			const float side = std::clamp((v.position[0] - 4.f) / 2.f, 0.f, 1.f);
			v.boneIDs[0] = 0;
			v.weights[0] = 1.f - side;
			v.boneIDs[1] = 1;
			v.weights[1] = side;
		}
		const auto c = buildClusterMesh(mesh);
		ASSERT_EQ(c.kind, ClusterMeshKind::Clustered);
		EXPECT_TRUE(c.skinned);
		expectValid(c, mesh);
		sweep(c, mesh, "skinned sheet");
	}

	// A sheet hung from a chain of four bones along x, each blended into the next over a metre round its joint, and a
	// strip of it along the far edge from none.
	constexpr float kJoints[] = { 2.5f, 5.f, 7.5f };
	Mesh<Vertex3D> chainSheet() {
		auto mesh = sheet(64);
		for (auto& v : mesh.vertices.edit()) {
			const float x = v.position[0];
			if (v.position[2] > 9.f) {
				continue;
			}
			int bone = 0;
			while (bone < 3 && x > kJoints[bone]) {
				++bone;
			}
			// Blended with the bone across the nearest joint, half and half at it.
			const int other = bone > 0 && (bone == 3 || x - kJoints[bone - 1] < kJoints[bone] - x) ? bone - 1 : bone + 1;
			const float joint = kJoints[(std::min)(bone, other)];
			const float across = std::clamp(0.5f - std::abs(x - joint), 0.f, 0.5f);
			v.boneIDs[0] = bone;
			v.weights[0] = 1.f - across;
			v.boneIDs[1] = other;
			v.weights[1] = across;
		}
		return mesh;
	}

	// The chain's bones in a pose: the first turned and moved anywhere, each next turned about its joint (the line along
	// z through it) by up to `bend` radians and about a random way through it by a little more.
	std::vector<Math::Mat4> chainPose(std::mt19937& random, const float bend) {
		std::uniform_real_distribution<float> unit(-1.f, 1.f);
		const auto turnAbout = [](const Math::Vec3& at, Math::Vec3 axis, const float angle) {
			axis = axis / Math::length(axis);
			const float c = std::cos(angle);
			const float s = std::sin(angle);
			const float t = 1.f - c;
			Math::Mat4 m{ 1.f };
			m[0] = Math::Vec4(t * axis[0] * axis[0] + c, t * axis[0] * axis[1] + s * axis[2], t * axis[0] * axis[2] - s * axis[1], 0.f);
			m[1] = Math::Vec4(t * axis[0] * axis[1] - s * axis[2], t * axis[1] * axis[1] + c, t * axis[1] * axis[2] + s * axis[0], 0.f);
			m[2] = Math::Vec4(t * axis[0] * axis[2] + s * axis[1], t * axis[1] * axis[2] - s * axis[0], t * axis[2] * axis[2] + c, 0.f);
			const Math::Vec3 moved = Math::Vec3(m * Math::Vec4(at[0], at[1], at[2], 1.f));
			m[3] = Math::Vec4(at[0] - moved[0], at[1] - moved[1], at[2] - moved[2], 1.f);
			return m;
		};
		std::vector<Math::Mat4> pose(4);
		pose[0] = turnAbout({ 5.f, 0.f, 5.f }, { unit(random), unit(random), unit(random) + 2.f }, kPi * unit(random));
		pose[0][3] += Math::Vec4(20.f * unit(random), 5.f * unit(random), 20.f * unit(random), 0.f);
		for (int k = 1; k < 4; ++k) {
			const Math::Vec3 joint{ kJoints[k - 1], 0.f, 5.f };
			pose[k] = pose[k - 1] * turnAbout(joint, { 0.f, 0.f, 1.f }, bend * unit(random))
				* turnAbout(joint, { unit(random), unit(random), unit(random) + 0.01f }, 0.5f * bend * unit(random));
		}
		return pose;
	}

	// A vertex where the vertex shader skins it in a pose of rigid bones (sfe_skin.glsl's dual quaternions), in the mesh's space.
	Math::Vec3 skinnedAt(const Vertex3D& v, const std::vector<Math::Mat4>& pose) {
		using Quat = std::array<float, 4>; // x, y, z, w
		const auto mul = [](const Quat& a, const Quat& b) -> Quat {
			return { a[3] * b[0] + b[3] * a[0] + a[1] * b[2] - a[2] * b[1], a[3] * b[1] + b[3] * a[1] + a[2] * b[0] - a[0] * b[2],
				a[3] * b[2] + b[3] * a[2] + a[0] * b[1] - a[1] * b[0], a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2] };
		};
		const auto quatOf = [](const Math::Mat4& m) -> Quat {
			const float t = m[0][0] + m[1][1] + m[2][2];
			if (t > 0.f) {
				const float s = std::sqrt(t + 1.f) * 2.f;
				return { (m[1][2] - m[2][1]) / s, (m[2][0] - m[0][2]) / s, (m[0][1] - m[1][0]) / s, 0.25f * s };
			}
			if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
				const float s = std::sqrt(1.f + m[0][0] - m[1][1] - m[2][2]) * 2.f;
				return { 0.25f * s, (m[1][0] + m[0][1]) / s, (m[2][0] + m[0][2]) / s, (m[1][2] - m[2][1]) / s };
			}
			if (m[1][1] > m[2][2]) {
				const float s = std::sqrt(1.f + m[1][1] - m[0][0] - m[2][2]) * 2.f;
				return { (m[1][0] + m[0][1]) / s, 0.25f * s, (m[2][1] + m[1][2]) / s, (m[2][0] - m[0][2]) / s };
			}
			const float s = std::sqrt(1.f + m[2][2] - m[0][0] - m[1][1]) * 2.f;
			return { (m[2][0] + m[0][2]) / s, (m[2][1] + m[1][2]) / s, 0.25f * s, (m[0][1] - m[1][0]) / s };
		};
		Quat real{}, dual{}, pivot{};
		float weight = 0.f;
		for (int k = 0; k < 4; ++k) {
			if (v.weights[k] <= 0.f || v.boneIDs[k] < 0) {
				continue;
			}
			const Math::Mat4& bone = pose[static_cast<size_t>(v.boneIDs[k])];
			Quat turn = quatOf(bone);
			if (weight <= 0.f) {
				pivot = turn;
			}
			else if (turn[0] * pivot[0] + turn[1] * pivot[1] + turn[2] * pivot[2] + turn[3] * pivot[3] < 0.f) {
				turn = { -turn[0], -turn[1], -turn[2], -turn[3] };
			}
			const Quat move = mul({ bone[3][0], bone[3][1], bone[3][2], 0.f }, turn);
			for (int i = 0; i < 4; ++i) {
				real[i] += turn[i] * v.weights[k];
				dual[i] += 0.5f * move[i] * v.weights[k];
			}
			weight += v.weights[k];
		}
		const Math::Vec3 p{ v.position[0], v.position[1], v.position[2] };
		const float size = std::sqrt(real[0] * real[0] + real[1] * real[1] + real[2] * real[2] + real[3] * real[3]);
		if (weight <= 0.f || size < 1e-6f) {
			return p;
		}
		for (int i = 0; i < 4; ++i) {
			real[i] /= size;
			dual[i] /= size;
		}
		const Quat turned = mul(mul(real, { p[0], p[1], p[2], 0.f }), { -real[0], -real[1], -real[2], real[3] });
		const Quat moved = mul(dual, { -real[0], -real[1], -real[2], real[3] });
		return { turned[0] + 2.f * moved[0], turned[1] + 2.f * moved[1], turned[2] + 2.f * moved[2] };
	}

	// A skinned mesh's clusters, groups and nodes name the bones that move them, a vertex no bone moves by kNoBone, every
	// group all its members' and those under them (validate). In any pose of its bones, from every view of the sweep,
	// what is drawn covers it once, the walk finds what the rule picks and no group shows as less than one under it; in
	// its rest pose it is drawn as without one.
	TEST(ClusterMesh, ASkinnedMeshIsDrawnOnceInAnyPose) {
		const auto mesh = chainSheet();
		const auto c = buildClusterMesh(mesh);
		ASSERT_EQ(c.kind, ClusterMeshKind::Clustered);
		ASSERT_TRUE(c.skinned);
		expectValid(c, mesh);
		EXPECT_EQ(std::set<uint32_t>(c.bones.begin(), c.bones.end()), (std::set<uint32_t>{ 0, 1, 2, 3, ClusterMesh::kNoBone }));
		size_t oneBone = 0;
		for (const auto& cluster : c.clusters) {
			oneBone += cluster.bones.count == 1 ? 1 : 0;
		}
		EXPECT_GT(oneBone, 0u) << "no cluster on one bone";
		EXPECT_LT(oneBone, c.clusters.size()) << "no cluster on more than one";

		const std::vector<Math::Mat4> rest(4, Math::Mat4{ 1.f });
		for (const float distance : { 1.f, 8.f, 40.f, 300.f }) {
			auto view = camera({ 5.f + distance, 3.f, 5.f }, 60.f, 1080.f, 1.f);
			const auto without = Render::selectClusters(c, view);
			view.pose = &rest;
			EXPECT_EQ(Render::selectClusters(c, view), without) << distance;
		}
		std::mt19937 random(309);
		for (int k = 0; k < 6; ++k) {
			const auto pose = chainPose(random, 0.3f * static_cast<float>(k));
			sweep(c, mesh, "chain in pose " + std::to_string(k), {}, &pose);
		}
	}

	// In any pose every vertex of a skinned mesh, skinned as the vertex shader skins it, lies inside the sphere the walk
	// culls its cluster by, and inside each node's above it: the walk never culls what is in view.
	TEST(ClusterMesh, ASkinnedClusterIsCulledWhereItsVerticesAre) {
		const auto mesh = chainSheet();
		const auto c = buildClusterMesh(mesh);
		ASSERT_EQ(c.kind, ClusterMeshKind::Clustered);
		// The clusters under each node.
		std::vector<std::vector<uint32_t>> under(c.nodes.size());
		for (size_t n = c.nodes.size(); n-- > 0;) {
			const auto& node = c.nodes[n];
			for (uint32_t k = node.first; k < node.first + node.count; ++k) {
				if (node.leaf) {
					under[n].push_back(k);
				}
				else {
					under[n].insert(under[n].end(), under[k].begin(), under[k].end());
				}
			}
		}
		std::mt19937 random(2309);
		for (int k = 0; k < 8; ++k) {
			const auto pose = chainPose(random, 0.25f * static_cast<float>(k));
			ClusterView view;
			view.pose = &pose;
			view.model[0] *= 1.5f;
			view.model[1] *= 1.5f;
			view.model[2] *= 1.5f;
			view.model[3] = Math::Vec4(3.f, -2.f, 7.f, 1.f);
			std::vector<Math::Vec3> skinned(mesh.vertices.size());
			for (size_t v = 0; v < mesh.vertices.size(); ++v) {
				const Math::Vec3 at = skinnedAt(mesh.vertices.read()[v], pose);
				skinned[v] = Math::Vec3(view.model * Math::Vec4(at[0], at[1], at[2], 1.f));
			}
			const auto holds = [&](const Math::Vec4& sphere, const uint32_t cluster) {
				const auto& made = c.clusters[cluster];
				float out = 0.f;
				for (uint32_t i = made.firstVertex; i < made.firstVertex + made.vertexCount; ++i) {
					out = (std::max)(out, Math::length(skinned[c.vertices[i]] - Math::Vec3(sphere)) - sphere[3]);
				}
				return out;
			};
			for (uint32_t i = 0; i < c.clusters.size(); ++i) {
				EXPECT_LE(holds(Render::clusterWorldSphere(c, i, view), i), 1e-4f * (1.f + Render::clusterWorldSphere(c, i, view)[3]))
					<< "pose " << k << ", cluster " << i;
			}
			for (uint32_t n = 0; n < c.nodes.size(); ++n) {
				const auto sphere = Render::clusterNodeWorldSphere(c, n, view);
				for (const uint32_t i : under[n]) {
					EXPECT_LE(holds(sphere, i), 1e-4f * (1.f + sphere[3])) << "pose " << k << ", node " << n << ", cluster " << i;
				}
			}
		}
	}

	// Farther off, never more triangles; inside the near plane the mesh as it is; past every error, its roots alone.
	TEST(ClusterMeshCut, CoarserFartherFromTheMeshAsItIsToItsRoots) {
		const auto mesh = ball(48, 96);
		const auto c = buildClusterMesh(mesh);
		ASSERT_TRUE(c);
		size_t last = SIZE_MAX;
		for (float distance = 4.f; distance < 1e5f; distance *= 1.3f) {
			const auto view = camera({ distance, 0.f, 0.f }, 60.f, 1080.f, 1.f);
			const size_t drawn = trianglesOf(c, Render::selectClusters(c, view)).size() / 3;
			EXPECT_LE(drawn, last) << distance;
			last = drawn;
		}
		auto inside = camera({ 10.f, 0.f, 0.f }, 60.f, 1080.f, 1.f);
		inside.nearPlane = 1e6f;
		std::vector<uint32_t> own;
		std::vector<uint32_t> roots;
		for (uint32_t i = 0; i < c.clusters.size(); ++i) {
			if (c.clusters[i].self == ClusterMesh::kNoGroup) {
				own.push_back(i);
			}
			if (c.clusters[i].parent == ClusterMesh::kNoGroup) {
				roots.push_back(i);
			}
		}
		EXPECT_EQ(Render::selectClusters(c, inside), own);
		EXPECT_EQ(Render::selectClusters(c, camera({ 1e9f, 0.f, 0.f }, 60.f, 1080.f, 1.f)), roots);
	}

	// Twice as large seen from twice as far is the same cut; more lines, a narrower field of view, a lower threshold or more
	// of a shadow map's texels a unit, never fewer triangles.
	TEST(ClusterMeshCut, ScaleLinesFieldOfViewAndProjection) {
		const auto mesh = ball(48, 96);
		const auto c = buildClusterMesh(mesh);
		ASSERT_TRUE(c);
		const auto count = [&](const ClusterView& view) { return trianglesOf(c, Render::selectClusters(c, view)).size() / 3; };
		for (const float distance : { 6.f, 20.f, 60.f, 200.f }) {
			const auto near = camera({ distance, 1.f, 2.f }, 60.f, 1080.f, 1.f);
			auto doubled = camera({ 2.f * distance, 2.f, 4.f }, 60.f, 1080.f, 1.f);
			doubled.model = Math::Mat4{ 1.f };
			for (int a = 0; a < 3; ++a) {
				doubled.model[a][a] = 2.f;
			}
			doubled.nearPlane = 2.f * near.nearPlane;
			EXPECT_EQ(Render::selectClusters(c, near), Render::selectClusters(c, doubled)) << distance;
			const auto plain = camera({ distance, 0.f, 0.f }, 60.f, 1080.f, 1.f);
			EXPECT_GE(count(camera({ distance, 0.f, 0.f }, 60.f, 2160.f, 1.f)), count(plain));
			EXPECT_GE(count(camera({ distance, 0.f, 0.f }, 20.f, 1080.f, 1.f)), count(plain));
			EXPECT_GE(count(camera({ distance, 0.f, 0.f }, 60.f, 1080.f, 0.5f)), count(camera({ distance, 0.f, 0.f }, 60.f, 1080.f, 2.f)));
			// Each step of bias as half the lines; where the eye looks, nothing.
			auto biased = plain;
			biased.bias = 1;
			EXPECT_EQ(Render::selectClusters(c, biased), Render::selectClusters(c, camera({ distance, 0.f, 0.f }, 60.f, 540.f, 1.f))) << distance;
			// A shadow map's texels never show an error as more than the camera does: never more triangles than the camera's.
			auto shadow = plain;
			shadow.texelsPerMetre = 50.f;
			EXPECT_LE(count(shadow), count(plain)) << distance;
		}
		size_t last = 0;
		for (float pixelsPerUnit = 0.01f; pixelsPerUnit < 1e5f; pixelsPerUnit *= 2.f) {
			const size_t drawn = count(shadowMap(pixelsPerUnit));
			EXPECT_GE(drawn, last) << pixelsPerUnit;
			last = drawn;
		}
	}

	// With a frustum the walk still finds what the rule picks: whole nodes outside it are passed over, nothing inside is.
	TEST(ClusterMeshCut, TheWalkCullsAsTheRuleDoes) {
		const auto mesh = sheet(64);
		const auto c = buildClusterMesh(mesh);
		ASSERT_TRUE(c);
		for (const float x : { -5.f, 0.f, 5.f, 12.f }) {
			for (const float height : { 1.f, 4.f, 15.f }) {
				// Looking down -z from beyond the sheet's far side, so part of it is out of the field of view.
				const Math::Vec3 eye{ x, height, 14.f };
				Math::Mat4 viewMatrix{ 1.f };
				viewMatrix[3] = Math::Vec4(-eye[0], -eye[1], -eye[2], 1.f);
				const auto frustum = FrustumModule::createFrustum(Math::perspectiveRH_NO(40.f * kPi / 180.f, 1.f, 0.05f, 500.f) * viewMatrix);
				auto view = camera(eye, 40.f, 1080.f, 1.f);
				view.frustum = &frustum;
				const auto chosen = Render::selectClusters(c, view);
				EXPECT_EQ(chosen, Render::walkClusters(c, view)) << x << ", " << height;
				view.frustum = nullptr;
				EXPECT_LE(chosen.size(), Render::selectClusters(c, view).size());
			}
		}
	}

	// The walk of the cluster pass (cluster_walk.cs) over a mesh's part of the registry's pool, by its rule
	// (sfe_clusters.glsl's sfeClusterSpherePixels): the root first, a tier at a time, a node gone into while any cluster under
	// it may be drawn, a leaf's clusters tried one by one. Its clusters as the part numbers them, ascending; the widest tier
	// it took.
	std::pair<std::vector<uint32_t>, size_t> poolWalk(const ClusterPoolPart& part, const uint32_t firstCluster, const uint32_t firstNode,
		const ClusterView& view) {
		using namespace Render::ClusterLodRule;
		const auto pixels = [&](const float error, const vec4& sphere) {
			if (error <= 0.f || error >= kSfeClusterNever) {
				return error <= 0.f ? 0.f : kSfeClusterNever;
			}
			const Math::Vec3 centre{ sphere[0], sphere[1], sphere[2] };
			const float depth = Math::length(centre - view.eye) - sphere[3];
			return sfeClusterViewPixels(error, depth, view.pixelsPerUnit, view.nearPlane, view.bias, view.texelsPerMetre);
		};
		std::vector<uint32_t> drawn;
		size_t widest = 0;
		std::vector<uint32_t> tier{ firstNode };
		while (!tier.empty()) {
			widest = (std::max)(widest, tier.size());
			std::vector<uint32_t> next;
			for (const uint32_t id : tier) {
				const auto& node = part.nodes[id - firstNode];
				if (!sfeClusterNodeNeeded(pixels(node.parentError, node.lodBounds), pixels(node.parentLost, node.lodBounds), view.threshold,
						view.lostThreshold)) {
					continue;
				}
				for (uint32_t c = node.first; c < node.first + node.count; ++c) {
					if (!node.leaf) {
						next.push_back(c);
						continue;
					}
					const auto& cluster = part.clusters[c - firstCluster];
					if (sfeClusterDrawn(pixels(cluster.selfError, cluster.lodSelf), pixels(cluster.selfLost, cluster.lodSelf),
							pixels(cluster.parentError, cluster.lodParent), pixels(cluster.parentLost, cluster.lodParent), view.threshold,
							view.lostThreshold)) {
						drawn.push_back(c - firstCluster);
					}
				}
			}
			tier = std::move(next);
		}
		std::sort(drawn.begin(), drawn.end());
		return { drawn, widest };
	}

	// A mesh's clusters in the registry's pool (clusterPoolPart) keep their own as they were made, every id the pool's from
	// where the mesh's part starts in each of its lists, the triangles' corners a byte each; and the walk the cluster pass
	// takes over them picks from every view what the CPU's walk does (walkClusters), its tiers no wider than the pass holds.
	TEST(ClusterPool, APartIsTheMeshsClustersInThePoolsIds) {
		auto mesh = ball(48, 96);
		markOneSided(mesh);
		const auto c = buildClusterMesh(mesh);
		ASSERT_TRUE(c);
		constexpr uint32_t kMesh = 7, kCluster = 100, kNode = 50, kVertex = 1000, kTriangle = 2000;
		const auto part = clusterPoolPart(c, kMesh, kCluster, kNode, kVertex, kTriangle);
		ASSERT_EQ(part.clusters.size(), c.clusters.size());
		ASSERT_EQ(part.nodes.size(), c.nodes.size());
		EXPECT_EQ(part.vertices, c.vertices);
		ASSERT_EQ(part.triangles.size() * 3, c.triangles.size());
		for (size_t t = 0; t < part.triangles.size(); ++t) {
			for (uint32_t corner = 0; corner < 3; ++corner) {
				ASSERT_EQ((part.triangles[t] >> (8 * corner)) & 0xFFu, c.triangles[3 * t + corner]) << t;
			}
		}
		for (size_t i = 0; i < c.clusters.size(); ++i) {
			const auto& made = c.clusters[i];
			const auto& kept = part.clusters[i];
			EXPECT_EQ(kept.firstVertex, kVertex + made.firstVertex);
			EXPECT_EQ(kept.firstTriangle, kTriangle + made.firstTriangle);
			EXPECT_EQ(kept.triangleCount, made.triangleCount);
			EXPECT_EQ(kept.mesh, kMesh);
			EXPECT_EQ(kept.bounds[3], made.bounds.radius);
			EXPECT_EQ(kept.cone[3], made.coneCutoff);
			EXPECT_EQ(kept.selfError, made.self == ClusterMesh::kNoGroup ? 0.f : c.groups[made.self].error);
			EXPECT_EQ(kept.parentError, made.parent == ClusterMesh::kNoGroup ? ClusterMesh::kNever : c.groups[made.parent].error);
			EXPECT_EQ(kept.selfLost, made.self == ClusterMesh::kNoGroup ? 0.f : c.groups[made.self].lost);
			EXPECT_EQ(kept.parentLost, made.parent == ClusterMesh::kNoGroup ? ClusterMesh::kNever : c.groups[made.parent].lost);
		}
		for (size_t n = 0; n < c.nodes.size(); ++n) {
			EXPECT_EQ(part.nodes[n].first, (c.nodes[n].leaf ? kCluster : kNode) + c.nodes[n].first) << n;
			EXPECT_EQ(part.nodes[n].count, c.nodes[n].count);
			EXPECT_EQ(part.nodes[n].parentError, c.nodes[n].parentError);
			EXPECT_EQ(part.nodes[n].parentLost, c.nodes[n].parentLost);
		}
		EXPECT_GE(part.widestTier, 1u);
		EXPECT_LE(part.widestTier, kClusterTier);
		EXPECT_TRUE(part.skins.empty()) << "a rigid mesh's part with skin words";
		EXPECT_EQ(part.clusterSkin, 0u);

		size_t widest = 0;
		for (const float distance : { 0.5f, 4.f, 12.f, 40.f, 150.f, 600.f }) {
			for (const auto& way : { Math::Vec3{ 1.f, 0.f, 0.f }, Math::Vec3{ 0.f, 0.6f, 0.8f }, Math::Vec3{ -0.36f, -0.48f, 0.8f } }) {
				for (const auto& view : { camera(way * (3.f + distance), 60.f, 1080.f, 1.f), camera(way * (3.f + distance), 60.f, 2160.f, 2.f),
						shadowMap(distance) }) {
					const auto [drawn, tier] = poolWalk(part, kCluster, kNode, view);
					EXPECT_EQ(drawn, Render::walkClusters(c, view)) << distance << " away";
					widest = (std::max)(widest, tier);
				}
			}
		}
		EXPECT_LE(widest, part.widestTier);
	}

	// A skinned mesh's part says which bones move each cluster: a record of four words a cluster, where its mesh's entry
	// (clusterSkin) says, its lists among the pool's skin words as the mesh's runs; each node its own two; and each vertex
	// list begins with where the mesh's vertices start in the streams.
	TEST(ClusterPool, ASkinnedPartSaysWhichBonesMoveEachCluster) {
		const auto mesh = chainSheet();
		const auto c = buildClusterMesh(mesh);
		ASSERT_TRUE(c.skinned);
		constexpr uint32_t kMesh = 3, kCluster = 100, kNode = 50, kVertex = 1000, kTriangle = 2000, kSkin = 40, kBase = 5000;
		const auto part = clusterPoolPart(c, kMesh, kCluster, kNode, kVertex, kTriangle, kSkin, kBase);
		ASSERT_EQ(part.clusters.size(), c.clusters.size());
		ASSERT_GE(part.skins.size(), 4 * c.clusters.size());
		EXPECT_EQ(part.clusterSkin + 4u * kCluster, kSkin);
		const auto listAt = [&](const uint32_t at) {
			std::vector<uint32_t> out;
			if (at == 0) {
				return out;
			}
			EXPECT_GE(at, kSkin + 4 * c.clusters.size());
			const size_t i = at - kSkin;
			if (i >= part.skins.size() || i + 1 + part.skins[i] > part.skins.size()) {
				ADD_FAILURE() << "a list past the part's words: " << at;
				return out;
			}
			out.assign(part.skins.begin() + static_cast<ptrdiff_t>(i) + 1, part.skins.begin() + static_cast<ptrdiff_t>(i + 1 + part.skins[i]));
			return out;
		};
		const auto runOf = [&](const ClusterBones& run) {
			return std::vector<uint32_t>(c.bones.begin() + run.first, c.bones.begin() + run.first + run.count);
		};
		for (uint32_t i = 0; i < c.clusters.size(); ++i) {
			const auto& made = c.clusters[i];
			const uint32_t* record = part.skins.data() + (part.clusterSkin + 4u * (kCluster + i) - kSkin);
			EXPECT_EQ(listAt(record[0]), runOf(made.bones)) << i;
			EXPECT_EQ(listAt(record[1]), made.self == ClusterMesh::kNoGroup ? runOf(made.bones) : runOf(c.groups[made.self].bones)) << i;
			EXPECT_EQ(listAt(record[2]), made.parent == ClusterMesh::kNoGroup ? std::vector<uint32_t>{} : runOf(c.groups[made.parent].bones)) << i;
			EXPECT_EQ(record[3], made.bones.count == 1 ? 1u : 0u) << i;
			const uint32_t list = part.clusters[i].firstVertex - kVertex;
			ASSERT_LT(list + made.vertexCount, part.vertices.size() + 1);
			EXPECT_EQ(part.vertices[list], kBase) << i;
			EXPECT_TRUE(std::equal(c.vertices.begin() + made.firstVertex, c.vertices.begin() + made.firstVertex + made.vertexCount,
				part.vertices.begin() + list + 1)) << i;
		}
		for (size_t n = 0; n < c.nodes.size(); ++n) {
			EXPECT_EQ(listAt(part.nodes[n].bones), runOf(c.nodes[n].bones)) << n;
			EXPECT_EQ(listAt(part.nodes[n].lodBones), runOf(c.nodes[n].lodBones)) << n;
		}
	}

	// A crown of loose pieces as a model makes it goes down as its levels of detail do (buildMeshLods): a group drops its
	// narrowest pieces whole, the mesh's widest few never. A piece gone counts in its group's error by its width, so from
	// any view a piece is gone only where its width shows within the threshold at its own distance; a twig gone counts in
	// what the group has lost too, held to its own budget, and a view that allows nothing lost draws every twig however far
	// off while the cards still go. The walk finds what the rule picks.
	// Where another section of the model meets a loose piece -- needles held at a twig's end -- the piece keeps those places
	// where they are while it is drawn, and still goes whole, the places with it: they hold its shape, not the piece.
	TEST(ClusterMesh, LoosePiecesGoWithTheirKeptPlaces) {
		const Crown made = crown(600, 60);
		const auto& mesh = made.mesh;
		ClusterMeshOptions options;
		options.kept.assign(mesh.vertices.size(), 0);
		for (size_t p = 0; p < made.width.size(); ++p) {
			options.kept[made.first[p]] = options.kept[made.first[p] + 1] = 1;
		}
		const auto c = buildClusterMesh(mesh, options);
		ASSERT_TRUE(c) << static_cast<int>(c.kind) << " " << c.why;
		expectValid(c, mesh);
		EXPECT_GT(c.stats.piecesGone, 0u);
		EXPECT_LT(c.stats.rootTriangles * 3, c.stats.triangles);
		sweep(c, mesh, "crown held at its ends", options.kept);
	}

	// A mesh of loose cards alike, each as wide as the widest: from far enough every one of them goes, and the graph has
	// no root -- what replaces the last groups is nothing, drawn where the cards' width no longer shows.
	TEST(ClusterMesh, AMeshOfLoosePiecesMayGoWhole) {
		const auto mesh = cards(600);
		ClusterMeshOptions options;
		options.kept.assign(mesh.vertices.size(), 0);
		const auto c = buildClusterMesh(mesh, options);
		ASSERT_TRUE(c) << static_cast<int>(c.kind) << " " << c.why;
		expectValid(c, mesh);
		EXPECT_EQ(c.stats.rootTriangles, 0u);
		sweep(c, mesh, "cards gone whole", options.kept);
		const auto [centre, radius] = extentOf(mesh);
		const auto near = camera(centre + Math::Vec3{ 0.f, 1.f, 0.f } * (2.f * radius), 60.f, 1080.f, 1.f);
		EXPECT_FALSE(Render::walkClusters(c, near).empty());
		const auto far = camera(centre + Math::Vec3{ 0.f, 1.f, 0.f } * (1e5f * radius), 60.f, 1080.f, 1.f);
		EXPECT_TRUE(Render::walkClusters(c, far).empty());
		EXPECT_TRUE(Render::selectClusters(c, far).empty());
	}

	TEST(ClusterMesh, LoosePiecesGoNarrowestFirst) {
		const Crown made = crown(600, 60);
		const auto& mesh = made.mesh;
		ClusterMeshOptions options;
		options.kept.assign(mesh.vertices.size(), 0);
		const auto c = buildClusterMesh(mesh, options);
		ASSERT_TRUE(c) << static_cast<int>(c.kind) << " " << c.why;
		expectValid(c, mesh);
		EXPECT_GT(c.stats.piecesGone, 0u);
		EXPECT_LT(c.stats.rootTriangles * 3, c.stats.triangles);
		// Every cut covers it once with what went, and opens nothing inside.
		sweep(c, mesh, "crown", options.kept);
		const size_t pieces = made.width.size();

		const auto [centre, radius] = extentOf(mesh);
		const auto present = [&](const std::vector<uint32_t>& ids) {
			std::vector<uint8_t> out(pieces, 0);
			for (const unsigned v : trianglesOf(c, ids)) {
				out[made.pieceOf(v)] = 1;
			}
			return out;
		};
		size_t goneSeen = 0;
		for (const float distance : { 0.3f, 1.f, 2.f, 4.f, 8.f, 16.f, 40.f }) {
			for (const auto& way : { Math::Vec3{ 0.f, 1.f, 0.f }, Math::Vec3{ 0.577f, 0.577f, -0.577f } }) {
				for (const auto& [threshold, lostThreshold] : { std::pair{ 1.f, 0.25f }, std::pair{ 4.f, 1e30f } }) {
					auto view = camera(centre + way * (distance * radius), 60.f, 1080.f, threshold);
					view.lostThreshold = lostThreshold;
					const auto chosen = Render::selectClusters(c, view);
					ASSERT_EQ(chosen, Render::walkClusters(c, view)) << distance;
					const auto drawn = present(chosen);
					for (size_t p = 0; p < pieces; ++p) {
						if (drawn[p]) {
							continue;
						}
						++goneSeen;
						float nearest = 1e30f;
						for (uint32_t v = made.first[p]; v < made.first[p + 1]; ++v) {
							const auto& at = mesh.vertices.read()[v].position;
							nearest = (std::min)(nearest, Math::length(Math::Vec3(at[0], at[1], at[2]) - view.eye));
						}
						const float shown = Render::ClusterLodRule::sfeClusterViewPixels(made.width[p], nearest, view.pixelsPerUnit,
							view.nearPlane, 0u, 0.f);
						const bool twig = p >= made.cards;
						ASSERT_LE(shown, (twig ? (std::min)(threshold, lostThreshold) : threshold) * 1.001f)
							<< (twig ? "twig " : "card ") << p << " gone at " << distance << " radii";
					}
				}
			}
		}
		EXPECT_GT(goneSeen, 0u);

		// From afar, the roots: the widest pieces still there; and with nothing allowed lost, every twig, but not every card.
		auto far = camera(centre + Math::Vec3{ 0.f, 1.f, 0.f } * (1e4f * radius), 60.f, 1080.f, 1.f);
		far.lostThreshold = 1e30f;
		const auto roots = present(Render::walkClusters(c, far));
		std::vector<uint32_t> widest(pieces);
		for (uint32_t p = 0; p < pieces; ++p) {
			widest[p] = p;
		}
		std::partial_sort(widest.begin(), widest.begin() + kLoosePiecesKept, widest.end(),
			[&](const uint32_t a, const uint32_t b) { return made.width[a] > made.width[b]; });
		for (size_t k = 0; k < kLoosePiecesKept; ++k) {
			EXPECT_TRUE(roots[widest[k]]) << "the " << k << "th widest piece is gone";
		}
		far.lostThreshold = 1e-9f;
		const auto chosen = Render::walkClusters(c, far);
		EXPECT_EQ(chosen, Render::selectClusters(c, far));
		const auto kept = present(chosen);
		size_t cards = 0;
		for (size_t p = 0; p < pieces; ++p) {
			if (p >= made.cards) {
				EXPECT_TRUE(kept[p]) << "twig " << p << " gone where nothing may be lost";
			}
			else {
				cards += kept[p];
			}
		}
		EXPECT_LT(cards, made.cards);
	}

	// What cannot be cut is said so: a small mesh, a sheet every vertex of which is kept, and what is no mesh at all.
	TEST(ClusterMesh, WhatIsNotCutSaysWhy) {
		EXPECT_EQ(buildClusterMesh(sheet(8)).kind, ClusterMeshKind::TooSmall);
		const auto held = sheet(32);
		ClusterMeshOptions everyVertex;
		everyVertex.kept.assign(held.vertices.size(), 1);
		const auto still = buildClusterMesh(held, everyVertex);
		EXPECT_EQ(still.kind, ClusterMeshKind::NoGain);
		EXPECT_TRUE(still.clusters.empty());

		auto past = sheet(32);
		past.indices[7] = static_cast<unsigned>(past.vertices.size());
		const auto refused = buildClusterMesh(past);
		EXPECT_EQ(refused.kind, ClusterMeshKind::Invalid);
		EXPECT_FALSE(refused.why.empty());
		auto nowhere = sheet(32);
		nowhere.vertices.edit()[3].position[1] = std::nanf("");
		EXPECT_EQ(buildClusterMesh(nowhere).kind, ClusterMeshKind::Invalid);
		auto torn = sheet(32);
		torn.indices.pop_back();
		EXPECT_EQ(buildClusterMesh(torn).kind, ClusterMeshKind::Invalid);

		// Triangles with two corners at one place are left out and counted.
		auto degenerate = sheet(32);
		degenerate.indices.insert(degenerate.indices.end(), { 0u, 0u, 1u, 5u, 6u, 6u });
		const auto dropped = buildClusterMesh(degenerate);
		ASSERT_TRUE(dropped);
		EXPECT_EQ(dropped.stats.dropped, 2u);
		EXPECT_EQ(dropped.stats.triangles, 32u * 32u * 2u);
	}

	// Made twice, a mesh's clusters are the same to the byte, whatever the workers' order.
	TEST(ClusterMesh, TheSameMeshMakesTheSameClusters) {
		const auto mesh = ball(40, 80);
		const auto a = buildClusterMesh(mesh);
		const auto b = buildClusterMesh(mesh);
		const std::string first = (FileSystem::root() / "cache" / "cluster_test_a.bin").string();
		const std::string second = (FileSystem::root() / "cache" / "cluster_test_b.bin").string();
		std::filesystem::create_directories(FileSystem::root() / "cache");
		ASSERT_TRUE(writeClusterMesh(first, 1, a));
		ASSERT_TRUE(writeClusterMesh(second, 1, b));
		const auto bytes = [](const std::string& path) {
			std::ifstream in(path, std::ios::binary);
			return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		};
		// The time it took is the one thing that may differ: compared with it set alike.
		auto a2 = a;
		auto b2 = b;
		a2.stats.buildMs = b2.stats.buildMs = 0.f;
		ASSERT_TRUE(writeClusterMesh(first, 1, a2));
		ASSERT_TRUE(writeClusterMesh(second, 1, b2));
		EXPECT_EQ(bytes(first), bytes(second));
		std::filesystem::remove(first);
		std::filesystem::remove(second);
	}

	// The cache gives back what it was given, for that mesh and those options only, and a file damaged anywhere is made
	// again rather than read.
	TEST(ClusterMeshCache, WhatIsKeptComesBackAndNothingElse) {
		const auto mesh = sheet(40);
		ClusterMeshOptions options;
		const uint64_t key = clusterMeshKey(mesh, options);
		auto moved = mesh;
		moved.vertices.edit()[10].position[1] += 1e-3f;
		ClusterMeshOptions smaller;
		smaller.maxTriangles = 64;
		smaller.maxVertices = 64;
		EXPECT_NE(key, clusterMeshKey(moved, options));
		EXPECT_NE(key, clusterMeshKey(mesh, smaller));
		auto oneSided = mesh;
		oneSided.oneSided = true;
		EXPECT_NE(key, clusterMeshKey(oneSided, options));
		ClusterMeshOptions keeping;
		keeping.kept.assign(mesh.vertices.size(), 0);
		EXPECT_NE(key, clusterMeshKey(mesh, keeping));
		// What the making reads of a vertex keys it; what else it carries does not.
		for (const int field : { 0, 1, 2, 3 }) {
			auto changed = mesh;
			auto& v = changed.vertices.edit()[7];
			if (field == 0) { v.texCoords[0] += 0.01f; }
			if (field == 1) { v.normal[2] += 0.01f; }
			if (field == 2) { v.boneIDs[0] = 3; }
			if (field == 3) { v.weights[1] = 0.5f; }
			EXPECT_NE(key, clusterMeshKey(changed, options)) << field;
		}
		auto carried = mesh;
		for (auto& v : carried.vertices.edit()) {
			v.tangent = { 1.f, 2.f, 3.f };
			v.biTangent = { 3.f, 2.f, 1.f };
			v.color = { 0.5f, 0.5f, 0.5f, 1.f };
			v.texCoords1 = { 0.25f, 0.75f };
		}
		EXPECT_EQ(key, clusterMeshKey(carried, options));

		const std::string path = clusterMeshFile(key);
		std::filesystem::remove(path);
		const auto made = clusterMeshOf(mesh, options);
		ASSERT_TRUE(made);
		ASSERT_TRUE(std::filesystem::exists(path));
		ClusterMesh read;
		ASSERT_TRUE(readClusterMesh(path, key, mesh.vertices.size(), read));
		const std::string copy = path + ".copy";
		ASSERT_TRUE(writeClusterMesh(copy, key, read));
		std::ifstream x(path, std::ios::binary);
		std::ifstream y(copy, std::ios::binary);
		const std::string kept((std::istreambuf_iterator<char>(x)), std::istreambuf_iterator<char>());
		const std::string again((std::istreambuf_iterator<char>(y)), std::istreambuf_iterator<char>());
		x.close();
		y.close();
		EXPECT_EQ(kept, again);
		std::filesystem::remove(copy);
		ClusterMesh other;
		EXPECT_FALSE(readClusterMesh(path, key + 1, mesh.vertices.size(), other));
		EXPECT_FALSE(readClusterMesh(path, key, 10, other)) << "read for a mesh with fewer vertices than it refers to";

		// A byte changed anywhere, or the file cut short: not read, and made again over it.
		for (const size_t at : { kept.size() / 7, kept.size() / 2, kept.size() - 3 }) {
			std::string damaged = kept;
			damaged[at] = static_cast<char>(damaged[at] ^ 0x10);
			std::ofstream(path, std::ios::binary | std::ios::trunc) << damaged;
			EXPECT_FALSE(readClusterMesh(path, key, mesh.vertices.size(), other)) << at;
		}
		std::ofstream(path, std::ios::binary | std::ios::trunc) << kept.substr(0, kept.size() / 2);
		EXPECT_FALSE(readClusterMesh(path, key, mesh.vertices.size(), other));
		const auto remade = clusterMeshOf(mesh, options);
		ASSERT_TRUE(remade);
		ASSERT_TRUE(readClusterMesh(path, key, mesh.vertices.size(), other));
		std::filesystem::remove(path);
	}

	// The rule in numbers: an error further off shows as less; nothing errs by nothing; a sphere at the near plane shows as
	// the most there is; orthographic pixels do not fall off; drawn is fine enough itself and its replacement not; a scene's
	// view's bias and shadow map.
	TEST(ClusterLodRule, PixelsOfAnError) {
		using namespace Render::ClusterLodRule;
		EXPECT_FLOAT_EQ(sfeClusterPixels(0.01f, 10.f, 540.f, 1u, 0.1f), 0.54f);
		EXPECT_FLOAT_EQ(sfeClusterPixels(0.01f, 20.f, 540.f, 1u, 0.1f), 0.27f);
		EXPECT_EQ(sfeClusterPixels(0.f, 0.f, 540.f, 1u, 0.1f), 0.f);
		EXPECT_EQ(sfeClusterPixels(0.01f, 0.05f, 540.f, 1u, 0.1f), kSfeClusterNever);
		EXPECT_EQ(sfeClusterPixels(0.01f, -3.f, 540.f, 1u, 0.1f), kSfeClusterNever);
		EXPECT_EQ(sfeClusterPixels(kSfeClusterNever, 10.f, 540.f, 1u, 0.1f), kSfeClusterNever);
		EXPECT_FLOAT_EQ(sfeClusterPixels(0.5f, -100.f, 4.f, 0u, 0.1f), 2.f);
		EXPECT_TRUE(sfeClusterDrawn(0.5f, 0.f, 2.f, 0.f, 1.f, 0.25f));
		EXPECT_FALSE(sfeClusterDrawn(1.5f, 0.f, 2.f, 0.f, 1.f, 0.25f));
		EXPECT_FALSE(sfeClusterDrawn(0.5f, 0.f, 1.f, 0.f, 1.f, 0.25f));
		// What a group has lost holds it to a budget of its own: a replacement within the error's but past the lost one's
		// does not pass, so what it replaces is drawn.
		EXPECT_TRUE(sfeClusterDrawn(0.5f, 0.1f, 0.8f, 0.5f, 1.f, 0.25f));
		EXPECT_FALSE(sfeClusterDrawn(0.5f, 0.5f, 0.8f, 0.6f, 1.f, 0.25f));
		EXPECT_TRUE(sfeClusterNodeNeeded(1.5f, 0.f, 1.f, 0.25f));
		EXPECT_TRUE(sfeClusterNodeNeeded(0.5f, 0.3f, 1.f, 0.25f));
		EXPECT_FALSE(sfeClusterNodeNeeded(1.f, 0.25f, 1.f, 0.25f));
		// A scene's view: each step of bias halves the camera's pixels, a shadow map's texels cap them, and at the eye the
		// map's texels alone.
		EXPECT_FLOAT_EQ(sfeClusterViewPixels(0.01f, 10.f, 540.f, 0.1f, 0u, 0.f), 0.54f);
		EXPECT_FLOAT_EQ(sfeClusterViewPixels(0.01f, 10.f, 540.f, 0.1f, 2u, 0.f), 0.135f);
		EXPECT_FLOAT_EQ(sfeClusterViewPixels(0.01f, 10.f, 540.f, 0.1f, 0u, 20.f), 0.2f);
		EXPECT_FLOAT_EQ(sfeClusterViewPixels(0.01f, 10.f, 540.f, 0.1f, 0u, 100.f), 0.54f);
		EXPECT_FLOAT_EQ(sfeClusterViewPixels(0.01f, 0.f, 540.f, 0.1f, 0u, 100.f), 1.f);
		EXPECT_EQ(sfeClusterViewPixels(0.01f, 0.f, 540.f, 0.1f, 3u, 0.f), kSfeClusterNever);
		EXPECT_EQ(ClusterMesh::kNever, kSfeClusterNever) << "ClusterMesh::kNever is not the shader's";
	}

	// The rule's text compiles as a compute shader, as the GPU's walk will take it.
	TEST(ClusterLodRule, TheTextIsGlslToo) {
		std::string rule;
		ASSERT_TRUE(FileSystem::readFile("shaders/sfe_cluster_lod.glsl", rule));
		const std::string source = "#version 450\nlayout(local_size_x = 1) in;\n" + rule + R"(
layout(set = 0, binding = 0, std430) buffer Out { float values[]; };
void main() {
    values[0] = sfeClusterPixels(values[1], values[2], values[3], uint(values[4]), values[5]);
    values[6] = sfeClusterDrawn(values[7], values[8], values[9], values[20], values[21], values[22]) ? 1.0 : 0.0;
    values[10] = sfeClusterNodeNeeded(values[11], values[12], values[23], values[24]) ? 1.0 : 0.0;
    values[13] = sfeClusterViewPixels(values[14], values[15], values[16], values[17], uint(values[18]), values[19]);
}
)";
		EXPECT_FALSE(Render::compileSpirv(Render::ShaderStage::Compute, "cluster_lod_test", source, std::filesystem::path{}).empty());
	}

	// Not a check but a measure, run only when asked: SFE_CLUSTER_MODELS, model files or folders of them separated by ';',
	// each mesh clustered alone (its whole open border kept) and as its model makes it (sharedVertices), each graph's cuts
	// checked from all round; a line a mesh.
	TEST(ClusterMeshReport, Models) {
		std::string all;
#ifdef _WIN32
		char* list = nullptr;
		size_t length = 0;
		if (_dupenv_s(&list, &length, "SFE_CLUSTER_MODELS") == 0 && list) {
			all = list;
			std::free(list);
		}
#else
		const char* list = std::getenv("SFE_CLUSTER_MODELS");
		all = list ? list : "";
#endif
		if (all.empty()) {
			GTEST_SKIP() << "SFE_CLUSTER_MODELS names no models";
		}
		std::vector<std::filesystem::path> files;
		for (size_t from = 0; from <= all.size();) {
			const size_t to = (std::min)(all.find(';', from), all.size());
			const std::filesystem::path path = all.substr(from, to - from);
			from = to + 1;
			if (path.empty()) {
				continue;
			}
			if (std::filesystem::is_directory(path)) {
				for (const auto& entry : std::filesystem::recursive_directory_iterator(path)) {
					const auto ext = entry.path().extension().string();
					if (ext == ".gltf" || ext == ".glb" || ext == ".fbx") {
						files.push_back(entry.path());
					}
				}
			}
			else {
				files.push_back(path);
			}
		}
		std::sort(files.begin(), files.end());
		// What a shadow map of each of these resolutions draws of the mesh in its model at the shadows' thresholds (2 texels
		// moved, 1 lost), by its levels and by its clusters: the cut by the map's texels alone, where the camera asks for more.
		constexpr float kMaps[] = { 7.f, 28.f, 112.f };
		std::printf("%-46s %-22s %8s %8s | %6s %6s %5s %8s %6s %8s | %6s %8s %6s %6s %8s | %15s %15s %15s\n", "model", "mesh", "tris", "chain", "kind", "clus",
			"lvls", "roots", "stuck", "ms", "model", "roots", "stuck", "gone", "ms", "7/m lvl clus", "28/m lvl clus", "112/m lvl clus");
		size_t mapLevels[3]{};
		size_t mapClusters[3]{};
		double msAlone = 0.0;
		double msModel = 0.0;
		size_t triangles = 0;
		size_t rootsAlone = 0;
		size_t rootsModel = 0;
		size_t chainCoarsest = 0;
		size_t clustered = 0;
		const char* kinds[] = { "yes", "small", "nogain", "bad" };
		// A mesh drawn whole is its own coarsest.
		const auto rootsOf = [](const ClusterMesh& c) { return c ? c.stats.rootTriangles : c.stats.triangles; };
		for (const auto& file : files) {
			auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
			if (!model || model->getLODs()->empty()) {
				std::printf("%-46s did not read\n", file.filename().string().c_str());
				continue;
			}
			std::vector<Mesh<Vertex3D>*> meshes;
			for (auto* object : model->getLODs()->front().meshes) {
				meshes.push_back(&object->mesh);
			}
			const auto shared = sharedVertices(meshes);
			for (size_t m = 0; m < meshes.size(); ++m) {
				const auto& mesh = *meshes[m];
				const std::string name = file.filename().string() + " mesh " + std::to_string(m) + " " + model->getLODs()->front().meshes[m]->nodeName;
				// Alone, its whole open border kept; and as the model makes it, keeping only where it meets its other meshes.
				const auto alone = buildClusterMesh(mesh);
				ClusterMeshOptions inModel;
				inModel.kept = shared[m];
				const auto made = buildClusterMesh(mesh, inModel);
				std::string why;
				EXPECT_TRUE(validateClusterMesh(alone, mesh.vertices.size(), &why)) << name << ": " << why;
				EXPECT_TRUE(validateClusterMesh(made, mesh.vertices.size(), &why)) << name << ": " << why;
				if (alone) {
					sweep(alone, mesh, name + " alone");
				}
				if (made) {
					sweep(made, mesh, name + " in its model", shared[m]);
				}
				clustered += alone ? 1 : 0;
				triangles += mesh.indices.size() / 3;
				rootsAlone += rootsOf(alone);
				rootsModel += rootsOf(made);
				// The mesh's own levels' coarsest (buildMeshLods), which the clusters' roots are held up to.
				const size_t chain = (mesh.lodIndices.empty() ? mesh.indices.size() : mesh.lodIndices.back().size()) / 3;
				chainCoarsest += chain;
				msAlone += alone.stats.buildMs;
				msModel += made.stats.buildMs;
				std::string maps;
				for (size_t k = 0; k < std::size(kMaps); ++k) {
					// The mesh's levels' extent, as the cull takes it: its box's diagonal.
					float lo[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
					float hi[3] = { std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
					for (const auto& v : mesh.vertices.read()) {
						for (int a = 0; a < 3; ++a) {
							lo[a] = (std::min)(lo[a], v.position[a]);
							hi[a] = (std::max)(hi[a], v.position[a]);
						}
					}
					const float across = (std::max)(Math::length(Math::Vec3(hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2])), 1e-6f) * kMaps[k];
					size_t level = 0;
					for (size_t l = 1; l <= mesh.lodIndices.size() && l <= mesh.lodErrors.size(); ++l) {
						const bool lostOk = mesh.lodLost.size() < l || mesh.lodLost[l - 1] <= 1.f / across;
						if (mesh.lodErrors[l - 1] <= 2.f / across && lostOk) {
							level = l;
						}
					}
					const size_t byLevels = (level == 0 ? mesh.indices.size() : mesh.lodIndices[level - 1].size()) / 3;
					size_t byClusters = byLevels;
					if (made) {
						auto view = shadowMap(kMaps[k]);
						view.threshold = 2.f;
						view.lostThreshold = 1.f;
						byClusters = trianglesOf(made, Render::selectClusters(made, view)).size() / 3;
					}
					mapLevels[k] += byLevels;
					mapClusters[k] += byClusters;
					char cell[32];
					std::snprintf(cell, sizeof(cell), " %7zu %7zu", byLevels, byClusters);
					maps += cell;
				}
				std::printf("%-46s %-22s %8zu %8zu | %6s %6zu %5u %8u %6u %8.1f | %6s %8u %6u %6u %8.1f |%s\n",
					file.filename().string().substr(0, 46).c_str(), model->getLODs()->front().meshes[m]->nodeName.substr(0, 22).c_str(),
					mesh.indices.size() / 3, chain, kinds[static_cast<int>(alone.kind)], alone.clusters.size(), alone.stats.levels, rootsOf(alone),
					alone.stats.stuckGroups, alone.stats.buildMs, kinds[static_cast<int>(made.kind)], rootsOf(made), made.stats.stuckGroups,
					made.stats.piecesGone, made.stats.buildMs, maps.c_str());
			}
		}
		std::printf("total: %zu triangles, %zu meshes clustered; the coarsest %zu triangles alone, %zu in their models, %zu by their levels; "
			"built in %.0f ms alone, %.0f ms in their models\n", triangles, clustered, rootsAlone, rootsModel, chainCoarsest, msAlone, msModel);
		for (size_t k = 0; k < std::size(kMaps); ++k) {
			std::printf("a shadow map of %.0f texels a metre: %zu triangles by the levels, %zu by the clusters\n", kMaps[k], mapLevels[k], mapClusters[k]);
		}
	}
}
