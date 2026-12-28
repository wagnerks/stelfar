#pragma once
#include <string>
#include <unordered_map>
#include <vector>

#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/MaterialPipelines.h"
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
		// What a group is drawn for: its colour; a solid one's depth (MaterialComponent::solidGlass), laid before its colour,
		// the colour kept; how far its bodies bend what is behind them (glass_bend.fs), added up.
		enum class Draws { Colour, Depth, Bend };
		// The pipeline drawing that with `vertexShader` and `fragmentShader`, made the first time it is asked for.
		PipelineHandle pipelineFor(const std::string& vertexShader, const std::string& fragmentShader, Draws draws = Draws::Colour);
		// The bends' target, there while any glass bends, and what puts the picture through it, made the first time any does;
		// the target, none where any of it could not be made.
		TextureHandle prepareBends(SystemsModule::RenderData& renderDataHandle);

		SfeTransparentBlock mParams{};
		TransparentLayer mLayer;
		GraphicsPipelineDesc mPipelineDesc; // all but the fragment shader
		MaterialPipelines mPipelines;
		Held<DescriptorSetLayoutHandle> mLayout;
		// The modules of every pipeline made, the lazy ones among them.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		// One a glass group (a fragment shader), sorted and drawn apart from the others.
		struct Group {
			GpuScene::View view;
			std::vector<Held<DescriptorSetHandle>> sets; // one per frame slot
		};
		std::vector<Group> mGroups;
		// How far aside each pixel of the picture behind is seen through all the glass over it, in shares of the picture.
		Held<RenderPassHandle> mBendPass;
		WhileUsed<Held<TextureHandle>> mBends{ "Glass's bends" };
		Held<DescriptorSetLayoutHandle> mBentLayout;
		Held<PipelineHandle> mBentPipeline;
		std::vector<Held<DescriptorSetHandle>> mBentSets; // one per frame slot
	};
}
