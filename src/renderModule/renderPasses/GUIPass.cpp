#include "GUIPass.h"

#include "core/Engine.h"
#include "core/WorldState.h"
#include "mathModule/Utils.h"
#include "renderModule/FrameBlackboard.h"
#include "systemsModule/systems/RenderSystem.h"
#include "windowsModule/Window.h"

#include <vector>

namespace SFE::Render::RenderPasses {
	namespace {
		// What the application's systems put on the screen: they went with the world.
		const WorldState kOfTheWorld = WorldState::by([] { GUIPass::registry.clear(); });
	}

	GUIPass::~GUIPass() {}

	void GUIPass::init(SystemsModule::RenderData&) {
		auto* rhi = Engine::instance()->rhi();

		RenderPassDesc rpd;
		rpd.colorAttachmentCount = 1;
		rpd.colorAttachments[0].loadOp = AttachmentLoadOp::Load;
		rpd.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
		rpd.colorAttachments[0].format = TextureFormat::RGBA8;
		mRenderPass = own(rhi->createRenderPass(rpd));

		DescriptorSetLayoutDesc texLayoutDesc;
		texLayoutDesc.bindings.emplace_back(1, DescriptorType::UniformBuffer, ShaderStage::Vertex | ShaderStage::Fragment);
		mTexSetLayout = own(rhi->createDescriptorSetLayout(texLayoutDesc));
		mTexSet = own(rhi->allocateDescriptorSet(mTexSetLayout));

		BufferDesc drawDataUBODesc;
		drawDataUBODesc.size = sizeof(Math::Mat4);
		drawDataUBODesc.usage = BufferUsage::Uniform;
		drawDataUBODesc.cpuAccess = CpuAccess::Write;
		drawDataUBODesc.debugName = "GUI projection";
		const auto proj = Math::orthoRH_NO(0.0f, static_cast<float>(Engine::instance()->getWindow()->getScreenData().width), 0.f, static_cast<float>(Engine::instance()->getWindow()->getScreenData().height), -1.f, 1.f);
		drawDataUBO = own(rhi->createBuffer(drawDataUBODesc, &proj));

		rhi->updateDescriptorSets({
			{
				.set = mTexSet,
				.binding = 1,
				
				.buffers = {{drawDataUBO}}
			}
			});

		GraphicsPipelineDesc pipelineDesc;
		pipelineDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/2dshader.vs"));
		pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/2dshader.fs"));
		pipelineDesc.topology = PrimitiveTopology::Triangles;
		pipelineDesc.cullMode = CullMode::None;
		pipelineDesc.blend = { true, BlendFactor::SrcAlpha, BlendFactor::OneMinusSrcAlpha };
		pipelineDesc.depthStencilState = { false, false };
		pipelineDesc.renderPass = mRenderPass;
		pipelineDesc.descriptorSetLayouts = { mTexSetLayout };
		pipelineDesc.pushConstantSize = static_cast<uint32_t>(sizeof(Math::Vec4));
		pipelineDesc.pushConstantStages = ShaderStage::Fragment;
		pipelineDesc.layout.bindings.push_back(VertexBindingDesc{ 0, sizeof(Math::Vec2), VertexInputRate::PerVertex });
		pipelineDesc.layout.attributes.push_back(VertexAttributeDesc{
			.location = 0,
			.binding = 0,
			.format = VertexFormat::Float2,
			.offset = 0,
			.normalized = false
			});
		pipeline = own(rhi->createGraphicsPipeline(pipelineDesc));
	}

	void GUIPass::gather(SystemsModule::RenderData&) {
		mVertices.clear();
		mColors.clear();
		mTexts.clear();
		if (registry.getAllEntities().empty()) {
			return;
		}

		constexpr uint32_t kMaxQuads = 1000;
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		const float semiW = screen.width * 0.5f;
		const float semiH = screen.height * 0.5f;
		for (auto [entId, position, color, textComp] : registry.view<PosComponent, ColorComponent, TextComponent>()) {
			if (textComp) {
				continue;
			}
			if (mColors.size() >= kMaxQuads) {
				break;
			}

			auto pos = position->pos;
			pos.x += -position->pivot.x * position->size.x;

			pos.y = screen.height - pos.y;
			pos.y -= position->size.y;
			pos.y += position->pivot.y * position->size.y;

			const float startX = (pos.x - semiW) / semiW;
			const float startY = (pos.y - semiH) / semiH;
			const float endX = (pos.x + position->size.x - semiW) / semiW;
			const float endY = (pos.y + position->size.y - semiH) / semiH;

			mVertices.push_back({ startX, endY });
			mVertices.push_back({ startX, startY });
			mVertices.push_back({ endX, startY });
			mVertices.push_back({ startX, endY });
			mVertices.push_back({ endX, startY });
			mVertices.push_back({ endX, endY });
			mColors.push_back(color->color);
		}

		for (auto [entId, textComp, fontComp, position, color] : registry.view<TextComponent, FontComponent, PosComponent, ColorComponent>()) {
			mTexts.push_back({ textComp->text,
				{ position->pos.x + -position->pivot.x * position->size.x, position->pos.y + (1.f - position->pivot.y) * position->size.y },
				textComp->scale, color->color, fontComp->font });
		}
	}

	void GUIPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
		if (mColors.empty() && mTexts.empty()) {
			return;
		}

		auto* rhi = Engine::instance()->rhi();
		const auto fb = renderDataHandle.frame.framebuffer(FrameId::Final);
		if (!fb || !mRenderPass) {
			return;
		}

		TransientAllocation vbo;
		if (!mVertices.empty()) {
			vbo = rhi->allocTransient(mVertices.size() * sizeof(Math::Vec2));
			std::memcpy(vbo.data, mVertices.data(), mVertices.size() * sizeof(Math::Vec2));
		}

		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		RenderPassBeginInfo rpBeginInfo;
		rpBeginInfo.renderPass = mRenderPass;
		rpBeginInfo.framebuffer = fb;
		rpBeginInfo.width = screen.postW;
		rpBeginInfo.height = screen.postH;
		rhi->cmdBeginRenderPass(cmd, rpBeginInfo);

		if (!mColors.empty() && vbo) {
			rhi->cmdBindPipeline(cmd, pipeline);
			rhi->cmdBindVertexBuffer(cmd, 0, vbo.buffer, vbo.offset);
			const DescriptorSetHandle texSet = mTexSet;
			rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &texSet, 1);
			for (uint32_t i = 0; i < static_cast<uint32_t>(mColors.size()); ++i) {
				rhi->cmdPushConstants(cmd, pipeline, ShaderStage::Fragment, &mColors[i], sizeof(Math::Vec4));
				rhi->cmdDraw(cmd, 6, 1, i * 6, 0);
			}
		}

		for (const auto& text : mTexts) {
			TextRenderer::instance()->renderText(cmd, text.text, text.at.x, text.at.y, text.scale, text.color, text.font);
		}

		rhi->cmdEndRenderPass(cmd);
	}
}
