#pragma once
#include <cstdint>

namespace SFE::Render {
	// What a batch of the scene's lists is (GpuScene's batch record's last word), for the culls and the measure of what
	// the copies ask for (gpu_cull.cs, gpu_need.cs). Mirrors sfe_batch_kind.glsl.
	enum class BatchKind : uint32_t {
		// Its copies culled one by one, each drawn at the level its size on the screen asks for.
		Plain = 0,
		// A bin of the scene's tree (SceneCopies): no copy joins it, the tree's walk writes its command.
		TreeBin = 1,
		// Of a clustered group: its copies culled as any, then drawn cluster by cluster at the mesh's own level
		// (GpuScene::DrawGroup::clustered).
		Clustered = 2,
		// A clustered group's draw: no copy joins it, the cluster pass writes its command.
		ClusterDraw = 3,
		// Of the G-buffer's ground (DrawClass::Ground), seen from above: a level coarser past
		// GraphicsSettings::terrainLodDistance, where its triangles turned edge on are slivers.
		Ground = 4,
	};

	constexpr uint32_t batchWord(const BatchKind kind) { return static_cast<uint32_t>(kind); }
}
