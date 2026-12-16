#pragma once
#include <vector>
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// What its steps are pushed: SfePixelCostView, SfePixelCostClear.
#include "../../../bin/shaders/sfe_pixel_cost.glsl"
	// The pixel cost view (Render::PixelCost): while it is on, the buffer every timed fragment shader adds its cycles to,
	// a region for each size a pass is drawn at (the render size and its halves down to a sixteenth, and a region of
	// 0 x 0 for a pass of none of them, a shadow map's), given to them by the RHI (setPixelCost); after Final, the regions
	// summed for each pixel, a half-size texel's cycles shared among the four pixels it covers, shown as heat over the
	// picture with a scale along its foot (pixel_cost_view.fs); then cleared for the next frame (pixel_cost_clear.cs).
	// Made while the view is on or an ask of it waits (pixelCostBusy): takes up what was asked before the frame's
	// commands, the shaders read again where what is timed changed.
	class PixelCostPass : public RenderPass {
	public:
		~PixelCostPass() override;
		void init(SystemsModule::RenderData& renderDataHandle) override;
		void prepare(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:
		// The levels: the render size and its halves.
		static constexpr uint32_t kLevels = 5;

		// The buffer and its regions for a render size; nothing if it is that already.
		void makeCost(uint32_t width, uint32_t height);

		Held<BufferHandle> mCost;
		std::vector<PixelCostRegion> mRegions; // the 0 x 0 one first, then the levels
		uint32_t mCostWidth = 0;
		uint32_t mCostHeight = 0;
		bool mCleared = false;
		Held<TextureHandle> mView;
		Held<FramebufferHandle> mViewFbo;
		Held<RenderPassHandle> mViewPass;
		Held<SamplerHandle> mNearest;
		Held<DescriptorSetLayoutHandle> mViewLayout;
		std::vector<Held<DescriptorSetHandle>> mViewSets; // one per frame slot
		Held<PipelineHandle> mViewPipeline;
		Held<DescriptorSetLayoutHandle> mClearLayout;
		std::vector<Held<DescriptorSetHandle>> mClearSets; // one per frame slot
		Held<PipelineHandle> mClearPipeline;
		std::vector<Held<ShaderModuleHandle>> mShaders;
	};
}
