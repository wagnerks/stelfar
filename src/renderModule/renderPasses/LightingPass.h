#pragma once
#include <array>
#include <atomic>
#include <utility>
#include <vector>

#include "renderModule/Held.h"
#include "renderModule/PerFrame.h"
#include "renderModule/AmbientVolumes.h"
#include "renderModule/renderPasses/RenderPass.h"
#include "renderModule/IblBaker.h"
#include "renderModule/SceneLights.h"
#include "multithreading/Tasks.h"
#include "core/Pending.h"

namespace SFE::Render {
	struct CsmFrame;
}

namespace SFE::Render::RenderPasses {
	// The deferred shading's numbers (SfeDeferredBlock; its lights are SceneLights.h's SfePointLight) and the sun's shadow
	// block (SfeSunShadow).
#include "../../../bin/shaders/sfe_deferred_block.glsl"
#include "../../../bin/shaders/sfe_sun_shadow.glsl"
	class LightingPass : public RenderPass {
	public:
		// The sun shadow block (sfe_sun_shadow.glsl) of this frame's cascades, for every pass that looks the shadow up:
		// this one, and SunShadowPass before it.
		static void fillCascadedShadows(const SystemsModule::RenderData& renderDataHandle, const CsmFrame& csm,
			SfeSunShadow& block);

		LightingPass();
		void init(SystemsModule::RenderData& renderDataHandle) override;
		// The scene's shelters, into the draw block.
		void gather(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;
		// This frame's sun shadow block (sfe_sun_shadow.glsl), for the passes after this one that look the shadow up too.
		const auto& cascadedShadows() const { return cascadedShadowData; }

	private:
		// The shader modules its pipelines are made of, let go of with it.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		// This frame's blocks for the dynamic bindings of mUboSet.
		struct UboBlocks {
			TransientAllocation pointMatrices;   // 3
			TransientAllocation cascadedShadows; // 9
			TransientAllocation pointLights;     // 10
			TransientAllocation lightMatrices;   // 11
			TransientAllocation drawData;        // 15
		};
		void updateTextures(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd, PipelineHandle pipeline, const UboBlocks& blocks);

		SfeSunShadow cascadedShadowData{};
		SfeDeferredBlock drawData{};

		Held<DescriptorSetLayoutHandle> mTexSetLayout;
		Held<DescriptorSetLayoutHandle> mUboSetLayout;
		bool                              mTexSetInitialized = false;

		// The picture's, by the lights a frame has (kLamps, kFarLights); and what is drawn instead of it (debugView), made as it
		// is first asked for. pipelineFor: the one this frame is drawn with.
		static constexpr size_t kLamps = 1;
		static constexpr size_t kFarLights = 2;
		std::array<Held<PipelineHandle>, 4> mPipelines;
		Held<PipelineHandle> mDebugPipeline;
		Held<PipelineHandle> makePipeline(const char* fragment);
		PipelineHandle pipelineFor(int lights);
		Held<RenderPassHandle> renderPass;

		SfePointLight pointLight[kSfePointLights]{};

		Held<TextureHandle> mDummyPointShadow;
		Held<SamplerHandle> mDummyPointShadowSampler;
		// Bound for the rays of what stands over the scene and for the share its own walk found while there are none (its
		// strength 0, never read), and the sampler they are bound with (texelFetch alone reads them).
		Held<TextureHandle> mDummySkyCover;
		Held<TextureHandle> mDummySkyCoverMap;
		Held<SamplerHandle> mNearestSampler;

		Held<SamplerHandle> mPresentSampler;

		IblMaps mIbl;
		IblMaps mIblSpare; // what the next bake is written into, then swapped with mIbl
		// What the environment's light was baked from (skyLightKey), and the bake under way on a worker.
		std::array<uint64_t, 2> mIblKey{};
		std::array<uint64_t, 2> mIblShown{}; // what the maps bound were baked from
		SFE::Tasks::Future<IblTexels> mIblBaking;
		// Whether the sky light shown is not the sky's now (lightBehind), and the frame whose sky that is (the device's thread
		// writes them, the first first), told to what waits for the picture.
		std::atomic<uint32_t> mSkyLightBehind{ 0 };
		std::atomic<uint64_t> mSkyLightOn{ 0 };
		SFE::Pending::Source mSkyLightPending{ "sky light", [this] { return size_t{ mSkyLightBehind.load() }; },
			[this] { return SFE::Pending::onDevice(mSkyLightOn.load()); } };
		void bakeSkyLight(SystemsModule::RenderData& renderDataHandle);
		// mIbl bound for the frames to come.
		void useSkyLight(SystemsModule::RenderData& renderDataHandle);
		void updateSkyLight(SystemsModule::RenderData& renderDataHandle);
		// The environment's bake and the settings' gain: what the light is made of.
		static std::array<uint64_t, 2> skyLightKey(const SystemsModule::RenderData& renderDataHandle);

		struct BoundImage {
			TextureHandle texture;
			SamplerHandle sampler;
		};
		// One set per frame slot: the G-buffer and the lit target alternate per slot, so a shared set would be
		// rewritten every frame -- and writing a set the previous frame still binds costs a copy of it.
		struct Slot {
			Held<DescriptorSetHandle> texSet;
			Held<DescriptorSetHandle> uboSet;
			BoundImage gMaterial{};
			BoundImage sceneDepth{};
			BoundImage gNormal{};
			BoundImage gAlbedo{};
			BoundImage gVelocity{};
			BoundImage gEmissive{};
			BoundImage ssao{};
			BoundImage sunShadow{};
			BoundImage pointShadow{};
			BoundImage outlines{};
			BoundImage csm{};
			BoundImage csmDepth{};
			BoundImage skyCover{};
			BoundImage skyCoverMap{};
			BoundImage iblIrr{};
			BoundImage iblPref{};
			BoundImage iblLut{};
			BufferHandle lightMat{};
			BufferHandle pointMat{};
			BufferHandle pc{};
			BufferHandle shadows{};
			BufferHandle pointLights{};
			BufferHandle cam{};
		};
		PerFrame<Slot> mSlots;
	};
}
