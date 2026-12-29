#include "TransparentPass.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "assetsModule/shaderModule/ShaderBase.h"
#include "renderModule/MaterialTextures.h"
#include "assetsModule/modelModule/Material.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/Vertex.h"
#include "componentsModule/ArmatureComponent.h"
#include "componentsModule/MaterialComponent.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "logsModule/logger.h"
#include "ecss/Registry.h"
#include "mathModule/VectorOperations.h"
#include "mathModule/MatrixOperators.h"
#include "renderModule/EntityUser.h"
#include "renderModule/GBuffer.h"
#include "renderModule/Limbs.h"
#include "renderModule/PerFrame.h"
#include "renderModule/RenderResources.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// glass_bent.fs's inputs: the picture behind, and how far aside it is seen.
	constexpr uint32_t kBentPicture = 0;
	constexpr uint32_t kBends = 1;
}

void TransparentPass::init(SystemsModule::RenderData& renderDataHandle) {

	auto* rhi = Engine::instance()->rhi();

	mLayer.init(renderDataHandle, AddressMode::MirrorRepeat);

	DescriptorSetLayoutDesc layoutDesc;
	TransparentLayer::layout(layoutDesc);
	layoutDesc.bindings.emplace_back(13, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.push_back({ 16, DescriptorType::CombinedImageSampler, ShaderStage::Fragment, static_cast<uint32_t>(GpuMaterialTable::kTransparentTextureSlots) });
	layoutDesc.bindings.emplace_back(1, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	layoutDesc.bindings.emplace_back(2, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	// g_buffer.vs reads last frame's transforms and bones for the motion vectors.
	layoutDesc.bindings.emplace_back(8, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	layoutDesc.bindings.emplace_back(70, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	layoutDesc.bindings.emplace_back(9, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	layoutDesc.bindings.emplace_back(3, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	layoutDesc.bindings.emplace_back(7, DescriptorType::StorageBuffer, ShaderStage::Vertex | ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Vertex | ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	// g_buffer.vs reads each entity's words (EntityUser), and a plant's limbs (Limbs).
	layoutDesc.bindings.emplace_back(37, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	layoutDesc.bindings.emplace_back(38, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	// And how a vertex hangs from bones.
	MeshVaoRegistry::addPullBindings(layoutDesc);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));

	auto& pipelineDesc = mPipelineDesc;
	Render::VertexLayoutDesc& layout = pipelineDesc.layout;
	// A mesh of the registry, its vertices in streams (VertexStreams).
	layout = SFE::VertexStreams::layout();
	pipelineDesc.topology = PrimitiveTopology::Triangles;
	pipelineDesc.cullMode = CullMode::None;
	pipelineDesc.frontFace = FrontFace::CounterClockWise;
	pipelineDesc.depthStencilState.depthTest = true;
	pipelineDesc.depthStencilState.depthWrite = false;
	pipelineDesc.depthStencilState.depthCompareOp = CompareOp::GreaterEqual;
	pipelineDesc.blend.enabled = true;
	pipelineDesc.blend.srcColor = BlendFactor::One;
	pipelineDesc.blend.dstColor = BlendFactor::OneMinusSrcAlpha;
	pipelineDesc.renderPass = mLayer.pass();
	pipelineDesc.descriptorSetLayouts = { mLayout };
	// Set 3, the application's frame data (UserFrameSet), for what its glass hook (sfe_user_glass.glsl) reads of its own;
	// every pipeline pipelineFor makes is a copy of this desc.
	UserFrameSet::instance().extend(pipelineDesc);
	pipelineDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/g_buffer.vs"));
}

void TransparentPass::resize(SystemsModule::RenderData& renderDataHandle) {
	// Made again at the new size by the next glass that bends.
	mBends.reset();
}

SFE::Render::TextureHandle TransparentPass::prepareBends(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	if (!mBendPass) {
		RenderPassDesc desc;
		desc.colorAttachmentCount = 1;
		desc.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
		desc.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
		desc.colorAttachments[0].format = TextureFormat::RG16F;
		desc.hasDepthStencil = true;
		desc.depthAttachment.loadOp = AttachmentLoadOp::Load;
		desc.depthAttachment.storeOp = AttachmentStoreOp::Store;
		desc.depthAttachment.format = kGBufferDepthFormat;
		desc.depthAttachment.clipZeroToOne = true;
		mBendPass = own(rhi->createRenderPass(desc));

		DescriptorSetLayoutDesc layout;
		layout.bindings.emplace_back(kBentPicture, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
		layout.bindings.emplace_back(kBends, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
		mBentLayout = own(rhi->createDescriptorSetLayout(layout));
		mBentPipeline = own(rhi->createGraphicsPipeline(Utils::screenPipeline(mShaders, mLayer.pass(), { mBentLayout }, "shaders/glass_bent.fs")));
	}
	if (!mBentPipeline) {
		return {};
	}
	return mBends.use([&] { return renderDataHandle.resources->target(name() + ".bends", { TextureFormat::RG16F }); });
}

SFE::Render::PipelineHandle TransparentPass::pipelineFor(const std::string& vertexShader, const std::string& fragmentShader, const Draws draws) {
	const auto key = vertexShader + '|' + fragmentShader + (draws == Draws::Depth ? "|depth" : draws == Draws::Bend ? "|bend" : "");
	auto desc = mPipelineDesc;
	// Only where it is, through the shader's own discards: the colour under it is kept as it is.
	if (draws == Draws::Depth) {
		desc.depthStencilState.depthWrite = true;
		desc.blend.srcColor = BlendFactor::Zero;
		desc.blend.dstColor = BlendFactor::One;
	}
	if (draws == Draws::Bend) {
		desc.blend.dstColor = BlendFactor::One;
		desc.renderPass = mBendPass;
	}
	// One being made is not drawn till it is; nor is one whose shader is missing.
	return mPipelines.get(key, [desc, vertexShader, fragmentShader]() mutable {
		auto* rhi = Engine::instance()->rhi();
		MaterialPipelines::Made out;
		// Its own vertex shader where the material names one (a held thing drawn from the eyes, fp_held.vs), else g_buffer.vs.
		if (vertexShader != ComponentsModule::DefaultGBufferVS) {
			desc.shaders.vertex = keep(out.shaders, rhi->loadShader(ShaderStage::Vertex, vertexShader));
		}
		desc.shaders.fragment = keep(out.shaders, rhi->loadShader(ShaderStage::Fragment, fragmentShader));
		if (desc.shaders.vertex && desc.shaders.fragment) {
			out.pipeline = own(rhi->createGraphicsPipeline(desc));
		}
		if (!out.pipeline) {
			LogsModule::Logger::LOG_WARNING("Transparent shader missing: %s or %s", vertexShader.c_str(), fragmentShader.c_str());
		}
		return out;
	}).pipeline;
}

void TransparentPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;

	auto* rhi = Engine::instance()->rhi();
	mPipelines.frame();
	if (!mLayer.prepare(renderDataHandle)) {
		return;
	}

	// Each group culled and sorted far to near on the GPU; outside the render pass, since it is compute. The groups
	// are drawn one after another: a shader's surfaces are in order among themselves, not among another's.
	auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
	auto& scene = renderSystem->scene();
	const auto materials = renderSystem->materials().upload();
	const auto& groups = scene.groups(GpuScene::List::Transparent);
	if (mGroups.size() < groups.size()) {
		mGroups.resize(groups.size());
	}
	// A solid group's depth first, then its colour only where that left its nearest surface: none of it seen through
	// the rest of it.
	struct Drawn {
		uint32_t group;
		PipelineHandle pipeline;
		PipelineHandle depthFirst;
		PipelineHandle bend;
	};
	TextureHandle bends;
	std::vector<Drawn> drawn;
	for (uint32_t group = 0; group < groups.size(); ++group) {
		const auto pipeline = pipelineFor(groups[group].vertexShader, groups[group].fragmentShader);
		const auto depthFirst = groups[group].solid ? pipelineFor(groups[group].vertexShader, groups[group].fragmentShader, Draws::Depth) : PipelineHandle{};
		// A solid one only with its depth's there too (either may still be being made): else it is seen through.
		if (pipeline && (depthFirst || !groups[group].solid) && scene.sortTransparent(cmd, mGroups[group].view, group, renderDataHandle.mCamFrustum, renderDataHandle.mCameraPos,
			renderDataHandle.mViewDir)) {
			auto& one = drawn.emplace_back(Drawn{ .group = group, .pipeline = pipeline });
			one.depthFirst = depthFirst;
			if (groups[group].bends) {
				if (const auto target = prepareBends(renderDataHandle)) {
					one.bend = pipelineFor(groups[group].vertexShader, "shaders/glass_bend.fs", Draws::Bend);
					if (one.bend) {
						bends = target;
					}
				}
			}
		}
	}
	if (drawn.empty()) {
		return;
	}

	auto& frame = renderDataHandle.frame;

	mParams.viewPos = renderDataHandle.mCameraPos;
	mParams.roughness = renderDataHandle.graphics.glassRoughness;
	{
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		mParams.resolution.x = screen.renderW > 0 ? static_cast<float>(screen.renderW) : 1.f;
		mParams.resolution.y = screen.renderH > 0 ? static_cast<float>(screen.renderH) : 1.f;
	}
	if (const auto* csm = frame.data<CsmFrame>(FrameId::Csm)) {
		mParams.lightDir = csm->lightDirection;
		mParams.lightColor = csm->lightColor;
	}
	// Per-material ior, opacity and tint come from the material table; the rest is the same for every draw.
	const auto params = rhi->allocTransient(mParams);

	// The inputs every group's set has; each also has its own visible list.
	const DescriptorSetHandle materialSet{};
	std::vector<WriteDescriptor> writes;
	writes.push_back(mLayer.colour(materialSet));
	writes.push_back(mLayer.depth(materialSet));
	{
		WriteDescriptor w{};
		w.set = materialSet;
		w.binding = 15;
		w.buffers.push_back({ params.buffer, 0, sizeof(SfeTransparentBlock) });
		writes.push_back(std::move(w));
	}
	if (frame.texture(FrameId::IblPrefilter)) {
		WriteDescriptor w{};
		w.set = materialSet;
		w.binding = 13;
		w.images.push_back({ frame.texture(FrameId::IblPrefilter), frame.sampler(FrameId::IblPrefilter) });
		writes.push_back(std::move(w));
	}
	if (renderDataHandle.cameraMatricesUBO) {
		WriteDescriptor w{};
		w.set = materialSet;
		w.binding = 5;
		w.buffers.push_back({ renderDataHandle.cameraMatricesUBO });
		writes.push_back(std::move(w));
	}
	if (renderDataHandle.transformsSSBO) {
		WriteDescriptor w{};
		w.set = materialSet;
		w.binding = 1;
		w.buffers.push_back({ renderDataHandle.transformsSSBO });
		writes.push_back(std::move(w));
	}
	if (renderDataHandle.bonesSSBO) {
		WriteDescriptor w{};
		w.set = materialSet;
		w.binding = 2;
		w.buffers.push_back({ renderDataHandle.bonesSSBO });
		writes.push_back(std::move(w));
	}
	if (renderDataHandle.movedBeforeSSBO) {
		writes.push_back({ .set = materialSet, .binding = 8, .buffers{ { renderDataHandle.movedBeforeSSBO } } });
		writes.push_back({ .set = materialSet, .binding = 70, .buffers{ { renderDataHandle.movedPlacesSSBO } } });
	}
	if (renderDataHandle.prevBonesSSBO) {
		WriteDescriptor w{};
		w.set = materialSet;
		w.binding = 9;
		w.buffers.push_back({ renderDataHandle.prevBonesSSBO });
		writes.push_back(std::move(w));
	}
	// The transparent materials' maps as one array, so every instance draws from the same set; read as a material's maps are.
	{
		const auto* white = SFE::Render::whiteTexel();
		const auto textures = renderSystem->materials().transparentTextures();
		WriteDescriptor albedo{};
		albedo.set = materialSet;
		albedo.binding = 16;
		for (size_t i = 0; i < GpuMaterialTable::kTransparentTextureSlots; ++i) {
			const auto tex = i < textures.size() && textures[i] ? textures[i] : white->texture;
			albedo.images.push_back({ tex, white->sampler });
		}
		writes.push_back(std::move(albedo));
	}
	writes.push_back({ .set = materialSet, .binding = 7, .buffers{ { materials } } });
	writes.push_back({ .set = materialSet, .binding = 37, .buffers{ { EntityUser::instance().buffer() } } });
	writes.push_back({ .set = materialSet, .binding = 38, .buffers{ { Limbs::instance().buffer() } } });
	// One set per frame slot: its inputs (the scene copy's transient parameters, the visible list) differ per
	// frame, and writing a set the previous frame still binds costs a copy of it.
	const auto slot = frameSlot();
	std::vector<WriteDescriptor> all;
	for (const auto& one : drawn) {
		const auto group = one.group;
		auto& sets = mGroups[group].sets;
		sets.resize(frameSlots());
		if (!sets[slot]) {
			sets[slot] = own(rhi->allocateDescriptorSet(mLayout));
		}
		for (auto write : writes) {
			write.set = sets[slot];
			all.push_back(std::move(write));
		}
		all.push_back({ .set = sets[slot], .binding = 3, .buffers{ { mGroups[group].view.visible } } });
		MeshVaoRegistry::instance()->bindPull(*rhi, sets[slot]);
	}
	if (bends) {
		mBentSets.resize(frameSlots());
		if (!mBentSets[slot]) {
			mBentSets[slot] = own(rhi->allocateDescriptorSet(mBentLayout));
		}
		auto picture = mLayer.colour(mBentSets[slot]);
		picture.binding = kBentPicture;
		all.push_back(std::move(picture));
		all.push_back({ .set = mBentSets[slot], .binding = kBends, .images{ { bends, frame.sampler(FrameId::SceneDepth) } } });
	}
	rhi->updateDescriptorSets(all);

	const auto* meshes = SFE::MeshVaoRegistry::instance();
	const auto draw = [&](const uint32_t group, const PipelineHandle pipeline) {
		if (!pipeline) {
			return;
		}
		rhi->cmdBindPipeline(cmd, pipeline);
		meshes->bindVertexBuffers(cmd);
		rhi->cmdBindIndexBuffer(cmd, meshes->indexBuffer(), IndexType::Uint32, 0);
		const DescriptorSetHandle set = mGroups[group].sets[slot];
		rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1, &params.offset, 1);
		// The application's frame data, after the pass's own set (UserFrameSet::bind).
		UserFrameSet::instance().bind(cmd, pipeline);
		scene.drawSorted(cmd, mGroups[group].view, group);
	};

	// The picture behind bent once by all the glass over it, before any of that is drawn: how far each body of it throws
	// the eye's ray is added up, whatever their order, and the opaque picture put through the sum. The layers then filter
	// and mirror over it as walls do, so none hides another, and what is laid on them stays where it is.
	const FramebufferHandle bendsTarget = bends
		? renderDataHandle.resources->framebuffer(bends, frame.texture(FrameId::GBufferDepth), mBendPass) : FramebufferHandle{};
	if (bendsTarget) {
		RenderPassBeginInfo begin;
		begin.framebuffer = bendsTarget;
		begin.renderPass = mBendPass;
		begin.width = static_cast<int>(mParams.resolution.x);
		begin.height = static_cast<int>(mParams.resolution.y);
		rhi->cmdBeginRenderPass(cmd, begin);
		for (const auto& one : drawn) {
			draw(one.group, one.bend);
		}
		rhi->cmdEndRenderPass(cmd);

		mLayer.begin(cmd);
		rhi->cmdBindPipeline(cmd, mBentPipeline);
		const DescriptorSetHandle set = mBentSets[slot];
		rhi->cmdBindDescriptorSets(cmd, mBentPipeline, 0, &set, 1, nullptr, 0);
		Utils::renderQuad(cmd);
		rhi->cmdEndRenderPass(cmd);
	}

	mLayer.begin(cmd);
	for (const auto& one : drawn) {
		draw(one.group, one.depthFirst);
		draw(one.group, one.pipeline);
	}
	rhi->cmdEndRenderPass(cmd);
}
