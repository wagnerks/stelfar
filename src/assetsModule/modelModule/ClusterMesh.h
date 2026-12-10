#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "Mesh.h"
#include "Vertex.h"

namespace SFE {
	// A mesh cut into clusters of up to a hundred or so triangles, with coarser stand-ins for parts of it, each part drawn at
	// the detail its own distance asks while the parts round it are drawn at theirs, with no crack where they meet. Made from
	// the mesh alone, the same way for a model read from a file and for one an application makes, and kept in the cache
	// (clusterMeshOf); nothing of the device in it.
	//
	// How it is made (buildClusterMesh). The mesh is cut into clusters; neighbouring clusters are taken a few at a time as a
	// group, the group simplified as one piece to about half its triangles, and what comes out cut into clusters again; those
	// are grouped and simplified in turn, and so on until a few clusters are left for the whole mesh, or nothing simplifies
	// any further. A group's simplification keeps every vertex it shares with another group where it is, and every vertex of
	// the mesh's open border (or those the caller says, ClusterMeshOptions::kept: where the mesh meets another section of its
	// model): what replaces a group has the same edge as the group all round, so it fits against whatever its neighbours are
	// drawn as. The vertices of every level are the mesh's own -- a simplification keeps or drops them, never moves them -- so
	// one vertex is one place at every level and in every cluster.
	//
	// What is drawn (ClusterSelect, sfe_cluster_lod.glsl). Every cluster has the group that made it (`self`; none for a
	// cluster of the mesh as it is, which strays by nothing) and the group that replaces it (`parent`; none for a root). A
	// group's error grows up the graph and its sphere holds those of the groups below it, so how many pixels a group's error
	// shows as never falls going up. A cluster is drawn when its own group shows within the threshold and its parent does
	// not: all of a group's clusters switch at once, for every one sees the same group, and the clusters drawn cover the
	// mesh once, whatever the view.
	//
	// The walk (nodes). Clusters are kept in leaves -- the clusters a group replaces, together -- and leaves in a tree,
	// one under the root for each level of group that replaces them and one for the roots; a node holds a sphere round its
	// clusters for culling, and one round their replacements' with the most error any of them has, under which nothing in
	// it is drawn. Clusters are numbered in the order the tree's leaves are walked, and their triangles and vertices lie in
	// that order, so a run of clusters near each other in the mesh and in detail is a run of the data: what a page of it
	// streamed in will be.
	struct ClusterSphere {
		float centre[3]{};
		float radius = 0.f;
	};

	// A group of clusters simplified together: its members are replaced by its outputs.
	struct ClusterGroup {
		// The sphere its error is measured at: holding the sphere of every member's own group (or of the member itself,
		// for a cluster of the mesh as it is).
		ClusterSphere lodBounds;
		// How far its outputs stray from the mesh as it is, in the mesh's own units, grown from its members' own: the most
		// of `geometric` and `appearance`, which is what a view measures in pixels.
		float error = 0.f;
		// Of which: how far the surface has moved, by the vertices each simplification dropped and their distance from what
		// it left (the mesh's units); and what the simplifier counts besides -- texture coordinates, normals, bones -- as its
		// own error, in the same units.
		float geometric = 0.f;
		float appearance = 0.f;
		uint32_t firstMember = 0; // into ClusterMesh::members
		uint32_t memberCount = 0;
		uint32_t firstOutput = 0; // into ClusterMesh::outputs
		uint32_t outputCount = 0;
		uint32_t level = 0;       // which round of grouping made it, from 0
	};

	struct Cluster {
		ClusterSphere bounds;     // round its triangles: for culling
		float boxMin[3]{};
		float boxMax[3]{};
		// Its normals' cone, for culling a one-sided mesh's cluster seen from behind: seen from `eye`, every triangle faces
		// away when dot(bounds' centre - eye, coneAxis) >= coneCutoff * |centre - eye| + radius. coneCutoff above 1 culls
		// nothing (a mesh seen from both sides, or a cluster whose normals spread too far).
		float coneAxis[3]{};
		float coneCutoff = 2.f;
		uint32_t self = 0;        // the group that made it, kNoGroup for a cluster of the mesh as it is
		uint32_t parent = 0;      // the group that replaces it, kNoGroup for a root
		uint32_t level = 0;       // 0 for the mesh as it is, the level of its own group + 1 above
		uint32_t firstVertex = 0; // into ClusterMesh::vertices: its own vertices, each once
		uint32_t vertexCount = 0; // at most 256
		uint32_t firstTriangle = 0; // into ClusterMesh::triangles, three a triangle: corners among its own vertices
		uint32_t triangleCount = 0;
	};

	// A node of the walk (see above): its children, other nodes, or for a leaf the clusters a run of `count` from `first`.
	struct ClusterNode {
		ClusterSphere bounds;     // holds every cluster's bounds below
		ClusterSphere lodBounds;  // holds every one of their parents' lodBounds
		float parentError = 0.f;  // the most of their parents' errors; kNever when a root is among them
		uint32_t first = 0;
		uint32_t count = 0;
		uint32_t leaf = 0;
	};

	enum class ClusterMeshKind : uint8_t {
		Clustered,
		TooSmall, // fewer triangles than ClusterMeshOptions::minTriangles: drawn whole, as it is
		NoGain,   // no group of it simplifies (loose cards, sheets every edge of which is kept): drawn whole
		Invalid,  // its indices or vertices make no mesh: ClusterMesh::why
	};

	struct ClusterMeshStats {
		uint32_t triangles = 0;     // the mesh's, without the degenerate ones
		uint32_t dropped = 0;       // degenerate triangles left out: two corners at one place
		uint32_t clusters = 0;      // of the mesh as it is
		uint32_t rootTriangles = 0; // the coarsest it is drawn at
		uint32_t levels = 0;        // rounds of grouping
		uint32_t stuckGroups = 0;   // groups that did not simplify by enough, their clusters tried again a round up
		float buildMs = 0.f;
	};

	struct ClusterMesh {
		// Raised with every change to what is made or how it is kept: a cache of another version is made again.
		static constexpr uint32_t kVersion = 2; // 2: a kept place's neighbours along the open border kept with it
		static constexpr uint32_t kNoGroup = UINT32_MAX;
		// What nothing replaces errs by (sfe_cluster_lod.glsl's kSfeClusterNever).
		static constexpr float kNever = 3.0e38f;

		ClusterMeshKind kind = ClusterMeshKind::Invalid;
		std::string why; // Invalid: what is wrong with the mesh
		bool oneSided = false; // Mesh::oneSided: its cones cull
		bool skinned = false;  // its vertices hang from bones: its bounds are those of its rest pose
		ClusterMeshStats stats;

		// The graph and the walk: what the GPU's selection reads.
		std::vector<Cluster> clusters;
		std::vector<ClusterGroup> groups;
		std::vector<uint32_t> members; // cluster ids, a group's in a run
		std::vector<uint32_t> outputs;
		std::vector<ClusterNode> nodes; // the root first
		// What is drawn of each cluster: its vertices, as the mesh's own vertex ids, and its triangles' corners among them.
		std::vector<uint32_t> vertices;
		std::vector<uint8_t> triangles;

		explicit operator bool() const { return kind == ClusterMeshKind::Clustered; }
	};

	struct ClusterMeshOptions {
		// A cluster's most triangles (a multiple of 4, at most 512) and vertices (at most 256): 64 to 128 of each.
		uint32_t maxTriangles = 128;
		uint32_t maxVertices = 128;
		// Clusters simplified together as a group.
		uint32_t groupSize = 8;
		// A mesh with fewer triangles is drawn whole: cutting it gains nothing.
		uint32_t minTriangles = 256;
		// The vertices that stay where they are at every level, one byte a vertex of the mesh: where it meets another
		// section of its model, which is drawn by its own clusters (sharedVertices). Their neighbours along the open border
		// are kept with them, so none of them is ever dropped. Empty: every vertex of its open border.
		std::vector<uint8_t> kept;
	};

	// The mesh's clusters, made anew. Weld it first (weldMesh): a vertex shared by the triangles round it is what tells the
	// simplifier they are one surface. Any thread; the groups of a round are simplified on the engine's workers (Tasks).
	ClusterMesh buildClusterMesh(const Mesh<Vertex3D>& mesh, const ClusterMeshOptions& options = {});

	// Read from the cache when it holds them for this very mesh and these options, else made and kept there.
	ClusterMesh clusterMeshOf(const Mesh<Vertex3D>& mesh, const ClusterMeshOptions& options = {});

	// The clusters of a model's meshes, made side by side, each read from the cache when it is there (clusterMeshOf), put
	// in each mesh's `clusters`. A place one mesh shares with another of the model -- where two parts meet -- stays where it
	// is at every level, so the parts meet at any detail; the rest of each one's open border is simplified with it, an edge
	// nothing meets. The meshes are in one space, the model's (the loader bakes each part's node into it). options.kept is
	// not read: what is kept is found here (sharedVertices). Any thread.
	void buildModelClusters(const std::vector<Mesh<Vertex3D>*>& meshes, const ClusterMeshOptions& options = {});
	// For each of a model's meshes, one byte a vertex: whether another of the meshes has a vertex at its place (-0 and +0
	// one place). What buildModelClusters keeps; the meshes are not changed.
	std::vector<std::vector<uint8_t>> sharedVertices(const std::vector<Mesh<Vertex3D>*>& meshes);

	// What the cache is keyed by: what the making reads of a mesh -- every index, each vertex's position, texture
	// coordinates, normal and bones, whether it is one-sided --, the options and kVersion. What else a vertex carries (its
	// tangents, colour, second coordinates, what an application writes there after it loads) does not change its clusters.
	uint64_t clusterMeshKey(const Mesh<Vertex3D>& mesh, const ClusterMeshOptions& options);
	// The cache file for a key (BinaryCache::path).
	std::string clusterMeshFile(uint64_t key);
	bool writeClusterMesh(const std::string& path, uint64_t key, const ClusterMesh& clusters);
	// False when the file is not there, is of another key or version, is not whole, or holds a graph that does not hold
	// together for a mesh of `sourceVertices` vertices (validateClusterMesh); then `clusters` is not to be used.
	bool readClusterMesh(const std::string& path, uint64_t key, size_t sourceVertices, ClusterMesh& clusters);

	// Whether the graph holds together: every id and range inside what it refers to, every cluster made by one group (or
	// none) and replaced by one (or none), each group's error no less and its sphere holding its members' own, every
	// node's spheres and error holding what is below it, every cluster in one leaf. `why` the first thing that does not.
	bool validateClusterMesh(const ClusterMesh& clusters, size_t sourceVertices, std::string* why = nullptr);
}
