#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "Material.h"
#include "Vertex.h"
#include "VertexList.h"
#include "BoundingVolume.h"

namespace SFE {
	struct ClusterMesh;

	template<class VertexType>
	struct Mesh {
		Mesh() = default;
		Mesh(std::vector<VertexType>&& vertices, std::vector<unsigned int>&& indices = {}) : indices(std::move(indices)), vertices(std::move(vertices)){}

		std::vector<unsigned int> indices;
		VertexList<VertexType> vertices;
		// Coarser index sets over the same vertices, each about half the triangles of the one before it.
		// A distant model drawn from these has triangles bigger than a pixel, which is the only thing that
		// stops its silhouette from boiling; no amount of temporal filtering fixes geometry that small.
		std::vector<std::vector<unsigned int>> lodIndices;
		// How far each of them strays from the full mesh, a share of its extent: a level is drawn once that is under a pixel.
		std::vector<float> lodErrors;
		// How large the things its shape is made of are, a share of its extent: what a change is weighed against
		// (noticedError). The breadth of its narrowest loose piece, a pole's its thickness; 1 and more for a mesh of many
		// (kLoosePiecesLeast), whose pieces are read together as leaves are. 0 where it was not told: every change then counts whole.
		float detail = 0.f;
		// And the widest piece of the full mesh each has none of left, a share of its extent: a piece gone is not an edge
		// moved, a twig a few pixels wide gone is a stroke less in the picture, so a level is drawn once that is under a
		// pixel's share of its own (sfe_lod.glsl). Empty for a chain that loses none, or was made before this was kept.
		std::vector<float> lodLost;
		// Skinned meshes of a model: 1 + the slot its pose bounds are written to (PoseBoxes). 0 for
		// a rigid mesh, or a skinned one without pose bounds.
		uint32_t poseBounds = 0;
		// Its back side is never seen (markOneSided), so it is drawn with its back faces culled: then a coarser level
		// whose thin walls cross -- the outer sheet of a tin bucket dipping behind the inner one -- still shows the side
		// that faces the eye, not the other sheet's inside.
		bool oneSided = false;
		// Its clusters and the graph of the coarser groups that replace them (ClusterMesh), made for a model's meshes
		// together when it loads (buildModelClusters) and shared by every copy of the mesh: what a view draws of it is
		// chosen cluster by cluster. Null where none were made; one that says it is not clustered is drawn whole.
		std::shared_ptr<const ClusterMesh> clusters;
	};

	using Mesh3D = Mesh<Vertex3D>;
	using Mesh2D = Mesh<Vertex2D>;

	template<class VertexType>
	struct MeshObject {
		Mesh<VertexType> mesh;
		Material material;
		Math::Mat4 transform;
		FrustumModule::AABB aabb;
		std::string nodeName;
		// The node's own data from the file (glTF extras), numbers written as text.
		std::map<std::string, std::string> extras;
	};

	using MeshObject3D = MeshObject<Vertex3D>;
	using MeshObject2D = MeshObject<Vertex2D>;
}
