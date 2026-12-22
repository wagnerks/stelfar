#pragma once

#include <cstdint>
#include <vector>

#include "assetsModule/modelModule/ClusterMesh.h"
#include "mathModule/Forward.h"

namespace SFE::FrustumModule {
	struct Frustum;
}

namespace SFE::Render {
	// One instance of a clustered mesh in one view, as the choice of its clusters reads it (sfe_cluster_lod.glsl's
	// sfeClusterViewPixels, cluster_walk.cs): the CPU's choice, what the GPU's is held to.
	struct ClusterView {
		Math::Mat4 model{ 1.f }; // the instance: the mesh's space to the world's
		// The camera the detail is measured from, the world's: its eye, the pixels a unit covers one unit away
		// (clusterPixelsPerUnit) and its near plane.
		Math::Vec3 eye{};
		float pixelsPerUnit = 540.f;
		float nearPlane = 0.1f;
		// Steps that halve the camera's pixels (a view seen blurred or small).
		uint32_t bias = 0;
		// A shadow map's texels a world unit, which an error never shows as more than; 0: no map, the camera alone.
		float texelsPerMetre = 0.f;
		// The pixels an error may show as, and what a group has lost (ClusterGroup::lost).
		float threshold = 1.f;
		float lostThreshold = 1.f;
		// Clusters wholly outside it are not drawn; none: nothing is culled.
		const FrustumModule::Frustum* frustum = nullptr;
		// A copy of a skinned mesh: its bones as the vertex shader skins by them (each the bone's pose times its offset,
		// the mesh's rest space to the posed one), by the mesh's bone ids; its spheres placed by them (ClusterMesh's "A
		// skinned mesh"). None: a rigid mesh, or a skinned one in its rest pose.
		const std::vector<Math::Mat4>* pose = nullptr;
	};

	// A perspective view's pixels a unit covers one unit deep: half its projection's [1][1] (1 / tan(fovY / 2)) times the
	// lines of the screen they are counted on.
	inline float clusterPixelsPerUnit(const float projYY, const float lines) { return 0.5f * projYY * lines; }

	// The pixels a group's error shows as in the view, and what it has lost: 0 for no group (the mesh as it is), kNever
	// for kNoGroup as a replacement is the caller's to say (a root's parent).
	float clusterGroupPixels(const ClusterMesh& clusters, uint32_t group, const ClusterView& view);
	float clusterGroupLostPixels(const ClusterMesh& clusters, uint32_t group, const ClusterView& view);

	// The clusters drawn, ascending: every cluster tried by the rule.
	std::vector<uint32_t> selectClusters(const ClusterMesh& clusters, const ClusterView& view);
	// The same found by the walk the GPU takes: down the nodes while any of a node's clusters may be drawn.
	std::vector<uint32_t> walkClusters(const ClusterMesh& clusters, const ClusterView& view);

	// Where a cluster, or a node of the walk, lies in the world as the walk culls it: xyz its centre, w its radius --
	// placed by the view's model, and a skinned copy's round every place its bones carry it (sfe_clusters.glsl's
	// sfeClusterPosedSphere).
	Math::Vec4 clusterWorldSphere(const ClusterMesh& clusters, uint32_t cluster, const ClusterView& view);
	Math::Vec4 clusterNodeWorldSphere(const ClusterMesh& clusters, uint32_t node, const ClusterView& view);
}
