#pragma once
#include <future>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>
#include <vector>

#include "assetsModule/TextureHandler.h"
#include "logsModule/logger.h"
#include "renderModule/RenderResources.h"
#include "renderModule/MaterialPipelines.h"
#include "renderModule/WhileUsed.h"
#include "renderModule/GpuScene.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/PerFrame.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// What the editor's grid is pushed: SfeGridPush.
#include "../../../bin/shaders/sfe_grid_push.glsl"


	class GeometryPass : public RenderPass {
	public:
		struct Data {
			Held<FramebufferHandle> gFramebuffer;

			Held<TextureHandle> materialBuffer;
			Held<TextureHandle> normalBuffer;
			Held<TextureHandle> albedoBuffer;
			Held<TextureHandle> velocityBuffer;
			Held<TextureHandle> emissiveBuffer;
			Held<TextureHandle> depthsBuffer;
		};

		void publish(SystemsModule::RenderData& renderDataHandle);

		Held<RenderPassHandle> geometryPass;
		Held<RenderPassHandle> mGeometryLoadPass;
		Held<PipelineHandle> geometryPipeline;
		// The scene's voxels and impostors, after the second phase's draws (GpuScene::drawVoxels, drawImpostors).
		Held<PipelineHandle> mVoxelPipeline;
		Held<PipelineHandle> mImpostorPipeline;
		// Those of copies with no words of their own, by the variants that read none (SFE_NO_WORDS).
		Held<PipelineHandle> mVoxelPlainPipeline;
		Held<PipelineHandle> mImpostorPlainPipeline;

		Held<PipelineHandle> gBufferOutlinePipeline;
		Held<RenderPassHandle> outlineBufferRenderPass;
		Held<PipelineHandle> outlinePipeline;
		Held<RenderPassHandle> outlineRenderPass;

		Held<DescriptorSetLayoutHandle> mTexSetLayoutOutlines;
		// One per frame slot: what they bind alternates with the slot.
		struct OutlineTextures {
			Held<DescriptorSetHandle> set;
			TextureHandle mask{};
			BufferHandle box{}; // the outlined instances' pixels (GpuScene::ScreenBox)
		};
		std::vector<OutlineTextures>      mTexSetsOutlines;
		FrameSets mOutlineFrameSets;

		Held<DescriptorSetLayoutHandle> gBuffetLayout;
		Held<DescriptorSetHandle> gBuffetLayoutSet;

		void init(SystemsModule::RenderData& renderDataHandle) override;
		// The bits the rounds of a material drawn in rounds leave each other, as big as the picture needs, written into
		// the frame's set before anything binds it.
		void prepare(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

		// The opaque scene culled into `view`, drawn with each material's G-buffer pipeline into whatever render pass
		// is open, as long as it has this pass's attachments. `frameSet` is laid out like the renderer's frame set and
		// carries the camera to draw from; the visible list and the materials are written into it here.
		void drawGBuffer(CommandListHandle cmd, const GpuScene::View& view, DescriptorSetHandle frameSet, BufferHandle materials,
			PolygonFillMode fillMode = PolygonFillMode::Fill, bool secondPhase = false);
		// The ground drawn in rounds (Render::Rounds) as drawGBuffer left it this frame: its depth round laid there, each of
		// its shading rounds drawn here over that depth into the G-buffer, so it is shaded only where nothing drawn into it
		// since hides it -- what the passes between Geometry and GroundShade draw (an application's grass, litter). All the
		// groups' first round, then all their second, and so on, each in a render pass of its own: what one round leaves
		// the next (sfe_rounds.glsl, cleared before the first) is written before the next reads it. Geometry calls it itself
		// after its own draws where GroundShade will not: "Geometry"/"groundLast" off, wireframe, no GroundShade in the list.
		void shadeGround(SystemsModule::RenderData& renderDataHandle, CommandListHandle cmd);
	private:
		// The fill mode is part of the key: wireframe is a second pipeline, not a state change. The
		// RHI has no dynamic polygon mode -- Vulkan bakes it into the PSO and cannot override it. So is whether back faces
		// are culled: a one-sided mesh, the ground. And whether it is tessellated, its mesh moved by its relief
		// (DefaultGBufferReliefTCS and TES between the two).
		// Its vertex input the kind's (GpuScene::vertexLayout): a clustered group's none, its vertices pulled.
		// One not made yet may be on its way (MaterialPipelines).
		MaterialPipelines::Got getGBufferPipeline(const std::string& vertexShader, const std::string& fragmentShader,
			Render::PolygonFillMode fillMode, bool cullBack, bool tessellated, GpuScene::VertexKind kind);
		static MaterialPipelines::Made makeGBufferPipeline(const std::string& vs, const std::string& fs, GraphicsPipelineDesc desc,
			const Held<PipelineHandle>& plain, Render::PolygonFillMode fillMode, bool cullBack, bool tessellated, GpuScene::VertexKind kind);
		// A G-buffer group's pipelines, by its place in the scene's list (GpuScene keeps a group where it was first put):
		// its shaders' variant names put together and looked up once, not at every draw of every frame. Resolved again when
		// what they come of changes: the group at that place, the fill mode, the wordless switch, whether it is laid by the
		// cut-out pre-pass, the shaders reloaded (roundsOf).
		struct Resolved {
			std::string vertexShader; // the group's own, as it was resolved
			std::string fragmentShader;
			uint32_t switches = UINT32_MAX;
			uint32_t words = 0; // the kind it reads
			uint32_t reloads = UINT32_MAX;
			uint32_t rounds = 1;
			bool making = false; // some of its pipelines still being made: resolved again next frame
			// One a round; a group the pre-pass lays, its depth's and then its surface's (the early test's). While they are
			// being made, the plain surface's in their place, or none: it is not drawn yet.
			std::vector<Render::PipelineHandle> pipelines;
			// The set of the material's textures (mTextureSets) it was last drawn with, and their key: looked up again only
			// when its textures change, not in the map at every draw.
			uint64_t textureKey = UINT64_MAX;
			DescriptorSetHandle textures{};
		};
		const Resolved& resolve(size_t index, const GpuScene::DrawGroup& group, Render::PolygonFillMode fillMode, bool wordless, bool laid);
		// The ground drawn dense near the camera (TerrainPatch): g_buffer_ground.vs with the first Ground group's fragment
		// shader, no vertex input. None if its shaders are missing.
		Render::PipelineHandle groundPatchPipeline(Render::PolygonFillMode fillMode, const std::string& fragmentShader);
		// A furred group's shells (SFE::Fur, g_buffer_fur.vs and .fs): the shell a draw is pushed to it, its back faces
		// culled. Empty without its shaders: the fur is not drawn.
		Render::PipelineHandle furPipeline(Render::PolygonFillMode fillMode, bool skinned);
		void initGrid(Render::DescriptorSetLayoutHandle frameLayout);
		void drawGrid(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd);
		// The rate each block of the G-buffer is shaded at by the pipelines that may shade coarsely (a material's
		// SFE_COARSE_SHADING), from the frame before as it was shown (shading_rate.cs); a pixel a fragment all over while
		// that is not there to judge by. Nothing where the device has no rate images (RHI::shadingRateTexel).
		void updateShadingRate(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd);
		Held<TextureHandle> mRateImage;
		Held<FramebufferHandle> mRateFbo;
		Held<RenderPassHandle> mRatePass;
		Held<PipelineHandle> mRatePipeline;
		Held<DescriptorSetLayoutHandle> mRateLayout;
		FrameSets mRateSets;
		Held<SamplerHandle> mRateSampler;
		uint32_t mRateBlocks[2]{};
		bool mRateFresh = false; // made anew (a resize): cleared, nothing judged into it yet


		bool mInited = false;
		// One for all the frames the RHI keeps in flight: each draws it anew and reads it before the next begins, but for how
		// the frame before moved (updateShadingRate), read before this one's is drawn.
		Data mTargets;
		Held<SamplerHandle> mSampler;
		// The outlined things' mask and the glow round it (FrameId::GBufferOutlines): in a frame that outlines any.
		struct Outlines {
			ScreenTarget mask;
			ScreenTarget glow;
		};
		WhileUsed<Outlines> mOutlines{ "Outlines" };


		GpuScene::View mCameraView;
		GpuScene::View mOutlineView;
		std::unordered_map<uint64_t, Held<DescriptorSetHandle>> mTextureSets;
		// Per frame set: the visible-instance and material buffers last written, so a set is rewritten
		// only when one of them was replaced.
		std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> mFrameSetBuffers;

		GraphicsPipelineDesc mGBufferPipelineDesc;
		MaterialPipelines mGBufferPipelines;
		std::vector<Resolved> mResolved; // by the group's place in GpuScene::List::GBuffer
		std::unordered_map<std::string, Held<PipelineHandle>> mGroundPatchPipelines; // by fragment shader and fill mode
		Held<PipelineHandle> mFurPipelines[4]; // by fill mode, fill and line, without the skin and with it (GpuScene::vertexVariant)
		bool mFurTried[4]{};

		// The ground's shading rounds left to shadeGround this frame: each group by its place in the scene's list, with its
		// textures' set and its phase; the ground patch's pipelines, a round each, and its square, where it went with one.
		struct GroundLater {
			uint32_t group = 0;
			DescriptorSetHandle textures{};
			bool patch = false;
			bool secondPhase = false;
		};
		std::vector<GroundLater> mGroundLater;
		std::vector<PipelineHandle> mGroundLaterPatch;
		Math::Vec4 mGroundLaterSquare{};
		bool mShadeGroundLater = false; // this frame's: GroundShade shades the ground drawn in rounds, not Geometry
		// Which pixels each round of a material drawn in rounds leaves to the next (Render::Rounds, sfe_rounds.glsl): a bit
		// a pixel, binding Rounds::kLeftBinding of the frame set; grown with the picture in prepare and written into each
		// frame set there, before the frame binds it; cleared before the first round (rounds_clear.cs).
		Held<BufferHandle> mRoundsLeft;
		uint32_t mRoundsLeftWords = 0;
		std::unordered_map<uint32_t, uint32_t> mRoundsLeftBound; // a frame set's id: the buffer's it was written with
		Held<PipelineHandle> mRoundsClearPipeline;
		Held<DescriptorSetLayoutHandle> mRoundsClearLayout;
		FrameSets mRoundsClearSets;
		// What puts in the stencil the pixels a round left the next (Rounds::leftState), by the round and whether its
		// material shades a block at once; made the first time it is asked for, none without its shaders.
		Render::PipelineHandle roundsLeftPipeline(uint32_t round, bool coarse);
		std::unordered_map<uint32_t, Held<PipelineHandle>> mRoundsLeftPipelines;

		Held<PipelineHandle> mGridPipeline;
		Held<BufferHandle> mGridVBO;
		Held<BufferHandle> mGridEBO;
		// The shader modules its pipelines are made of, let go of with it.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		SfeGridPush mGridDrawData{};
	};

	// The ground GeometryPass drew in rounds, shaded after what is drawn into the G-buffer over it (GeometryPass::
	// shadeGround): an entry of its own after Geometry, so the passes an application puts between the two (grass, litter
	// on the ground) hide the ground before it is shaded, not after. Its shader, a blend of many layers, is the costliest
	// a pixel, and under a meadow's grass most of the ground near the eye was shaded to be covered.
	class GroundShadePass : public RenderPass {
	public:
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
	};
}
