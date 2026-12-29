#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "Mesh.h"
#include "Vertex.h"

namespace SFE {
	// How much of an error `strays` of a mesh is noticed, in the unit it is given in; `detail` how large what it changes is, in
	// that unit too (Mesh::detail times the mesh's extent). A lamp's edge moved by a tenth of the lamp is another shape however
	// few pixels that is, once it is any; a wall's moved as far is the same wall. So a change counts whole from kNoticedShare of
	// the thing it is made to, and under that by how near it comes to it. The levels and the clusters of every mesh are drawn
	// by this (GpuMesh::lodErrors, SfeCluster::selfError), against one number, the fewest pixels the eye sees (Render/lod
	// pixels): what may change then grows as the root of how large the thing is on the screen. It grows with the error, so
	// what is coarser is never noticed less.
	constexpr float kNoticedShare = 0.02f;
	float noticedError(float strays, float detail);

	// Merges vertices that are identical in every attribute. Meshes arrive from the importer with a separate
	// vertex per triangle corner, which is not just three times the vertex buffer: with no shared vertices
	// there is no topology at all, every edge reads as the border of the surface, and anything downstream
	// that needs to know which triangles touch -- simplification above all -- can do nothing.
	void weldMesh(Mesh<Vertex3D>& mesh);

	struct MeshLodOptions {
		// Fraction of the mesh's size a vertex may move in the first level, twice as much in each level on: each is drawn
		// at about half the size on screen of the one before (gpu_cull.cs), where twice the error shows as much.
		float errorPerLevel = 0.03f;
		// The open edges stay where they are: a piece of a larger surface, such as a terrain chunk, then meets its
		// neighbour at any level of either.
		bool lockBorder = false;
	};

	// What the simplifier weighs besides where the vertices are (meshopt_simplifyWithAttributes): their texture coordinates
	// and normals, and a skinned mesh's bones -- the same for every simplification of a mesh, its levels of detail and its
	// clusters' (ClusterMesh). `data` points into the mesh or, for a skinned one, into `skin`: moved, never copied.
	struct SimplifyAttributes {
		SimplifyAttributes() = default;
		SimplifyAttributes(SimplifyAttributes&&) = default;
		SimplifyAttributes& operator=(SimplifyAttributes&&) = default;
		SimplifyAttributes(const SimplifyAttributes&) = delete;
		SimplifyAttributes& operator=(const SimplifyAttributes&) = delete;

		const float* data = nullptr;
		size_t stride = 0;
		const float* weights = nullptr;
		size_t count = 0;
		std::vector<float> skin;
		VertexList<Vertex3D>::Read held; // the vertices `data` points into
	};
	SimplifyAttributes simplifyAttributes(const Mesh<Vertex3D>& mesh);

	// Fills mesh.lodIndices with coarser index sets over the mesh's own vertices. Index only: a vertex is
	// either kept with everything it carries -- bone weights included -- or no longer referenced. A vertex
	// merged away goes where the bones of those left round it take it, so a skinned mesh's error counts what
	// moves its vertices too: merging across bones costs about as much as their parts are wide. Weld first.
	void buildMeshLods(Mesh<Vertex3D>& mesh, const MeshLodOptions& options = {});
	// The same of many meshes, side by side, and kept in the cache's file `file` (BinaryCache::path), named by all that the
	// meshes are made of: read back from there instead, once they are.
	void buildMeshLods(std::span<Mesh<Vertex3D>* const> meshes, const MeshLodOptions& options, const std::string& file);

	// A mesh of loose pieces -- a tree's needle sprays, a bush's leaves: cards of a few triangles each, every card's edge a
	// border of the surface -- is one the simplifier cannot collapse: each card is already as simple as it goes. Its levels
	// (buildMeshLods) and its clusters' groups (ClusterMesh) drop whole pieces instead, the narrowest first; a mesh of fewer
	// pieces than kLoosePiecesLeast is no such mesh, and one that is keeps its kLoosePiecesKept widest at every level. A
	// piece is the triangles joined by corners at one place, whatever they carry: a box's faces split at its sharp edges,
	// each its own normals, are one box.
	constexpr size_t kLoosePiecesLeast = 16;
	constexpr size_t kLoosePiecesKept = 4;

	// What a loose piece's going changes, by the measure the levels are drawn by. `width`: the stroke it leaves on the
	// screen, how far the surface strays where it went -- an edge moved by that much changes as many pixels along its
	// length. `lost`: the same width for a piece whose going reads as a stroke gone -- closed and several times as long as it
	// is wide, a twig -- which the levels hold to a budget of its own (Mesh::lodLost), 0 for one that does not: a card, a
	// leaf, a frond, a block. `corners` its triangles' corners, three a triangle.
	struct PieceWidth {
		float width = 0.f;
		float lost = 0.f;
	};
	PieceWidth pieceWidth(const std::vector<std::array<float, 3>>& corners);

	// Sets mesh.oneSided: whether its back side is never seen. A closed surface facing out is not, in any pose. Nor is
	// a rigid mesh of which, drawn from all round at full detail, hardly any of what is seen is back faces: a tin
	// bucket closed but for the ends of its handle's wire. A sheet, an open box or a mesh facing in is seen from behind.
	void markOneSided(Mesh<Vertex3D>& mesh);
}
