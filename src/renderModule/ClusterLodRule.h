#pragma once

#include <cstdint>

// The rule of which clusters of a clustered mesh are drawn (ClusterMesh), for the walk on the CPU (ClusterSelect): the very
// text of shaders/sfe_cluster_lod.glsl compiled as C++, so the GPU's walk and the CPU's cannot part.
// sfeClusterPixels(error, depth, pixelsPerUnit, perspective, nearPlane) the pixels an error shows as, sfeClusterDrawn and
// sfeClusterNodeNeeded what is drawn and what is walked.
namespace SFE::Render::ClusterLodRule {
	using uint = std::uint32_t;
#define SFE_CLUSTER_FN inline
#include "../../bin/shaders/sfe_cluster_lod.glsl"
#undef SFE_CLUSTER_FN
}
