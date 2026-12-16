#pragma once
#include <unordered_map>
#include <vector>

#include "renderModule/GpuScene.h"
#include "renderModule/Held.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// What stands over the scene, for the sky's light it takes from what is under it (sfe_sky_cover.glsl, read by the
	// lighting): the depth of the topmost of what casts a shadow, seen from straight above over a square round the eye --
	// the scene's casters and those of every ShadowCasterPass that draws into a far cascade, the leaves cut out as in the
	// sun's (a crown is as open to the sky as it is to the sun). Drawn again when the eye has gone a quarter of the way to
	// its edge, and every so often for what moves; read by LightingPass, which finds it by type. And every frame, the one
	// share of the sky the eye stands in -- what stands over it and the enclosures round it (RenderData::ambient) -- and
	// what of the dark that makes the eye leaves to the exposure (kEye). Exists while either keeps some sky out: its
	// strength above 0 (Params "Sky cover"; the engine's own is 0, and the map is then left empty) or an enclosure given.
	class SkyCoverPass : public RenderPass {
	public:
		// The map, compared (sampler2DShadow): 1 where nothing stands above the depth asked.
		static constexpr const char* kMap = "skyCover.map";
		// One texel, r: the share of the exposure the eye keeps for the sky kept out of where it stands, the sky left there
		// (by what stands over it and the enclosures round it) to the power of the stops it does not make up of it
		// (AmbientVolumes::eyeAdaptation); FinalPass eases it into its adaptation.
		static constexpr const char* kEye = "skyCover.eye";
		// The share of the sky's light what stands over a point takes from it, 0..1.
		static float& strength();

		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;

		// World to a map drawn round `centre`, `reach` metres each way: x and z across it to -1..1, y down into its depth
		// from -1 150 m over the centre to 1 250 m under it (OpenGL's clip space, as the cascades'), so the higher of two
		// points has the smaller depth.
		static Math::Mat4 mapMatrix(const Math::Vec3& centre, float reach);
		// The one it was last drawn with. Identity before the first.
		const Math::Mat4& matrix() const { return mMatrix; }
		// Metres over a point below which what stands there takes none of its sky (Params "Sky cover"/"lift").
		float lift() const;
		bool drawn() const { return mDrawn; }

	private:
		void drawMap(SystemsModule::RenderData& renderDataHandle, CommandListHandle cmd, const Math::Vec3& centre, float reach);
		void drawEye(SystemsModule::RenderData& renderDataHandle, CommandListHandle cmd);

		Held<TextureHandle> mDepth;
		Held<SamplerHandle> mCompare;
		Held<RenderPassHandle> mRenderPass;
		Held<FramebufferHandle> mFbo;
		Held<DescriptorSetLayoutHandle> mBufferLayout;
		Held<DescriptorSetLayoutHandle> mTextureLayout;
		// Each a pair: for the casters that hang from no bone and for those that do (GpuScene::vertexVariant).
		Held<PipelineHandle> mOpaque[GpuScene::kVertexKinds];
		Held<PipelineHandle> mVoxels; // the scene's voxels (GpuScene::drawVoxels)
		Held<PipelineHandle> mImpostors; // and its impostors (GpuScene::drawImpostors)
		Held<PipelineHandle> mCutout[GpuScene::kVertexKinds];
		std::vector<Held<ShaderModuleHandle>> mShaders;
		Held<DescriptorSetHandle> mSet;
		uint32_t mBoundIds[5]{};
		uint32_t mMatricesId = UINT32_MAX;
		// The caster's mask texture's set, by texture id.
		std::unordered_map<uint32_t, Held<DescriptorSetHandle>> mMaskSets;
		GpuScene::View mView;
		// The eye's texel and what draws it.
		Held<TextureHandle> mEye;
		Held<RenderPassHandle> mEyePass;
		Held<FramebufferHandle> mEyeFbo;
		Held<DescriptorSetLayoutHandle> mEyeLayout;
		Held<DescriptorSetHandle> mEyeSet;
		Held<PipelineHandle> mEyePipeline;

		Math::Mat4 mMatrix{ 1.f };
		bool mDrawn = false;
		bool mCleared = false; // the map cleared, open everywhere, while only the enclosures keep the sky out
		Math::Vec3 mCentre{}; // where it was drawn round, on its grid
		float mReach = 0.f;   // and how far each way
		double mDrawnAt = 0.0; // on the simulation's clock
	};
}
