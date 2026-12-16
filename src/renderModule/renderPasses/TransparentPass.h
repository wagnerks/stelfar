#pragma once
#include <string>
#include <unordered_map>
#include <vector>

#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/renderPasses/FinalDepthTargets.h"
#include "renderModule/renderPasses/RenderPass.h"
#include "renderModule/GpuScene.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render::RenderPasses {
	// What a transparent surface's fragment shader is given: SfeTransparentBlock.
#include "../../../bin/shaders/sfe_transparent.glsl"
	class TransparentPass : public RenderPass {
	public:
		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:
		// The pipeline drawing with `vertexShader` and `fragmentShader`, made the first time it is asked for.
		// `depthOnly`: a solid group's (MaterialComponent::solidGlass) depth, laid before its colour, the colour kept.
		PipelineHandle pipelineFor(const std::string& vertexShader, const std::string& fragmentShader, bool depthOnly = false);

		SfeTransparentBlock mParams{};
		TransparentLayer mLayer;
		GraphicsPipelineDesc mPipelineDesc; // all but the fragment shader
		std::unordered_map<std::string, Held<PipelineHandle>> mPipelines;
		Held<DescriptorSetLayoutHandle> mLayout;
		// The modules of every pipeline made, the lazy ones among them.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		// One a glass group (a fragment shader), sorted and drawn apart from the others.
		struct Group {
			GpuScene::View view;
			std::vector<Held<DescriptorSetHandle>> sets; // one per frame slot
		};
		std::vector<Group> mGroups;
	};
}
