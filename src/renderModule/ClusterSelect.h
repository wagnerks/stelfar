#pragma once

#include <cstdint>
#include <vector>

#include "assetsModule/modelModule/ClusterMesh.h"
#include "mathModule/Forward.h"

namespace SFE::FrustumModule {
	struct Frustum;
}

namespace SFE::Render {
	// One instance of a clustered mesh in one view, as the choice of its clusters reads it (sfe_cluster_lod.glsl): the
	// CPU's choice, what the GPU's is held to.
	struct ClusterView {
		Math::Mat4 model{ 1.f };          // the instance: the mesh's space to the world's
		Math::Vec3 eye{};                 // the world's
		Math::Vec3 forward{ 0.f, 0.f, -1.f }; // the view's depth axis, of length 1
		// Perspective: the pixels a unit covers one unit deep (clusterPixelsPerUnit); orthographic: at any depth.
		float pixelsPerUnit = 540.f;
		bool perspective = true;
		float nearPlane = 0.1f;
		// The pixels an error may show as.
		float threshold = 1.f;
		// Clusters wholly outside it are not drawn; none: nothing is culled.
		const FrustumModule::Frustum* frustum = nullptr;
	};

	// A perspective view's pixels a unit covers one unit deep: half its projection's [1][1] (1 / tan(fovY / 2)) times the
	// lines of the screen they are counted on.
	inline float clusterPixelsPerUnit(const float projYY, const float lines) { return 0.5f * projYY * lines; }

	// The pixels a group's error shows as in the view: 0 for no group (the mesh as it is), kNever for kNoGroup as a
	// replacement is the caller's to say (a root's parent).
	float clusterGroupPixels(const ClusterMesh& clusters, uint32_t group, const ClusterView& view);

	// The clusters drawn, ascending: every cluster tried by the rule.
	std::vector<uint32_t> selectClusters(const ClusterMesh& clusters, const ClusterView& view);
	// The same found by the walk the GPU takes: down the nodes while any of a node's clusters may be drawn.
	std::vector<uint32_t> walkClusters(const ClusterMesh& clusters, const ClusterView& view);
}
