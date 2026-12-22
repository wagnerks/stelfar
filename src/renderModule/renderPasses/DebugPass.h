#pragma once
#include <vector>

#include "renderModule/Utils.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// What its draws are pushed: SfeDebugTriangles, SfeDebugLines.
#include "../../../bin/shaders/sfe_debug_push.glsl"
	class DebugPass : public RenderPass {
	public:
		DebugPass();
		~DebugPass();
		void init(SystemsModule::RenderData& renderDataHandle) override;
		// The gizmos drawn into the debug shapes, and the frame's shapes (Utils) taken: what is drawn after
		// is the next frame's.
		void gather(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
	private:
		// The shader modules its pipelines are made of, let go of with it.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		decltype(Utils::renderTriangles) mTriangles;
		decltype(Utils::renderVertices) mVertices;

		SfeDebugTriangles drawDataTriangles{};
		SfeDebugLines drawDataLines{};

		Held<PipelineHandle> trianglesPipeline;
		Held<PipelineHandle> linesPipeline;

		Held<RenderPassHandle> debugRenderPass;
	};
}
