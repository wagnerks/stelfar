#pragma once

#include <vector>

#include "renderModule/Held.h"
#include "renderModule/Media.h"
#include "renderModule/renderPasses/FinalDepthTargets.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// Integrates the scene's media (MediumComponent, docs/primitives.md) and the optional shadowed light grid in one
	// composite.
	class MediaPass : public RenderPass {
	public:
		static bool active(const SystemsModule::RenderData& data);
		void gather(SystemsModule::RenderData& data) override;
		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;

	private:
		std::vector<SfeMedium> mMedia;
		FinalDepthTargets mTargets;
		Held<RenderPassHandle> mRenderPass;
		Held<PipelineHandle> mPipeline;
		Held<DescriptorSetLayoutHandle> mLayout;
		Held<SamplerHandle> mNearest;
		std::vector<Held<DescriptorSetHandle>> mSets; // one per frame slot
		std::vector<Held<ShaderModuleHandle>> mShaders;
	};
}
