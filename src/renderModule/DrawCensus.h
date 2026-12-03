#pragma once

#include <string>

namespace SFE::Render {
	// What the scene's culls drew in one frame (GpuScene): each cull's commands copied out as the GPU left them, every view
	// apart -- the camera's G-buffer with both of its occlusion phases, each shadow cascade -- and by model, mesh and level
	// of detail the instances drawn and their triangles and vertices. Costs nothing until asked for: armDrawCensus, then a
	// frame later readDrawCensus. Main thread (the bridge's `drawn`).
	void armDrawCensus();
	// The census as JSON, a view an entry; "taking" while the frame is not over, an error when none was asked for. Waits for
	// the GPU to go idle.
	std::string readDrawCensus();
}
