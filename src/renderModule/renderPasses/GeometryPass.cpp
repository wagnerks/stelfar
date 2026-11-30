#include "GeometryPass.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include "imgui.h"
#include "componentsModule/ModelComponent.h"
#include "assetsModule/shaderModule/ShaderBase.h"
#include "assetsModule/shaderModule/ShaderReloads.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "renderModule/Atmosphere.h"
#include "renderModule/GBuffer.h"
#include "renderModule/MaterialTextures.h"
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
#include "multithreading/ThreadPool.h"
#include "debugModule/Benchmark.h"
#include "ecss/Registry.h"
#include "logsModule/logger.h"
#include "systemsModule/systems/CameraSystem.h"
#include "systemsModule/systems/OcTreeSystem.h"
#include "systemsModule/systems/RenderSystem.h"
#include "systemsModule/SystemManager.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// The foliage pre-pass (drawGBuffer): g_buffer_masked.fs's cut alone, into the depth, and then the surface shaded
	// where that depth is its own. All three are sfe_gbuffer_masked.glsl, so they cut alike.
	constexpr const char* kMaskedDepthFS = "shaders/g_buffer_masked_depth.fs";
	constexpr const char* kMaskedEarlyFS = "shaders/g_buffer_masked_early.fs";

	// How many rounds a G-buffer fragment shader is drawn in: its own `#define SFE_ROUNDS n` (1 without one), read from
	// its text once a run and again after the shaders are reloaded. Such a material is drawn once a round, in order, its
	// shader compiled for each with SFE_ROUND the round's number (the path's variant, "x.fs?SFE_ROUND=1",
	// ShaderBase::loadShaderCode). The first round draws all its pixels and their depth, with less where it can (fewer
	// registers: more pixels shaded at once). Each later round is drawn with the depth test and no depth write, so it
	// shades only where the depth laid is behind its own surface: the first marks a pixel for them by putting its depth
	// a hair further, and they test before they shade (early_fragment_tests; a shader that writes its depth is otherwise
	// tested only after, and would be shaded all over again). So every pixel is drawn whatever the rounds tell apart, and
	// keeps the depth the first round gave it. (A round that discarded instead would cost the early test its depth write.)
	uint32_t roundsOf(const std::string& fragmentShader) {
		static std::mutex mutex;
		static std::unordered_map<std::string, uint32_t> known;
		static uint32_t readAt = 0;
		std::lock_guard lock(mutex);
		// Read again once the shaders are: a file that takes up rounds or gives them up is drawn so from then on.
		if (const auto reloads = SFE::ShaderModule::shaderReloads(); reloads != readAt) {
			readAt = reloads;
			known.clear();
		}
		if (const auto it = known.find(fragmentShader); it != known.end()) {
			return it->second;
		}
		uint32_t rounds = 1;
		const auto code = fragmentShader.empty() ? std::string() : SFE::ShaderModule::ShaderBase::loadShaderCode(fragmentShader);
		constexpr std::string_view kWord = "#define SFE_ROUNDS";
		for (size_t at = code.find(kWord); at != std::string::npos; at = code.find(kWord, at + 1)) {
			const auto lineStart = code.rfind('\n', at);
			const auto before = code.find_first_not_of(" \t", lineStart == std::string::npos ? 0 : lineStart + 1);
			if (before != at) {
				continue;
			}
			rounds = static_cast<uint32_t>((std::max)(1, std::atoi(code.c_str() + at + kWord.size())));
			break;
		}
		known.emplace(fragmentShader, rounds);
		return rounds;
	}

	constexpr std::string_view kRoundVariant = "SFE_ROUND=";

	// After whatever variant the name gives already (GpuScene::fragmentVariant's).
	std::string roundShader(const std::string& fragmentShader, const uint32_t round, const uint32_t rounds) {
		if (rounds <= 1) {
			return fragmentShader;
		}
		return fragmentShader + (fragmentShader.find('?') == std::string::npos ? '?' : '&') + std::string(kRoundVariant)
			+ std::to_string(round);
	}

	// A round after the first (roundShader's name for it): drawn without writing depth.
	bool laterRound(const std::string& fragmentShader) {
		const auto at = fragmentShader.rfind(kRoundVariant);
		return at != std::string::npos && at > 0 && (fragmentShader[at - 1] == '?' || fragmentShader[at - 1] == '&')
			&& std::atoi(fragmentShader.c_str() + at + kRoundVariant.size()) != 0;
	}
}

void GeometryPass::init(SystemsModule::RenderData& renderDataHandle) {
	if (mInited) {
		return;
	}
	mInited = true;

	auto rhi = Engine::instance()->rhi();
	mGpuFrames = (std::max)(1u, rhi->framesInFlight());
	mFrames.resize(mGpuFrames);
	auto* renderSystem = ECSHandler::getSystem<SFE::SystemsModule::RenderSystem>();
	const auto frameLayout = renderDataHandle.frameSetLayout
		? renderDataHandle.frameSetLayout
		: (renderSystem ? renderSystem->frameSetLayoutHandle() : Render::DescriptorSetLayoutHandle{});

	SamplerDesc gbufferSamplerDesc;
	gbufferSamplerDesc.minFilter = FilterMode::Nearest;
	gbufferSamplerDesc.magFilter = FilterMode::Nearest;
	mSampler = rhi->createSampler(gbufferSamplerDesc);

	geometryPass = rhi->createRenderPass(gBufferPassDesc(false));
	// The second occlusion phase draws over the first one's targets.
	mGeometryLoadPass = rhi->createRenderPass(gBufferPassDesc(true));

	GraphicsPipelineDesc pipelineDesc;

	Render::VertexLayoutDesc& layout = pipelineDesc.layout;
	layout.bindings.push_back({ 0,sizeof(Vertex3D), Render::VertexInputRate::PerVertex });
	layout.attributes.push_back({ 0,0, Render::VertexFormat::Float3, static_cast<std::uint32_t>(offsetof(Vertex3D, position)), true });
	layout.attributes.push_back({ 1,0, Render::VertexFormat::Float3, static_cast<std::uint32_t>(offsetof(Vertex3D, normal)),  true });
	layout.attributes.push_back({ 2,0, Render::VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex3D, texCoords)), true });
	layout.attributes.push_back({ 3,0, Render::VertexFormat::Float3, static_cast<std::uint32_t>(offsetof(Vertex3D, tangent)), true });
	layout.attributes.push_back({ 4,0, Render::VertexFormat::Float3, static_cast<std::uint32_t>(offsetof(Vertex3D, biTangent)), true });
	layout.attributes.push_back({ 5,0, Render::VertexFormat::Int4, static_cast<std::uint32_t>(offsetof(Vertex3D, boneIDs)), false }); //todo only for dynamic mesh
	layout.attributes.push_back({ 6,0, Render::VertexFormat::Float4, static_cast<std::uint32_t>(offsetof(Vertex3D, weights)), false });
	layout.attributes.push_back({ 7,0, Render::VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex3D, texCoords1)), true });
	layout.attributes.push_back({ 8, 0, Render::VertexFormat::Float4, static_cast<std::uint32_t>(offsetof(Vertex3D, color)), false }); // a plant's vertex's limb (Limbs)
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
	pipelineDesc.shaders.vertex = Engine::instance()->rhi()->loadShader(ShaderStage::Vertex, "shaders/g_buffer.vs");
	pipelineDesc.shaders.fragment = Engine::instance()->rhi()->loadShader(ShaderStage::Fragment, "shaders/g_buffer.fs");

	const Render::DescriptorSetLayoutDesc texLayoutDescGBuf = materialTextureLayout();
	gBuffetLayout = rhi->createDescriptorSetLayout(texLayoutDescGBuf);
	gBuffetLayoutSet = rhi->allocateDescriptorSet(gBuffetLayout);
	if (frameLayout) {
		pipelineDesc.descriptorSetLayouts.push_back(gBuffetLayout);
	}
	// Set 3, the application's frame data (UserFrameSet), for what its hooks compiled into these shaders read of its own.
	// The ground patch's pipelines and each material's are copies of this desc, and take the set with it.
	UserFrameSet::instance().extend(pipelineDesc);

	geometryPipeline = Engine::instance()->rhi()->createGraphicsPipeline(pipelineDesc);
	mGBufferPipelineDesc = pipelineDesc;
	mGBufferPipelines.emplace(std::string(ComponentsModule::DefaultGBufferVS) + "|" + ComponentsModule::DefaultGBufferFS, geometryPipeline);

	RenderPassDesc gbrp;
	gbrp.colorAttachmentCount = 1;
	gbrp.colorAttachments[0] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, {0.f, 0.f, 0.f, 0.f}, TextureFormat::RGBA8 };
	outlineBufferRenderPass = rhi->createRenderPass(gbrp);

	RenderPassDesc outlineRPD;
	outlineRPD.colorAttachmentCount = 1;
	outlineRPD.colorAttachments[0] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, {0.f, 0.f, 0.f, 0.f}, TextureFormat::RGBA8 };
	outlineRenderPass = rhi->createRenderPass(outlineRPD);

	resize(renderDataHandle);

	GraphicsPipelineDesc gBufferOutlinePDesc;
	gBufferOutlinePDesc.layout = layout;
	gBufferOutlinePDesc.shaders.vertex = rhi->loadShader(ShaderStage::Vertex, "shaders/g_buffer_outlines.vs");
	gBufferOutlinePDesc.shaders.fragment = rhi->loadShader(ShaderStage::Fragment, "shaders/g_buffer_outlines.fs");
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
		mOutlineFrameSets.resize(mGpuFrames);
		for (auto& set : mOutlineFrameSets) {
			set = rhi->allocateDescriptorSet(frameLayout);
		}
	}
	gBufferOutlinePipeline = rhi->createGraphicsPipeline(gBufferOutlinePDesc);

	// The glow round the mask (g_outline.fs), drawn over the pixels the outlined instances cover alone (g_outline.vs).
	Render::DescriptorSetLayoutDesc texLayoutDesc;
	texLayoutDesc.bindings.emplace_back(27, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::Fragment);
	texLayoutDesc.bindings.emplace_back(39, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex);
	mTexSetLayoutOutlines = rhi->createDescriptorSetLayout(texLayoutDesc);
	mTexSetsOutlines.resize(mGpuFrames);
	for (auto& set : mTexSetsOutlines) {
		set.set = rhi->allocateDescriptorSet(mTexSetLayoutOutlines);
	}

	GraphicsPipelineDesc outlinePDesc;
	outlinePDesc.shaders.vertex = rhi->loadShader(ShaderStage::Vertex, "shaders/g_outline.vs");
	outlinePDesc.shaders.fragment = rhi->loadShader(ShaderStage::Fragment, "shaders/g_outline.fs");
	outlinePDesc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex2D)), Render::VertexInputRate::PerVertex);
	outlinePDesc.layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, position)), false);
	outlinePDesc.layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, texCoords)), false);
	outlinePDesc.topology = PrimitiveTopology::Triangles;
	outlinePDesc.cullMode = CullMode::None;
	outlinePDesc.depthStencilState.depthTest = false;
	outlinePDesc.depthStencilState.depthWrite = false;
	outlinePDesc.renderPass = outlineRenderPass;
	outlinePDesc.descriptorSetLayouts = { mTexSetLayoutOutlines };
	outlinePipeline = rhi->createGraphicsPipeline(outlinePDesc);

	initGrid(frameLayout);
}

void GeometryPass::resize(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const auto target = [&](TextureHandle& texture, const TextureFormat format, const TextureUsage usage) {
		if (texture) {
			rhi->destroyTexture(texture);
		}
		TextureDesc desc;
		desc.width = screen.renderW;
		desc.height = screen.renderH;
		desc.format = format;
		desc.usage = usage;
		texture = rhi->createTexture(desc);
	};
	const auto color = TextureUsage::Sampled | TextureUsage::ColorAttachment;
	for (auto& slot : mFrames) {
		if (slot.gFramebuffer) {
			rhi->destroyFramebuffer(slot.gFramebuffer);
		}
		target(slot.materialBuffer, TextureFormat::RGBA8, color);
		target(slot.normalBuffer, TextureFormat::RGBA16F, color);
		target(slot.albedoBuffer, TextureFormat::RGBA16F, color);
		// Where each pixel was last frame, in UV. TAA reprojects its history by this instead of by the camera alone,
		// which is what let a skinned character smear a trail of itself.
		target(slot.velocityBuffer, TextureFormat::RGBA16F, color);
		// The light the surfaces give off themselves (MaterialComponent::emissive), added once they are lit.
		target(slot.emissiveBuffer, TextureFormat::RGBA16F, color);
		target(slot.depthsBuffer, TextureFormat::DEPTH_COMPONENT32, TextureUsage::DepthStencilAttachment | TextureUsage::Sampled);
		FramebufferDesc mainFboDesc;
		mainFboDesc.width = screen.renderW;
		mainFboDesc.height = screen.renderH;
		mainFboDesc.renderPass = geometryPass;
		mainFboDesc.colorAttachments = { {slot.materialBuffer}, {slot.normalBuffer}, {slot.albedoBuffer}, {slot.velocityBuffer}, {slot.emissiveBuffer} };
		mainFboDesc.depthStencilAttachment = FramebufferAttachmentDesc{.texture = slot.depthsBuffer };
		slot.gFramebuffer = rhi->createFramebuffer(mainFboDesc);
	}
	target(lightsBuffer, TextureFormat::RGBA8, color);
	Utils::screenTarget(outlinesMask, outlineFramebuffer, outlineBufferRenderPass, TextureFormat::RGBA8);
	Utils::screenTarget(outlinesBuffer, outlineResultFbo, outlineRenderPass, TextureFormat::RGBA8);
	// The outline sets bind them again the next frame.
	for (auto& textures : mTexSetsOutlines) {
		textures.mask = {};
	}
	publish(renderDataHandle);
}

void GeometryPass::publish(SystemsModule::RenderData& renderDataHandle) {
	auto& frame = renderDataHandle.frame;
	const auto s = mSampler;
	const auto& slot = mFrames[Engine::instance()->rhi()->frameInFlight() % mGpuFrames];
	frame.set(FrameId::GBufferFbo, { .framebuffer = slot.gFramebuffer });
	frame.set(FrameId::GBufferOutlineFbo, { .framebuffer = outlineFramebuffer });
	frame.set(FrameId::GBufferMaterial, { .texture = slot.materialBuffer, .sampler = s });
	frame.set(FrameId::GBufferNormal, { .texture = slot.normalBuffer, .sampler = s });
	frame.set(FrameId::GBufferAlbedo, { .texture = slot.albedoBuffer, .sampler = s });
	frame.set(FrameId::GBufferVelocity, { .texture = slot.velocityBuffer, .sampler = s });
	frame.set(FrameId::GBufferEmissive, { .texture = slot.emissiveBuffer, .sampler = s });
	frame.set(FrameId::GBufferOutlines, { .texture = outlinesBuffer, .sampler = s });
	frame.set(FrameId::GBufferLights, { .texture = lightsBuffer, .sampler = s });
	frame.set(FrameId::GBufferDepth, { .texture = slot.depthsBuffer, .sampler = s });
}

void GeometryPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	if (!mInited) {
		return;
	}

	publish(renderDataHandle);
	auto rhi = Engine::instance()->rhi();
	const auto& slot = mFrames[rhi->frameInFlight() % mGpuFrames];
	const bool wireframe = renderDataHandle.mRenderType == SystemsModule::RenderMode::WIREFRAME;

	RenderPassBeginInfo geometryPassBegin;
	geometryPassBegin.renderPass = geometryPass;
	geometryPassBegin.framebuffer = slot.gFramebuffer;
	geometryPassBegin.width = Engine::instance()->getWindow()->getScreenData().renderW;
	geometryPassBegin.height = Engine::instance()->getWindow()->getScreenData().renderH;
	// Their draws recorded in parts at once (drawGBuffer).
	geometryPassBegin.parts = true;

	// Culling is a compute dispatch, so it is recorded before the render pass opens.
	auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
	const auto materials = renderSystem->materials().upload();
	auto& scene = renderSystem->scene();
	const bool sceneVisible = scene.cullVisibleLastFrame(cmd, GpuScene::List::GBuffer, mCameraView, renderDataHandle.mCamFrustum);
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const GpuScene::ScreenBox outlineScreen{ renderDataHandle.current.PV, static_cast<uint32_t>(screen.renderW), static_cast<uint32_t>(screen.renderH) };
	const bool outlineVisible = scene.cullFrustum(cmd, GpuScene::List::Outline, mOutlineView, renderDataHandle.mCamFrustum, outlineScreen);

	rhi->cmdBeginRenderPass(cmd, geometryPassBegin);
	const auto fillMode = wireframe ? PolygonFillMode::Line : PolygonFillMode::Fill;
	if (sceneVisible) {
		drawGBuffer(cmd, mCameraView, renderSystem->frameSetHandle(), materials, fillMode, false);
	}
	rhi->cmdEndRenderPass(cmd);

	// What was visible last frame is in the depth now: everything else is drawn only where it is not behind it.
	if (sceneVisible) {
		scene.buildDepthPyramid(cmd, mCameraView, slot.depthsBuffer, mSampler, geometryPassBegin.width, geometryPassBegin.height);
	}
	const bool occludedVisible = sceneVisible && scene.cullOccluded(cmd, GpuScene::List::GBuffer, mCameraView, renderDataHandle.mCamFrustum, renderDataHandle.current.PV);
	geometryPassBegin.renderPass = mGeometryLoadPass;
	rhi->cmdBeginRenderPass(cmd, geometryPassBegin);
	if (occludedVisible) {
		drawGBuffer(cmd, mCameraView, renderSystem->frameSetHandle(), materials, fillMode, true);
	}
	// The grid keeps its own pipeline, so it stays filled in wireframe mode -- which is what it
	// already did, since binding a pipeline reset the polygon mode on OpenGL anyway.
	// An outdoor scene has its own ground; the grid would only cut through it.
	if (!Atmosphere::sceneSky()) {
		drawGrid(renderDataHandle, cmd);
	}
	rhi->cmdEndRenderPass(cmd);

	if (outlinePipeline && outlineFramebuffer && outlineVisible) {
		const int rw = Engine::instance()->getWindow()->getScreenData().renderW;
		const int rh = Engine::instance()->getWindow()->getScreenData().renderH;
		needClearOutlines = true;

		RenderPassBeginInfo beginGBuf;
		beginGBuf.renderPass = outlineBufferRenderPass;
		beginGBuf.framebuffer = outlineFramebuffer;
		beginGBuf.width = rw;
		beginGBuf.height = rh;
		rhi->cmdBeginRenderPass(cmd, beginGBuf);
		rhi->cmdBindPipeline(cmd, gBufferOutlinePipeline);
		const auto outlineFrameSet = mOutlineFrameSets[rhi->frameInFlight() % mGpuFrames];
		auto& outlineTextures = mTexSetsOutlines[rhi->frameInFlight() % mGpuFrames];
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
		}
		rhi->cmdBindVertexBuffer(cmd, 0, MeshVaoRegistry::instance()->vertexBuffer(), 0);
		rhi->cmdBindIndexBuffer(cmd, MeshVaoRegistry::instance()->indexBuffer(), IndexType::Uint32, 0);
		rhi->cmdBindDescriptorSets(cmd, gBufferOutlinePipeline, 0, &outlineFrameSet, 1);
		for (const auto& group : scene.groups(GpuScene::List::Outline)) {
			scene.draw(cmd, mOutlineView, group);
		}
		rhi->cmdEndRenderPass(cmd);

		if (outlineResultFbo && mOutlineView.screenBox) {
			RenderPassBeginInfo beginOutlines;
			beginOutlines.renderPass = outlineRenderPass;
			beginOutlines.framebuffer = outlineResultFbo;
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
			bindIfChanged(27, outlinesMask, outlineTextures.mask);
			if (mOutlineView.screenBox.id != outlineTextures.box.id) {
				outlineTextures.box = mOutlineView.screenBox;
				writes.push_back({ .set = outlineTextures.set, .binding = 39, .buffers{ { mOutlineView.screenBox } } });
			}
			if (!writes.empty()) {
				rhi->updateDescriptorSets(writes);
			}
			rhi->cmdBindDescriptorSets(cmd, outlinePipeline, 0, &outlineTextures.set, 1);
			Utils::renderQuad(cmd);
			rhi->cmdEndRenderPass(cmd);
		}
	}
	else if (outlinePipeline && needClearOutlines) {
		const int rw = Engine::instance()->getWindow()->getScreenData().renderW;
		const int rh = Engine::instance()->getWindow()->getScreenData().renderH;
		if (outlineFramebuffer) {
			RenderPassBeginInfo beginGBuf;
			beginGBuf.renderPass = outlineBufferRenderPass;
			beginGBuf.framebuffer = outlineFramebuffer;
			beginGBuf.width = rw;
			beginGBuf.height = rh;
			rhi->cmdBeginRenderPass(cmd, beginGBuf);
			rhi->cmdEndRenderPass(cmd);
		}
		if (outlineResultFbo) {
			RenderPassBeginInfo beginOutlines;
			beginOutlines.renderPass = outlineRenderPass;
			beginOutlines.framebuffer = outlineResultFbo;
			beginOutlines.width = rw;
			beginOutlines.height = rh;
			rhi->cmdBeginRenderPass(cmd, beginOutlines);
			rhi->cmdEndRenderPass(cmd);
		}
		needClearOutlines = false;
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
	// With the foliage pre-pass (GraphicsSettings::foliagePrepass) the leaves of g_buffer_masked.fs lay their depth
	// after the solid surfaces, with nothing but their cut, and are then shaded only where that depth is their own:
	// once a pixel, rather than once for every leaf card over it. Other cut-out surfaces cut in shaders of their own,
	// which a pre-pass would have to match exactly, so they are drawn as before; and so is wireframe.
	const bool prepass = renderSystem->getRenderData().graphics.foliagePrepass > 0.5f && fillMode == PolygonFillMode::Fill;
	enum class Turn { Solid, Prepass, Cutout, Ground };
	bool patched = false;
	static bool& wordless = SFE::Params::value("Geometry", "wordless", true, { .help = "Whether the entities no words reach "
		"(EntityUser: none of their own, and the engine's vertex shader) are drawn by their G-buffer shaders' variant without "
		"them (SFE_NO_WORDS, GpuScene::fragmentVariant): off, every one by the variant that reads words, as to compare." });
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
		const auto its = group.drawClass == ComponentsModule::DrawClass::Ground ? Turn::Ground
			: group.drawClass == ComponentsModule::DrawClass::Cutout ? Turn::Cutout : Turn::Solid;
		const auto& resolved = resolve(index, group, fillMode, wordless, laid);
		if (resolved.pipelines.empty()) {
			continue;
		}
		const uint32_t listed = static_cast<uint32_t>(index) | (laid ? kLaid : 0u);
		if (laid) {
			turns[static_cast<size_t>(Turn::Prepass)].push_back({ resolved.pipelines[0].id, listed, group.textureKey, &resolved });
		}
		turns[static_cast<size_t>(its)].push_back({ resolved.pipelines[laid ? 1 : 0].id, listed, group.textureKey, &resolved });
	}
	// Each turn's groups by their pipeline, then their textures: a pipeline bound once for all its groups, where in the
	// list's order the groups of a few pipelines took turns, and one was bound again nearly every group. The ground's
	// as they are: its patch goes with the first.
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
	};
	static std::vector<Step> steps;
	static std::vector<size_t> weights; // the draws up to each step, and after the last
	static std::vector<PipelineHandle> patchPipelines;
	steps.clear();
	weights.assign(1, 0);
	patchPipelines.clear();
	const auto& patch = terrainPatch();
	for (const auto turn : { Turn::Solid, Turn::Prepass, Turn::Cutout, Turn::Ground })
	for (const auto& entry : turns[static_cast<size_t>(turn)]) {
		const size_t index = entry.listed & ~kLaid;
		const auto& group = groups[index];
		auto& slot = mResolved[index];
		if (slot.textureKey != group.textureKey || !slot.textures) {
			auto& made = mTextureSets[group.textureKey];
			if (!made) {
				made = rhi->allocateDescriptorSet(gBuffetLayout);
				rhi->updateDescriptorSets(materialTextureWrites(made, group.textures));
			}
			slot.textureKey = group.textureKey;
			slot.textures = made;
		}
		// The ground drawn dense near the camera (TerrainPatch, as its producer published it), with the terrain's textures,
		// once: the terrain's own mesh is put out of sight under it (sfe_ground_patch.glsl), and drawn after it is rejected
		// there before it is shaded. With the first phase, so the second's occlusion test has it.
		const bool drawPatch = turn == Turn::Ground && !secondPhase && !patched;
		patched = patched || drawPatch;
		// A material whose shader is drawn in rounds (roundsOf), once a round: the patch's rounds all before the mesh's,
		// which is put out of sight under it. Its vertex shaders hand on no words (g_buffer_ground.vs, .tese).
		const uint32_t rounds = entry.resolved->rounds;
		for (uint32_t step = 0; drawPatch && patch.square.z > 0.f && step < rounds; ++step) {
			patchPipelines.push_back(groundPatchPipeline(fillMode, roundShader(GpuScene::fragmentVariant(group.fragmentShader, !wordless), step, rounds)));
		}
		// Its fur's shells over it (below); the pre-pass's turn only lays depth.
		const auto fur = group.furShells > 0 && turn != Turn::Prepass && furDrawn ? furPipeline(fillMode, group.skinned) : PipelineHandle{};
		steps.push_back({ &entry, turn, slot.textures, fur, drawPatch });
		weights.push_back(weights.back() + rounds + (drawPatch ? patchPipelines.size() : 0) + (fur ? group.furShells : 0));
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
			const auto& [entry, turn, textures, fur, drawPatch] = steps[k];
			const auto& group = groups[entry->listed & ~kLaid];
			const bool laid = (entry->listed & kLaid) != 0;
			const DescriptorSetHandle sets[] = { frameSet, textures };
			const auto& resolved = *entry->resolved;
			for (size_t round = 0; drawPatch && round < patchPipelines.size(); ++round) {
				if (const auto ground = patchPipelines[round]) {
					bound = ground;
					rhi->cmdBindPipeline(list, ground);
					rhi->cmdBindDescriptorSets(list, ground, 0, sets, 2);
					UserFrameSet::instance().bind(list, ground);
					Utils::drawGroundPatch(list, patch.square);
				}
			}
			for (uint32_t step = 0; step < resolved.rounds; ++step) {
				const auto pipeline = resolved.pipelines[laid ? (turn == Turn::Prepass ? 0 : 1) : step];
				if (pipeline.id != bound.id) {
					bound = pipeline;
					rhi->cmdBindPipeline(list, pipeline);
					// After the pipeline: OpenGL keeps the vertex and index buffers on the pipeline's VAO.
					rhi->cmdBindVertexBuffer(list, 0, meshes->vertexBuffer(), 0);
					rhi->cmdBindIndexBuffer(list, meshes->indexBuffer(), IndexType::Uint32, 0);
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
				rhi->cmdBindVertexBuffer(list, 0, meshes->vertexBuffer(), 0);
				rhi->cmdBindIndexBuffer(list, meshes->indexBuffer(), IndexType::Uint32, 0);
				rhi->cmdBindDescriptorSets(list, fur, 0, sets, 2);
				UserFrameSet::instance().bind(list, fur);
				for (uint32_t shell = 1; shell <= group.furShells; ++shell) {
					const struct { uint32_t shell; uint32_t shells; uint32_t pad[2]; } push{ shell, group.furShells, {} };
					rhi->cmdPushConstants(list, fur, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
					scene.draw(list, view, group, secondPhase);
				}
			}
		}
	});
}

SFE::Render::PipelineHandle GeometryPass::furPipeline(const Render::PolygonFillMode fillMode, const bool skinned) {
	const size_t index = (fillMode == PolygonFillMode::Line ? 1 : 0) + (skinned ? 2 : 0);
	if (!mFurTried[index]) {
		mFurTried[index] = true;
		auto* rhi = Engine::instance()->rhi();
		auto desc = mGBufferPipelineDesc;
		desc.shaders.vertex = rhi->loadShader(ShaderStage::Vertex, GpuScene::vertexVariant(ComponentsModule::DefaultGBufferFurVS, skinned));
		desc.shaders.fragment = rhi->loadShader(ShaderStage::Fragment, ComponentsModule::DefaultGBufferFurFS);
		if (!desc.shaders.vertex || !desc.shaders.fragment) {
			LogsModule::Logger::LOG_WARNING("GBuffer fur shaders missing: %s / %s", ComponentsModule::DefaultGBufferFurVS,
				ComponentsModule::DefaultGBufferFurFS);
			return {};
		}
		desc.fillMode = fillMode;
		desc.cullMode = CullMode::Back;
		desc.pushConstantSize = 16u;
		desc.pushConstantStages = ShaderStage::Vertex | ShaderStage::Fragment;
		mFurPipelines[index] = rhi->createGraphicsPipeline(desc);
	}
	return mFurPipelines[index];
}

SFE::Render::PipelineHandle GeometryPass::groundPatchPipeline(const Render::PolygonFillMode fillMode, const std::string& fragmentShader) {
	auto& pipeline = mGroundPatchPipelines[fragmentShader + (fillMode == PolygonFillMode::Line ? "|line" : "|fill")];
	if (!pipeline) {
		auto* rhi = Engine::instance()->rhi();
		auto desc = mGBufferPipelineDesc;
		desc.shaders.vertex = rhi->loadShader(ShaderStage::Vertex, "shaders/g_buffer_ground.vs");
		desc.shaders.fragment = rhi->loadShader(ShaderStage::Fragment, fragmentShader);
		if (!desc.shaders.vertex || !desc.shaders.fragment) {
			return {};
		}
		// Its vertices are made from their index.
		desc.layout = {};
		desc.fillMode = fillMode;
		desc.cullMode = CullMode::Back;
		desc.depthStencilState.depthWrite = !laterRound(fragmentShader);
		// Its triangles cut by their size on the screen and pressed in where they are cut; without the device's
		// tessellation (or its shaders), the mesh's triangles pressed in at their corners.
		const auto control = rhi->loadShader(ShaderStage::TessControl, "shaders/g_buffer_ground.tesc");
		const auto evaluation = rhi->loadShader(ShaderStage::TessEval, "shaders/g_buffer_ground.tese");
		if (control && evaluation) {
			desc.shaders.tessControl = control;
			desc.shaders.tessEval = evaluation;
			desc.patchControlPoints = 3;
		}
		pipeline = rhi->createGraphicsPipeline(desc);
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
	const uint32_t switches = (fillMode == PolygonFillMode::Line ? 1u : 0u) | (wordless ? 2u : 0u) | (laid ? 4u : 0u)
		| (group.skinned ? 8u : 0u) | (group.worded ? 16u : 0u) | (cullBack ? 32u : 0u) | (group.tessellated ? 64u : 0u);
	const uint32_t reloads = SFE::ShaderModule::shaderReloads();
	if (resolved.switches == switches && resolved.reloads == reloads && resolved.vertexShader == group.vertexShader
		&& resolved.fragmentShader == group.fragmentShader) {
		return resolved;
	}
	resolved.vertexShader = group.vertexShader;
	resolved.fragmentShader = group.fragmentShader;
	resolved.switches = switches;
	resolved.reloads = reloads;
	resolved.pipelines.clear();
	const auto vertex = GpuScene::vertexVariant(group.vertexShader, group.skinned);
	if (laid) {
		resolved.rounds = 1;
		resolved.pipelines.push_back(getGBufferPipeline(vertex, kMaskedDepthFS, fillMode, cullBack, group.tessellated));
		resolved.pipelines.push_back(getGBufferPipeline(vertex, kMaskedEarlyFS, fillMode, cullBack, group.tessellated));
		return resolved;
	}
	resolved.rounds = roundsOf(group.fragmentShader);
	const auto fragment = GpuScene::fragmentVariant(group.fragmentShader, group.worded || !wordless);
	for (uint32_t step = 0; step < resolved.rounds; ++step) {
		resolved.pipelines.push_back(getGBufferPipeline(vertex, roundShader(fragment, step, resolved.rounds), fillMode, cullBack, group.tessellated));
	}
	return resolved;
}

SFE::Render::PipelineHandle GeometryPass::getGBufferPipeline(const std::string& vertexShader, const std::string& fragmentShader,
	const Render::PolygonFillMode fillMode, const bool cullBack, const bool tessellated) {
	const std::string vs = vertexShader.empty() ? ComponentsModule::DefaultGBufferVS : vertexShader;
	const std::string fs = fragmentShader.empty() ? ComponentsModule::DefaultGBufferFS : fragmentShader;
	const auto key = vs + "|" + fs + (fillMode == PolygonFillMode::Line ? "|line" : "|fill") + (cullBack ? "|back" : "")
		+ (tessellated ? "|tess" : "");
	if (const auto it = mGBufferPipelines.find(key); it != mGBufferPipelines.end()) {
		return it->second;
	}

	auto* rhi = Engine::instance()->rhi();
	const auto vert = rhi->loadShader(ShaderStage::Vertex, vs);
	const auto frag = rhi->loadShader(ShaderStage::Fragment, fs);
	if (!vert || !frag) {
		LogsModule::Logger::LOG_WARNING("GBuffer shader missing: %s / %s", vs.c_str(), fs.c_str());
		// Remember the failure: otherwise the broken shader is recompiled every draw group, every frame.
		mGBufferPipelines.emplace(key, geometryPipeline);
		return geometryPipeline;
	}

	auto desc = mGBufferPipelineDesc;
	desc.shaders.vertex = vert;
	desc.shaders.fragment = frag;
	desc.fillMode = fillMode;
	// A displaced relief: each triangle a patch, cut by its size on screen and moved by its heights. Without the
	// device's tessellation (or its shaders), drawn as it is, its parallax alone.
	if (tessellated) {
		const auto control = rhi->loadShader(ShaderStage::TessControl, ComponentsModule::DefaultGBufferReliefTCS);
		const auto evaluation = rhi->loadShader(ShaderStage::TessEval, ComponentsModule::DefaultGBufferReliefTES);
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
	// The foliage pre-pass (drawGBuffer): the cut into the depth alone; then the leaves shaded over it where it is
	// exactly theirs, tested before they are shaded (g_buffer_masked_early.fs), the depth left as it is.
	if (fs == kMaskedDepthFS) {
		desc.colorWrite = false;
	}
	else if (fs == kMaskedEarlyFS) {
		desc.depthStencilState.depthWrite = false;
		desc.depthStencilState.depthCompareOp = CompareOp::Equal;
	}
	// A material's later round (roundsOf) shades over the depth its first round laid, and leaves it so.
	else if (laterRound(fs)) {
		desc.depthStencilState.depthWrite = false;
	}
	const auto pipeline = rhi->createGraphicsPipeline(desc);
	mGBufferPipelines.emplace(key, pipeline);
	return pipeline;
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
	mGridVBO = rhi->createBuffer(vboDesc, vertices.data());

	BufferDesc eboDesc;
	eboDesc.size = indices.size() * sizeof(unsigned);
	eboDesc.usage = BufferUsage::Index;
	eboDesc.cpuAccess = CpuAccess::None;
	mGridEBO = rhi->createBuffer(eboDesc, indices.data());

	GraphicsPipelineDesc pipelineDesc;
	pipelineDesc.layout.bindings.push_back({ 0, sizeof(SFE::Vertex3D), VertexInputRate::PerVertex });
	pipelineDesc.layout.attributes.push_back({ 0, 0, VertexFormat::Float3, static_cast<std::uint32_t>(offsetof(Vertex3D, position)), false });
	pipelineDesc.layout.attributes.push_back({ 1, 0, VertexFormat::Float3, static_cast<std::uint32_t>(offsetof(SFE::Vertex3D, normal)), true });
	pipelineDesc.layout.attributes.push_back({ 2, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(SFE::Vertex3D, texCoords)), true });
	pipelineDesc.shaders.vertex = rhi->loadShader(ShaderStage::Vertex, "shaders/grid.vs");
	pipelineDesc.shaders.fragment = rhi->loadShader(ShaderStage::Fragment, "shaders/grid.fs");
	pipelineDesc.renderPass = geometryPass;
	if (frameLayout) {
		pipelineDesc.descriptorSetLayouts = { frameLayout };
	}
	pipelineDesc.pushConstantSize = static_cast<uint32_t>(sizeof(GridDrawData));
	pipelineDesc.topology = PrimitiveTopology::Triangles;
	pipelineDesc.cullMode = CullMode::None;
	pipelineDesc.frontFace = FrontFace::CounterClockWise;
	pipelineDesc.fillMode = PolygonFillMode::Fill;
	pipelineDesc.depthStencilState = { true, true, CompareOp::LessEqual };
	pipelineDesc.blend = { false };
	mGridPipeline = rhi->createGraphicsPipeline(pipelineDesc);
}

void GeometryPass::drawGrid(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	if (!mGridPipeline) {
		return;
	}

	auto camera = ECSHandler::getSystem<SFE::SystemsModule::CameraSystem>()->getCurrentCamera();
	auto cameraComp = ECSHandler::registry().pinComponent<const CameraComponent>(camera);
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
	mGridDrawData.viewPos.xyz = renderDataHandle.mCameraPos;
	mGridDrawData.far = cameraComp->getProjection().getFar();
	mGridDrawData.near = cameraComp->getProjection().getNear();
	rhi->cmdPushConstants(cmd, mGridPipeline, mGridDrawData);
	rhi->cmdDrawIndexed(cmd, 6);
}
