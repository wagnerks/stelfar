#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The draws of the render pass last begun on `cmd` (begun with `parts`), recorded in `count` parts, record(part, list)
	// each: at once, the first on this thread and the rest on the render workers, where the backend can
	// (RenderHardwareInterface::beginParts) and the GPU's spans are not marked by pipeline (gpuShaderMarks: those marks are
	// the frame list's own); else one after another into `cmd`. Either way their draws run in the parts' order, where this
	// is called. A part begins with nothing bound and records binds, push constants, dynamic state and draws alone:
	// everything a part needs made (its sets, its pipelines) is made before.
	void recordParts(CommandListHandle cmd, uint32_t count, const std::function<void(uint32_t part, CommandListHandle list)>& record);

	// How many parts `weight` worth of draws are split into: one for each `grain` of it, as many as Render/partsMost at the
	// most (this thread and the render workers'). One where recording in parts gains nothing: too little to split.
	uint32_t partsFor(size_t weight, size_t grain);
}
