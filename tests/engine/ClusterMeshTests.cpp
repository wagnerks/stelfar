#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/modelModule/ClusterMesh.h"
#include "assetsModule/modelModule/MeshLod.h"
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
				mesh.vertices.push_back(vertexAt(x, h, z, x / size, z / size));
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
				mesh.vertices.push_back(point(ring, column));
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
					mesh.vertices.push_back(v);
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
			mesh.vertices.push_back(vertexAt(x, 0.f, z));
			mesh.vertices.push_back(vertexAt(x + 0.5f, 0.f, z));
			mesh.vertices.push_back(vertexAt(x + 0.5f, 0.5f, z + 0.1f));
			mesh.vertices.push_back(vertexAt(x, 0.5f, z + 0.1f));
			mesh.indices.insert(mesh.indices.end(), { first, first + 1, first + 2, first, first + 2, first + 3 });
		}
		return mesh;
	}

	// Every vertex's place: the first vertex at its position.
	std::vector<unsigned> placesOf(const Mesh<Vertex3D>& mesh) {
		std::map<std::tuple<float, float, float>, unsigned> first;
		std::vector<unsigned> out(mesh.vertices.size());
		for (unsigned v = 0; v < mesh.vertices.size(); ++v) {
			const auto& p = mesh.vertices[v].position;
			out[v] = first.emplace(std::make_tuple(p[0], p[1], p[2]), v).first->second;
		}
		return out;
	}

	using Triangles = std::vector<unsigned>; // three a triangle, the mesh's vertex ids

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
				const auto& p = mesh.vertices[e.first].position;
				const auto& q = mesh.vertices[e.second].position;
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
			const auto& a = mesh.vertices[triangles[t]].position;
			const auto& b = mesh.vertices[triangles[t + 1]].position;
			const auto& c = mesh.vertices[triangles[t + 2]].position;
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
	// its members held by their own areas. Clusters drawn that cover the mesh once add up to the whole; a part drawn twice
	// or left out does not.
	std::vector<double> sharesOf(const ClusterMesh& c, const Mesh<Vertex3D>& mesh) {
		std::vector<double> share(c.clusters.size(), 0.0);
		for (uint32_t i = 0; i < c.clusters.size(); ++i) {
			if (c.clusters[i].self == ClusterMesh::kNoGroup) {
				share[i] = areaOf(mesh, trianglesOf(c, { i }));
			}
		}
		// A group's members are made by groups before it.
		for (const auto& g : c.groups) {
			double held = 0.0;
			for (uint32_t k = 0; k < g.memberCount; ++k) {
				held += share[c.members[g.firstMember + k]];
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
		return share;
	}

	struct Checked {
		size_t views = 0;
		size_t fewestTriangles = SIZE_MAX;
		size_t mostTriangles = 0;
	};

	// What the edge of a cut must be. Made with the mesh's whole open border kept (keptPlace empty): the mesh's own, all
	// round. Made with only some places kept: the mesh's own wherever both ends of an edge of it are kept, and nowhere off
	// the mesh's open border -- the rest of that border may be simplified, but nothing inside opens.
	struct EdgeRule {
		std::map<std::pair<unsigned, unsigned>, int> edge; // the mesh's own
		std::vector<uint8_t> keptPlace;                    // by place
		std::set<unsigned> border;                         // the places on the mesh's open border
	};

	// One view's cut checked: the walk finds what the rule picks, what is drawn covers the mesh once, its edge is as the
	// rule says, and no group shows its error as less than one under it. False, said why, at the first that does not hold.
	bool checkCut(const ClusterMesh& c, const Mesh<Vertex3D>& mesh, const std::vector<unsigned>& place, const std::vector<double>& share,
		const EdgeRule& rule, const ClusterView& view, Checked& checked, const std::string& said) {
		const auto chosen = Render::selectClusters(c, view);
		if (chosen != Render::walkClusters(c, view)) {
			ADD_FAILURE() << said << ": the walk finds other clusters than the rule";
			return false;
		}
		double whole = 0.0;
		double drawn = 0.0;
		for (uint32_t i = 0; i < c.clusters.size(); ++i) {
			whole += c.clusters[i].self == ClusterMesh::kNoGroup ? share[i] : 0.0;
		}
		for (const uint32_t i : chosen) {
			drawn += share[i];
		}
		if (std::abs(drawn / whole - 1.0) > 1e-6) {
			ADD_FAILURE() << said << ": the mesh is not covered once but " << drawn / whole << " times";
			return false;
		}
		const auto triangles = trianglesOf(c, chosen);
		const auto drawnEdge = edgeOf(triangles, place);
		if (rule.keptPlace.empty() && drawnEdge != rule.edge) {
			ADD_FAILURE() << said << ": what is drawn has an edge the mesh has not, " << edgesApart(mesh, rule.edge, drawnEdge);
			return false;
		}
		if (!rule.keptPlace.empty()) {
			for (const auto& [e, n] : drawnEdge) {
				if (!rule.border.contains(e.first) || !rule.border.contains(e.second)) {
					ADD_FAILURE() << said << ": what is drawn opens inside, " << edgesApart(mesh, rule.edge, drawnEdge);
					return false;
				}
			}
			for (const auto& [e, n] : rule.edge) {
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
			const float pixels = Render::clusterGroupPixels(c, static_cast<uint32_t>(&g - c.groups.data()), view);
			for (uint32_t k = 0; k < g.memberCount; ++k) {
				const uint32_t below = c.clusters[c.members[g.firstMember + k]].self;
				if (Render::clusterGroupPixels(c, below, view) > pixels) {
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
		for (const auto& v : mesh.vertices) {
			for (int a = 0; a < 3; ++a) {
				lo[a] = (std::min)(lo[a], v.position[a]);
				hi[a] = (std::max)(hi[a], v.position[a]);
			}
		}
		const Math::Vec3 centre = (lo + hi) * 0.5f;
		return { centre, Math::length(hi - centre) };
	}

	ClusterView perspective(const Math::Vec3& eye, const Math::Vec3& at, const float fovDegrees, const float lines, const float threshold) {
		ClusterView view;
		view.eye = eye;
		view.forward = Math::normalize(at - eye);
		view.pixelsPerUnit = Render::clusterPixelsPerUnit(1.f / std::tan(fovDegrees * kPi / 360.f), lines);
		view.nearPlane = 0.05f;
		view.threshold = threshold;
		return view;
	}

	// Views from all round at every distance from inside the mesh to far past it, at two fields of view, two screens and
	// two thresholds, and orthographic ones at a run of resolutions: every one's cut checked. `kept`: the vertices the
	// graph was made keeping (ClusterMeshOptions::kept); empty, the mesh's whole open border.
	Checked sweep(const ClusterMesh& c, const Mesh<Vertex3D>& mesh, const std::string& name, const std::vector<uint8_t>& kept = {}) {
		const auto place = placesOf(mesh);
		const auto share = sharesOf(c, mesh);
		EdgeRule edge;
		edge.edge = edgeOf(coveringOf(mesh, place), place);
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
							const auto view = perspective(centre + way * (distance * radius), centre, fov, lines, threshold);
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
			ClusterView view;
			view.perspective = false;
			view.pixelsPerUnit = pixelsPerUnit;
			const bool held = checkCut(c, mesh, place, share, edge, view, checked, name + " orthographic at " + std::to_string(pixelsPerUnit) + " pixels a unit");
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
			const auto& p = mesh.vertices[e.first].position;
			const auto& q = mesh.vertices[e.second].position;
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
				const auto va = perspective({ 2.5f, near, 5.f }, { 2.5f, 0.f, 5.f }, 60.f, 1080.f, 1.f);
				const auto vb = perspective({ 7.5f, far, 5.f }, { 7.5f, 0.f, 5.f }, 60.f, 1080.f, 1.f);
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
			EXPECT_EQ(shared[0][v] != 0, left.vertices[v].position[0] == 5.f) << v;
			EXPECT_EQ(shared[1][v] != 0, right.vertices[v].position[0] == 5.f) << v;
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
		one.vertices = { vertexAt(-0.f, 0.f, -0.f), vertexAt(1.f, 0.f, 0.f), vertexAt(0.f, 0.f, 1.f) };
		one.indices = { 0, 1, 2 };
		Mesh<Vertex3D> other;
		other.vertices = { vertexAt(0.f, -0.f, 0.f), vertexAt(-1.f, 0.f, 0.f), vertexAt(0.f, 0.f, -1.f) };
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
		auto* plain = AssetsModule::ModelLoader::instance()->reload("../tests/data/models/gas-tank/Gas Tank.dae");
		wanted = true;
		auto* clustered = AssetsModule::ModelLoader::instance()->reload("../tests/data/models/gas-tank/Gas Tank.fbx");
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
			const auto view = perspective(centre + Math::Vec3{ 0.f, distance * radius, 0.f }, centre, 60.f, 1080.f, 1.f);
			const auto chosen = Render::selectClusters(c, view);
			EXPECT_EQ(chosen, Render::walkClusters(c, view));
			for (const auto& [e, n] : edgeOf(trianglesOf(c, chosen), place)) {
				EXPECT_TRUE(border.contains(e.first) && border.contains(e.second)) << "an edge inside the sheet at " << distance;
			}
			double drawn = 0.0;
			double whole = 0.0;
			for (const uint32_t i : chosen) {
				drawn += share[i];
			}
			for (uint32_t i = 0; i < c.clusters.size(); ++i) {
				whole += c.clusters[i].self == ClusterMesh::kNoGroup ? share[i] : 0.0;
			}
			EXPECT_NEAR(drawn / whole, 1.0, 1e-6);
		}
	}

	// A skinned sheet whose two halves hang from two bones: clustered whole, its bounds those of its rest pose.
	TEST(ClusterMesh, ASkinnedMeshIsClusteredWhole) {
		auto mesh = sheet(48);
		for (auto& v : mesh.vertices) {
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

	// Farther off, never more triangles; inside the near plane the mesh as it is; past every error, its roots alone.
	TEST(ClusterMeshCut, CoarserFartherFromTheMeshAsItIsToItsRoots) {
		const auto mesh = ball(48, 96);
		const auto c = buildClusterMesh(mesh);
		ASSERT_TRUE(c);
		size_t last = SIZE_MAX;
		for (float distance = 4.f; distance < 1e5f; distance *= 1.3f) {
			const auto view = perspective({ distance, 0.f, 0.f }, { 0.f, 0.f, 0.f }, 60.f, 1080.f, 1.f);
			const size_t drawn = trianglesOf(c, Render::selectClusters(c, view)).size() / 3;
			EXPECT_LE(drawn, last) << distance;
			last = drawn;
		}
		auto inside = perspective({ 10.f, 0.f, 0.f }, { 0.f, 0.f, 0.f }, 60.f, 1080.f, 1.f);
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
		EXPECT_EQ(Render::selectClusters(c, perspective({ 1e9f, 0.f, 0.f }, { 0.f, 0.f, 0.f }, 60.f, 1080.f, 1.f)), roots);
	}

	// Twice as large seen from twice as far is the same cut; more lines, a narrower field of view, a lower threshold or more
	// of an orthographic view's pixels a unit, never fewer triangles.
	TEST(ClusterMeshCut, ScaleLinesFieldOfViewAndProjection) {
		const auto mesh = ball(48, 96);
		const auto c = buildClusterMesh(mesh);
		ASSERT_TRUE(c);
		const auto count = [&](const ClusterView& view) { return trianglesOf(c, Render::selectClusters(c, view)).size() / 3; };
		for (const float distance : { 6.f, 20.f, 60.f, 200.f }) {
			const auto near = perspective({ distance, 1.f, 2.f }, { 0.f, 0.f, 0.f }, 60.f, 1080.f, 1.f);
			auto doubled = perspective({ 2.f * distance, 2.f, 4.f }, { 0.f, 0.f, 0.f }, 60.f, 1080.f, 1.f);
			doubled.model = Math::Mat4{ 1.f };
			for (int a = 0; a < 3; ++a) {
				doubled.model[a][a] = 2.f;
			}
			doubled.nearPlane = 2.f * near.nearPlane;
			EXPECT_EQ(Render::selectClusters(c, near), Render::selectClusters(c, doubled)) << distance;
			EXPECT_GE(count(perspective({ distance, 0.f, 0.f }, {}, 60.f, 2160.f, 1.f)), count(perspective({ distance, 0.f, 0.f }, {}, 60.f, 1080.f, 1.f)));
			EXPECT_GE(count(perspective({ distance, 0.f, 0.f }, {}, 20.f, 1080.f, 1.f)), count(perspective({ distance, 0.f, 0.f }, {}, 60.f, 1080.f, 1.f)));
			EXPECT_GE(count(perspective({ distance, 0.f, 0.f }, {}, 60.f, 1080.f, 0.5f)), count(perspective({ distance, 0.f, 0.f }, {}, 60.f, 1080.f, 2.f)));
		}
		size_t last = 0;
		for (float pixelsPerUnit = 0.01f; pixelsPerUnit < 1e5f; pixelsPerUnit *= 2.f) {
			ClusterView view;
			view.perspective = false;
			view.pixelsPerUnit = pixelsPerUnit;
			const size_t drawn = count(view);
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
				auto view = perspective(eye, eye + Math::Vec3{ 0.f, 0.f, -1.f }, 40.f, 1080.f, 1.f);
				view.frustum = &frustum;
				const auto chosen = Render::selectClusters(c, view);
				EXPECT_EQ(chosen, Render::walkClusters(c, view)) << x << ", " << height;
				view.frustum = nullptr;
				EXPECT_LE(chosen.size(), Render::selectClusters(c, view).size());
			}
		}
	}

	// What cannot be cut is said so: a small mesh, loose cards, and what is no mesh at all.
	TEST(ClusterMesh, WhatIsNotCutSaysWhy) {
		EXPECT_EQ(buildClusterMesh(sheet(8)).kind, ClusterMeshKind::TooSmall);
		const auto loose = buildClusterMesh(cards(600));
		EXPECT_EQ(loose.kind, ClusterMeshKind::NoGain);
		EXPECT_TRUE(loose.clusters.empty());

		auto past = sheet(32);
		past.indices[7] = static_cast<unsigned>(past.vertices.size());
		const auto refused = buildClusterMesh(past);
		EXPECT_EQ(refused.kind, ClusterMeshKind::Invalid);
		EXPECT_FALSE(refused.why.empty());
		auto nowhere = sheet(32);
		nowhere.vertices[3].position[1] = std::nanf("");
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
		moved.vertices[10].position[1] += 1e-3f;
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
			auto& v = changed.vertices[7];
			if (field == 0) { v.texCoords[0] += 0.01f; }
			if (field == 1) { v.normal[2] += 0.01f; }
			if (field == 2) { v.boneIDs[0] = 3; }
			if (field == 3) { v.weights[1] = 0.5f; }
			EXPECT_NE(key, clusterMeshKey(changed, options)) << field;
		}
		auto carried = mesh;
		for (auto& v : carried.vertices) {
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
	// the most there is; orthographic pixels do not fall off; drawn is fine enough itself and its replacement not.
	TEST(ClusterLodRule, PixelsOfAnError) {
		using namespace Render::ClusterLodRule;
		EXPECT_FLOAT_EQ(sfeClusterPixels(0.01f, 10.f, 540.f, 1u, 0.1f), 0.54f);
		EXPECT_FLOAT_EQ(sfeClusterPixels(0.01f, 20.f, 540.f, 1u, 0.1f), 0.27f);
		EXPECT_EQ(sfeClusterPixels(0.f, 0.f, 540.f, 1u, 0.1f), 0.f);
		EXPECT_EQ(sfeClusterPixels(0.01f, 0.05f, 540.f, 1u, 0.1f), kSfeClusterNever);
		EXPECT_EQ(sfeClusterPixels(0.01f, -3.f, 540.f, 1u, 0.1f), kSfeClusterNever);
		EXPECT_EQ(sfeClusterPixels(kSfeClusterNever, 10.f, 540.f, 1u, 0.1f), kSfeClusterNever);
		EXPECT_FLOAT_EQ(sfeClusterPixels(0.5f, -100.f, 4.f, 0u, 0.1f), 2.f);
		EXPECT_TRUE(sfeClusterDrawn(0.5f, 2.f, 1.f));
		EXPECT_FALSE(sfeClusterDrawn(1.5f, 2.f, 1.f));
		EXPECT_FALSE(sfeClusterDrawn(0.5f, 1.f, 1.f));
		EXPECT_TRUE(sfeClusterNodeNeeded(1.5f, 1.f));
		EXPECT_FALSE(sfeClusterNodeNeeded(1.f, 1.f));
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
    values[6] = sfeClusterDrawn(values[7], values[8], values[9]) ? 1.0 : 0.0;
    values[10] = sfeClusterNodeNeeded(values[11], values[12]) ? 1.0 : 0.0;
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
		std::printf("%-46s %-22s %8s | %6s %6s %5s %8s %6s %8s | %6s %8s %6s %8s\n", "model", "mesh", "tris", "kind", "clus", "lvls", "roots",
			"stuck", "ms", "model", "roots", "stuck", "ms");
		double msAlone = 0.0;
		double msModel = 0.0;
		size_t triangles = 0;
		size_t rootsAlone = 0;
		size_t rootsModel = 0;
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
				msAlone += alone.stats.buildMs;
				msModel += made.stats.buildMs;
				std::printf("%-46s %-22s %8zu | %6s %6zu %5u %8u %6u %8.1f | %6s %8u %6u %8.1f\n", file.filename().string().substr(0, 46).c_str(),
					model->getLODs()->front().meshes[m]->nodeName.substr(0, 22).c_str(), mesh.indices.size() / 3,
					kinds[static_cast<int>(alone.kind)], alone.clusters.size(), alone.stats.levels, rootsOf(alone), alone.stats.stuckGroups,
					alone.stats.buildMs, kinds[static_cast<int>(made.kind)], rootsOf(made), made.stats.stuckGroups, made.stats.buildMs);
			}
		}
		std::printf("total: %zu triangles, %zu meshes clustered; the coarsest %zu triangles alone, %zu in their models; built in %.0f ms "
			"alone, %.0f ms in their models\n", triangles, clustered, rootsAlone, rootsModel, msAlone, msModel);
	}
}
