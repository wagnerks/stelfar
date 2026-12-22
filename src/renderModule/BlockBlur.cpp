#include "BlockBlur.h"

#include "core/Engine.h"

namespace SFE::Render {
	namespace {
		// block_blur.cs's work group: a tile of this many texels a side.
		constexpr uint32_t kTile = 16;

		bool same(const DescriptorImageInfo& a, const DescriptorImageInfo& b) {
			return a.texture.id == b.texture.id && a.sampler.id == b.sampler.id;
		}
	}

	void BlockBlur::init(const uint32_t slots) {
		auto* rhi = Engine::instance()->rhi();
		DescriptorSetLayoutDesc layout;
		layout.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		layout.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		layout.bindings.emplace_back(2, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		layout.bindings.emplace_back(3, DescriptorType::UniformBuffer, ShaderStage::Compute);
		layout.bindings.emplace_back(4, DescriptorType::StorageImage, ShaderStage::Compute);
		layout.bindings.emplace_back(5, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		mLayout = own(rhi->createDescriptorSetLayout(layout));
		mShader = own(rhi->loadShader(ShaderStage::Compute, "shaders/block_blur.cs"));
		if (mShader) {
			ComputePipelineDesc desc;
			desc.compute = mShader;
			desc.descriptorSetLayouts = { mLayout };
			desc.pushConstantSize = sizeof(SfeBlockBlur);
			mPipeline = own(rhi->createComputePipeline(desc));
		}
		mSlots.resize((std::max)(1u, slots));
		for (auto& slot : mSlots) {
			slot.set = own(rhi->allocateDescriptorSet(mLayout));
		}
	}

	void BlockBlur::blur(const CommandListHandle cmd, const uint32_t slotIndex, const Inputs& in, const SfeBlockBlur& params, const uint32_t width,
		const uint32_t height) {
		if (!mPipeline || mSlots.empty() || !in.target || width == 0 || height == 0) {
			return;
		}
		auto* rhi = Engine::instance()->rhi();
		auto& slot = mSlots[slotIndex % mSlots.size()];
		const DescriptorSetHandle set = slot.set;
		std::vector<WriteDescriptor> writes;
		if (!same(slot.bound.source, in.source)) {
			writes.push_back({ .set = set, .binding = 0, .images{ in.source } });
		}
		if (!same(slot.bound.depth, in.depth)) {
			writes.push_back({ .set = set, .binding = 1, .images{ in.depth } });
		}
		if (!same(slot.bound.material, in.material)) {
			writes.push_back({ .set = set, .binding = 2, .images{ in.material } });
		}
		if (slot.bound.camera.id != in.camera.id) {
			writes.push_back({ .set = set, .binding = 3, .buffers{ { in.camera } } });
		}
		if (slot.bound.target.id != in.target.id) {
			writes.push_back({ .set = set, .binding = 4, .images{ { .texture = in.target } } });
		}
		if (!same(slot.bound.normal, in.normal)) {
			writes.push_back({ .set = set, .binding = 5, .images{ in.normal } });
		}
		if (!writes.empty()) {
			rhi->updateDescriptorSets(writes);
			slot.bound = in;
		}
		rhi->cmdBindPipeline(cmd, mPipeline);
		rhi->cmdBindDescriptorSets(cmd, mPipeline, 0, &set, 1);
		rhi->cmdPushConstants(cmd, mPipeline, ShaderStage::Compute, &params, sizeof(params));
		rhi->cmdDispatch(cmd, (width + kTile - 1) / kTile, (height + kTile - 1) / kTile, 1);
	}
}
