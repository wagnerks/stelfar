#include "TAAPass.h"

#include "mathModule/MatrixOperations.h"

#include "assetsModule/modelModule/Vertex.h"
#include "assetsModule/shaderModule/ShaderBase.h"
#include "core/Clocks.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

bool TAAPass::drawsUp() {
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	return screen.postW != screen.renderW || screen.postH != screen.renderH;
}

void TAAPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	SFE::Render::SamplerDesc lin;
	lin.minFilter = SFE::Render::FilterMode::Linear;
	lin.magFilter = SFE::Render::FilterMode::Linear;
	mLinear = own(rhi->createSampler(lin));
	SFE::Render::SamplerDesc nearS;
	nearS.minFilter = SFE::Render::FilterMode::Nearest;
	nearS.magFilter = SFE::Render::FilterMode::Nearest;
	mNearest = own(rhi->createSampler(nearS));

	SFE::Render::RenderPassDesc rpDesc;
	rpDesc.colorAttachmentCount = 1;
	rpDesc.colorAttachments[0].loadOp = SFE::Render::AttachmentLoadOp::Clear;
	rpDesc.colorAttachments[0].storeOp = SFE::Render::AttachmentStoreOp::Store;
	rpDesc.colorAttachments[0].format = SFE::Render::TextureFormat::RGBA16F;
	mRenderPass = own(rhi->createRenderPass(rpDesc));
	// Drawing up, the depth at the picture's size beside it.
	rpDesc.hasDepthStencil = true;
	rpDesc.depthAttachment.loadOp = SFE::Render::AttachmentLoadOp::DontCare;
	rpDesc.depthAttachment.storeOp = SFE::Render::AttachmentStoreOp::Store;
	rpDesc.depthAttachment.format = SFE::Render::TextureFormat::DEPTH_COMPONENT32;
	mUpRenderPass = own(rhi->createRenderPass(rpDesc));

	SFE::Render::DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(0, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(1, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(2, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(3, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(4, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(15, SFE::Render::DescriptorType::UniformBufferDynamic, SFE::Render::ShaderStage::Fragment);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	// One set per frame slot: what it binds alternates with the slot, and writing a set the previous
	// frame still binds costs a copy of it.
	for (uint32_t i = 0; i < (std::max)(1u, rhi->framesInFlight()); ++i) {
		mSets.push_back(own(rhi->allocateDescriptorSet(mLayout)));
	}

	SFE::Render::GraphicsPipelineDesc pipelineDesc;
	pipelineDesc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(SFE::Vertex2D)), SFE::Render::VertexInputRate::PerVertex);
	pipelineDesc.layout.attributes.emplace_back(0, 0, SFE::Render::VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(SFE::Vertex2D, position)), false);
	pipelineDesc.layout.attributes.emplace_back(1, 0, SFE::Render::VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(SFE::Vertex2D, texCoords)), false);
	pipelineDesc.topology = SFE::Render::PrimitiveTopology::Triangles;
	pipelineDesc.cullMode = SFE::Render::CullMode::None;
	pipelineDesc.depthStencilState.depthTest = false;
	pipelineDesc.depthStencilState.depthWrite = false;
	pipelineDesc.renderPass = mRenderPass;
	pipelineDesc.descriptorSetLayouts = { mLayout };
	pipelineDesc.shaders.vertex = keep(mShaders, rhi->loadShader(SFE::Render::ShaderStage::Vertex, "shaders/deferred_shading.vs"));
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(SFE::Render::ShaderStage::Fragment, "shaders/taa.fs"));
	mPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));
	// Drawing up: every pixel of the picture gets the depth of the render's pixel it is drawn from.
	pipelineDesc.renderPass = mUpRenderPass;
	pipelineDesc.depthStencilState.depthTest = true;
	pipelineDesc.depthStencilState.depthWrite = true;
	pipelineDesc.depthStencilState.depthCompareOp = SFE::Render::CompareOp::Always;
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(SFE::Render::ShaderStage::Fragment, "shaders/taa.fs?SFE_TAA_UP"));
	mUpPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));
	resize(renderDataHandle);
}

void TAAPass::resize(SystemsModule::RenderData& renderDataHandle) {
	// At the resolved picture's size: the render's, or the window's where the resolve draws it up.
	for (int i = 0; i < 2; ++i) {
		SFE::Render::screenTarget(*renderDataHandle.resources, name() + (i == 0 ? ".history0" : ".history1"), mHistory[i], mFbo[i],
			mRenderPass, SFE::Render::TextureFormat::RGBA16F, 1, true);
	}
	for (auto& fbo : mUpFbo) {
		fbo.reset();
	}
	mDepth.reset();
	if (drawsUp() && mUpRenderPass) {
		SFE::Render::TargetDesc depthDesc;
		depthDesc.format = SFE::Render::TextureFormat::DEPTH_COMPONENT32;
		depthDesc.usage = SFE::Render::TextureUsage::DepthStencilAttachment | SFE::Render::TextureUsage::Sampled;
		depthDesc.post = true;
		mDepth = renderDataHandle.resources->target(name() + ".depth", depthDesc);
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		for (int i = 0; i < 2; ++i) {
			if (!mDepth || !mHistory[i]) {
				break;
			}
			SFE::Render::FramebufferDesc fb;
			fb.width = static_cast<uint32_t>((std::max)(1, screen.postW));
			fb.height = static_cast<uint32_t>((std::max)(1, screen.postH));
			fb.renderPass = mUpRenderPass;
			fb.colorAttachments = { { mHistory[i].get() } };
			fb.depthStencilAttachment = { .texture = mDepth.get() };
			mUpFbo[i] = own(Engine::instance()->rhi()->createFramebuffer(fb));
		}
	}
	// What it held was a picture of another size.
	mHasHistory = false;
}

void TAAPass::render(SystemsModule::RenderData& renderDataHandle, SFE::Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;

	auto* rhi = Engine::instance()->rhi();
	const DescriptorSetHandle mSet = mSets[rhi->frameInFlight() % mSets.size()];
	auto& frame = renderDataHandle.frame;
	const auto src = frame.texture(SFE::Render::FrameId::Final);
	const auto pos = frame.texture(SFE::Render::FrameId::SceneDepth);
	const auto velocity = frame.texture(SFE::Render::FrameId::GBufferVelocity);
	// The pictures start again (a hold of the animation clock): nothing kept from before.
	if (SFE::Clocks::restarting()) {
		mHasHistory = false;
	}
	const bool up = drawsUp() && mUpPipeline && mDepth && mUpFbo[mWrite];
	const auto gbufferDepth = frame.texture(SFE::Render::FrameId::GBufferDepth);
	if (!src || !pos || !velocity || !mPipeline || (up && !gbufferDepth)) {
		return;
	}

	// Both unjittered. The shader needs the pair, not just the previous one: differencing them
	// gives a true motion vector, so a still camera samples the history at the pixel centre
	// instead of at this frame's jitter offset, which would feed the jitter back into it.
	mParams.prevPV = renderDataHandle.prevPV;
	mParams.curPV = renderDataHandle.current.PV;
	// The sky's: by the camera's turn alone, both frames' projections by their turns with no place in them. Inverted
	// with the eye's place in it, a thousand metres from the world's middle, the floats' rounding moved the sky's history
	// another way by up to half a pixel each frame the eye moved: the clouds trembled as one walked.
	{
		auto turned = renderDataHandle.current.view;
		turned[3][0] = turned[3][1] = turned[3][2] = 0.f;
		const Math::Mat4 turnNow = renderDataHandle.current.projection * turned;
		mParams.skyBefore = (mHasTurn ? mTurnBefore : turnNow) * Math::inverse(turnNow);
		mTurnBefore = turnNow;
		mHasTurn = true;
	}
	mParams.blend = renderDataHandle.graphics.taaBlend;
	mParams.reset = mHasHistory ? 0 : 1;
	mParams.jitterX = renderDataHandle.taaJitterX;
	mParams.jitterY = renderDataHandle.taaJitterY;
	{
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		mParams.resX = screen.renderW > 0 ? static_cast<float>(screen.renderW) : 1.f;
		mParams.resY = screen.renderH > 0 ? static_cast<float>(screen.renderH) : 1.f;
	}
	const auto params = rhi->allocTransient(mParams);

	const int hist = 1 - mWrite;
	std::vector<SFE::Render::WriteDescriptor> writes;
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 0;
		w.images.push_back({ src, mLinear });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 1;
		w.images.push_back({ mHistory[hist], mLinear });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 2;
		// Always nearest: world position must never be filtered. Across a depth discontinuity a
		// linear tap blends foreground and background into a point that exists nowhere, which
		// reprojects far off and pins the current weight high on exactly the silhouette pixels
		// that need the history most.
		w.images.push_back({ pos, mNearest });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 3;
		// Nearest for the same reason as the position: a filtered velocity across a silhouette points nowhere.
		w.images.push_back({ velocity, mNearest });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 4;
		// The g-buffer's own depth, for the depth at the picture's size drawing up; bound all the same otherwise.
		w.images.push_back({ gbufferDepth ? gbufferDepth : pos, mNearest });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 15;
		w.buffers.push_back({ params.buffer, 0, sizeof(Params) });
		writes.push_back(std::move(w));
	}
	rhi->updateDescriptorSets(writes);

	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	SFE::Render::RenderPassBeginInfo beginInfo;
	beginInfo.framebuffer = up ? mUpFbo[mWrite] : mFbo[mWrite];
	beginInfo.renderPass = up ? mUpRenderPass : mRenderPass;
	beginInfo.width = screen.postW;
	beginInfo.height = screen.postH;
	const auto pipeline = up ? mUpPipeline.get() : mPipeline.get();
	rhi->cmdBeginRenderPass(cmd, beginInfo);
	rhi->cmdBindPipeline(cmd, pipeline);
	rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &mSet, 1, &params.offset, 1);
	SFE::Render::Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);

	frame.set(SFE::Render::FrameId::Final, { .texture = mHistory[mWrite], .sampler = mLinear, .framebuffer = mFbo[mWrite] });
	if (up) {
		// From here on the picture is the larger one: what is drawn over it is tested against its depth, and placed by the
		// camera without the jitter (the resolve took it out), the screen lane its size.
		frame.set(SFE::Render::FrameId::GBufferDepth, { .texture = mDepth, .sampler = mNearest });
		if (renderDataHandle.cameraMatricesPostUBO) {
			renderDataHandle.cameraMatricesUBO = renderDataHandle.cameraMatricesPostUBO;
		}
	}
	mWrite = hist;
	mHasHistory = true;
}
