#include "RhiTestFixture.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <random>
#include <span>

// The rules every backend keeps where they once differed, each pinned by a draw, a dispatch or a refusal said aloud:
// a set and a binding name a descriptor; the push constants take no set's binding; vertex and index buffers are bound
// by binding number whatever pipeline is bound, before or after; an indexed indirect draw takes indices from the index
// buffer's start; a pipeline, a set or a framebuffer that is not live is refused aloud and what depends on it dropped;
// a draw or a dispatch with no pipeline of its kind is dropped aloud; graphics and compute keep their own pipeline and
// sets; a sampler's filter is read by parts; an attachment
// not cared about passes validation; a buffer mapped for writing holds what was written once it is unmapped; and all
// of it together in long lists of draws in any order.
namespace SFE::Render::Tests {
	namespace {
		constexpr int kSide = 4;
		constexpr float k255(const int byteValue) { return static_cast<float>(byteValue) / 255.f; }

		const RhiVec4 kClear{ 1.f, 0.f, 1.f, 1.f };
		const Rgba kClearTexel{ 255, 0, 255, 255 };

		TextureHandle target(RenderHardwareInterface& rhi, const TextureFormat format = TextureFormat::RGBA8, const uint32_t mips = 1,
			const uint32_t side = kSide)
		{
			TextureDesc desc;
			desc.width = side;
			desc.height = side;
			desc.depth = 1;
			desc.arrayLayers = 1;
			desc.mipLevels = mips;
			desc.dimension = TextureDimension::Tex2D;
			desc.format = format;
			desc.usage = (isDepthFormat(format) ? TextureUsage::DepthStencilAttachment : TextureUsage::ColorAttachment) | TextureUsage::Sampled
				| TextureUsage::TransferSrc | TextureUsage::TransferDst;
			return rhi.createTexture(desc);
		}

		RenderPassHandle pass(RenderHardwareInterface& rhi, const bool depth = false, const AttachmentLoadOp load = AttachmentLoadOp::Clear,
			const AttachmentStoreOp store = AttachmentStoreOp::Store)
		{
			RenderPassDesc desc;
			desc.colorAttachmentCount = 1;
			desc.colorAttachments[0].loadOp = load;
			desc.colorAttachments[0].storeOp = store;
			desc.colorAttachments[0].format = TextureFormat::RGBA8;
			desc.colorAttachments[0].clearColor = kClear;
			desc.hasDepthStencil = depth;
			desc.depthAttachment.loadOp = AttachmentLoadOp::Clear;
			desc.depthAttachment.storeOp = AttachmentStoreOp::Store;
			desc.depthAttachment.format = TextureFormat::DEPTH_COMPONENT32;
			desc.depthAttachment.clearDepth = 1.f;
			desc.depthAttachment.clipZeroToOne = true;
			return rhi.createRenderPass(desc);
		}

		FramebufferHandle framebuffer(RenderHardwareInterface& rhi, const RenderPassHandle renderPass, const TextureHandle colour,
			const TextureHandle depth = {}, const uint32_t mip = 0, const uint32_t side = kSide)
		{
			FramebufferDesc desc;
			desc.width = side;
			desc.height = side;
			desc.layers = 1;
			desc.renderPass = renderPass;
			FramebufferAttachmentDesc attachment;
			attachment.texture = colour;
			attachment.mipLevel = mip;
			attachment.layer = UINT32_MAX;
			desc.colorAttachments = { attachment };
			if (depth) {
				FramebufferAttachmentDesc depthAttachment;
				depthAttachment.texture = depth;
				depthAttachment.layer = UINT32_MAX;
				desc.depthStencilAttachment = depthAttachment;
			}
			return rhi.createFramebuffer(desc);
		}

		DescriptorSetLayoutHandle layout(RenderHardwareInterface& rhi, std::initializer_list<DescriptorSetLayoutBinding> bindings) {
			DescriptorSetLayoutDesc desc;
			desc.bindings = bindings;
			return rhi.createDescriptorSetLayout(desc);
		}

		BufferHandle uniform(RenderHardwareInterface& rhi, const RhiVec4& value) {
			BufferDesc desc;
			desc.size = sizeof(RhiVec4);
			desc.usage = BufferUsage::Uniform;
			desc.cpuAccess = CpuAccess::Write;
			desc.debugName = "rhi_test_rules_uniform";
			return rhi.createBuffer(desc, &value);
		}

		DescriptorSetHandle setOf(RenderHardwareInterface& rhi, const DescriptorSetLayoutHandle setLayout, const uint32_t binding,
			const BufferHandle buffer)
		{
			const auto set = rhi.allocateDescriptorSet(setLayout);
			WriteDescriptor write{};
			write.set = set;
			write.binding = binding;
			write.buffers.push_back({ buffer, 0, 0 });
			rhi.updateDescriptorSets({ write });
			return set;
		}

		GraphicsPipelineDesc pipelineDesc(RenderHardwareInterface& rhi, const RenderPassHandle renderPass, const char* vertex,
			const char* fragment, std::vector<DescriptorSetLayoutHandle> layouts)
		{
			GraphicsPipelineDesc desc;
			desc.renderPass = renderPass;
			desc.topology = PrimitiveTopology::Triangles;
			desc.cullMode = CullMode::None;
			desc.frontFace = FrontFace::CounterClockWise;
			desc.fillMode = PolygonFillMode::Fill;
			desc.depthStencilState = { false, false, CompareOp::Always };
			desc.blend = { false };
			desc.descriptorSetLayouts = std::move(layouts);
			desc.shaders.vertex = rhi.loadShader(ShaderStage::Vertex, vertex);
			desc.shaders.fragment = rhi.loadShader(ShaderStage::Fragment, fragment);
			return desc;
		}

		PipelineHandle fullscreen(RenderHardwareInterface& rhi, const RenderPassHandle renderPass, const char* fragment,
			std::vector<DescriptorSetLayoutHandle> layouts, const uint32_t pushSize = 0)
		{
			auto desc = pipelineDesc(rhi, renderPass, "shaders/rhi_test_fullscreen.vs", fragment, std::move(layouts));
			desc.pushConstantSize = pushSize;
			return rhi.createGraphicsPipeline(desc);
		}

		// Two floats of position and four of colour a vertex, at `binding`: rhi_test_vertex.vs.
		PipelineHandle vertexPipeline(RenderHardwareInterface& rhi, const RenderPassHandle renderPass, const uint32_t binding) {
			auto desc = pipelineDesc(rhi, renderPass, "shaders/rhi_test_vertex.vs", "shaders/rhi_test_vertex.fs", {});
			desc.layout.bindings.push_back({ binding, static_cast<uint32_t>(6 * sizeof(float)), VertexInputRate::PerVertex });
			desc.layout.attributes.push_back({ 0, binding, VertexFormat::Float2, 0 });
			desc.layout.attributes.push_back({ 1, binding, VertexFormat::Float4, static_cast<uint32_t>(2 * sizeof(float)) });
			return rhi.createGraphicsPipeline(desc);
		}

		// A triangle over the whole target in `colour`, as rhi_test_vertex.vs reads it.
		void fullTriangle(std::vector<float>& into, const RhiVec4& colour) {
			const float corners[3][2] = { { -1.f, -1.f }, { 3.f, -1.f }, { -1.f, 3.f } };
			for (const auto& corner : corners) {
				into.insert(into.end(), { corner[0], corner[1], colour.x, colour.y, colour.z, colour.w });
			}
		}

		BufferHandle buffer(RenderHardwareInterface& rhi, const BufferUsage usage, const void* data, const size_t size) {
			BufferDesc desc;
			desc.size = size;
			desc.usage = usage;
			desc.cpuAccess = CpuAccess::Write;
			desc.debugName = "rhi_test_rules_buffer";
			return rhi.createBuffer(desc, data);
		}

		// One list, recorded by `record`, sent and waited for.
		template <typename Record>
		void frame(RenderHardwareInterface& rhi, Record&& record) {
			rhi.beginFrame();
			const auto cmd = rhi.beginCommandList(CommandListType::Graphics);
			record(cmd);
			rhi.endCommandList(cmd);
			rhi.submit(cmd);
			rhi.present();
			rhi.waitIdle();
		}

		void begin(RenderHardwareInterface& rhi, const CommandListHandle cmd, const RenderPassHandle renderPass, const FramebufferHandle fb,
			const int side = kSide)
		{
			RenderPassBeginInfo info;
			info.renderPass = renderPass;
			info.framebuffer = fb;
			info.width = side;
			info.height = side;
			rhi.cmdBeginRenderPass(cmd, info);
		}

		std::vector<uint8_t> read(RenderHardwareInterface& rhi, const TextureHandle texture) {
			std::vector<uint8_t> pixels;
			int w = 0;
			int h = 0;
			if (!rhi.readbackTexture(texture, pixels, w, h, 0, ReadbackRows::Texture) || w != kSide || h != kSide) {
				return {};
			}
			return pixels;
		}

		// Every texel of `texture` is `expected`.
		void expectAll(RenderHardwareInterface& rhi, const TextureHandle texture, const Rgba& expected, const std::string& what) {
			const auto pixels = read(rhi, texture);
			ASSERT_EQ(pixels.size(), static_cast<size_t>(kSide) * kSide * 4u) << what << ": readback refused";
			for (size_t i = 0; i < pixels.size(); i += 4) {
				const Rgba texel{ pixels[i], pixels[i + 1], pixels[i + 2], pixels[i + 3] };
				ASSERT_EQ(texel, expected) << what << " (texel " << i / 4 << ")";
			}
		}

		bool said(const char* part) {
			auto& capture = rhiLogCapture();
			std::lock_guard lock(capture.mutex);
			return std::any_of(capture.messages.begin(), capture.messages.end(),
				[part](const auto& message) { return message.second.find(part) != std::string::npos; });
		}

		void forget() {
			auto& capture = rhiLogCapture();
			std::lock_guard lock(capture.mutex);
			capture.messages.clear();
		}
	}

	// Two sets whose blocks share a binding number reach their own buffers: a set and a binding name a descriptor on every
	// backend, OpenGL's units laid out by the pipeline's sets rather than by the binding number alone.
	TEST_P(RhiBackendTest, SetsWithTheSameBindingNumberReachTheirOwnBuffers) {
		const auto colour = target(rhi());
		const auto renderPass = pass(rhi());
		const auto fb = framebuffer(rhi(), renderPass, colour);
		const auto zeroLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto oneLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto zeroBuffer = uniform(rhi(), { k255(10), k255(20), 0.f, 0.f });
		const auto oneBuffer = uniform(rhi(), { k255(30), k255(40), 0.f, 0.f });
		const auto zero = setOf(rhi(), zeroLayout, 0, zeroBuffer);
		const auto one = setOf(rhi(), oneLayout, 0, oneBuffer);
		const auto pipeline = fullscreen(rhi(), renderPass, "shaders/rhi_test_same_bindings.fs", { zeroLayout, oneLayout });
		ASSERT_TRUE(pipeline);

		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, fb);
			rhi().cmdBindPipeline(cmd, pipeline);
			const DescriptorSetHandle sets[] = { zero, one };
			rhi().cmdBindDescriptorSets(cmd, pipeline, 0, sets, 2);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		expectAll(rhi(), colour, { 10, 20, 30, 40 }, "set 0 and set 1, both at binding 0");
	}

	// The sets a draw reads are read by its own pipeline's layout, and only those it has: a set bound for the pipeline
	// before, past this one's sets, takes nothing of it. OpenGL once put such a set on the units again at the next draw,
	// by the other pipeline's layout, over this one's (in the game a shadow map's unit took another set's sampler, and
	// the buffers others' -- the GPU hung).
	TEST_P(RhiBackendTest, ASetBoundForThePipelineBeforeTakesNothingOfTheNextOne) {
		const auto colour = target(rhi());
		const auto renderPass = pass(rhi());
		const auto fb = framebuffer(rhi(), renderPass, colour);
		const auto zeroLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto oneLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto pairLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment },
			{ 1, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto zeroBuffer = uniform(rhi(), { k255(10), k255(20), 0.f, 0.f });
		const auto oneBuffer = uniform(rhi(), { k255(30), k255(40), 0.f, 0.f });
		const auto firstBuffer = uniform(rhi(), { k255(90), k255(100), 0.f, 0.f });
		const auto secondBuffer = uniform(rhi(), { k255(110), k255(120), 0.f, 0.f });
		const auto zero = setOf(rhi(), zeroLayout, 0, zeroBuffer);
		const auto one = setOf(rhi(), oneLayout, 0, oneBuffer);
		const auto pair = rhi().allocateDescriptorSet(pairLayout);
		{
			WriteDescriptor first{};
			first.set = pair;
			first.binding = 0;
			first.buffers.push_back({ firstBuffer, 0, 0 });
			WriteDescriptor second{};
			second.set = pair;
			second.binding = 1;
			second.buffers.push_back({ secondBuffer, 0, 0 });
			rhi().updateDescriptorSets({ first, second });
		}
		const auto twoSets = fullscreen(rhi(), renderPass, "shaders/rhi_test_same_bindings.fs", { zeroLayout, oneLayout });
		const auto oneSet = fullscreen(rhi(), renderPass, "shaders/rhi_test_one_set_two_blocks.fs", { pairLayout });
		ASSERT_TRUE(twoSets);
		ASSERT_TRUE(oneSet);
		const auto second = target(rhi());
		const auto secondFb = framebuffer(rhi(), renderPass, second);
		// A dispatch between the two: OpenGL's units then held the compute sets, and every graphics set went on again.
		const auto computeLayout = layout(rhi(), { { 0, DescriptorType::StorageBuffer, ShaderStage::Compute } });
		BufferDesc storageDesc;
		storageDesc.size = 16 * sizeof(uint32_t);
		storageDesc.usage = BufferUsage::Storage;
		storageDesc.cpuAccess = CpuAccess::None;
		const auto storage = rhi().createBuffer(storageDesc);
		const auto computeSet = rhi().allocateDescriptorSet(computeLayout);
		{
			WriteDescriptor write{};
			write.set = computeSet;
			write.binding = 0;
			write.buffers.push_back({ storage, 0, 0 });
			rhi().updateDescriptorSets({ write });
		}
		ComputePipelineDesc computeDesc;
		computeDesc.compute = rhi().loadShader(ShaderStage::Compute, "shaders/rhi_test_compute.cs");
		computeDesc.descriptorSetLayouts = { computeLayout };
		const auto computePipeline = rhi().createComputePipeline(computeDesc);
		ASSERT_TRUE(computePipeline);

		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, fb);
			rhi().cmdBindPipeline(cmd, twoSets);
			const DescriptorSetHandle sets[] = { zero, one };
			rhi().cmdBindDescriptorSets(cmd, twoSets, 0, sets, 2);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
			rhi().cmdBindPipeline(cmd, computePipeline);
			rhi().cmdBindDescriptorSets(cmd, computePipeline, 0, &computeSet, 1);
			rhi().cmdDispatch(cmd, 4, 1, 1);
			begin(rhi(), cmd, renderPass, secondFb);
			rhi().cmdBindPipeline(cmd, oneSet);
			rhi().cmdBindDescriptorSets(cmd, oneSet, 0, &pair, 1);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		expectAll(rhi(), colour, { 10, 20, 30, 40 }, "the pipeline of two sets");
		expectAll(rhi(), second, { 90, 100, 110, 120 }, "the pipeline of one set, after the one of two");
	}

	// A descriptor at binding 15 and the push constants are apart: the push block takes no binding of any set's.
	TEST_P(RhiBackendTest, ADescriptorAtBindingFifteenAndThePushConstantsAreApart) {
		const auto colour = target(rhi());
		const auto renderPass = pass(rhi());
		const auto fb = framebuffer(rhi(), renderPass, colour);
		const auto setLayout = layout(rhi(), { { 15, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto block = uniform(rhi(), { k255(50), k255(60), 0.f, 0.f });
		const auto set = setOf(rhi(), setLayout, 15, block);
		const auto pipeline = fullscreen(rhi(), renderPass, "shaders/rhi_test_binding_fifteen.fs", { setLayout }, sizeof(RhiVec4));
		ASSERT_TRUE(pipeline);

		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, fb);
			rhi().cmdBindPipeline(cmd, pipeline);
			rhi().cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1);
			const RhiVec4 push{ k255(70), k255(80), 0.f, 0.f };
			rhi().cmdPushConstants(cmd, pipeline, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		expectAll(rhi(), colour, { 50, 60, 70, 80 }, "the block at binding 15 and the push block");
	}

	// A vertex buffer is bound at its binding number, before the pipeline, and stays bound across pipelines and passes:
	// the second pipeline's draw takes the same buffer with nothing bound again.
	TEST_P(RhiBackendTest, AVertexBufferBoundBeforeThePipelineStaysAcrossPipelines) {
		const auto first = target(rhi());
		const auto second = target(rhi());
		const auto renderPass = pass(rhi());
		const auto firstFb = framebuffer(rhi(), renderPass, first);
		const auto secondFb = framebuffer(rhi(), renderPass, second);
		std::vector<float> vertices;
		fullTriangle(vertices, { k255(11), k255(22), k255(33), 1.f });
		fullTriangle(vertices, { k255(44), k255(55), k255(66), 1.f });
		const auto vertexBuffer = buffer(rhi(), BufferUsage::Vertex, vertices.data(), vertices.size() * sizeof(float));
		const auto firstPipeline = vertexPipeline(rhi(), renderPass, 1);
		const auto secondPipeline = vertexPipeline(rhi(), renderPass, 1);
		ASSERT_TRUE(firstPipeline && secondPipeline);

		frame(rhi(), [&](const CommandListHandle cmd) {
			rhi().cmdBindVertexBuffer(cmd, 1, vertexBuffer, 0);
			begin(rhi(), cmd, renderPass, firstFb);
			rhi().cmdBindPipeline(cmd, firstPipeline);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
			begin(rhi(), cmd, renderPass, secondFb);
			rhi().cmdBindPipeline(cmd, secondPipeline);
			rhi().cmdDraw(cmd, 3, 1, 3, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		expectAll(rhi(), first, { 11, 22, 33, 255 }, "the first pipeline, the buffer bound before it");
		expectAll(rhi(), second, { 44, 55, 66, 255 }, "the second pipeline, the buffer bound before the first");
	}

	// An indexed indirect draw takes indices from the index buffer's start on every backend: bound at an offset, the
	// draw is refused aloud and nothing is drawn; bound at 0, it draws.
	TEST_P(RhiBackendTest, AnIndexedIndirectDrawWithTheIndexBufferAtAnOffsetIsRefusedAloud) {
		const auto drawn = target(rhi());
		const auto refused = target(rhi());
		const auto renderPass = pass(rhi());
		const auto drawnFb = framebuffer(rhi(), renderPass, drawn);
		const auto refusedFb = framebuffer(rhi(), renderPass, refused);
		std::vector<float> vertices;
		fullTriangle(vertices, { k255(90), k255(100), k255(110), 1.f });
		const auto vertexBuffer = buffer(rhi(), BufferUsage::Vertex, vertices.data(), vertices.size() * sizeof(float));
		const uint16_t indices[] = { 0, 1, 2, 0, 1, 2 };
		const auto indexBuffer = buffer(rhi(), BufferUsage::Index, indices, sizeof(indices));
		const uint32_t args[5] = { 3, 1, 0, 0, 0 };
		const auto indirect = buffer(rhi(), BufferUsage::Indirect | BufferUsage::Storage, args, sizeof(args));
		const auto pipeline = vertexPipeline(rhi(), renderPass, 0);
		ASSERT_TRUE(pipeline);

		const auto drawAt = [&](const FramebufferHandle fb, const uint32_t indexOffset) {
			frame(rhi(), [&](const CommandListHandle cmd) {
				begin(rhi(), cmd, renderPass, fb);
				rhi().cmdBindPipeline(cmd, pipeline);
				rhi().cmdBindVertexBuffer(cmd, 0, vertexBuffer, 0);
				rhi().cmdBindIndexBuffer(cmd, indexBuffer, IndexType::Uint16, indexOffset);
				rhi().cmdDrawIndexedIndirect(cmd, indirect, 0, 1, 20);
				rhi().cmdEndRenderPass(cmd);
			});
		};
		drawAt(drawnFb, 0);
		expectAll(rhi(), drawn, { 90, 100, 110, 255 }, "the index buffer at 0");
		EXPECT_FALSE(said("index buffer bound at offset"));
		drawAt(refusedFb, 6);
		EXPECT_TRUE(said("index buffer bound at offset")) << "the draw with the index buffer at an offset was not refused aloud";
		expectAll(rhi(), refused, kClearTexel, "the index buffer at an offset: nothing drawn");
	}

	// A pipeline that is not live, bound, is refused aloud and leaves none: the draw after it is dropped, never drawn with
	// the pipeline bound before it.
	TEST_P(RhiBackendTest, ABoundPipelineThatIsNotLiveDropsTheDrawsAfterIt) {
		const auto colour = target(rhi());
		const auto renderPass = pass(rhi());
		const auto fb = framebuffer(rhi(), renderPass, colour);
		std::vector<float> vertices;
		fullTriangle(vertices, { k255(1), k255(2), k255(3), 1.f });
		const auto vertexBuffer = buffer(rhi(), BufferUsage::Vertex, vertices.data(), vertices.size() * sizeof(float));
		const auto live = vertexPipeline(rhi(), renderPass, 0);
		const auto gone = vertexPipeline(rhi(), renderPass, 0);
		ASSERT_TRUE(live && gone);
		rhi().destroyGraphicsPipeline(gone);

		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, fb);
			rhi().cmdBindVertexBuffer(cmd, 0, vertexBuffer, 0);
			rhi().cmdBindPipeline(cmd, live);
			rhi().cmdBindPipeline(cmd, gone);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		EXPECT_TRUE(said("pipeline is not live")) << "the pipeline let go of was bound in silence";
		expectAll(rhi(), colour, kClearTexel, "a draw after a pipeline that is not live");
	}

	// A draw with no pipeline bound, and a dispatch with no compute pipeline, are dropped aloud.
	TEST_P(RhiBackendTest, ADrawOrADispatchWithNoPipelineOfItsKindIsDroppedAloud) {
		const auto colour = target(rhi());
		const auto renderPass = pass(rhi());
		const auto fb = framebuffer(rhi(), renderPass, colour);
		std::vector<float> vertices;
		fullTriangle(vertices, { k255(5), k255(6), k255(7), 1.f });
		const auto vertexBuffer = buffer(rhi(), BufferUsage::Vertex, vertices.data(), vertices.size() * sizeof(float));
		const auto pipeline = vertexPipeline(rhi(), renderPass, 0);
		ASSERT_TRUE(pipeline);

		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, fb);
			rhi().cmdBindVertexBuffer(cmd, 0, vertexBuffer, 0);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		EXPECT_TRUE(said("no live graphics pipeline")) << "a draw with no pipeline was not dropped aloud";
		expectAll(rhi(), colour, kClearTexel, "a draw with no pipeline");

		frame(rhi(), [&](const CommandListHandle cmd) {
			rhi().cmdBindPipeline(cmd, pipeline);
			rhi().cmdDispatch(cmd, 1, 1, 1);
		});
		EXPECT_TRUE(said("no live compute pipeline")) << "a dispatch with only a graphics pipeline bound was not dropped aloud";
	}

	// A set that is not live refuses the whole bind aloud: none of its sets bound, what was bound before kept.
	TEST_P(RhiBackendTest, ASetThatIsNotLiveRefusesTheWholeBind) {
		const auto colour = target(rhi());
		const auto renderPass = pass(rhi());
		const auto fb = framebuffer(rhi(), renderPass, colour);
		const auto zeroLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto oneLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto keptZero = setOf(rhi(), zeroLayout, 0, uniform(rhi(), { k255(12), k255(13), 0.f, 0.f }));
		const auto keptOne = setOf(rhi(), oneLayout, 0, uniform(rhi(), { k255(14), k255(15), 0.f, 0.f }));
		const auto newZero = setOf(rhi(), zeroLayout, 0, uniform(rhi(), { k255(200), k255(201), 0.f, 0.f }));
		const auto gone = setOf(rhi(), oneLayout, 0, uniform(rhi(), { k255(202), k255(203), 0.f, 0.f }));
		rhi().freeDescriptorSet(gone);
		const auto pipeline = fullscreen(rhi(), renderPass, "shaders/rhi_test_same_bindings.fs", { zeroLayout, oneLayout });
		ASSERT_TRUE(pipeline);

		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, fb);
			rhi().cmdBindPipeline(cmd, pipeline);
			const DescriptorSetHandle kept[] = { keptZero, keptOne };
			rhi().cmdBindDescriptorSets(cmd, pipeline, 0, kept, 2);
			const DescriptorSetHandle refused[] = { newZero, gone };
			rhi().cmdBindDescriptorSets(cmd, pipeline, 0, refused, 2);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		EXPECT_TRUE(said("is not live; nothing bound")) << "a bind with a set let go of was not refused aloud";
		expectAll(rhi(), colour, { 12, 13, 14, 15 }, "the sets bound before the refused bind");
	}

	// Graphics and compute keep their own pipeline and sets: a dispatch between two passes leaves the graphics pipeline
	// and set bound, and the second pass draws with them, nothing bound again.
	TEST_P(RhiBackendTest, ADispatchBetweenPassesLeavesTheGraphicsPipelineAndSets) {
		const auto first = target(rhi());
		const auto second = target(rhi());
		const auto renderPass = pass(rhi());
		const auto firstFb = framebuffer(rhi(), renderPass, first);
		const auto secondFb = framebuffer(rhi(), renderPass, second);
		const auto drawLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto drawSet = setOf(rhi(), drawLayout, 0, uniform(rhi(), { k255(21), k255(42), k255(63), 1.f }));
		const auto drawPipeline = fullscreen(rhi(), renderPass, "shaders/rhi_test_uniform.fs", { drawLayout });
		ASSERT_TRUE(drawPipeline);

		const auto computeLayout = layout(rhi(), { { 0, DescriptorType::StorageBuffer, ShaderStage::Compute } });
		BufferDesc storageDesc;
		storageDesc.size = 16 * sizeof(uint32_t);
		storageDesc.usage = BufferUsage::Storage;
		storageDesc.cpuAccess = CpuAccess::None;
		const auto storage = rhi().createBuffer(storageDesc);
		const auto computeSet = rhi().allocateDescriptorSet(computeLayout);
		WriteDescriptor write{};
		write.set = computeSet;
		write.binding = 0;
		write.buffers.push_back({ storage, 0, 0 });
		rhi().updateDescriptorSets({ write });
		ComputePipelineDesc computeDesc;
		computeDesc.compute = rhi().loadShader(ShaderStage::Compute, "shaders/rhi_test_compute.cs");
		computeDesc.descriptorSetLayouts = { computeLayout };
		const auto computePipeline = rhi().createComputePipeline(computeDesc);
		ASSERT_TRUE(computePipeline);

		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, firstFb);
			rhi().cmdBindPipeline(cmd, drawPipeline);
			rhi().cmdBindDescriptorSets(cmd, drawPipeline, 0, &drawSet, 1);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
			rhi().cmdBindPipeline(cmd, computePipeline);
			rhi().cmdBindDescriptorSets(cmd, computePipeline, 0, &computeSet, 1);
			rhi().cmdDispatch(cmd, 4, 1, 1);
			begin(rhi(), cmd, renderPass, secondFb);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		expectAll(rhi(), first, { 21, 42, 63, 255 }, "the draw before the dispatch");
		expectAll(rhi(), second, { 21, 42, 63, 255 }, "the draw after the dispatch, nothing bound again");
	}

	// A sampler's filter is read by parts on every backend: each filter that names a mip mode reads the level asked, one
	// that names none reads level 0 alone.
	TEST_P(RhiBackendTest, EveryMipFilterReadsTheLevelAskedAndNoneReadsLevelZero) {
		constexpr uint32_t kBig = 8;
		const auto texture = target(rhi(), TextureFormat::RGBA8, 2, kBig);
		ASSERT_TRUE(texture);
		const auto clearPass = pass(rhi());
		const RhiVec4 levelColour[2] = { { k255(250), 0.f, 0.f, 1.f }, { 0.f, 0.f, k255(240), 1.f } };
		for (uint32_t level = 0; level < 2; ++level) {
			const auto fb = framebuffer(rhi(), clearPass, texture, {}, level, kBig >> level);
			ASSERT_TRUE(fb);
			frame(rhi(), [&](const CommandListHandle cmd) {
				RenderPassBeginInfo info;
				info.renderPass = clearPass;
				info.framebuffer = fb;
				info.overrideClearColors = std::span<const RhiVec4>(&levelColour[level], 1);
				rhi().cmdBeginRenderPass(cmd, info);
				rhi().cmdEndRenderPass(cmd);
			});
			rhi().destroyFramebuffer(fb);
		}

		const auto colour = target(rhi());
		const auto renderPass = pass(rhi());
		const auto fb = framebuffer(rhi(), renderPass, colour);
		const auto setLayout = layout(rhi(), { { 0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment },
			{ 1, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto at = uniform(rhi(), { 0.5f, 0.5f, 1.f, 0.f }); // the middle, level 1
		const auto pipeline = fullscreen(rhi(), renderPass, "shaders/rhi_test_sampler_lod.fs", { setLayout });
		ASSERT_TRUE(pipeline);

		const struct {
			FilterMode filter;
			Rgba expected;
		} cases[] = {
			{ FilterMode::NearestMipmapNearest, { 0, 0, 240, 255 } },
			{ FilterMode::LinearMipmapNearest, { 0, 0, 240, 255 } },
			{ FilterMode::NearestMipmapLinear, { 0, 0, 240, 255 } },
			{ FilterMode::LinearMipmapLinear, { 0, 0, 240, 255 } },
			{ FilterMode::Nearest, { 250, 0, 0, 255 } },
			{ FilterMode::Linear, { 250, 0, 0, 255 } },
		};
		for (const auto& c : cases) {
			SamplerDesc samplerDesc;
			samplerDesc.minFilter = c.filter;
			samplerDesc.magFilter = filterLinear(c.filter) ? FilterMode::Linear : FilterMode::Nearest;
			const auto sampler = rhi().createSampler(samplerDesc);
			const auto set = rhi().allocateDescriptorSet(setLayout);
			WriteDescriptor image{};
			image.set = set;
			image.binding = 0;
			image.images.push_back({ texture, sampler });
			WriteDescriptor block{};
			block.set = set;
			block.binding = 1;
			block.buffers.push_back({ at, 0, 0 });
			rhi().updateDescriptorSets({ image, block });
			frame(rhi(), [&](const CommandListHandle cmd) {
				begin(rhi(), cmd, renderPass, fb);
				rhi().cmdBindPipeline(cmd, pipeline);
				rhi().cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1);
				rhi().cmdDraw(cmd, 3, 1, 0, 0);
				rhi().cmdEndRenderPass(cmd);
			});
			ASSERT_NO_FATAL_FAILURE(expectAll(rhi(), colour, c.expected, "filter " + std::to_string(static_cast<int>(c.filter)) + " at level 1"));
			rhi().freeDescriptorSet(set);
			rhi().destroySampler(sampler);
		}
	}

	// Attachments a pass does not care about pass validation on every backend, and what the pass draws over all of its
	// area still lands.
	TEST_P(RhiBackendTest, AttachmentsNotCaredAboutPassValidation) {
		const auto colour = target(rhi());
		const auto dropped = target(rhi());
		const auto notLoaded = pass(rhi(), false, AttachmentLoadOp::DontCare, AttachmentStoreOp::Store);
		const auto notKept = pass(rhi(), false, AttachmentLoadOp::Clear, AttachmentStoreOp::DontCare);
		const auto colourFb = framebuffer(rhi(), notLoaded, colour);
		const auto droppedFb = framebuffer(rhi(), notKept, dropped);
		const auto drawLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto drawSet = setOf(rhi(), drawLayout, 0, uniform(rhi(), { k255(77), k255(88), k255(99), 1.f }));
		const auto loadPipeline = fullscreen(rhi(), notLoaded, "shaders/rhi_test_uniform.fs", { drawLayout });
		const auto keepPipeline = fullscreen(rhi(), notKept, "shaders/rhi_test_uniform.fs", { drawLayout });
		ASSERT_TRUE(loadPipeline && keepPipeline);

		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, notLoaded, colourFb);
			rhi().cmdBindPipeline(cmd, loadPipeline);
			rhi().cmdBindDescriptorSets(cmd, loadPipeline, 0, &drawSet, 1);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
			begin(rhi(), cmd, notKept, droppedFb);
			rhi().cmdBindPipeline(cmd, keepPipeline);
			rhi().cmdBindDescriptorSets(cmd, keepPipeline, 0, &drawSet, 1);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		expectAll(rhi(), colour, { 77, 88, 99, 255 }, "a pass that does not load, drawn over whole");
	}

	// A buffer mapped for writing holds what was written once it is unmapped, as a draw reads it.
	TEST_P(RhiBackendTest, ABufferMappedForWritingHoldsWhatWasWritten) {
		const auto colour = target(rhi());
		const auto renderPass = pass(rhi());
		const auto fb = framebuffer(rhi(), renderPass, colour);
		const auto drawLayout = layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } });
		const auto block = uniform(rhi(), { 0.f, 0.f, 0.f, 0.f });
		const auto drawSet = setOf(rhi(), drawLayout, 0, block);
		const auto pipeline = fullscreen(rhi(), renderPass, "shaders/rhi_test_uniform.fs", { drawLayout });
		ASSERT_TRUE(pipeline);

		auto* mapped = rhi().mapBuffer(block, MapMode::Write);
		ASSERT_NE(mapped, nullptr) << "a buffer made for the CPU to write gave no mapping";
		const RhiVec4 written{ k255(31), k255(62), k255(93), 1.f };
		std::memcpy(mapped, &written, sizeof(written));
		rhi().unmapBuffer(block);

		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, fb);
			rhi().cmdBindPipeline(cmd, pipeline);
			rhi().cmdBindDescriptorSets(cmd, pipeline, 0, &drawSet, 1);
			rhi().cmdDraw(cmd, 3, 1, 0, 0);
			rhi().cmdEndRenderPass(cmd);
		});
		expectAll(rhi(), colour, { 31, 62, 93, 255 }, "what was written through the mapping");
	}

	// A framebuffer that is not live is refused aloud, by a pass and by a blit; a blit inside a pass is refused aloud.
	TEST_P(RhiBackendTest, FramebuffersThatAreNotLiveAndBlitsInsideAPassAreRefusedAloud) {
		const auto colour = target(rhi());
		const auto other = target(rhi());
		const auto renderPass = pass(rhi());
		const auto fb = framebuffer(rhi(), renderPass, colour);
		const auto otherFb = framebuffer(rhi(), renderPass, other);
		const auto gone = framebuffer(rhi(), renderPass, target(rhi()));
		ASSERT_TRUE(fb && otherFb && gone);
		rhi().destroyFramebuffer(gone);

		forget();
		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, gone);
			rhi().cmdEndRenderPass(cmd);
		});
		EXPECT_TRUE(said("cmdBeginRenderPass")) << "a pass into a framebuffer let go of was not refused aloud";

		forget();
		frame(rhi(), [&](const CommandListHandle cmd) { rhi().cmdBlit(cmd, fb, gone, BlitMask::Color, BlitFilter::Nearest); });
		EXPECT_TRUE(said("framebuffer is not live")) << "a blit into a framebuffer let go of was not refused aloud";

		forget();
		frame(rhi(), [&](const CommandListHandle cmd) {
			begin(rhi(), cmd, renderPass, fb);
			rhi().cmdBlit(cmd, otherFb, fb, BlitMask::Color, BlitFilter::Nearest);
			rhi().cmdEndRenderPass(cmd);
		});
		EXPECT_TRUE(said("inside a render pass")) << "a blit inside a pass was not refused aloud";
	}

	// The rules above together, in long lists of draws whose order a seeded generator picks: pipelines with sets, with
	// one set of two blocks, with a block at binding 15 and push constants, with vertex buffers and none; sets bound
	// before the pipeline or after it, with the pipeline named or none, all at once or from one set up, kept or bound
	// again; vertex buffers bound once and again; dispatches between passes. Each draw lands in a target of its own and
	// is read back against what a model of the rules says it reads: the sets a pipeline's layout shares with the one
	// they were bound by, from set 0 up, as every backend reads them. A rule one backend breaks only in some order --
	// OpenGL's sets of the pipeline before over the next one's after a dispatch -- shows here as one draw's colour.
	TEST_P(RhiBackendTest, LongListsOfDrawsInAnyOrderReadWhatTheRulesSay) {
		const auto renderPass = pass(rhi());

		// Layouts: 0 a block at 0 (set 0 of the two-set and the one-block pipelines), 1 a block at 0 (set 1 of the
		// two-set one), 2 two blocks at 0 and 1, 3 a block at 15.
		const DescriptorSetLayoutHandle layouts[4] = {
			layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } }),
			layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment } }),
			layout(rhi(), { { 0, DescriptorType::UniformBuffer, ShaderStage::Fragment },
				{ 1, DescriptorType::UniformBuffer, ShaderStage::Fragment } }),
			layout(rhi(), { { 15, DescriptorType::UniformBuffer, ShaderStage::Fragment } }),
		};
		// Three sets of each layout, each block with bytes of its own: r, g, r + 1, g + 1 (a second block r + 5, g + 5).
		constexpr int kSetsEach = 3;
		const auto bytesOf = [](const int layoutIndex, const int set) { return 10 + (layoutIndex * kSetsEach + set) * 8; };
		DescriptorSetHandle sets[4][kSetsEach];
		for (int l = 0; l < 4; ++l) {
			for (int s = 0; s < kSetsEach; ++s) {
				const int r = bytesOf(l, s);
				const auto block = uniform(rhi(), { k255(r), k255(r + 3), k255(r + 1), k255(r + 4) });
				if (l == 2) {
					const auto second = uniform(rhi(), { k255(r + 5), k255(r + 6), 0.f, 0.f });
					sets[l][s] = rhi().allocateDescriptorSet(layouts[l]);
					WriteDescriptor first{};
					first.set = sets[l][s];
					first.binding = 0;
					first.buffers.push_back({ block, 0, 0 });
					WriteDescriptor other{};
					other.set = sets[l][s];
					other.binding = 1;
					other.buffers.push_back({ second, 0, 0 });
					rhi().updateDescriptorSets({ first, other });
				}
				else {
					sets[l][s] = setOf(rhi(), layouts[l], l == 3 ? 15 : 0, block);
				}
			}
		}

		struct Pipe {
			PipelineHandle handle;
			std::vector<int> layouts; // by set number
			uint32_t push = 0;
			const char* name;
		};
		enum { TwoSets, OneBlock, Pair, Fifteen, Vertex, Pipes };
		constexpr uint32_t kVertexBinding = 1;
		const Pipe pipes[Pipes] = {
			{ fullscreen(rhi(), renderPass, "shaders/rhi_test_same_bindings.fs", { layouts[0], layouts[1] }), { 0, 1 }, 0, "two sets" },
			{ fullscreen(rhi(), renderPass, "shaders/rhi_test_uniform.fs", { layouts[0] }), { 0 }, 0, "one block" },
			{ fullscreen(rhi(), renderPass, "shaders/rhi_test_one_set_two_blocks.fs", { layouts[2] }), { 2 }, 0, "two blocks" },
			{ fullscreen(rhi(), renderPass, "shaders/rhi_test_binding_fifteen.fs", { layouts[3] }, sizeof(RhiVec4)), { 3 },
				static_cast<uint32_t>(sizeof(RhiVec4)), "binding 15 and push" },
			{ vertexPipeline(rhi(), renderPass, kVertexBinding), {}, 0, "vertex buffer" },
		};
		for (const auto& pipe : pipes) {
			ASSERT_TRUE(pipe.handle) << pipe.name;
		}
		const Rgba vertexColours[2] = { { 200, 40, 90, 255 }, { 60, 210, 150, 255 } };
		BufferHandle vertexBuffers[2];
		for (int v = 0; v < 2; ++v) {
			std::vector<float> vertices;
			const auto& c = vertexColours[v];
			fullTriangle(vertices, { k255(c.r), k255(c.g), k255(c.b), k255(c.a) });
			vertexBuffers[v] = buffer(rhi(), BufferUsage::Vertex, vertices.data(), vertices.size() * sizeof(float));
		}

		const auto computeLayout = layout(rhi(), { { 0, DescriptorType::StorageBuffer, ShaderStage::Compute } });
		BufferDesc storageDesc;
		storageDesc.size = 16 * sizeof(uint32_t);
		storageDesc.usage = BufferUsage::Storage;
		storageDesc.cpuAccess = CpuAccess::None;
		const auto storage = rhi().createBuffer(storageDesc);
		const auto computeSet = rhi().allocateDescriptorSet(computeLayout);
		{
			WriteDescriptor write{};
			write.set = computeSet;
			write.binding = 0;
			write.buffers.push_back({ storage, 0, 0 });
			rhi().updateDescriptorSets({ write });
		}
		ComputePipelineDesc computeDesc;
		computeDesc.compute = rhi().loadShader(ShaderStage::Compute, "shaders/rhi_test_compute.cs");
		computeDesc.descriptorSetLayouts = { computeLayout };
		const auto computePipeline = rhi().createComputePipeline(computeDesc);
		ASSERT_TRUE(computePipeline);

		// Two pipelines share a set number when their layouts agree from set 0 up to it and their push constants do.
		const auto shares = [&](const int a, const int b, const size_t number) {
			if (pipes[a].push != pipes[b].push || pipes[a].layouts.size() <= number || pipes[b].layouts.size() <= number) {
				return false;
			}
			for (size_t k = 0; k <= number; ++k) {
				if (pipes[a].layouts[k] != pipes[b].layouts[k]) {
					return false;
				}
			}
			return true;
		};

		constexpr int kDraws = 40;
		for (const uint32_t seed : { 1u, 7u, 1234u }) {
			std::mt19937 random(seed);
			const auto chance = [&](const int percent) { return static_cast<int>(random() % 100) < percent; };
			const auto pick = [&](const int count) { return static_cast<int>(random() % static_cast<uint32_t>(count)); };

			std::vector<TextureHandle> targets;
			std::vector<FramebufferHandle> fbs;
			for (int i = 0; i < kDraws; ++i) {
				targets.push_back(target(rhi()));
				fbs.push_back(framebuffer(rhi(), renderPass, targets.back()));
			}
			std::vector<Rgba> expected(kDraws);
			std::vector<std::string> steps(kDraws);

			frame(rhi(), [&](const CommandListHandle cmd) {
				struct Bound { int set = -1; int by = -1; }; // which set of its layout, bound with which pipeline's layout
				std::array<Bound, 2> bound{};
				int current = -1;      // the graphics pipeline bound
				bool lastGraphics = false; // the pipeline bound last is a graphics one: sets with none named go to it
				int vertexBound = 0;
				rhi().cmdBindVertexBuffer(cmd, kVertexBinding, vertexBuffers[0], 0);

				const auto valid = [&](const int pipe, const size_t number) {
					return bound[number].set >= 0 && shares(bound[number].by, pipe, number);
				};
				const auto bindSets = [&](const int pipe, std::string& said) {
					const auto& needs = pipes[pipe].layouts;
					size_t first = needs.size();
					for (size_t m = 0; m < needs.size(); ++m) {
						if (!valid(pipe, m) || chance(20)) {
							first = m;
							break;
						}
					}
					if (first == needs.size()) {
						said += " sets kept;";
						return;
					}
					DescriptorSetHandle handles[2];
					for (size_t m = first; m < needs.size(); ++m) {
						const int set = valid(pipe, m) && !chance(50) ? bound[m].set : pick(kSetsEach);
						handles[m - first] = sets[needs[m]][set];
						bound[m] = { set, pipe };
					}
					// Sets past them stay only where this layout shares them.
					for (size_t m = needs.size(); m < bound.size(); ++m) {
						if (bound[m].set >= 0 && !shares(bound[m].by, pipe, m)) {
							bound[m] = {};
						}
					}
					const bool unnamed = current == pipe && lastGraphics && chance(40);
					rhi().cmdBindDescriptorSets(cmd, unnamed ? PipelineHandle{} : pipes[pipe].handle, static_cast<uint32_t>(first),
						handles, static_cast<uint32_t>(needs.size() - first));
					said += " sets from " + std::to_string(first) + (unnamed ? " with no pipeline named;" : ";");
				};

				for (int i = 0; i < kDraws; ++i) {
					std::string& said = steps[i];
					if (chance(25)) {
						rhi().cmdBindPipeline(cmd, computePipeline);
						rhi().cmdBindDescriptorSets(cmd, chance(50) ? PipelineHandle{} : computePipeline, 0, &computeSet, 1);
						rhi().cmdDispatch(cmd, 4, 1, 1);
						lastGraphics = false;
						said += " dispatch;";
					}
					const int pipe = chance(30) && current >= 0 ? current : pick(Pipes);
					const bool setsFirst = !pipes[pipe].layouts.empty() && pipe != current && chance(30);
					if (setsFirst) {
						bindSets(pipe, said);
					}
					if (pipe != current || chance(15)) {
						rhi().cmdBindPipeline(cmd, pipes[pipe].handle);
						current = pipe;
						lastGraphics = true;
						said += std::string(" pipeline ") + pipes[pipe].name + ";";
					}
					if (!setsFirst && !pipes[pipe].layouts.empty()) {
						bindSets(pipe, said);
					}
					if (pipe == Vertex && chance(30)) {
						vertexBound = pick(2);
						rhi().cmdBindVertexBuffer(cmd, kVertexBinding, vertexBuffers[vertexBound], 0);
						said += " vertex buffer " + std::to_string(vertexBound) + ";";
					}
					const uint8_t pushR = static_cast<uint8_t>(100 + pick(100));
					const uint8_t pushG = static_cast<uint8_t>(100 + pick(100));
					begin(rhi(), cmd, renderPass, fbs[i]);
					if (pipe == Fifteen) {
						const RhiVec4 push{ k255(pushR), k255(pushG), 0.f, 0.f };
						rhi().cmdPushConstants(cmd, pipes[pipe].handle, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
					}
					rhi().cmdDraw(cmd, 3, 1, 0, 0);
					rhi().cmdEndRenderPass(cmd);
					said += std::string(" draw ") + pipes[pipe].name;

					const auto r = [&](const size_t number) { return bytesOf(pipes[pipe].layouts[number], bound[number].set); };
					const auto byte = [](const int value) { return static_cast<uint8_t>(value); };
					switch (pipe) {
					case TwoSets: expected[i] = { byte(r(0)), byte(r(0) + 3), byte(r(1)), byte(r(1) + 3) }; break;
					case OneBlock: expected[i] = { byte(r(0)), byte(r(0) + 3), byte(r(0) + 1), byte(r(0) + 4) }; break;
					case Pair: expected[i] = { byte(r(0)), byte(r(0) + 3), byte(r(0) + 5), byte(r(0) + 6) }; break;
					case Fifteen: expected[i] = { byte(r(0)), byte(r(0) + 3), pushR, pushG }; break;
					default: expected[i] = vertexColours[vertexBound]; break;
					}
				}
			});

			for (int i = 0; i < kDraws; ++i) {
				std::string history;
				for (int j = (std::max)(0, i - 3); j <= i; ++j) {
					history += "\n  " + std::to_string(j) + ":" + steps[j];
				}
				ASSERT_NO_FATAL_FAILURE(expectAll(rhi(), targets[i], expected[i],
					"seed " + std::to_string(seed) + ", draw " + std::to_string(i) + ", after:" + history));
			}
			for (int i = 0; i < kDraws; ++i) {
				rhi().destroyFramebuffer(fbs[i]);
				rhi().destroyTexture(targets[i]);
			}
		}
	}
}
