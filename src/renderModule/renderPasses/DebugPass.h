#pragma once
#include <map>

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
		// The octrees and gizmos drawn into the debug shapes, and the frame's shapes (Utils) taken: what is drawn after
		// is the next frame's.
		void gather(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
	private:
		// The shader modules its pipelines are made of, let go of with it.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		decltype(Utils::renderTriangles) mTriangles;
		decltype(Utils::renderVertices) mVertices;

		PipelineHandle getTrianglePipeline(bool blend, bool depthTest, bool cull, std::pair<BlendFactor, BlendFactor> blendFactors);
		struct PipelineDesc
		{
			friend bool operator<(const PipelineDesc& lhs, const PipelineDesc& rhs)
			{
				if (lhs.blend < rhs.blend)
					return true;
				if (rhs.blend < lhs.blend)
					return false;
				if (lhs.depthTest < rhs.depthTest)
					return true;
				if (rhs.depthTest < lhs.depthTest)
					return false;
				if (lhs.cull < rhs.cull)
					return true;
				if (rhs.cull < lhs.cull)
					return false;
				return lhs.blendFactors < rhs.blendFactors;
			}

			friend bool operator<=(const PipelineDesc& lhs, const PipelineDesc& rhs)
			{
				return !(rhs < lhs);
			}

			friend bool operator>(const PipelineDesc& lhs, const PipelineDesc& rhs)
			{
				return rhs < lhs;
			}

			friend bool operator>=(const PipelineDesc& lhs, const PipelineDesc& rhs)
			{
				return !(lhs < rhs);
			}

			bool blend;
			bool depthTest;
			bool cull;
			std::pair<BlendFactor, BlendFactor> blendFactors;

			friend bool operator==(const PipelineDesc& lhs, const PipelineDesc& rhs)
			{
				return lhs.blend == rhs.blend
					&& lhs.depthTest == rhs.depthTest
					&& lhs.cull == rhs.cull
					&& lhs.blendFactors == rhs.blendFactors;
			}

			friend bool operator!=(const PipelineDesc& lhs, const PipelineDesc& rhs)
			{
				return !(lhs == rhs);
			}
		};
		std::map<PipelineDesc, Held<PipelineHandle>> trianglesPipelinesCache;

		SfeDebugTriangles drawDataTriangles{};
		SfeDebugLines drawDataLines{};

		Held<PipelineHandle> trianglesPipeline;
		Held<PipelineHandle> linesPipeline;

		Held<RenderPassHandle> debugRenderPass;
	};
}
