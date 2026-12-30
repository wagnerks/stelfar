#include "GeometryPass.h"

#include <algorithm>
#include <array>
#include <string_view>
#include "imgui.h"
#include "componentsModule/ModelComponent.h"
#include "assetsModule/shaderModule/ShaderReloads.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/TextureStreaming.h"
#include "assetsModule/modelModule/MeshStreaming.h"
#include "debugModule/Profiler.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "assetsModule/modelModule/Vertex.h"
#include "renderModule/Environment.h"
#include "renderModule/GBuffer.h"
#include "renderModule/MaterialRounds.h"
#include "renderModule/MaterialTextures.h"
#include "renderModule/PerFrame.h"
#include "renderModule/RenderParts.h"
#include "renderModule/TerrainPatch.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "componentsModule/ArmatureComponent.h"
#include "componentsModule/CameraComponent.h"
#include "componentsModule/IsDrawableComponent.h"
#include "componentsModule/LightSourceComponent.h"
#include "componentsModule/MaterialComponent.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/TransformComponent.h"
#include "componentsModule/OutlineComponent.h"
#include "containersModule/Vector.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/Benchmark.h"
#include "ecss/Registry.h"
#include "logsModule/logger.h"
#include "systemsModule/systems/CameraSystem.h"
#include "systemsModule/systems/RenderSystem.h"
#include "systemsModule/SystemManager.h"

using namespace SFE::Render::RenderPasses;

namespace SFE::Render {
	// What a fur shell's draw is pushed: SfeFurShell.
#include "../../../bin/shaders/sfe_fur_shell.glsl"
}

namespace {
	// The cut-out pre-pass (drawGBuffer): g_buffer_masked.fs's cut alone, into the depth, and then the surface shaded
	// where that depth is its own. All three are sfe_gbuffer_masked.glsl, so they cut alike.
	constexpr const char* kMaskedDepthFS = "shaders/g_buffer_masked_depth.fs";
	constexpr const char* kMaskedEarlyFS = "shaders/g_buffer_masked_early.fs";

	// A material drawn in rounds (Render::Rounds): its own `#define SFE_ROUNDS n`, read from its text once a run and again
	// after the shaders are reloaded. Each pipeline of it is set by the round its shader's variant says.
	void roundState(SFE::Render::GraphicsPipelineDesc& desc, const std::string& fragmentShader) {
		SFE::Render::Rounds::state(desc, fragmentShader, SFE::Render::Rounds::declaredBy(fragmentShader.substr(0, fragmentShader.find('?'))));
	}

	// What a G-buffer pipeline is kept by.
	std::string gBufferKey(const std::string& vs, const std::string& fs, const SFE::Render::PolygonFillMode fillMode, const bool cullBack, const bool tessellated) {
		return vs + "|" + fs + (fillMode == SFE::Render::PolygonFillMode::Line ? "|line" : "|fill") + (cullBack ? "|back" : "") + (tessellated ? "|tess" : "");
	}

	// The pipelines a material of `rounds` is drawn with (Rounds::shaders), each made by `make`.
	template <typename Make>
	std::vector<SFE::Render::PipelineHandle> roundPipelines(const std::string& fragment, const uint32_t rounds, Make&& make) {
		std::vector<SFE::Render::PipelineHandle> pipelines;
		for (const auto& shader : SFE::Render::Rounds::shaders(fragment, rounds)) {
			pipelines.push_back(make(shader));
		}
		return pipelines;
	}
}

void GeometryPass::init(SystemsModule::RenderData& renderDataHandle) {
	if (mInited) {
		return;
	}
	mInited = true;

	auto rhi = Engine::instance()->rhi();
	auto* renderSystem = ECSHandler::getSystem<SFE::SystemsModule::RenderSystem>();
	const auto frameLayout = renderDataHandle.frameSetLayout
		? renderDataHandle.frameSetLayout
		: (renderSystem ? renderSystem->frameSetLayoutHandle() : Render::DescriptorSetLayoutHandle{});

	SamplerDesc gbufferSamplerDesc;
	gbufferSamplerDesc.minFilter = FilterMode::Nearest;
	gbufferSamplerDesc.magFilter = FilterMode::Nearest;
	mSampler = own(rhi->createSampler(gbufferSamplerDesc));

	geometryPass = own(rhi->createRenderPass(gBufferPassDesc(false)));
	// The second occlusion phase draws over the first one's targets.
	mGeometryLoadPass = own(rhi->createRenderPass(gBufferPassDesc(true)));

	if (rhi->shadingRateTexel() > 0) {
		// Cleared to a pixel a fragment, while there is nothing to judge by (updateShadingRate).
		RenderPassDesc rateDesc;
		rateDesc.colorAttachmentCount = 1;
		rateDesc.colorAttachments[0] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 0.f }, TextureFormat::R8UI };
		mRatePass = own(rhi->createRenderPass(rateDesc));
		DescriptorSetLayoutDesc rateLayout;
		rateLayout.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		rateLayout.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		rateLayout.bindings.emplace_back(2, DescriptorType::StorageImage, ShaderStage::Compute);
		rateLayout.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Compute);
		mRateLayout = own(rhi->createDescriptorSetLayout(rateLayout));
		mRateSets = frameSets(mRateLayout);
		SamplerDesc linear;
		linear.minFilter = FilterMode::Linear;
		linear.magFilter = FilterMode::Linear;
		mRateSampler = own(rhi->createSampler(linear));
		ComputePipelineDesc rateDescP;
		rateDescP.compute = keep(mShaders, rhi->loadShader(ShaderStage::Compute, "shaders/shading_rate.cs"));
		rateDescP.descriptorSetLayouts = { mRateLayout };
		if (rateDescP.compute) {
			mRatePipeline = own(rhi->createComputePipeline(rateDescP));
		}
	}

	// What each round of a material drawn in rounds leaves the next, cleared before the first (shadeGround).
	DescriptorSetLayoutDesc roundsClearLayout;
	roundsClearLayout.bindings.emplace_back(0, DescriptorType::StorageBuffer, ShaderStage::Compute);
	mRoundsClearLayout = own(rhi->createDescriptorSetLayout(roundsClearLayout));
	mRoundsClearSets = frameSets(mRoundsClearLayout);
	ComputePipelineDesc roundsClear;
	roundsClear.compute = keep(mShaders, rhi->loadShader(ShaderStage::Compute, "shaders/rounds_clear.cs"));
	roundsClear.descriptorSetLayouts = { mRoundsClearLayout };
	roundsClear.pushConstantSize = 4 * sizeof(uint32_t);
	if (roundsClear.compute) {
		mRoundsClearPipeline = own(rhi->createComputePipeline(roundsClear));
	}

	GraphicsPipelineDesc pipelineDesc;

	Render::VertexLayoutDesc& layout = pipelineDesc.layout;
	// A mesh of the registry, its vertices in streams (VertexStreams).
	layout = SFE::VertexStreams::layout();
	pipelineDesc.topology = PrimitiveTopology::Triangles;
	pipelineDesc.cullMode = CullMode::None;
	pipelineDesc.frontFace = FrontFace::CounterClockWise;
	pipelineDesc.fillMode = PolygonFillMode::Fill;
	pipelineDesc.depthStencilState.depthTest = true;
	pipelineDesc.depthStencilState.depthWrite = true;
	pipelineDesc.depthStencilState.depthCompareOp = CompareOp::Greater;
	pipelineDesc.blend.enabled = false;
	pipelineDesc.renderPass = geometryPass;
	if (frameLayout) {
		pipelineDesc.descriptorSetLayouts = { frameLayout };
	}
	pipelineDesc.shaders.vertex = keep(mShaders, Engine::instance()->rhi()->loadShader(ShaderStage::Vertex, "shaders/g_buffer.vs"));
	pipelineDesc.shaders.fragment = keep(mShaders, Engine::instance()->rhi()->loadShader(ShaderStage::Fragment, "shaders/g_buffer.fs"));

	const Render::DescriptorSetLayoutDesc texLayoutDescGBuf = materialTextureLayout();
	gBuffetLayout = own(rhi->createDescriptorSetLayout(texLayoutDescGBuf));
	gBuffetLayoutSet = own(rhi->allocateDescriptorSet(gBuffetLayout));
	if (frameLayout) {
		pipelineDesc.descriptorSetLayouts.push_back(gBuffetLayout);
	}
	// Set 3, the application's frame data (UserFrameSet), for what its hooks compiled into these shaders read of its own.
	// The ground patch's pipelines and each material's are copies of this desc, and take the set with it.
	UserFrameSet::instance().extend(pipelineDesc);

	geometryPipeline = own(Engine::instance()->rhi()->createGraphicsPipeline(pipelineDesc));
	mGBufferPipelineDesc = pipelineDesc;
	if (renderDataHandle.scene && frameLayout) {
		mVoxelPipeline = own(renderDataHandle.scene->voxelPipeline(pipelineDesc, frameLayout, {}));
		mImpostorPipeline = own(renderDataHandle.scene->impostorPipeline(pipelineDesc, frameLayout, {}));
		mVoxelPlainPipeline = own(renderDataHandle.scene->voxelPipeline(pipelineDesc, frameLayout, "SFE_NO_WORDS"));
		mImpostorPlainPipeline = own(renderDataHandle.scene->impostorPipeline(pipelineDesc, frameLayout, "SFE_NO_WORDS"));
	}

	RenderPassDesc gbrp;
	gbrp.colorAttachmentCount = 1;
	gbrp.colorAttachments[0] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, {0.f, 0.f, 0.f, 0.f}, TextureFormat::RGBA8 };
	outlineBufferRenderPass = own(rhi->createRenderPass(gbrp));

	RenderPassDesc outlineRPD;
	outlineRPD.colorAttachmentCount = 1;
	outlineRPD.colorAttachments[0] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, {0.f, 0.f, 0.f, 0.f}, TextureFormat::RGBA8 };
	outlineRenderPass = own(rhi->createRenderPass(outlineRPD));

	resize(renderDataHandle);

	GraphicsPipelineDesc gBufferOutlinePDesc;
	gBufferOutlinePDesc.layout = layout;
	gBufferOutlinePDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/g_buffer_outlines.vs"));
	gBufferOutlinePDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/g_buffer_outlines.fs"));
	gBufferOutlinePDesc.topology = PrimitiveTopology::Triangles;
	gBufferOutlinePDesc.cullMode = CullMode::Back;
	gBufferOutlinePDesc.frontFace = FrontFace::CounterClockWise;
	gBufferOutlinePDesc.depthStencilState.depthTest = false;
	gBufferOutlinePDesc.depthStencilState.depthWrite = false;
	gBufferOutlinePDesc.renderPass = outlineBufferRenderPass;
	if (frameLayout) {
		gBufferOutlinePDesc.descriptorSetLayouts = { frameLayout };
		// One set per frame slot, like the outline texture set below: their inputs alternate per slot, and writing
		// a set the previous frame still binds costs a copy of it.
		mOutlineFrameSets = frameSets(frameLayout);
	}
	gBufferOutlinePipeline = own(rhi->createGraphicsPipeline(gBufferOutlinePDesc));

	// The glow round the mask (g_outline.fs), drawn over the pixels the outlined instances cover alone (g_outline.vs).
	Render::DescriptorSetLayoutDesc texLayoutDesc;
	texLayoutDesc.bindings.emplace_back(27, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::Fragment);
	texLayoutDesc.bindings.emplace_back(39, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex);
	mTexSetLayoutOutlines = own(rhi->createDescriptorSetLayout(texLayoutDesc));
	mTexSetsOutlines.resize(frameSlots());
	for (auto& set : mTexSetsOutlines) {
		set.set = own(rhi->allocateDescriptorSet(mTexSetLayoutOutlines));
	}

	auto outlinePDesc = Utils::screenPipeline(mShaders, outlineRenderPass, { mTexSetLayoutOutlines }, "shaders/g_outline.fs", "shaders/g_outline.vs");
	outlinePipeline = own(rhi->createGraphicsPipeline(outlinePDesc));

	initGrid(frameLayout);
}

void GeometryPass::prepare(SystemsModule::RenderData& renderDataHandle) {
	(void)renderDataHandle;
	mGBufferPipelines.frame();
	auto* rhi = Engine::instance()->rhi();
	auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
	if (!rhi || !renderSystem) {
		return;
	}
	// As many words as the rounds of the scene's materials take at the render's size (the most any declares, Rounds::
	// declaredBy, read before this frame draws one); grown, never shrunk, the old destroyed (the RHI keeps it while frames
	// in flight still bind it). A word a pixel a plane: sized for the most a shader may declare, a picture 4K across took
	// 100 MB for rounds no material is drawn in.
	uint32_t rounds = 1;
	for (const auto& group : renderSystem->scene().groups(GpuScene::List::GBuffer)) {
		if (group.batchCount > 0) {
			rounds = (std::max)(rounds, Rounds::declaredBy(group.fragmentShader).rounds);
		}
	}
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	// A word at least: the frame set's binding always holds a buffer.
	const uint32_t words = (std::max)(1u, Rounds::leftWords(static_cast<uint32_t>((std::max)(1, screen.renderW)),
		static_cast<uint32_t>((std::max)(1, screen.renderH)), rounds));
	if (!mRoundsLeft || words > mRoundsLeftWords) {
		mRoundsLeft.reset();
		BufferDesc desc;
		desc.size = static_cast<size_t>(words) * sizeof(uint32_t);
		desc.usage = BufferUsage::Storage;
		desc.cpuAccess = CpuAccess::None;
		desc.debugName = "Rounds left";
		desc.always = "drawn into every frame";
		mRoundsLeft = own(rhi->createBuffer(desc));
		mRoundsLeftWords = words;
	}
	const auto frameSet = renderSystem->frameSetHandle();
	auto& bound = mRoundsLeftBound[frameSet.id];
	if (frameSet && mRoundsLeft && bound != mRoundsLeft.get().id) {
		rhi->updateDescriptorSets({ { .set = frameSet, .binding = Rounds::kLeftBinding, .buffers{ { mRoundsLeft } } } });
		bound = mRoundsLeft.get().id;
	}
}

void GeometryPass::resize(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const auto target = [&](const char* name, Held<TextureHandle>& texture, const TextureFormat format, const TextureUsage usage) {
		texture.reset();
		TextureDesc desc;
		desc.width = screen.renderW;
		desc.height = screen.renderH;
		desc.format = format;
		desc.usage = usage;
		desc.debugName = name;
		desc.always = "drawn into every frame";
		texture = own(rhi->createTexture(desc));
	};
	const auto color = TextureUsage::Sampled | TextureUsage::ColorAttachment;
	if (mRatePass) {
		mRateFbo.reset();
		mRateImage.reset();
		const uint32_t texel = rhi->shadingRateTexel();
		mRateBlocks[0] = (static_cast<uint32_t>((std::max)(1, screen.renderW)) + texel - 1) / texel;
		mRateBlocks[1] = (static_cast<uint32_t>((std::max)(1, screen.renderH)) + texel - 1) / texel;
		TextureDesc rateDesc;
		rateDesc.width = mRateBlocks[0];
		rateDesc.height = mRateBlocks[1];
		rateDesc.format = TextureFormat::R8UI;
		rateDesc.usage = color | TextureUsage::ShadingRate | TextureUsage::Storage;
		rateDesc.debugName = "Shading rates";
		rateDesc.always = "drawn into every frame";
		mRateImage = own(rhi->createTexture(rateDesc));
		FramebufferDesc rateFbo;
		rateFbo.width = mRateBlocks[0];
		rateFbo.height = mRateBlocks[1];
		rateFbo.renderPass = mRatePass;
		rateFbo.colorAttachments = { { mRateImage } };
		mRateFbo = own(rhi->createFramebuffer(rateFbo));
		mRateFresh = true;
	}
	mTargets.gFramebuffer.reset();
	// Those the ambient occlusion and the sky cover's rays read, which work beside the drawing (PassEntry::beside).
	const auto besideToo = color | TextureUsage::Beside;
	target("G-buffer material", mTargets.materialBuffer, TextureFormat::RGBA8, besideToo);
	target("G-buffer normal", mTargets.normalBuffer, TextureFormat::RGBA16F, besideToo);
	target("G-buffer albedo", mTargets.albedoBuffer, kGBufferAlbedoFormat, color);
	// Where each pixel was last frame, in UV. TAA reprojects its history by this instead of by the camera alone,
	// which is what let a skinned character smear a trail of itself.
	target("G-buffer velocity", mTargets.velocityBuffer, TextureFormat::RGBA16F, besideToo);
	// The light the surfaces give off themselves (MaterialComponent::emissive), added once they are lit.
	target("G-buffer emissive", mTargets.emissiveBuffer, TextureFormat::RGBA16F, color);
	target("G-buffer depth", mTargets.depthsBuffer, kGBufferDepthFormat, TextureUsage::DepthStencilAttachment | TextureUsage::Sampled);
	FramebufferDesc mainFboDesc;
	mainFboDesc.width = screen.renderW;
	mainFboDesc.height = screen.renderH;
	mainFboDesc.renderPass = geometryPass;
	mainFboDesc.colorAttachments = { {mTargets.materialBuffer}, {mTargets.normalBuffer}, {mTargets.albedoBuffer}, {mTargets.velocityBuffer}, {mTargets.emissiveBuffer} };
	mainFboDesc.depthStencilAttachment = FramebufferAttachmentDesc{.texture = mTargets.depthsBuffer };
	if (mRateImage) {
		mainFboDesc.shadingRate = FramebufferAttachmentDesc{ .texture = mRateImage };
	}
	mTargets.gFramebuffer = own(rhi->createFramebuffer(mainFboDesc));
	// Made again at the new size by the next thing outlined.
	mOutlines.reset();
	publish(renderDataHandle);
}

void GeometryPass::publish(SystemsModule::RenderData& renderDataHandle) {
	auto& frame = renderDataHandle.frame;
	const auto s = mSampler;
	frame.set(FrameId::GBufferFbo, { .framebuffer = mTargets.gFramebuffer });
	frame.set(FrameId::GBufferMaterial, { .texture = mTargets.materialBuffer, .sampler = s });
	frame.set(FrameId::GBufferNormal, { .texture = mTargets.normalBuffer, .sampler = s });
	frame.set(FrameId::GBufferAlbedo, { .texture = mTargets.albedoBuffer, .sampler = s });
	frame.set(FrameId::GBufferVelocity, { .texture = mTargets.velocityBuffer, .sampler = s });
	frame.set(FrameId::GBufferEmissive, { .texture = mTargets.emissiveBuffer, .sampler = s });
	// Until this frame outlines something.
	frame.set(FrameId::GBufferOutlines, {});
	frame.set(FrameId::GBufferDepth, { .texture = mTargets.depthsBuffer, .sampler = s });
}

void GeometryPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	if (!mInited) {
		return;
	}

	publish(renderDataHandle);
	auto rhi = Engine::instance()->rhi();
	const bool wireframe = renderDataHandle.mRenderType == SystemsModule::RenderMode::WIREFRAME;

	RenderPassBeginInfo geometryPassBegin;
	geometryPassBegin.renderPass = geometryPass;
	geometryPassBegin.framebuffer = mTargets.gFramebuffer;
	geometryPassBegin.width = Engine::instance()->getWindow()->getScreenData().renderW;
	geometryPassBegin.height = Engine::instance()->getWindow()->getScreenData().renderH;
	// Their draws recorded in parts at once (drawGBuffer).
	geometryPassBegin.parts = true;

	// Culling is a compute dispatch, so it is recorded before the render pass opens.
	auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
	const auto materials = renderSystem->materials().upload();
	auto& scene = renderSystem->scene();
	// What the scene's materials' textures are asked for from here (TextureStreaming): the pixels a metre a metre away
	// covers on the picture they are read for -- the frame as drawn, times what the temporal resolve draws it up by where it
	// does, as the surfaces then read their maps as many levels finer (RenderSystem's texture bias, sfeMap); and which
	// copies the camera's view drew on its last frame, culled again below.
	{
		const auto& screenData = Engine::instance()->getWindow()->getScreenData();
		const float eye[3] = { renderDataHandle.mCameraPos.x, renderDataHandle.mCameraPos.y, renderDataHandle.mCameraPos.z };
		const float up = screenData.postW > screenData.renderW
			? static_cast<float>(screenData.postW) / static_cast<float>((std::max)(1, screenData.renderW)) : 1.f;
		const float pixelsPerMetre = static_cast<float>((std::max)(1, screenData.renderH)) * 0.5f * up * renderDataHandle.current.projection[1][1];
		// Called every frame, measuring or not, to read back what a slot measured as soon as it comes round. The meshes'
		// levels (MeshStreaming) with them, read by the camera's pixels, the lead the textures'.
		SFE_PROFILE_ZONE("Scene need");
		const auto asked = AssetsModule::TextureStreaming::measure(eye, pixelsPerMetre);
		const uint32_t meshes = SFE::MeshStreaming::measure(renderDataHandle.graphics.lodPixels, renderDataHandle.graphics.lodLostPixels);
		scene.measureNeed(cmd, mCameraView, renderDataHandle.mCameraPos, asked.pixelsPerMetre, asked.lead, asked.nearest, asked.materials, meshes);
	}
	const bool sceneVisible = scene.cullVisibleLastFrame(cmd, GpuScene::List::GBuffer, mCameraView, renderDataHandle.mCamFrustum);
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const GpuScene::ScreenBox outlineScreen{ renderDataHandle.current.PV, static_cast<uint32_t>(screen.renderW), static_cast<uint32_t>(screen.renderH) };
	const bool outlineVisible = scene.cullFrustum(cmd, GpuScene::List::Outline, mOutlineView, renderDataHandle.mCamFrustum, outlineScreen);
	// The pass's parts, each its span of the GPU's time in a profile (RenderHardwareInterface::cmdGpuMark): the views'
	// walks and culls, what was seen last frame, the depth's pyramid, the walk against it, what it let through, the voxels.
	rhi->cmdGpuMark(cmd, "walk, seen last frame", false);

	updateShadingRate(renderDataHandle, cmd);
	// The ground drawn in rounds left to GroundShade to shade, after what is drawn over it, while the list has one
	// (shadeGround); else shaded at the end of this pass, after all drawn here. Here only its depth.
	static bool& groundLast = SFE::Params::value("Geometry", "groundLast", true, { .help = "Whether the ground drawn in "
		"rounds is shaded in GroundShade, after what the passes before it draw over it into the G-buffer (grass, litter), "
		"and so only where they leave it in sight: off, shaded at the end of Geometry, under whatever is drawn over it after." });
	mGroundLater.clear();
	mGroundLaterPatch.clear();
	mShadeGroundLater = false;
	if (groundLast && !wireframe) {
		for (const auto& pass : renderSystem->renderPasses()) {
			mShadeGroundLater = mShadeGroundLater || dynamic_cast<const GroundShadePass*>(pass.get()) != nullptr;
		}
	}
	rhi->cmdBeginRenderPass(cmd, geometryPassBegin);
	const auto fillMode = wireframe ? PolygonFillMode::Line : PolygonFillMode::Fill;
	if (sceneVisible) {
		drawGBuffer(cmd, mCameraView, renderSystem->frameSetHandle(), materials, fillMode, false);
	}
	rhi->cmdEndRenderPass(cmd);
	rhi->cmdGpuMark(cmd, "drawn, seen last frame", false);

	// What was visible last frame is in the depth now: everything else is drawn only where it is not behind it.
	if (sceneVisible) {
		scene.buildDepthPyramid(cmd, mCameraView, mTargets.depthsBuffer, mSampler, geometryPassBegin.width, geometryPassBegin.height);
		rhi->cmdGpuMark(cmd, "depth pyramid", false);
	}
	const bool occludedVisible = sceneVisible && scene.cullOccluded(cmd, GpuScene::List::GBuffer, mCameraView, renderDataHandle.mCamFrustum, renderDataHandle.current.PV);
	rhi->cmdGpuMark(cmd, "walk, occluded", false);
	geometryPassBegin.renderPass = mGeometryLoadPass;
	rhi->cmdBeginRenderPass(cmd, geometryPassBegin);
	if (occludedVisible) {
		drawGBuffer(cmd, mCameraView, renderSystem->frameSetHandle(), materials, fillMode, true);
		rhi->cmdGpuMark(cmd, "drawn, occluded", false);
		// The scene's voxels the walk listed with this phase, tested against the pyramid as the rest, and the copies it listed
		// as their impostors: those of copies with no words of their own by the variants that read none, then the rest.
		const auto frameSet = renderSystem->frameSetHandle();
		const auto far_ = [&](const PipelineHandle pipeline, const bool worded, const bool voxels) {
			if (!pipeline) {
				return;
			}
			rhi->cmdBindPipeline(cmd, pipeline);
			rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &frameSet, 1);
			if (voxels) {
				scene.drawVoxels(cmd, mCameraView, pipeline, worded);
			}
			else {
				scene.drawImpostors(cmd, mCameraView, pipeline, worded);
			}
		};
		far_(mVoxelPlainPipeline, false, true);
		far_(mVoxelPipeline, true, true);
		rhi->cmdGpuMark(cmd, "voxels", false);
		far_(mImpostorPlainPipeline, false, false);
		far_(mImpostorPipeline, true, false);
		rhi->cmdGpuMark(cmd, "impostors", false);
	}
	// The grid keeps its own pipeline, so it stays filled in wireframe mode -- which is what it
	// already did, since binding a pipeline reset the polygon mode on OpenGL anyway.
	// A scene with an environment of its own is a world with its own ground; the grid would only cut through it.
	if (!Environment::present()) {
		drawGrid(renderDataHandle, cmd);
	}
	rhi->cmdEndRenderPass(cmd);
	// The ground drawn in rounds shaded now, after all drawn here, where GroundShade will not shade it later.
	if (!mShadeGroundLater) {
		shadeGround(renderDataHandle, cmd);
	}

	if (outlinePipeline && gBufferOutlinePipeline && outlineVisible) {
		const int rw = Engine::instance()->getWindow()->getScreenData().renderW;
		const int rh = Engine::instance()->getWindow()->getScreenData().renderH;
		const auto& outlines = mOutlines.use([&] {
			return Outlines{ screenTarget(*renderDataHandle.resources, name() + ".outlineMask", outlineBufferRenderPass, TextureFormat::RGBA8),
				screenTarget(*renderDataHandle.resources, name() + ".outlines", outlineRenderPass, TextureFormat::RGBA8) };
		});

		RenderPassBeginInfo beginGBuf;
		beginGBuf.renderPass = outlineBufferRenderPass;
		beginGBuf.framebuffer = outlines.mask.framebuffer;
		beginGBuf.width = rw;
		beginGBuf.height = rh;
		rhi->cmdBeginRenderPass(cmd, beginGBuf);
		rhi->cmdBindPipeline(cmd, gBufferOutlinePipeline);
		const auto outlineFrameSet = mOutlineFrameSets.now();
		auto& outlineTextures = mTexSetsOutlines[frameSlot()];
		if (outlineFrameSet && renderDataHandle.transformsSSBO) {
			rhi->updateDescriptorSets({
				{
					.set = outlineFrameSet,
					.binding = 1,
					
					.buffers{ {renderDataHandle.transformsSSBO} }
				},
				{
					.set = outlineFrameSet,
					.binding = 2,
					
					.buffers{ {renderDataHandle.bonesSSBO} }
				},
				{
					.set = outlineFrameSet,
					.binding = 5,

					.buffers{ {renderDataHandle.cameraMatricesUBO} }
				},
				{ .set = outlineFrameSet, .binding = 3, .buffers{ { mOutlineView.visible } } },
			});
			MeshVaoRegistry::instance()->bindPull(*rhi, outlineFrameSet);
		}
		MeshVaoRegistry::instance()->bindVertexBuffers(cmd);
		rhi->cmdBindIndexBuffer(cmd, MeshVaoRegistry::instance()->indexBuffer(), IndexType::Uint32, 0);
		rhi->cmdBindDescriptorSets(cmd, gBufferOutlinePipeline, 0, outlineFrameSet.address(), 1);
		for (const auto& group : scene.groups(GpuScene::List::Outline)) {
			scene.draw(cmd, mOutlineView, group);
		}
		rhi->cmdEndRenderPass(cmd);

		if (outlines.glow.framebuffer && mOutlineView.screenBox) {
			RenderPassBeginInfo beginOutlines;
			beginOutlines.renderPass = outlineRenderPass;
			beginOutlines.framebuffer = outlines.glow.framebuffer;
			beginOutlines.width = rw;
			beginOutlines.height = rh;
			rhi->cmdBeginRenderPass(cmd, beginOutlines);
			rhi->cmdBindPipeline(cmd, outlinePipeline);

			std::vector<Render::WriteDescriptor> writes;
			auto bindIfChanged = [&](uint32_t binding, TextureHandle tex, TextureHandle& prev) {
				if (tex.id == prev.id) {
					return;
				}
				prev = tex;
				writes.push_back({
					.set = outlineTextures.set,
					.binding = binding,
					
					.images{ {tex, mSampler} }
				});
			};
			bindIfChanged(27, outlines.mask.texture, outlineTextures.mask);
			if (mOutlineView.screenBox.id != outlineTextures.box.id) {
				outlineTextures.box = mOutlineView.screenBox;
				writes.push_back({ .set = outlineTextures.set, .binding = 39, .buffers{ { mOutlineView.screenBox } } });
			}
			if (!writes.empty()) {
				rhi->updateDescriptorSets(writes);
			}
			rhi->cmdBindDescriptorSets(cmd, outlinePipeline, 0, outlineTextures.set.address(), 1);
			Utils::renderQuad(cmd);
			rhi->cmdEndRenderPass(cmd);
			renderDataHandle.frame.set(FrameId::GBufferOutlines, { .texture = outlines.glow.texture, .sampler = mSampler });
		}
	}
}

void GeometryPass::drawGBuffer(const CommandListHandle cmd, const GpuScene::View& view, const DescriptorSetHandle frameSet,
	const BufferHandle materials, const PolygonFillMode fillMode, const bool secondPhase) {
	auto* rhi = Engine::instance()->rhi();
	auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();

	auto& written = mFrameSetBuffers[frameSet.id];
	if (written.first != view.visible.id || written.second != materials.id) {
		written = { view.visible.id, materials.id };
		rhi->updateDescriptorSets({
			{ .set = frameSet, .binding = 3, .buffers{ { view.visible } } },
			{ .set = frameSet, .binding = 7, .buffers{ { materials } } },
		});
	}

	const auto* meshes = SFE::MeshVaoRegistry::instance();
	auto& scene = renderSystem->scene();
	// Solid surfaces first, cut-out ones (leaves, grass cards) after: a discarding shader turns early depth testing off,
	// so a leaf hidden behind a trunk is only rejected before shading if the trunk's depth is already there. The ground
	// last of all: it covers most of the view and costs the most a pixel, and where what stands on it hides it, it is
	// then rejected before it is shaded.
	// With the cut-out pre-pass (GraphicsSettings::cutoutPrepass) what g_buffer_masked.fs draws lays its depth
	// after the solid surfaces, with nothing but their cut, and is then shaded only where that depth is its own:
	// once a pixel, rather than once for every leaf card over it. Other cut-out surfaces cut in shaders of their own,
	// which a pre-pass would have to match exactly, so they are drawn as before; and so is wireframe.
	const bool prepass = renderSystem->getRenderData().graphics.cutoutPrepass > 0.5f && fillMode == PolygonFillMode::Fill;
	enum class Turn { Solid, Prepass, Cutout, Ground };
	bool patched = false;
	static bool& wordless = SFE::Params::value("Geometry", "wordless", true, { .help = "Whether the entities no words reach "
		"(EntityUser: none of their own, and the engine's vertex shader) are drawn by their G-buffer shaders' variant without "
		"them (SFE_NO_WORDS, GpuScene::fragmentVariant), and those with words by the one for their kind (SFE_WORDS_KIND): off, "
		"every one by the variant that reads words of any kind, as to compare." });
	const auto& groups = scene.groups(GpuScene::List::GBuffer);
	// The groups with anything to draw, by turn (kLaid marks one the pre-pass lays): the list walked once, not once a
	// turn. It holds every group the scene has made, most of them with nothing in a view (the litter's many materials).
	constexpr uint32_t kLaid = 1u << 31;
	struct Listed {
		uint32_t pipeline;  // the one it is drawn with in its turn (the first round's): what the turn is sorted by
		uint32_t listed;    // its index, and kLaid
		uint64_t textures;  // DrawGroup::textureKey, sorted by after the pipeline
		const Resolved* resolved;
	};
	static std::array<std::vector<Listed>, 4> turns;
	for (auto& listed : turns) {
		listed.clear();
	}
	// resolve() keeps its answers by group index: made as long as the list first, so what the walk keeps of them stays put.
	if (mResolved.size() < groups.size()) {
		mResolved.resize(groups.size());
	}
	for (size_t index = 0; index < groups.size(); ++index) {
		const auto& group = groups[index];
		// Textures let go of (the model's, AssetsModule::releaseModel): nothing of the group is left to draw, and its
		// set, written with them, is not bound.
		if (group.batchCount == 0 || !texturesLive(group.textures)) {
			continue;
		}
		const bool laid = prepass && group.cutout && group.vertexShader == ComponentsModule::DefaultGBufferVS
			&& group.fragmentShader == ComponentsModule::DefaultGBufferMaskedFS;
		const auto& resolved = resolve(index, group, fillMode, wordless, laid);
		if (resolved.pipelines.empty()) {
			continue;
		}
		// Whatever is drawn in rounds goes with the ground, whatever its class: only shadeGround puts the pixels a round
		// left in the stencil for the next. Drawn with the solid surfaces, its later rounds found none marked, and what the
		// first left them kept its depth with no colour: a hole onto what was drawn before it.
		const auto its = group.drawClass == ComponentsModule::DrawClass::Ground || resolved.rounds > 1 ? Turn::Ground
			: group.drawClass == ComponentsModule::DrawClass::Cutout ? Turn::Cutout : Turn::Solid;
		const uint32_t listed = static_cast<uint32_t>(index) | (laid ? kLaid : 0u);
		if (laid) {
			turns[static_cast<size_t>(Turn::Prepass)].push_back({ resolved.pipelines[0].id, listed, group.textureKey, &resolved });
		}
		turns[static_cast<size_t>(its)].push_back({ resolved.pipelines[laid ? 1 : 0].id, listed, group.textureKey, &resolved });
	}
	// Each turn's groups by their pipeline, then their textures: a pipeline bound once for all its groups, where in the
	// list's order the groups of a few pipelines took turns, and one was bound again nearly every group. The ground's
	// as they are.
	// A turn listed as the last time it was sorted (most frames, and the second phase after the first) takes that order
	// again: compared in one walk, not sorted anew.
	static std::array<std::vector<Listed>, 4> lastListed;
	static std::array<std::vector<Listed>, 4> lastSorted;
	static const Resolved* lastResolved = nullptr;
	const bool sameResolved = lastResolved == mResolved.data();
	lastResolved = mResolved.data();
	const auto same = [](const Listed& a, const Listed& b) { return a.pipeline == b.pipeline && a.listed == b.listed && a.textures == b.textures; };
	for (const auto turn : { Turn::Solid, Turn::Prepass, Turn::Cutout }) {
		auto& listed = turns[static_cast<size_t>(turn)];
		auto& last = lastListed[static_cast<size_t>(turn)];
		auto& sorted = lastSorted[static_cast<size_t>(turn)];
		if (sameResolved && listed.size() == last.size() && std::equal(listed.begin(), listed.end(), last.begin(), same)) {
			listed = sorted;
			continue;
		}
		last = listed;
		std::stable_sort(listed.begin(), listed.end(), [](const Listed& a, const Listed& b) {
			return a.pipeline != b.pipeline ? a.pipeline < b.pipeline : a.textures < b.textures;
		});
		sorted = listed;
	}
	// What each group of each turn draws, in order, worked out here: its material's textures' set (made the first time),
	// whether the ground's patch goes with it and on which pipelines, its fur's (each made the first time it is asked
	// for). So its draws can be recorded in parts at once (recordParts), each making nothing.
	static bool& furDrawn = SFE::Params::value("Fur", "drawn", true, { .help = "Whether furred materials' shells "
		"(SFE::Fur) are drawn over them: off, the surfaces alone, as to compare or to spare the GPU." });
	struct Step {
		const Listed* entry;
		Turn turn;
		DescriptorSetHandle textures;
		PipelineHandle fur;
		bool patch;
		bool depthOnly; // the ground's depth round alone, its shading rounds left to shadeGround
	};
	static std::vector<Step> steps;
	static std::vector<size_t> weights; // the draws up to each step, and after the last
	static std::vector<PipelineHandle> patchPipelines;
	steps.clear();
	weights.assign(1, 0);
	patchPipelines.clear();
	const auto& patch = terrainPatch();
	// The dense patch goes with the first G-buffer group of the copy it is drawn over (TerrainPatch::host): drawn with its
	// textures and fragment shader, in its turn, before it.
	uint32_t patchGroup = UINT32_MAX;
	if (patch.square.z > 0.f) {
		const auto hostGroups = scene.groupsOf(GpuScene::List::GBuffer, patch.host);
		patchGroup = hostGroups.empty() ? UINT32_MAX : hostGroups.front();
	}
	for (const auto turn : { Turn::Solid, Turn::Prepass, Turn::Cutout, Turn::Ground })
	for (const auto& entry : turns[static_cast<size_t>(turn)]) {
		const size_t index = entry.listed & ~kLaid;
		const auto& group = groups[index];
		auto& slot = mResolved[index];
		if (slot.textureKey != group.textureKey || !slot.textures) {
			auto& made = mTextureSets[group.textureKey];
			if (!made) {
				made = own(rhi->allocateDescriptorSet(gBuffetLayout));
				rhi->updateDescriptorSets(materialTextureWrites(made, group.textures));
			}
			slot.textureKey = group.textureKey;
			slot.textures = made;
		}
		// The dense patch (TerrainPatch, as its producer published it), with its host's textures, once: the host's own mesh
		// is put out of sight under it (sfeUnderPatch), and drawn after it is rejected there before it is shaded. With the
		// first phase, so the second's occlusion test has it.
		const bool drawPatch = index == patchGroup && !secondPhase && !patched;
		patched = patched || drawPatch;
		// A material whose shader is drawn in rounds (Render::Rounds), once a round: the patch's rounds all before the mesh's,
		// which is put out of sight under it. Its vertex shaders hand on no words (g_buffer_ground.vs, .tese).
		const uint32_t rounds = entry.resolved->rounds;
		if (drawPatch && patch.square.z > 0.f) {
			// In as many rounds as the group.
			patchPipelines = roundPipelines(GpuScene::fragmentVariant(group.fragmentShader, wordless ? 0u : EntityUser::kAnyKind, false),
				rounds > 1 ? Rounds::declaredBy(group.fragmentShader).rounds : 1u,
				[&](const std::string& shader) { return groundPatchPipeline(fillMode, shader); });
		}
		// Its fur's shells over it (below); the pre-pass's turn only lays depth.
		const auto fur = group.furShells > 0 && turn != Turn::Prepass && furDrawn ? furPipeline(fillMode, group.skinned) : PipelineHandle{};
		// The ground in rounds, its shading left to shadeGround: its depth round alone here, the patch's too.
		const bool depthOnly = turn == Turn::Ground && rounds > 1;
		if (depthOnly) {
			mGroundLater.push_back({ static_cast<uint32_t>(index), slot.textures, drawPatch && !patchPipelines.empty(), secondPhase });
			if (drawPatch && !patchPipelines.empty()) {
				mGroundLaterPatch = patchPipelines;
				mGroundLaterSquare = patch.square;
			}
		}
		const size_t patchDraws = !drawPatch ? 0 : depthOnly ? (std::min)(patchPipelines.size(), size_t{ 1 }) : patchPipelines.size();
		steps.push_back({ &entry, turn, slot.textures, fur, drawPatch, depthOnly });
		weights.push_back(weights.back() + (depthOnly ? 1 : rounds) + patchDraws + (fur ? group.furShells : 0));
	}
	static int& partDraws = SFE::Params::value("Geometry", "partDraws", 300, { .help = "Draws worth a part of their own as the "
		"G-buffer's are recorded in parts at once (recordParts); fewer, and handing them out costs more than it gains.",
		.min = 16.f, .max = 4000.f });
	const uint32_t parts = partsFor(weights.back(), static_cast<size_t>((std::max)(partDraws, 1)));
	// Each part the steps of its share of the draws, from nothing bound. The material's textures bound last with the
	// pipeline bound now (set 1); the pass's frame set (0) and the application's (UserFrameSet) go with each pipeline
	// bound, and stay for its groups, whose layouts are the same.
	recordParts(cmd, parts, [&](const uint32_t part, const CommandListHandle list) {
		const size_t fromWeight = weights.back() * part / parts;
		const size_t toWeight = weights.back() * (part + 1) / parts;
		const size_t from = static_cast<size_t>(std::lower_bound(weights.begin(), weights.end() - 1, fromWeight) - weights.begin());
		const size_t to = part + 1 == parts ? steps.size()
			: static_cast<size_t>(std::lower_bound(weights.begin(), weights.end() - 1, toWeight) - weights.begin());
		PipelineHandle bound{};
		DescriptorSetHandle boundTextures{};
		for (size_t k = from; k < to; ++k) {
			const auto& [entry, turn, textures, fur, drawPatch, depthOnly] = steps[k];
			const auto& group = groups[entry->listed & ~kLaid];
			const bool laid = (entry->listed & kLaid) != 0;
			const DescriptorSetHandle sets[] = { frameSet, textures };
			const auto& resolved = *entry->resolved;
			const size_t patchRounds = depthOnly ? (std::min)(patchPipelines.size(), size_t{ 1 }) : patchPipelines.size();
			for (size_t round = 0; drawPatch && round < patchRounds; ++round) {
				if (const auto ground = patchPipelines[round]) {
					bound = ground;
					rhi->cmdBindPipeline(list, ground);
					rhi->cmdBindDescriptorSets(list, ground, 0, sets, 2);
					UserFrameSet::instance().bind(list, ground);
					Utils::drawGroundPatch(list, patch.square);
				}
			}
			for (uint32_t step = 0; step < (depthOnly ? 1u : resolved.rounds); ++step) {
				const auto pipeline = resolved.pipelines[laid ? (turn == Turn::Prepass ? 0 : 1) : step];
				if (pipeline.id != bound.id) {
					bound = pipeline;
					rhi->cmdBindPipeline(list, pipeline);
					// After the pipeline: OpenGL keeps the vertex and index buffers on the pipeline's VAO.
					scene.bindGeometry(list, view, group);
					rhi->cmdBindDescriptorSets(list, pipeline, 0, sets, 2);
					// The application's frame data, after the pass's own sets (UserFrameSet::bind).
					UserFrameSet::instance().bind(list, pipeline);
					boundTextures = textures;
				}
				else if (textures.id != boundTextures.id) {
					rhi->cmdBindDescriptorSets(list, pipeline, 1, &textures, 1);
					boundTextures = textures;
				}
				scene.draw(list, view, group, secondPhase);
			}
			// Its fur's shells over it, the innermost first, each its instances again raised to its height
			// (g_buffer_fur.vs), its strands cut out of it (g_buffer_fur.fs).
			if (fur) {
				bound = fur;
				rhi->cmdBindPipeline(list, fur);
				meshes->bindVertexBuffers(list);
				rhi->cmdBindIndexBuffer(list, meshes->indexBuffer(), IndexType::Uint32, 0);
				rhi->cmdBindDescriptorSets(list, fur, 0, sets, 2);
				UserFrameSet::instance().bind(list, fur);
				for (uint32_t shell = 1; shell <= group.furShells; ++shell) {
					SFE::Render::SfeFurShell push{};
					push.shell = shell;
					push.shells = group.furShells;
					rhi->cmdPushConstants(list, fur, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
					scene.draw(list, view, group, secondPhase);
				}
			}
		}
	});
}

void GeometryPass::shadeGround(SystemsModule::RenderData& renderDataHandle, const CommandListHandle cmd) {
	if (mGroundLater.empty()) {
		return;
	}
	FUNCTION_BENCHMARK;
	auto* rhi = Engine::instance()->rhi();
	auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
	auto& scene = renderSystem->scene();
	const auto& groups = scene.groups(GpuScene::List::GBuffer);
	const auto frameSet = renderSystem->frameSetHandle();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	RenderPassBeginInfo begin;
	begin.renderPass = mGeometryLoadPass;
	begin.framebuffer = mTargets.gFramebuffer;
	begin.width = screen.renderW;
	begin.height = screen.renderH;
	// The shading rounds: the most any group or the patch with it is drawn in (its pipelines' first is its depth's).
	uint32_t rounds = 0;
	for (const auto& later : mGroundLater) {
		if (later.group < mResolved.size()) {
			rounds = (std::max)(rounds, mResolved[later.group].rounds - 1);
		}
		if (later.patch && !mGroundLaterPatch.empty()) {
			rounds = (std::max)(rounds, static_cast<uint32_t>(mGroundLaterPatch.size()) - 1);
		}
	}
	// What each round leaves the next (sfe_rounds.glsl) cleared first, after the frame before's rounds read it.
	const uint32_t words = Rounds::leftWords(static_cast<uint32_t>((std::max)(1, screen.renderW)),
		static_cast<uint32_t>((std::max)(1, screen.renderH)), rounds);
	if (words > 0 && words <= mRoundsLeftWords && mRoundsClearPipeline) {
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::FragmentShader, PipelineStage::Compute,
			AccessMask::ShaderRead | AccessMask::ShaderWrite, AccessMask::ShaderWrite });
		const auto clearSet = mRoundsClearSets.now();
		rhi->updateDescriptorSets({ { .set = clearSet, .binding = 0, .buffers{ { mRoundsLeft } } } });
		rhi->cmdBindPipeline(cmd, mRoundsClearPipeline);
		rhi->cmdBindDescriptorSets(cmd, mRoundsClearPipeline, 0, clearSet.address(), 1);
		const uint32_t push[4] = { words, 0u, 0u, 0u };
		rhi->cmdPushConstants(cmd, mRoundsClearPipeline, ShaderStage::Compute, push, sizeof(push));
		rhi->cmdDispatch(cmd, (words + 255u) / 256u, 1, 1);
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::FragmentShader, AccessMask::ShaderWrite,
			AccessMask::ShaderRead | AccessMask::ShaderWrite });
	}
	// Whether the groups shade a block of pixels at once, or a pixel a fragment: what marks the pixels a round left the
	// next is drawn at the rate they are, so its fragments are their blocks and read the bits they left.
	bool coarse[2]{};
	for (const auto& later : mGroundLater) {
		if (later.group < groups.size()) {
			const auto& fragment = groups[later.group].fragmentShader;
			coarse[Rounds::declaredBy(fragment.substr(0, fragment.find('?'))).coarse ? 1 : 0] = true;
		}
	}
	// Each round of every group as drawGBuffer would have drawn it after its depth round: the patch's first where it went
	// with the group, then the group's own, in the phase it was drawn in. A round in a render pass of its own, what the
	// one before left it written before it reads it, and put in the stencil first (Rounds::leftState).
	for (uint32_t round = 1; round <= rounds; ++round) {
		if (round > 1) {
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::FragmentShader, PipelineStage::FragmentShader, AccessMask::ShaderWrite,
				AccessMask::ShaderRead | AccessMask::ShaderWrite });
		}
		rhi->cmdBeginRenderPass(cmd, begin);
		for (uint32_t blocks = 0; round > 1 && blocks < 2; ++blocks) {
			if (const auto left = coarse[blocks] ? roundsLeftPipeline(round - 1, blocks == 1) : PipelineHandle{}) {
				rhi->cmdBindPipeline(cmd, left);
				rhi->cmdBindDescriptorSets(cmd, left, 0, &frameSet, 1);
				Utils::renderQuad(cmd);
			}
		}
		PipelineHandle bound{};
		DescriptorSetHandle boundTextures{};
		for (const auto& later : mGroundLater) {
			if (later.group >= groups.size() || later.group >= mResolved.size()) {
				continue;
			}
			const auto& group = groups[later.group];
			const auto& resolved = mResolved[later.group];
			const DescriptorSetHandle sets[] = { frameSet, later.textures };
			if (later.patch && round < mGroundLaterPatch.size()) {
				if (const auto ground = mGroundLaterPatch[round]) {
					bound = ground;
					rhi->cmdBindPipeline(cmd, ground);
					rhi->cmdBindDescriptorSets(cmd, ground, 0, sets, 2);
					UserFrameSet::instance().bind(cmd, ground);
					boundTextures = later.textures;
					Utils::drawGroundPatch(cmd, mGroundLaterSquare);
				}
			}
			if (round < resolved.rounds && round < resolved.pipelines.size()) {
				const auto pipeline = resolved.pipelines[round];
				if (pipeline.id != bound.id) {
					bound = pipeline;
					rhi->cmdBindPipeline(cmd, pipeline);
					scene.bindGeometry(cmd, mCameraView, group);
					rhi->cmdBindDescriptorSets(cmd, pipeline, 0, sets, 2);
					UserFrameSet::instance().bind(cmd, pipeline);
					boundTextures = later.textures;
				}
				else if (later.textures.id != boundTextures.id) {
					rhi->cmdBindDescriptorSets(cmd, pipeline, 1, &later.textures, 1);
					boundTextures = later.textures;
				}
				scene.draw(cmd, mCameraView, group, later.secondPhase);
			}
		}
		rhi->cmdEndRenderPass(cmd);
	}
	mGroundLater.clear();
}

void GroundShadePass::render(SystemsModule::RenderData& renderDataHandle, const Render::CommandListHandle cmd) {
	for (const auto& pass : ECSHandler::getSystem<SystemsModule::RenderSystem>()->renderPasses()) {
		if (auto* geometry = dynamic_cast<GeometryPass*>(pass.get())) {
			geometry->shadeGround(renderDataHandle, cmd);
		}
	}
}

SFE::Render::PipelineHandle GeometryPass::furPipeline(const Render::PolygonFillMode fillMode, const bool skinned) {
	const size_t index = (fillMode == PolygonFillMode::Line ? 1 : 0) + (skinned ? 2 : 0);
	if (!mFurTried[index]) {
		mFurTried[index] = true;
		auto* rhi = Engine::instance()->rhi();
		auto desc = mGBufferPipelineDesc;
		desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, GpuScene::vertexVariant(ComponentsModule::DefaultGBufferFurVS, skinned)));
		desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, ComponentsModule::DefaultGBufferFurFS));
		if (!desc.shaders.vertex || !desc.shaders.fragment) {
			LogsModule::Logger::LOG_WARNING("GBuffer fur shaders missing: %s / %s", ComponentsModule::DefaultGBufferFurVS,
				ComponentsModule::DefaultGBufferFurFS);
			return {};
		}
		desc.fillMode = fillMode;
		desc.cullMode = CullMode::Back;
		desc.pushConstantSize = 16u;
		desc.pushConstantStages = ShaderStage::Vertex | ShaderStage::Fragment;
		mFurPipelines[index] = own(rhi->createGraphicsPipeline(desc));
	}
	return mFurPipelines[index];
}

SFE::Render::PipelineHandle GeometryPass::roundsLeftPipeline(const uint32_t round, const bool coarse) {
	auto& pipeline = mRoundsLeftPipelines[round * 2u + (coarse ? 1u : 0u)];
	if (!pipeline) {
		auto* rhi = Engine::instance()->rhi();
		auto desc = mGBufferPipelineDesc;
		desc.shaders = {};
		desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/fullscreen.vs"));
		desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, Rounds::leftShader(round)));
		if (!desc.shaders.vertex || !desc.shaders.fragment || desc.descriptorSetLayouts.empty()) {
			return {};
		}
		// Utils::renderQuad's.
		desc.layout = Utils::quadLayout();
		desc.cullMode = CullMode::None;
		desc.fillMode = PolygonFillMode::Fill;
		desc.pushConstantSize = 0;
		// The frame set alone: its matrices (the picture's size) and the bits.
		desc.descriptorSetLayouts = { mGBufferPipelineDesc.descriptorSetLayouts.front() };
		Rounds::leftState(desc, round);
		desc.coarseShading = coarse;
		pipeline = own(rhi->createGraphicsPipeline(desc));
	}
	return pipeline;
}

SFE::Render::PipelineHandle GeometryPass::groundPatchPipeline(const Render::PolygonFillMode fillMode, const std::string& fragmentShader) {
	// Made once, a failure as well (an empty handle, drawn without): otherwise a shader a backend cannot build is built
	// again every frame, as getGBufferPipeline remembers its failures.
	const auto [found, fresh] = mGroundPatchPipelines.try_emplace(fragmentShader + (fillMode == PolygonFillMode::Line ? "|line" : "|fill"));
	auto& pipeline = found->second;
	if (fresh) {
		auto* rhi = Engine::instance()->rhi();
		auto desc = mGBufferPipelineDesc;
		desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/g_buffer_ground.vs"));
		desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, fragmentShader));
		if (!desc.shaders.vertex || !desc.shaders.fragment) {
			return {};
		}
		// Its vertices are made from their index.
		desc.layout = {};
		desc.fillMode = fillMode;
		desc.cullMode = CullMode::Back;
		roundState(desc, fragmentShader);
		// Its triangles cut by their size on the screen and pressed in where they are cut; without the device's
		// tessellation (or its shaders), the mesh's triangles pressed in at their corners.
		const auto control = keep(mShaders, rhi->loadShader(ShaderStage::TessControl, "shaders/g_buffer_ground.tesc"));
		const auto evaluation = keep(mShaders, rhi->loadShader(ShaderStage::TessEval, "shaders/g_buffer_ground.tese"));
		if (control && evaluation) {
			desc.shaders.tessControl = control;
			desc.shaders.tessEval = evaluation;
			desc.patchControlPoints = 3;
		}
		pipeline = own(rhi->createGraphicsPipeline(desc));
	}
	return pipeline;
}

const GeometryPass::Resolved& GeometryPass::resolve(const size_t index, const GpuScene::DrawGroup& group,
	const Render::PolygonFillMode fillMode, const bool wordless, const bool laid) {
	if (mResolved.size() <= index) {
		mResolved.resize(index + 1);
	}
	auto& resolved = mResolved[index];
	const bool cullBack = group.oneSided || group.drawClass == ComponentsModule::DrawClass::Ground;
	const uint32_t switches = (fillMode == PolygonFillMode::Line ? 1u : 0u) | (laid ? 2u : 0u) | (group.skinned ? 4u : 0u)
		| (cullBack ? 8u : 0u) | (group.tessellated ? 16u : 0u) | (group.nearFade ? 32u : 0u) | (group.clustered ? 64u : 0u);
	// The kind of the words it reads.
	const uint32_t reads = wordless ? group.words : EntityUser::kAnyKind;
	const uint32_t reloads = SFE::ShaderModule::shaderReloads();
	if (!resolved.making && resolved.switches == switches && resolved.words == reads && resolved.reloads == reloads && resolved.vertexShader == group.vertexShader
		&& resolved.fragmentShader == group.fragmentShader) {
		return resolved;
	}
	resolved.vertexShader = group.vertexShader;
	resolved.fragmentShader = group.fragmentShader;
	resolved.switches = switches;
	resolved.words = reads;
	resolved.reloads = reloads;
	resolved.pipelines.clear();
	const auto kind = GpuScene::vertexKind(group);
	const auto vertex = GpuScene::vertexVariant(group.vertexShader, kind);
	// The words it reads and whether it fades near the eye, as the group's own shader would: the pre-pass and the surface
	// over it the same variant, so they cut alike.
	resolved.making = false;
	// All the group is drawn with by one variant, each pipeline taken by `take`.
	const auto drawnBy = [&](const uint32_t words, const bool near, const auto& take) {
		if (laid) {
			return std::vector<PipelineHandle>{ take(GpuScene::fragmentVariant(kMaskedDepthFS, words, near)), take(GpuScene::fragmentVariant(kMaskedEarlyFS, words, near)) };
		}
		return roundPipelines(GpuScene::fragmentVariant(group.fragmentShader, words, near), Rounds::declaredBy(group.fragmentShader).rounds, take);
	};
	resolved.pipelines = drawnBy(reads, group.nearFade, [&](const std::string& shader) {
		const auto got = getGBufferPipeline(vertex, shader, fillMode, cullBack, group.tessellated, kind);
		resolved.making = resolved.making || got.making;
		return got.pipeline;
	});
	if (resolved.making) {
		// All of them or none. Till then by another variant of its own, if one is made: a thing told new words, or gone from the eye, was
		// drawn by that a frame ago, and is not to go out for as long as this one takes.
		const auto already = [&](const std::string& shader) { return mGBufferPipelines.made(gBufferKey(vertex, shader, fillMode, cullBack, group.tessellated)); };
		resolved.pipelines.clear();
		constexpr uint32_t kAny = EntityUser::kAnyKind;
		for (const auto& [words, near] : { std::pair{ reads, true }, { reads, false }, { kAny, true }, { kAny, false }, { 0u, true }, { 0u, false } }) {
			if (auto other = drawnBy(words, near, already); std::all_of(other.begin(), other.end(), [](const PipelineHandle pipeline) { return static_cast<bool>(pipeline); })) {
				resolved.pipelines = std::move(other);
				break;
			}
		}
		// Or the plain surface where that is made -- a cut-out would be drawn whole by it.
		if (resolved.pipelines.empty() && !group.cutout) {
			if (const auto plain = already(GpuScene::fragmentVariant(ComponentsModule::DefaultGBufferSolidFS, reads, group.nearFade))) {
				resolved.pipelines.push_back(plain);
			}
		}
	}
	resolved.rounds = laid || resolved.pipelines.empty() ? 1u : static_cast<uint32_t>(resolved.pipelines.size());
	return resolved;
}

SFE::Render::MaterialPipelines::Got GeometryPass::getGBufferPipeline(const std::string& vertexShader, const std::string& fragmentShader,
	const Render::PolygonFillMode fillMode, const bool cullBack, const bool tessellated, const GpuScene::VertexKind kind) {
	const std::string vs = vertexShader.empty() ? ComponentsModule::DefaultGBufferVS : vertexShader;
	const std::string fs = fragmentShader.empty() ? ComponentsModule::DefaultGBufferFS : fragmentShader;
	return mGBufferPipelines.get(gBufferKey(vs, fs, fillMode, cullBack, tessellated), [=, desc = mGBufferPipelineDesc, plain = geometryPipeline] {
		return makeGBufferPipeline(vs, fs, desc, plain, fillMode, cullBack, tessellated, kind);
	});
}

SFE::Render::MaterialPipelines::Made GeometryPass::makeGBufferPipeline(const std::string& vs, const std::string& fs, GraphicsPipelineDesc desc,
	const Held<PipelineHandle>& plain, const Render::PolygonFillMode fillMode, const bool cullBack, const bool tessellated, const GpuScene::VertexKind kind) {
	auto* rhi = Engine::instance()->rhi();
	MaterialPipelines::Made out;
	const auto vert = keep(out.shaders, rhi->loadShader(ShaderStage::Vertex, vs));
	const auto frag = keep(out.shaders, rhi->loadShader(ShaderStage::Fragment, fs));
	if (!vert || !frag) {
		LogsModule::Logger::LOG_WARNING("GBuffer shader missing: %s / %s", vs.c_str(), fs.c_str());
		// The failure is kept: otherwise the broken shader is compiled again every draw group, every frame.
		out.pipeline = plain;
		return out;
	}

	desc.shaders.vertex = vert;
	desc.shaders.fragment = frag;
	desc.fillMode = fillMode;
	// Its vertices from the streams, or a clustered group's pulled (the vertex shader's variant, which the key names).
	desc.layout = GpuScene::vertexLayout(kind);
	// A displaced relief: each triangle a patch, cut by its size on screen and moved by its heights. Without the
	// device's tessellation (or its shaders), drawn as it is, its parallax alone.
	if (tessellated) {
		const auto control = keep(out.shaders, rhi->loadShader(ShaderStage::TessControl, ComponentsModule::DefaultGBufferReliefTCS));
		const auto evaluation = keep(out.shaders, rhi->loadShader(ShaderStage::TessEval, ComponentsModule::DefaultGBufferReliefTES));
		if (control && evaluation) {
			desc.shaders.tessControl = control;
			desc.shaders.tessEval = evaluation;
			desc.patchControlPoints = 3;
		}
		else {
			LogsModule::Logger::LOG_WARNING("GBuffer tessellation missing: %s / %s", ComponentsModule::DefaultGBufferReliefTCS,
				ComponentsModule::DefaultGBufferReliefTES);
		}
	}
	// The ground is a height field seen from above: wherever one of its back faces is in view, a front face of it is
	// nearer. Left out, they are not rasterised, nor shaded for nothing where they come first.
	// So is a mesh whose back side is never seen (Mesh::oneSided), and then where a coarser level's thin walls cross,
	// what shows is still the side facing the eye. Its instances are taken to keep the winding: a mirroring transform
	// would show it inside out, and nothing in the content mirrors.
	if (cullBack) {
		desc.cullMode = CullMode::Back;
	}
	// The cut-out pre-pass (drawGBuffer): the cut into the depth alone; then the surface shaded over it where it is
	// exactly theirs, tested before they are shaded (g_buffer_masked_early.fs), the depth left as it is. Either in any of
	// its variants (GpuScene::fragmentVariant: the shader's name, then its defines after '?').
	const std::string_view fsFile = std::string_view(fs).substr(0, fs.find('?'));
	if (fsFile == kMaskedDepthFS) {
		desc.colorWrite = false;
	}
	else if (fsFile == kMaskedEarlyFS) {
		desc.depthStencilState.depthWrite = false;
		desc.depthStencilState.depthCompareOp = CompareOp::Equal;
	}
	// A material drawn in rounds (Render::Rounds).
	else {
		roundState(desc, fs);
	}
	out.pipeline = own(rhi->createGraphicsPipeline(desc));
	return out;
}

void GeometryPass::initGrid(const Render::DescriptorSetLayoutHandle frameLayout) {
	auto* rhi = Engine::instance()->rhi();
	std::vector<SFE::Vertex3D> vertices = {
		{{ 1.f, 0.f, -1.f}, {1.f,1.f}, {0.f,1.f,0.f}},
		{{ 1.f, 0.f,  1.f}, {1.f,0.f}, {0.f,1.f,0.f}},
		{{-1.f, 0.f,  1.f}, {0.f,0.f}, {0.f,1.f,0.f}},
		{{-1.f, 0.f, -1.f}, {0.f,1.f}, {0.f,1.f,0.f}},
	};
	std::vector<unsigned> indices = { 0, 2, 1, 3, 2, 0 };

	BufferDesc vboDesc;
	vboDesc.size = vertices.size() * sizeof(SFE::Vertex3D);
	vboDesc.usage = BufferUsage::Vertex;
	vboDesc.cpuAccess = CpuAccess::None;
	vboDesc.debugName = "Grid vertices";
	mGridVBO = own(rhi->createBuffer(vboDesc, vertices.data()));

	BufferDesc eboDesc;
	eboDesc.size = indices.size() * sizeof(unsigned);
	eboDesc.usage = BufferUsage::Index;
	eboDesc.cpuAccess = CpuAccess::None;
	eboDesc.debugName = "Grid indices";
	mGridEBO = own(rhi->createBuffer(eboDesc, indices.data()));

	GraphicsPipelineDesc pipelineDesc;
	pipelineDesc.layout.bindings.push_back({ 0, sizeof(SFE::Vertex3D), VertexInputRate::PerVertex });
	pipelineDesc.layout.attributes.push_back({ 0, 0, VertexFormat::Float3, static_cast<std::uint32_t>(offsetof(Vertex3D, position)), false });
	pipelineDesc.layout.attributes.push_back({ 1, 0, VertexFormat::Float3, static_cast<std::uint32_t>(offsetof(SFE::Vertex3D, normal)), true });
	pipelineDesc.layout.attributes.push_back({ 2, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(SFE::Vertex3D, texCoords)), true });
	pipelineDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/grid.vs"));
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/grid.fs"));
	pipelineDesc.renderPass = geometryPass;
	if (frameLayout) {
		pipelineDesc.descriptorSetLayouts = { frameLayout };
	}
	pipelineDesc.pushConstantSize = static_cast<uint32_t>(sizeof(SfeGridPush));
	pipelineDesc.topology = PrimitiveTopology::Triangles;
	pipelineDesc.cullMode = CullMode::None;
	pipelineDesc.frontFace = FrontFace::CounterClockWise;
	pipelineDesc.fillMode = PolygonFillMode::Fill;
	// The scene's depth is reversed (GBuffer.h): the nearer the larger.
	pipelineDesc.depthStencilState = { true, true, CompareOp::GreaterEqual };
	pipelineDesc.blend = { false };
	mGridPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));
}

void GeometryPass::drawGrid(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	if (!mGridPipeline) {
		return;
	}

	auto* rhi = Engine::instance()->rhi();
	rhi->cmdBindPipeline(cmd, mGridPipeline);
	if (auto* renderSystem = ECSHandler::getSystem<SFE::SystemsModule::RenderSystem>()) {
		const auto frameSet = renderSystem->frameSetHandle();
		if (frameSet) {
			rhi->cmdBindDescriptorSets(cmd, mGridPipeline, 0, &frameSet, 1);
		}
	}
	rhi->cmdBindIndexBuffer(cmd, mGridEBO, IndexType::Uint32);
	rhi->cmdBindVertexBuffer(cmd, 0, mGridVBO);
	mGridDrawData.cameraPos.xyz = renderDataHandle.mCameraPos;
	mGridDrawData.farPlane = renderDataHandle.cameraProjection.getFar();
	mGridDrawData.nearPlane = renderDataHandle.cameraProjection.getNear();
	rhi->cmdPushConstants(cmd, mGridPipeline, mGridDrawData);
	rhi->cmdDrawIndexed(cmd, 6);
}

void GeometryPass::updateShadingRate(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	if (!mRateFbo) {
		return;
	}
	static bool& coarse = SFE::Params::value("Render", "coarseShading", true, { .help = "Whether the G-buffer's materials that "
		"may (SFE_COARSE_SHADING) shade a block of pixels at once where the frame before was plain enough there "
		"(shading_rate.cs): off, every pixel shaded alone." });
	static float& error = SFE::Params::value("Render", "coarseError", 0.05f, { .help = "How much two pixels side by side "
		"may differ over a block, root of the mean square (of 0..1 of the picture's brightness, as shown), for one fragment to shade both: "
		"the higher, the more of the picture shaded coarsely. The picture's shadows and what is drawn over the G-buffer "
		"count as well, though a coarse G-buffer blurs neither.", .min = 0.f, .max = 0.2f });
	static float& plainError = SFE::Params::value("Render", "coarsePlainError", 0.01f, { .help = "The same limit where the "
		"block is plain the other way: lines (ripples, planks) on a plain face, whose loss nothing hides. Never over coarseError.",
		.min = 0.f, .max = 0.2f });
	static float& hides = SFE::Params::value("Render", "coarseHides", 1.5f, { .help = "Between those two limits, how much two "
		"pixels may differ one way for as much as they do the other way: a block's grain hides the loss of what is in it.",
		.min = 0.f, .max = 10.f });
	static float& looked = SFE::Params::value("Render", "coarseLooked", 16.f, { .help = "One frame in how many a block that "
		"may be shaded coarsely is shaded finely, to be judged by what is there (lines two pixels apart, shaded coarsely, are one "
		"plain face): the fewer, the sooner such a block comes fine and the less coarse shading saves. 0: never.",
		.min = 0.f, .max = 256.f });
	static uint32_t frame = 0;
	const uint32_t every = static_cast<uint32_t>((std::max)(looked, 0.f));
	const uint32_t turn = every ? frame++ % every : 0;
	auto* rhi = Engine::instance()->rhi();
	const auto picture = renderDataHandle.frame.texture(FrameId::Final);
	// Just made (a resize): what the frame before showed was of another size, and may be gone; a pixel a fragment.
	const bool judge = coarse && mRatePipeline && !mRateFresh && picture && mTargets.velocityBuffer;
	mRateFresh = false;
	if (!judge) {
		// Cleared to 0: a pixel a fragment.
		RenderPassBeginInfo begin;
		begin.renderPass = mRatePass;
		begin.framebuffer = mRateFbo;
		begin.width = static_cast<int>(mRateBlocks[0]);
		begin.height = static_cast<int>(mRateBlocks[1]);
		rhi->cmdBeginRenderPass(cmd, begin);
		rhi->cmdEndRenderPass(cmd);
		return;
	}
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const struct {
		float render[4];
		float limits[4];
	} params{ { static_cast<float>((std::max)(1, screen.renderW)), static_cast<float>((std::max)(1, screen.renderH)),
		static_cast<float>(rhi->shadingRateTexel()), static_cast<float>(every) }, { error, plainError, hides, static_cast<float>(turn) } };
	const auto uniforms = rhi->allocTransient(params);
	const auto set = mRateSets.now();
	std::vector<WriteDescriptor> writes(4);
	writes[0].set = set;
	writes[0].binding = 0;
	writes[0].images.push_back({ picture, mRateSampler });
	writes[1].set = set;
	writes[1].binding = 1;
	writes[1].images.push_back({ mTargets.velocityBuffer, mSampler });
	writes[2].set = set;
	writes[2].binding = 2;
	writes[2].images.push_back({ .texture = mRateImage });
	writes[3].set = set;
	writes[3].binding = 15;
	writes[3].buffers.push_back({ uniforms.buffer, 0, sizeof(params) });
	rhi->updateDescriptorSets(writes);
	// A work group a block (shading_rate.cs).
	rhi->cmdBindPipeline(cmd, mRatePipeline);
	rhi->cmdBindDescriptorSets(cmd, mRatePipeline, 0, set.address(), 1, &uniforms.offset, 1);
	rhi->cmdDispatch(cmd, mRateBlocks[0], mRateBlocks[1], 1);
}
