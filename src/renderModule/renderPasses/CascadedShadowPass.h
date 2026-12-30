#pragma once
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "assetsModule/modelModule/Mesh.h"
#include "componentsModule/MeshComponent.h"
#include "renderModule/FrameBlackboard.h"
#include "renderModule/GpuScene.h"
#include "renderModule/MaterialTextures.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/Held.h"
#include "renderModule/SceneLights.h"

#include "renderModule/renderPasses/RenderPass.h"


namespace SFE::Render::RenderPasses {

	class CascadedShadowPass : public RenderPass {
	public:

		using Data = Render::CsmFrame;

		CascadedShadowPass();
		~CascadedShadowPass() override;
		void init(SystemsModule::RenderData& renderDataHandle) override;
		// Its targets and pipelines; the scene's voxels' with `scene`'s layout (RenderData::scene), none without one.
		void initRender(GpuScene* scene);
		// Whether it draws the scene's voxels into its maps (GpuScene::drawVoxels).
		bool drawsVoxels() const { return static_cast<bool>(pipelineVoxels); }

		// The sun placed for the time of day (or the moon), its light, the cascades' matrices fitted to this frame's view:
		// the shadow source's components, on the main thread.
		void gather(SystemsModule::RenderData& renderDataHandle) override;
		// Which of the cascades this frame draws, and their casters culled: before the scene's own passes, as what draws
		// casters of its own (ShadowCasterPass) sorts them for the eye and for the cascades in one go.
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		// The maps render chose, drawn: ShadowMapsPass's, later in the frame.
		void drawMaps(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd);

		// The first this many metres are near: every cascade that holds any of them is drawn every frame (nearCascades).
		// Those past them are the far ones: drawn less often (GraphicsSettings::shadowRefreshRate), and their casters not
		// culled to what the camera sees.
		static constexpr float kNearReach = 12.f;
		// How many of the cascades are near, by `levels` (their slices' bounds from the near plane out, one more than the
		// cascades): those whose slice begins nearer than kNearReach. One that straddles it is near too: counted by where
		// it ends, the one from 6 to 24 m was far, and the leaves' shadows 6 to 12 m off stepped at its rate.
		static size_t nearCascades(const std::vector<float>& levels);
		// What the choice of a frame's cascades (chooseDrawn) knows of one.
		struct Timing {
			bool must = false; // drawn this frame whatever the rate: never drawn yet, or its map no longer stands for its slice
			float age = 0.f;   // seconds since it was drawn, this frame's included
		};
		// Whether a map drawn with `kept` still stands for one that would be drawn with `now` (each a cascade's light-space
		// matrix, orthographic): cast by the same light, and the slice it would be fitted to whole in it.
		static bool mapStands(const Math::Mat4& kept, const Math::Mat4& now);
		// Which of `cascades` are drawn this frame, a flag each. The first `firstFar` (the near ones) and those that must
		// be, every frame; a far one once its age times `rate` (a second's, 0: every frame) times its share (a half, a
		// third) reaches 1, the most overdue first, as many a frame as `budget` holds: what `rate` earns the far ones over
		// `step` (the frame's seconds), carried on from frame to frame.
		static std::vector<bool> chooseDrawn(const std::vector<Timing>& cascades, size_t firstFar, float rate, float step,
			float& budget);
		// The first of `cascades` that holds every caster towards the sun (CsmFrame::firstWhole); each before it holds only
		// what stands within its near pad (ShadowCascade::nearPad). One may when past its near pad every shadow is as soft
		// as a shadow gets -- the sun's width (`sunWidth`, metres of penumbra a metre from the caster) has spread it to
		// `widest` metres -- and the one after it, drawn every frame (one of the first `firstFar`), draws that penumbra
		// whole: its filter's least radius, `leastTexels` of its texels, no wider. The finest maps held the crowns
		// overhead at a millimetre or two a texel, each leaf card hundreds of texels across, layer on layer, for a shadow
		// no sharper than the next map draws it.
		static size_t firstWhole(const std::vector<ComponentsModule::ShadowCascade>& cascades, size_t firstFar,
			float leastTexels, float sunWidth, float widest);
	private:
		Math::Vec3 mSunRotation{ 1e9f, 0.f, 0.f }; // the key light's turn last taken, degrees
		Math::Vec3 mKeyRadiance{};
		float mKeyShadowStrength = 0.f;
		// The cascades turned to the first of `lights` that casts shadows, and its light taken; false with none.
		bool followKeyLight(const std::vector<Render::DirectionalLight>& lights);
		// The frame's data (mData) from the shadow source's components. Main thread (gather).
		void updateRenderData(SystemsModule::RenderData& renderDataHandle);
		// The cascades as gather fitted them, whichever of them this frame draws.
		std::vector<ComponentsModule::ShadowCascade> mCascadesNow;
		bool mGathered = false;
		void debug(SystemsModule::RenderData& renderDataHandle);

		// One framebuffer per cascade layer. The layer used to come from gl_Layer in a geometry
		// shader whose only other job was to copy the triangle through.
		std::vector<Held<FramebufferHandle>> lightFbos;
		// The cascades' maps and a framebuffer a layer, `size` texels a side: made with the pass, and anew when the size
		// asked for changed (Shadows/map size).
		void makeMaps(int size, uint32_t layers);
		int mMapSize = 0;      // as made
		int mMapSizeAsked = 0; // the number as last read
		Held<TextureHandle> lightDepthMa;
		Held<SamplerHandle> lightSampler;
		Held<SamplerHandle> lightDepthSampler;

		// Opaque casters render depth only; anything with a cutout or dithered opacity needs a
		// fragment shader with discard, which costs early-Z, so it gets its own pipeline.
		// Each one a kind of vertex (GpuScene::VertexKind): for the casters that hang from no bone, for those that do, and for
		// those drawn by their clusters, their vertices pulled.
		Held<PipelineHandle> pipelineOpaque[GpuScene::kVertexKinds];
		// The scene's voxels and impostors, after each cascade's casters (GpuScene::drawVoxels, drawImpostors).
		Held<PipelineHandle> pipelineVoxels;
		Held<PipelineHandle> pipelineImpostors;
		Held<PipelineHandle> pipelineCutout[GpuScene::kVertexKinds];
		Held<PipelineHandle> pipelineCutoutSolid[GpuScene::kVertexKinds]; // a cut-out caster drawn solid in the far cascades
		// The three again for a displaced relief (GpuScene::DrawGroup::tessellated): cut and moved by its heights as the
		// surface is (cascadeShadowMap_relief.*), so it casts the shadow of its relief. Empty where the device has no
		// tessellation: drawn as any caster. No relief is drawn by its clusters: the third of each empty.
		Held<PipelineHandle> pipelineOpaqueRelief[GpuScene::kVertexKinds];
		Held<PipelineHandle> pipelineCutoutRelief[GpuScene::kVertexKinds];
		Held<PipelineHandle> pipelineCutoutSolidRelief[GpuScene::kVertexKinds];
		Held<RenderPassHandle> renderPass;
		Held<RenderPassHandle> loadRenderPass; // the second occlusion phase draws over the first one's depth

		// Set 0 holds the buffers and differs per cascade (each has its own visible list); set 1 holds the
		// caster's mask texture and is shared by every cascade.
		struct Cascade {
			GpuScene::View view;
			Held<DescriptorSetHandle> set;
			uint32_t boundIds[5]{};
			uint32_t matricesId = UINT32_MAX; // transient buffer binding 11 was last written with
			// What the map was last drawn with; a cascade that skips a frame is lit with these.
			bool drawn = false;
			float age = 0.f;      // seconds since it was drawn
			Math::Mat4 lightSpace;
			ComponentsModule::ShadowCascade settings;
		};
		// Metres up-sun past a cascade's near plane that its casters are still drawn from.
		static constexpr float kCasterReachTowardsSun = 400.f;
		// Cascades that may yet be drawn, carried on from frame to frame (shadowRefreshRate).
		float mDrawBudget = 0.f;
		Held<DescriptorSetLayoutHandle> mBufferLayout;
		Held<DescriptorSetLayoutHandle> mTextureLayout;
		// Set 1 of the relief's pipelines: the mask at 4 and the heights at 6, a set each pair, made once.
		Held<DescriptorSetLayoutHandle> mReliefTextureLayout;
		std::unordered_map<uint64_t, Held<DescriptorSetHandle>> mReliefSets;
		// The shader modules its pipelines are made of, let go of with it.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		DescriptorSetHandle reliefSet(TextureHandle mask, TextureHandle heights);
		std::vector<Cascade> mCascades;
		SingleTextureSets mMaskSets;
		// What render left for drawMaps, this frame's.
		struct Chosen {
			bool any = false;    // whether there are maps to draw or to keep
			bool culled = false; // the scene's casters
			size_t firstFar = 0;
			std::vector<bool> skip; // a cascade's, by layer: its map kept as it was
			std::vector<FrustumModule::Frustum> volumes;
			std::vector<float> texels; // a metre covers
			std::vector<ShadowCasterPass*> casters;
			TransientAllocation matrices;
			BufferHandle materials;
		};
		Chosen mChosen;

		ecss::EntityId mShadowSource;
		bool mInited = false;
		Data mData;
	};
}

