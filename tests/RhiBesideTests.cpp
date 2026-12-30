#include "RhiTestFixture.h"

// Work beside the drawing (cmdFork, cmdJoin): dispatches of a list on the device's compute queue while the list goes on
// drawing. Every expectation here holds on every backend: where there is no such queue the work is recorded in its place.
namespace SFE::Render::Tests {
	namespace {
		constexpr uint32_t kCount = 16;           // what is written: four groups of four, rhi_test_compute.cs
		constexpr uint8_t kRed = 64;              // what the picture read beside the drawing is cleared to
		constexpr uint32_t made(const uint32_t i) { return 0xA5A50000u | (1000u + i * 7u); } // rhi_test_compute.cs's

		bool logged(const RhiLogLevel level, const std::string_view text) {
			auto& capture = rhiLogCapture();
			std::lock_guard lock(capture.mutex);
			return std::any_of(capture.messages.begin(), capture.messages.end(), [&](const auto& message) {
				return message.first == level && message.second.find(text) != std::string::npos;
			});
		}

		// A frame's work and what it is made of: a picture cleared and numbers dispatched before the fork; two dispatches
		// beside the drawing, one of what the other wrote, both of the picture; meanwhile the numbers drawn into a row; past
		// the join what the forked list wrote drawn into rows of their own.
		struct Work {
			RenderHardwareInterface& rhi;
			TextureHandle picture, image;
			std::vector<TextureHandle> rows; // the numbers, what the second dispatch wrote, the image it stored
			std::vector<FramebufferHandle> targets;
			RenderPassHandle clearing, row;
			FramebufferHandle pictureTarget;
			BufferHandle numbers, once, twice;
			SamplerHandle sampler;
			DescriptorSetLayoutHandle numbersLayout, besideLayout, imageLayout;
			PipelineHandle writing, adding, drawing, drawingImage;
			DescriptorSetHandle numbersSet, onceSet, twiceSet, twiceDrawn, imageDrawn;

			TextureHandle texture(const uint32_t width, const TextureUsage usage, const char* name) const {
				TextureDesc desc;
				desc.width = width;
				desc.height = 1;
				desc.dimension = TextureDimension::Tex2D;
				desc.format = TextureFormat::RGBA8;
				desc.usage = usage;
				desc.debugName = name;
				return rhi.createTexture(desc);
			}
			RenderPassHandle pass(const Math::Vec4& clear) const {
				RenderPassDesc desc;
				desc.colorAttachmentCount = 1;
				desc.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
				desc.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
				desc.colorAttachments[0].format = TextureFormat::RGBA8;
				desc.colorAttachments[0].clearColor = clear;
				return rhi.createRenderPass(desc);
			}
			FramebufferHandle target(const TextureHandle texture, const RenderPassHandle pass, const uint32_t width) const {
				FramebufferDesc desc;
				desc.width = width;
				desc.height = 1;
				desc.layers = 1;
				desc.renderPass = pass;
				FramebufferAttachmentDesc att;
				att.texture = texture;
				att.layer = UINT32_MAX;
				desc.colorAttachments = { att };
				return rhi.createFramebuffer(desc);
			}
			BufferHandle buffer(const char* name) const {
				const std::vector<uint32_t> nothing(kCount, 0u);
				BufferDesc desc;
				desc.size = nothing.size() * sizeof(uint32_t);
				desc.usage = BufferUsage::Storage;
				desc.debugName = name;
				return rhi.createBuffer(desc, nothing.data());
			}
			PipelineHandle compute(const DescriptorSetLayoutHandle layout, const char* shader) const {
				ComputePipelineDesc desc;
				desc.compute = rhi.loadShader(ShaderStage::Compute, shader);
				desc.descriptorSetLayouts = { layout };
				return rhi.createComputePipeline(desc);
			}
			PipelineHandle drawn(const DescriptorSetLayoutHandle layout, const char* shader) const {
				GraphicsPipelineDesc desc;
				desc.renderPass = row;
				desc.topology = PrimitiveTopology::Triangles;
				desc.cullMode = CullMode::None;
				desc.depthStencilState = { false, false, CompareOp::Always };
				desc.blend = { false };
				desc.descriptorSetLayouts = { layout };
				desc.shaders.vertex = rhi.loadShader(ShaderStage::Vertex, "shaders/rhi_test_fullscreen.vs");
				desc.shaders.fragment = rhi.loadShader(ShaderStage::Fragment, shader);
				return rhi.createGraphicsPipeline(desc);
			}
			DescriptorSetHandle set(const DescriptorSetLayoutHandle layout, const BufferHandle first, const BufferHandle second = {}) const {
				const auto made = rhi.allocateDescriptorSet(layout);
				std::vector<WriteDescriptor> writes(1);
				writes[0].set = made;
				writes[0].binding = 0;
				writes[0].buffers.push_back({ first, 0, 0 });
				if (second) {
					writes.resize(4);
					for (uint32_t i = 1; i < 4; ++i) {
						writes[i].set = made;
						writes[i].binding = i;
					}
					writes[1].buffers.push_back({ second, 0, 0 });
					writes[2].images.push_back({ picture, sampler });
					writes[3].images.push_back({ .texture = image, .mipLevel = 0 });
				}
				rhi.updateDescriptorSets(writes);
				return made;
			}

			explicit Work(RenderHardwareInterface& on, const TextureUsage pictureToo = TextureUsage::Beside) : rhi(on) {
				picture = texture(4, TextureUsage::ColorAttachment | TextureUsage::Sampled | TextureUsage::TransferSrc | pictureToo, "rhi_test_beside_picture");
				image = texture(kCount, TextureUsage::Sampled | TextureUsage::Storage, "rhi_test_beside_image");
				clearing = pass({ static_cast<float>(kRed) / 255.f, 0.f, 0.f, 1.f });
				row = pass({ 0.f, 0.f, 0.f, 0.f });
				pictureTarget = target(picture, clearing, 4);
				for (int i = 0; i < 3; ++i) {
					rows.push_back(texture(kCount, TextureUsage::ColorAttachment | TextureUsage::Sampled | TextureUsage::TransferSrc, "rhi_test_beside_row"));
					targets.push_back(target(rows.back(), row, kCount));
				}
				numbers = buffer("rhi_test_beside_numbers");
				once = buffer("rhi_test_beside_once");
				twice = buffer("rhi_test_beside_twice");
				SamplerDesc nearest;
				nearest.minFilter = nearest.magFilter = FilterMode::Nearest;
				sampler = rhi.createSampler(nearest);
				DescriptorSetLayoutDesc layout;
				layout.bindings.push_back({ 0, DescriptorType::StorageBuffer, ShaderStage::Compute | ShaderStage::Fragment });
				numbersLayout = rhi.createDescriptorSetLayout(layout);
				layout.bindings.push_back({ 1, DescriptorType::StorageBuffer, ShaderStage::Compute });
				layout.bindings.push_back({ 2, DescriptorType::CombinedImageSampler, ShaderStage::Compute });
				layout.bindings.push_back({ 3, DescriptorType::StorageImage, ShaderStage::Compute });
				besideLayout = rhi.createDescriptorSetLayout(layout);
				layout.bindings = { { 0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment } };
				imageLayout = rhi.createDescriptorSetLayout(layout);
				writing = compute(numbersLayout, "shaders/rhi_test_compute.cs");
				adding = compute(besideLayout, "shaders/rhi_test_beside.cs");
				drawing = drawn(numbersLayout, "shaders/rhi_test_compute_readback.fs");
				drawingImage = drawn(imageLayout, "shaders/rhi_test_beside_image.fs");
				numbersSet = set(numbersLayout, numbers);
				onceSet = set(besideLayout, numbers, once);
				twiceSet = set(besideLayout, once, twice);
				twiceDrawn = set(numbersLayout, twice);
				imageDrawn = rhi.allocateDescriptorSet(imageLayout);
				WriteDescriptor write{};
				write.set = imageDrawn;
				write.binding = 0;
				write.images.push_back({ image, sampler });
				rhi.updateDescriptorSets({ write });
			}
			bool ready() const {
				return picture && image && clearing && row && pictureTarget && numbers && once && twice && sampler && writing && adding && drawing
					&& drawingImage && numbersSet && onceSet && twiceSet && twiceDrawn && imageDrawn;
			}
			~Work() {
				for (const auto each : { numbersSet, onceSet, twiceSet, twiceDrawn, imageDrawn }) {
					rhi.freeDescriptorSet(each);
				}
				for (const auto each : { writing, adding, drawing, drawingImage }) {
					rhi.destroyGraphicsPipeline(each);
				}
				for (const auto each : { numbersLayout, besideLayout, imageLayout }) {
					rhi.destroyDescriptorSetLayout(each);
				}
				for (const auto each : { numbers, once, twice }) {
					rhi.destroyBuffer(each);
				}
				rhi.destroySampler(sampler);
				targets.push_back(pictureTarget);
				for (const auto each : targets) {
					rhi.destroyFramebuffer(each);
				}
				rhi.destroyRenderPass(clearing);
				rhi.destroyRenderPass(row);
				rows.insert(rows.end(), { picture, image });
				for (const auto each : rows) {
					rhi.destroyTexture(each);
				}
			}

			void between(const CommandListHandle cmd, const PipelineStage to) const {
				rhi.cmdPipelineBarrier(cmd, { PipelineStage::Compute, to, AccessMask::ShaderWrite, AccessMask::ShaderRead });
			}
			void dispatch(const CommandListHandle cmd, const PipelineHandle pipeline, const DescriptorSetHandle set) const {
				rhi.cmdBindPipeline(cmd, pipeline);
				rhi.cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1);
				rhi.cmdDispatch(cmd, kCount / 4);
			}
			void begin(const CommandListHandle cmd, const RenderPassHandle pass, const FramebufferHandle target, const uint32_t width) const {
				RenderPassBeginInfo info;
				info.renderPass = pass;
				info.framebuffer = target;
				info.width = static_cast<int>(width);
				info.height = 1;
				rhi.cmdBeginRenderPass(cmd, info);
			}
			void draw(const CommandListHandle cmd, const size_t to, const PipelineHandle pipeline, const DescriptorSetHandle set) const {
				begin(cmd, row, targets[to], kCount);
				rhi.cmdBindPipeline(cmd, pipeline);
				rhi.cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1);
				rhi.cmdDraw(cmd, 3);
				rhi.cmdEndRenderPass(cmd);
			}
			void before(const CommandListHandle cmd) const {
				begin(cmd, clearing, pictureTarget, 4);
				rhi.cmdEndRenderPass(cmd);
				dispatch(cmd, writing, numbersSet);
				between(cmd, PipelineStage::Compute);
				between(cmd, PipelineStage::FragmentShader);
			}
			void beside(const CommandListHandle forked) const {
				dispatch(forked, adding, onceSet);
				between(forked, PipelineStage::Compute);
				dispatch(forked, adding, twiceSet);
				between(forked, PipelineStage::FragmentShader);
			}
			void after(const CommandListHandle cmd) const {
				draw(cmd, 1, drawing, twiceDrawn);
				draw(cmd, 2, drawingImage, imageDrawn);
			}
			// A frame of `forks` such works one after another, the last joined by the list's end when `left` open.
			void frame(const int forks = 1, const bool left = false) const {
				rhi.beginFrame();
				const auto cmd = rhi.beginCommandList(CommandListType::Graphics);
				for (int i = 0; i < forks; ++i) {
					before(cmd);
					const auto forked = rhi.cmdFork(cmd);
					beside(forked);
					draw(cmd, 0, drawing, numbersSet);
					if (!left || i + 1 < forks) {
						rhi.cmdJoin(cmd, forked);
						after(cmd);
					}
				}
				rhi.endCommandList(cmd);
				rhi.submit(cmd);
				rhi.present();
			}
			std::vector<uint32_t> read(const size_t which) const {
				rhi.waitIdle();
				std::vector<uint8_t> pixels;
				int w = 0, h = 0;
				std::vector<uint32_t> values;
				if (rhi.readbackTexture(rows[which], pixels, w, h) && w == static_cast<int>(kCount) && pixels.size() == size_t{ kCount } * 4) {
					for (size_t i = 0; i < pixels.size(); i += 4) {
						values.push_back(pixels[i] | (pixels[i + 1] << 8) | (pixels[i + 2] << 16) | (static_cast<uint32_t>(pixels[i + 3]) << 24));
					}
				}
				return values;
			}
			void check(const char* when) const {
				const auto drawnNumbers = read(0), added = read(1), stored = read(2);
				ASSERT_EQ(drawnNumbers.size(), kCount) << when;
				ASSERT_EQ(added.size(), kCount) << when;
				ASSERT_EQ(stored.size(), kCount) << when;
				for (uint32_t i = 0; i < kCount; ++i) {
					const uint32_t want = made(i) + 2u * kRed;
					EXPECT_EQ(drawnNumbers[i], made(i)) << when << ": drawn beside, " << i;
					EXPECT_EQ(added[i], want) << when << ": written beside the drawing, " << i;
					EXPECT_EQ(stored[i], (i + 1u) | (uint32_t{ kRed } << 8) | ((want & 0xFFu) << 16) | 0xFF000000u) << when << ": stored beside, " << i;
				}
			}
		};
	}

	TEST_P(RhiBackendTest, WorkBesideTheDrawingHasWhatWasBeforeItAndGivesWhatIsPastTheJoin) {
		Work work(rhi());
		ASSERT_TRUE(work.ready());
		// Frame after frame with none waited for: each slot's command buffers come round while others are in flight.
		for (int i = 0; i < 8; ++i) {
			work.frame();
		}
		work.check("a fork a frame");
		work.frame(3);
		work.check("three forks one after another");
	}

	TEST_P(RhiBackendTest, WorkLeftBesideTheDrawingIsDoneAsTheListEnds) {
		Work work(rhi());
		ASSERT_TRUE(work.ready());
		work.frame(1, true);
		// A list of its own reads what it wrote.
		rhi().beginFrame();
		const auto cmd = rhi().beginCommandList(CommandListType::Graphics);
		work.after(cmd);
		rhi().endCommandList(cmd);
		rhi().submit(cmd);
		rhi().present();
		work.check("joined by the list's end");
	}

	TEST_P(RhiBackendTest, WorkBesideTheDrawingIsForkedOneAtATimeAndTakesNoDrawing) {
		Work work(rhi());
		ASSERT_TRUE(work.ready());
		rhi().beginFrame();
		const auto cmd = rhi().beginCommandList(CommandListType::Graphics);
		work.before(cmd);
		const auto forked = rhi().cmdFork(cmd);
		EXPECT_EQ(forked.id != cmd.id, rhi().worksBeside());
		// A second: in its place.
		EXPECT_EQ(rhi().cmdFork(cmd).id, cmd.id);
		EXPECT_EQ(rhi().cmdFork(forked).id, forked.id);
		if (rhi().worksBeside()) {
			work.begin(forked, work.row, work.targets[1], kCount);
			EXPECT_TRUE(logged(RhiLogLevel::Error, "cmdBeginRenderPass")) << "a render pass beside the drawing was not refused";
			const TextureCopy copy{ .width = 1, .height = 1 };
			rhi().cmdCopyTexture(forked, work.picture, work.rows[1], &copy, 1);
			EXPECT_TRUE(logged(RhiLogLevel::Error, "cmdCopyTexture")) << "a copy of a texture beside the drawing was not refused";
		}
		work.beside(forked);
		work.draw(cmd, 0, work.drawing, work.numbersSet);
		rhi().cmdJoin(cmd, forked);
		work.after(cmd);
		rhi().endCommandList(cmd);
		rhi().submit(cmd);
		rhi().present();
		work.check("what it does not take dropped");
	}

	// A pass beside the drawing is timed as the others are, told apart, and is none of the frame's own.
	TEST_P(RhiBackendTest, MarksOfWorkBesideTheDrawingAreSpansOfTheirOwn) {
		Work work(rhi());
		ASSERT_TRUE(work.ready());
		for (int i = 0; i < 8; ++i) {
			rhi().beginFrame();
			const auto cmd = rhi().beginCommandList(CommandListType::Graphics);
			rhi().cmdGpuMark(cmd, nullptr, false);
			work.before(cmd);
			rhi().cmdGpuMark(cmd, "before", true);
			const auto forked = rhi().cmdFork(cmd);
			work.beside(forked);
			rhi().cmdGpuMark(forked, "beside", true);
			work.draw(cmd, 0, work.drawing, work.numbersSet);
			rhi().cmdGpuMark(cmd, "drawn", true);
			rhi().cmdJoin(cmd, forked);
			work.after(cmd);
			rhi().cmdGpuMark(cmd, "after", true);
			rhi().endCommandList(cmd);
			rhi().submit(cmd);
			rhi().present();
			rhi().waitIdle();
		}
		if (!rhi().timesGpu()) {
			return;
		}
		const auto spans = rhi().gpuSpans();
		const auto span = [&](const std::string_view label) {
			return std::find_if(spans.begin(), spans.end(), [&](const auto& each) { return each.label && label == each.label; });
		};
		for (const char* label : { "before", "beside", "drawn", "after" }) {
			ASSERT_NE(span(label), spans.end()) << label;
			EXPECT_GE(span(label)->ms, 0.0) << label;
			EXPECT_EQ(span(label)->beside, rhi().worksBeside() && std::string_view(label) == "beside") << label;
		}
		EXPECT_EQ(std::count_if(spans.begin(), spans.end(), [](const auto& each) { return each.label && std::string_view(each.label) == "beside"; }), 1);
	}

	// Vulkan shares an attachment between its queues only where it was asked to be: one that was not is said.
	TEST_P(RhiBackendTest, AnAttachmentNotMadeToBeReadBesideTheDrawingIsSaid) {
		Work work(rhi(), TextureUsage::None);
		ASSERT_TRUE(work.ready());
		if (GetParam() != GraphicsBackend::Vulkan || !rhi().worksBeside()) {
			GTEST_SKIP() << "nothing to share between queues";
		}
		rhi().beginFrame();
		const auto cmd = rhi().beginCommandList(CommandListType::Graphics);
		work.before(cmd);
		const auto forked = rhi().cmdFork(cmd);
		rhi().cmdBindPipeline(forked, work.adding);
		rhi().cmdBindDescriptorSets(forked, work.adding, 0, &work.onceSet, 1);
		rhi().cmdDispatch(forked, 1);
		EXPECT_TRUE(logged(RhiLogLevel::Error, "rhi_test_beside_picture"));
		rhi().cmdJoin(cmd, forked);
		rhi().endCommandList(cmd);
		// Never submitted: what it holds is what the backend has just refused.
	}
}
