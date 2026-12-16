#include "SkyCoverPass.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "renderModule/MaterialTextures.h"
#include "assetsModule/modelModule/BoundingVolume.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/Vertex.h"
#include "core/Clocks.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/Benchmark.h"
#include "renderModule/FrameBlackboard.h"
#include "renderModule/Limbs.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// Texels across the map: at its reach of 64 m each way, an eighth of a metre each, fine enough that a crown's gaps
	// between its leaf cards come through as they do in the sun's shadow.
	constexpr uint32_t kResolution = 1024;
	// Metres the map's depth holds over and under the middle of its square, and the steps that middle takes up and down
	// with the eye: a tree on a hill under a crag, an eye over a forest from a cliff.
	constexpr float kAbove = 150.f;
	constexpr float kBelow = 250.f;
	constexpr float kHeightStep = 25.f;

	float& reach() {
		static float& value = SFE::Params::value("Sky cover", "reach", 64.f, { .help = "Metres from the middle of the map of "
			"what stands over the scene to its edge, each way (SkyCoverPass): what is further from the eye than about this "
			"less a quarter of it keeps all its sky. Its texels grow with it.", .min = 16.f, .max = 256.f });
		return value;
	}

	float& refresh() {
		static float& value = SFE::Params::value("Sky cover", "refresh", 0.5f, { .help = "Seconds of the simulation's clock "
			"after which the map of what stands over the scene is drawn again for what moved in it, the eye standing still.",
			.min = 0.f, .max = 5.f });
		return value;
	}

	// Of the light's casters (CascadedShadowPass): the cascade matrix at binding 11, the leaves' holes in the push block.
	struct CasterPush {
		int cascadeLayer = 0;
		float leafLight = 0.f;
		float pad[2]{};
	};

	// sky_cover_eye.fs's.
	struct EyePush {
		SFE::Math::Mat4 matrix{ 1.f };
		float eye[4]{};   // where it is, and the lift
		float cover[4]{}; // the strength, the stops the eye does not make up, the share the enclosures round it leave
	};
	static_assert(sizeof(EyePush) == 96);
}

float& SkyCoverPass::strength() {
	static float& value = SFE::Params::value("Sky cover", "strength", 0.f, { .help = "The share of the sky's light that what "
		"stands over a point takes from it (sfe_sky_cover.glsl): a wood's crowns from its floor and its trunks, a crown's outer "
		"leaves from its inner ones. 0 leaves the sky's light as it is, and the map is not drawn.", .min = 0.f, .max = 1.f });
	return value;
}

float SkyCoverPass::lift() const {
	static float& value = SFE::Params::value("Sky cover", "lift", 3.f, { .help = "Metres over a point below which what "
		"stands there takes none of its sky: grass, a body, a car's roof. The rays ask the map from this up, every 1.4 of it.",
		.min = 0.5f, .max = 10.f });
	return value;
}

SFE::Math::Mat4 SkyCoverPass::mapMatrix(const Math::Vec3& centre, const float reach) {
	// Straight down: x across to x, z across to y, y down into the depth.
	const float top = centre.y + kAbove;
	const float span = kAbove + kBelow;
	Math::Mat4 matrix{ 1.f };
	matrix[0][0] = 1.f / reach;
	matrix[1][0] = 0.f;
	matrix[2][0] = 0.f;
	matrix[3][0] = -centre.x / reach;
	matrix[0][1] = 0.f;
	matrix[1][1] = 0.f;
	matrix[2][1] = 1.f / reach;
	matrix[3][1] = -centre.z / reach;
	matrix[0][2] = 0.f;
	matrix[1][2] = -2.f / span;
	matrix[2][2] = 0.f;
	matrix[3][2] = 2.f * top / span - 1.f;
	return matrix;
}

void SkyCoverPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	TextureDesc depth;
	depth.width = kResolution;
	depth.height = kResolution;
	depth.format = TextureFormat::DEPTH_COMPONENT32;
	depth.usage = TextureUsage::DepthStencilAttachment | TextureUsage::Sampled;
	depth.debugName = "Sky cover depth";
	mDepth = own(rhi->createTexture(depth));

	// Compared and filtered: a lookup is the share of the four texels round it with nothing above the depth asked.
	SamplerDesc compare;
	compare.minFilter = FilterMode::Linear;
	compare.magFilter = FilterMode::Linear;
	compare.addressU = AddressMode::ClampToEdge;
	compare.addressV = AddressMode::ClampToEdge;
	compare.addressW = AddressMode::ClampToEdge;
	compare.compareOp = CompareOp::LessEqual;
	mCompare = own(rhi->createSampler(compare));

	RenderPassDesc passDesc;
	passDesc.hasDepthStencil = true;
	passDesc.depthAttachment.loadOp = AttachmentLoadOp::Clear;
	passDesc.depthAttachment.storeOp = AttachmentStoreOp::Store;
	passDesc.depthAttachment.format = TextureFormat::DEPTH_COMPONENT32;
	mRenderPass = own(rhi->createRenderPass(passDesc));

	FramebufferDesc fb{};
	fb.width = kResolution;
	fb.height = kResolution;
	fb.renderPass = mRenderPass;
	fb.layers = 1;
	FramebufferAttachmentDesc depthAttachment;
	depthAttachment.texture = mDepth;
	depthAttachment.mipLevel = 0;
	depthAttachment.layer = 0;
	fb.depthStencilAttachment = depthAttachment;
	mFbo = own(rhi->createFramebuffer(fb));

	// The sun's casters' layout and shaders (CascadedShadowPass), so whatever casts into the cascades casts here alike.
	DescriptorSetLayoutDesc bufferLayoutDesc;
	bufferLayoutDesc.bindings.emplace_back(11, DescriptorType::UniformBufferDynamic, ShaderStage::Vertex);
	bufferLayoutDesc.bindings.emplace_back(1, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	bufferLayoutDesc.bindings.emplace_back(2, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	bufferLayoutDesc.bindings.emplace_back(3, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	bufferLayoutDesc.bindings.emplace_back(7, DescriptorType::StorageBuffer, ShaderStage::Vertex | ShaderStage::Fragment);
	bufferLayoutDesc.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Vertex);
	// cascadeShadowMap_csm.vs reads a plant's limbs (Limbs).
	bufferLayoutDesc.bindings.emplace_back(38, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	// A clustered caster's vertices, pulled (MeshVaoRegistry::bindPull).
	MeshVaoRegistry::addPullBindings(bufferLayoutDesc);
	mBufferLayout = own(rhi->createDescriptorSetLayout(bufferLayoutDesc));
	DescriptorSetLayoutDesc textureLayoutDesc;
	textureLayoutDesc.bindings.emplace_back(4, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mTextureLayout = own(rhi->createDescriptorSetLayout(textureLayoutDesc));
	mSet = own(rhi->allocateDescriptorSet(mBufferLayout));

	GraphicsPipelineDesc pipelineDesc;
	pipelineDesc.depthStencilState.depthTest = true;
	pipelineDesc.depthStencilState.depthWrite = true;
	pipelineDesc.depthStencilState.depthCompareOp = CompareOp::Less;
	// Its topmost surface whichever way it faces: what is under it is under it.
	pipelineDesc.cullMode = CullMode::None;
	pipelineDesc.frontFace = FrontFace::CounterClockWise;
	pipelineDesc.renderPass = mRenderPass;
	pipelineDesc.descriptorSetLayouts = { mBufferLayout, mTextureLayout };
	UserFrameSet::instance().extend(pipelineDesc);
	pipelineDesc.pushConstantSize = sizeof(CasterPush);
	pipelineDesc.pushConstantStages = ShaderStage::Vertex | ShaderStage::Fragment;
	// Each pipeline made for each kind of vertex (GpuScene::VertexKind): the casters that hang from no bone, the skin's code
	// left out (GpuScene::vertexVariant), those that do, and those drawn by their clusters, their vertices pulled and none of
	// the streams' input (GpuScene::vertexLayout).
	ShaderModuleHandle vertex[GpuScene::kVertexKinds];
	for (size_t kind = 0; kind < GpuScene::kVertexKinds; ++kind) {
		vertex[kind] = keep(mShaders, rhi->loadShader(ShaderStage::Vertex,
			GpuScene::vertexVariant("shaders/cascadeShadowMap_csm.vs", static_cast<GpuScene::VertexKind>(kind))));
	}
	const auto make = [&](Held<PipelineHandle> (&made)[GpuScene::kVertexKinds]) {
		for (size_t kind = 0; kind < GpuScene::kVertexKinds; ++kind) {
			pipelineDesc.shaders.vertex = vertex[kind];
			pipelineDesc.layout = GpuScene::vertexLayout(static_cast<GpuScene::VertexKind>(kind));
			made[kind] = own(rhi->createGraphicsPipeline(pipelineDesc));
		}
	};
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/cascadeShadowMap_opaque.fs"));
	make(mOpaque);
	// The leaves cut out, never drawn solid: a crown's sky comes through its gaps.
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/cascadeShadowMap.fs"));
	make(mCutout);
	if (renderDataHandle.scene) {
		mVoxels = own(renderDataHandle.scene->voxelPipeline(pipelineDesc, mBufferLayout, "SFE_VOXEL_CASCADE"));
		mImpostors = own(renderDataHandle.scene->impostorPipeline(pipelineDesc, mBufferLayout, "SFE_IMPOSTOR_CASCADE"));
	}

	// The eye's texel.
	TextureDesc eye;
	eye.width = 1;
	eye.height = 1;
	eye.format = TextureFormat::RGBA16F;
	eye.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled;
	eye.debugName = "Sky cover at the eye";
	mEye = own(rhi->createTexture(eye));
	RenderPassDesc eyePassDesc;
	eyePassDesc.colorAttachmentCount = 1;
	eyePassDesc.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
	eyePassDesc.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
	eyePassDesc.colorAttachments[0].format = TextureFormat::RGBA16F;
	mEyePass = own(rhi->createRenderPass(eyePassDesc));
	FramebufferDesc eyeFb;
	eyeFb.width = 1;
	eyeFb.height = 1;
	eyeFb.renderPass = mEyePass;
	eyeFb.colorAttachments = { { mEye.get() } };
	mEyeFbo = own(rhi->createFramebuffer(eyeFb));
	DescriptorSetLayoutDesc eyeLayoutDesc;
	eyeLayoutDesc.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mEyeLayout = own(rhi->createDescriptorSetLayout(eyeLayoutDesc));
	mEyeSet = own(rhi->allocateDescriptorSet(mEyeLayout));
	rhi->updateDescriptorSets({ { .set = mEyeSet, .binding = 0, .images{ { mDepth.get(), mCompare.get() } } } });
	GraphicsPipelineDesc eyeDesc;
	eyeDesc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex2D)), VertexInputRate::PerVertex);
	eyeDesc.layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, position)), false);
	eyeDesc.layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, texCoords)), false);
	eyeDesc.topology = PrimitiveTopology::Triangles;
	eyeDesc.cullMode = CullMode::None;
	eyeDesc.depthStencilState.depthTest = false;
	eyeDesc.depthStencilState.depthWrite = false;
	eyeDesc.renderPass = mEyePass;
	eyeDesc.descriptorSetLayouts = { mEyeLayout };
	eyeDesc.pushConstantSize = sizeof(EyePush);
	eyeDesc.pushConstantStages = ShaderStage::Fragment;
	eyeDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/deferred_shading.vs"));
	eyeDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/sky_cover_eye.fs"));
	mEyePipeline = own(rhi->createGraphicsPipeline(eyeDesc));

	renderDataHandle.frame.set(kMap, { .texture = mDepth, .sampler = mCompare });
}

void SkyCoverPass::render(SystemsModule::RenderData& renderDataHandle, CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	renderDataHandle.frame.set(kMap, { .texture = mDepth, .sampler = mCompare });

	// Round a point of a grid a quarter of the reach across, under the eye: walking, it is drawn again every quarter of
	// the reach, and the eye is never more than an eighth of it from the middle, so all round it the square holds
	// the reach less that.
	const float reachNow = (std::max)(reach(), 1.f);
	const float step = reachNow * 0.25f;
	const auto& eye = renderDataHandle.mCameraPos;
	const Math::Vec3 centre{ (std::floor(eye.x / step) + 0.5f) * step, std::round(eye.y / kHeightStep) * kHeightStep,
		(std::floor(eye.z / step) + 0.5f) * step };
	const double now = SFE::Clocks::simulation();
	if (strength() <= 0.f) {
		// Only the enclosures keep the sky out: the map stays empty, open everywhere, for the eye's texel to read.
		mDrawn = false;
		if (!mCleared) {
			RenderPassBeginInfo begin;
			begin.renderPass = mRenderPass;
			begin.framebuffer = mFbo;
			begin.width = static_cast<int>(kResolution);
			begin.height = static_cast<int>(kResolution);
			Engine::instance()->rhi()->cmdBeginRenderPass(cmd, begin);
			Engine::instance()->rhi()->cmdEndRenderPass(cmd);
			mCleared = true;
		}
	}
	else if (!mDrawn || centre != mCentre || reachNow != mReach || SFE::Clocks::restarting() || now < mDrawnAt
		|| now - mDrawnAt >= static_cast<double>(refresh())) {
		drawMap(renderDataHandle, cmd, centre, reachNow);
		mDrawnAt = now;
	}
	drawEye(renderDataHandle, cmd);
}

void SkyCoverPass::drawMap(SystemsModule::RenderData& renderDataHandle, const CommandListHandle cmd, const Math::Vec3& centre,
	const float reachNow) {
	auto* rhi = Engine::instance()->rhi();
	const auto matrix = mapMatrix(centre, reachNow);

	auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
	auto& scene = renderSystem->scene();
	auto volume = FrustumModule::createFrustum(matrix);
	// Widened a little, for what moves past its bounds between the cull and the draw (CascadedShadowPass).
	for (auto* plane : { &volume.leftFace, &volume.rightFace, &volume.topFace, &volume.bottomFace, &volume.nearFace, &volume.farFace }) {
		plane->distance += 2.f;
	}
	const Math::Vec3 down{ 0.f, -1.f, 0.f };
	const float texelsPerMetre = static_cast<float>(kResolution) / (2.f * reachNow);
	mView.lodBias = 1u;
	const bool visible = scene.cullShadowCasters(cmd, mView, volume, nullptr, down, texelsPerMetre);

	const auto matrices = Utils::allocMatrices({ matrix }, CsmFrame::kMaxCascades);
	const auto materials = renderSystem->materials().upload();
	if (visible) {
		if (matrices.buffer.id != mMatricesId) {
			mMatricesId = matrices.buffer.id;
			rhi->updateDescriptorSets({ { .set = mSet, .binding = 11, .buffers{ { matrices.buffer, 0, sizeof(Math::Mat4) * CsmFrame::kMaxCascades } } } });
		}
		const uint32_t ids[5] = { renderDataHandle.transformsSSBO.id, renderDataHandle.bonesSSBO.id, mView.visible.id, materials.id,
			renderDataHandle.cameraMatricesUBO.id };
		if (!std::equal(std::begin(ids), std::end(ids), std::begin(mBoundIds))) {
			std::copy(std::begin(ids), std::end(ids), std::begin(mBoundIds));
			rhi->updateDescriptorSets({
				{ .set = mSet, .binding = 1, .buffers{ { renderDataHandle.transformsSSBO } } },
				{ .set = mSet, .binding = 2, .buffers{ { renderDataHandle.bonesSSBO } } },
				{ .set = mSet, .binding = 3, .buffers{ { mView.visible } } },
				{ .set = mSet, .binding = 7, .buffers{ { materials } } },
				{ .set = mSet, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
			});
		}
		Limbs::instance().bind(*rhi, mSet);
		MeshVaoRegistry::instance()->bindPull(*rhi, mSet);
	}

	RenderPassBeginInfo begin;
	begin.renderPass = mRenderPass;
	begin.framebuffer = mFbo;
	begin.width = static_cast<int>(kResolution);
	begin.height = static_cast<int>(kResolution);
	rhi->cmdBeginRenderPass(cmd, begin);
	if (visible) {
		CasterPush push;
		push.leafLight = renderDataHandle.graphics.shadowLeafLight;
		const auto maskSet = [&](TextureHandle texture) -> DescriptorSetHandle {
			if (texture && rhi->getNativeTextureId(texture) == 0) {
				texture = {};
			}
			auto& set = mMaskSets[texture.id];
			if (!set) {
				const auto* white = SFE::Render::whiteTexel();
				set = own(rhi->allocateDescriptorSet(mTextureLayout));
				rhi->updateDescriptorSets({ { .set = set, .binding = 4, .images{ { texture ? texture : white->texture, white->sampler } } } });
			}
			return set;
		};
		PipelineHandle bound{};
		// The solid first, so their depth turns away the leaves behind them before they are cut.
		for (const bool cutoutPass : { false, true }) {
			for (const auto& group : scene.groups(GpuScene::List::Shadow)) {
				if (group.batchCount == 0 || group.cutout != cutoutPass) {
					continue;
				}
				const PipelineHandle pipeline = (group.cutout ? mCutout : mOpaque)[static_cast<size_t>(GpuScene::vertexKind(group))];
				if (pipeline.id != bound.id) {
					bound = pipeline;
					rhi->cmdBindPipeline(cmd, pipeline);
					// After the pipeline: OpenGL keeps the vertex and index buffers on the pipeline's VAO.
					scene.bindGeometry(cmd, mView, group);
					rhi->cmdPushConstants(cmd, pipeline, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
				}
				const DescriptorSetHandle sets[] = { mSet, maskSet(group.maskTexture) };
				rhi->cmdBindDescriptorSets(cmd, pipeline, 0, sets, 2, &matrices.offset, 1);
				UserFrameSet::instance().bind(cmd, pipeline);
				scene.draw(cmd, mView, group);
			}
		}
		// The scene's voxels its walk listed: the cover of a far forest is its voxels'.
		if (const PipelineHandle voxels = mVoxels; voxels) {
			const DescriptorSetHandle set = mSet;
			rhi->cmdBindPipeline(cmd, voxels);
			rhi->cmdPushConstants(cmd, voxels, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
			rhi->cmdBindDescriptorSets(cmd, voxels, 0, &set, 1, &matrices.offset, 1);
			UserFrameSet::instance().bind(cmd, voxels);
			scene.drawVoxels(cmd, mView, voxels);
		}
		// And its impostors: a far forest's cover drawn so where its copies are.
		if (const PipelineHandle impostors = mImpostors; impostors) {
			const DescriptorSetHandle set = mSet;
			rhi->cmdBindPipeline(cmd, impostors);
			rhi->cmdPushConstants(cmd, impostors, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
			rhi->cmdBindDescriptorSets(cmd, impostors, 0, &set, 1, &matrices.offset, 1);
			scene.drawImpostors(cmd, mView, impostors);
		}
	}
	// And what draws casters of its own, as into a cascade past the last: what casts only into the near ones (low plants,
	// small things lying about, hair) stays out, being lower than any lift.
	const ShadowCascade cover{ renderDataHandle, cmd, matrix, volume, down, texelsPerMetre, static_cast<uint32_t>(CsmFrame::kMaxCascades) };
	for (const auto& pass : renderSystem->renderPasses()) {
		if (auto* caster = dynamic_cast<ShadowCasterPass*>(pass.get())) {
			caster->drawShadowCasters(cover);
		}
	}
	rhi->cmdEndRenderPass(cmd);

	mMatrix = matrix;
	mDrawn = true;
	mCentre = centre;
	mReach = reachNow;
}

void SkyCoverPass::drawEye(SystemsModule::RenderData& renderDataHandle, const CommandListHandle cmd) {
	auto* rhi = Engine::instance()->rhi();
	EyePush push;
	push.matrix = mMatrix;
	push.eye[0] = renderDataHandle.mCameraPos.x;
	push.eye[1] = renderDataHandle.mCameraPos.y;
	push.eye[2] = renderDataHandle.mCameraPos.z;
	push.eye[3] = lift();
	push.cover[0] = strength();
	push.cover[1] = 1.f - renderDataHandle.ambient.eyeAdaptation;
	push.cover[2] = renderDataHandle.ambient.transmission(renderDataHandle.mCameraPos);
	RenderPassBeginInfo begin;
	begin.renderPass = mEyePass;
	begin.framebuffer = mEyeFbo;
	begin.width = 1;
	begin.height = 1;
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mEyePipeline);
	const DescriptorSetHandle set = mEyeSet;
	rhi->cmdBindDescriptorSets(cmd, mEyePipeline, 0, &set, 1);
	rhi->cmdPushConstants(cmd, mEyePipeline, ShaderStage::Fragment, &push, sizeof(push));
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);
	renderDataHandle.frame.set(kEye, { .texture = mEye });
}
