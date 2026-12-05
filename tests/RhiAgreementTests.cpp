#include "RhiTestFixture.h"

#include <algorithm>
#include <optional>

// The rules every backend keeps the same way, each where the backends had their own: what a render pass covers
// (passViewport, passArea) and how cmdBlit moves one framebuffer's attachments into another's (blitKind). Read back
// with ReadbackRows::Texture, so a row here is a row of the texture as the pass and the blit address it.
namespace SFE::Render::Tests {
	namespace {
		constexpr uint32_t kSide = 8;

		TextureHandle ruleTexture(RenderHardwareInterface& rhi, const TextureFormat format, const uint32_t width, const uint32_t height,
			const TextureDimension dimension = TextureDimension::Tex2D, const uint32_t depth = 1, const uint32_t mips = 1,
			const uint32_t samples = 1, const void* data = nullptr)
		{
			TextureDesc desc;
			desc.width = width;
			desc.height = height;
			desc.depth = depth;
			desc.arrayLayers = depth;
			desc.mipLevels = mips;
			desc.sampleCount = samples;
			desc.dimension = dimension;
			desc.format = format;
			desc.usage = (isDepthFormat(format) ? TextureUsage::DepthStencilAttachment : TextureUsage::ColorAttachment)
				| TextureUsage::Sampled | TextureUsage::TransferSrc | TextureUsage::TransferDst;
			return rhi.createTexture(desc, data);
		}

		RenderPassHandle rulePass(RenderHardwareInterface& rhi, const uint32_t colours, const bool depth, const uint32_t samples = 1) {
			RenderPassDesc desc;
			desc.colorAttachmentCount = colours;
			for (uint32_t i = 0; i < colours; ++i) {
				desc.colorAttachments[i].loadOp = AttachmentLoadOp::Clear;
				desc.colorAttachments[i].storeOp = AttachmentStoreOp::Store;
				desc.colorAttachments[i].format = TextureFormat::RGBA8;
			}
			desc.hasDepthStencil = depth;
			desc.depthAttachment.loadOp = AttachmentLoadOp::Clear;
			desc.depthAttachment.storeOp = AttachmentStoreOp::Store;
			desc.depthAttachment.format = TextureFormat::DEPTH_COMPONENT32;
			desc.sampleCount = samples;
			return rhi.createRenderPass(desc);
		}

		FramebufferAttachmentDesc at(const TextureHandle texture, const uint32_t mip = 0, const uint32_t layer = 0) {
			FramebufferAttachmentDesc attachment;
			attachment.texture = texture;
			attachment.mipLevel = mip;
			attachment.layer = layer;
			return attachment;
		}

		FramebufferHandle ruleFramebuffer(RenderHardwareInterface& rhi, const RenderPassHandle pass, const uint32_t width, const uint32_t height,
			std::vector<FramebufferAttachmentDesc> colours, const std::optional<FramebufferAttachmentDesc> depth = std::nullopt)
		{
			FramebufferDesc desc;
			desc.width = width;
			desc.height = height;
			desc.layers = 1;
			desc.renderPass = pass;
			desc.colorAttachments = std::move(colours);
			desc.depthStencilAttachment = depth;
			return rhi.createFramebuffer(desc);
		}

		// One pass that only clears, over the area asked.
		void ruleClear(RenderHardwareInterface& rhi, const RenderPassHandle pass, const FramebufferHandle fb, const int x, const int y,
			const int width, const int height, const std::vector<RhiVec4>& colours, const float depth)
		{
			rhi.beginFrame();
			const auto cmd = rhi.beginCommandList(CommandListType::Graphics);
			RenderPassBeginInfo begin;
			begin.renderPass = pass;
			begin.framebuffer = fb;
			begin.x = x;
			begin.y = y;
			begin.width = width;
			begin.height = height;
			begin.overrideClearColors = colours.empty() ? nullptr : colours.data();
			begin.overrideClearDepth = &depth;
			rhi.cmdBeginRenderPass(cmd, begin);
			rhi.cmdEndRenderPass(cmd);
			rhi.endCommandList(cmd);
			rhi.submit(cmd);
			rhi.present();
			rhi.waitIdle();
		}

		void ruleBlit(RenderHardwareInterface& rhi, const FramebufferHandle src, const FramebufferHandle dst, const BlitMask mask,
			const BlitFilter filter)
		{
			rhi.beginFrame();
			const auto cmd = rhi.beginCommandList(CommandListType::Graphics);
			rhi.cmdBlit(cmd, src, dst, mask, filter);
			rhi.endCommandList(cmd);
			rhi.submit(cmd);
			rhi.present();
			rhi.waitIdle();
		}

		std::vector<uint8_t> ruleRead(RenderHardwareInterface& rhi, const TextureHandle texture, const uint32_t width, const uint32_t height,
			const uint32_t layer = 0)
		{
			std::vector<uint8_t> pixels;
			int w = 0;
			int h = 0;
			if (!rhi.readbackTexture(texture, pixels, w, h, layer, ReadbackRows::Texture) || w != static_cast<int>(width)
				|| h != static_cast<int>(height)) {
				return {};
			}
			return pixels;
		}

		Rgba texel(const std::vector<uint8_t>& pixels, const uint32_t width, const uint32_t col, const uint32_t row) {
			const size_t offset = (static_cast<size_t>(row) * width + col) * 4u;
			return offset + 3 < pixels.size() ? Rgba{ pixels[offset], pixels[offset + 1], pixels[offset + 2], pixels[offset + 3] } : Rgba{};
		}

		// A depth as readback gives it (depthToRgba8): 16 bits over R and G, B the high byte, A 255.
		Rgba depthTexel(const float depth) {
			const auto q = static_cast<uint32_t>(depth * 65535.f + 0.5f);
			return { static_cast<uint8_t>(q >> 8), static_cast<uint8_t>(q & 0xFF), static_cast<uint8_t>(q >> 8), 255 };
		}

		bool logged(const char* part) {
			auto& capture = rhiLogCapture();
			std::lock_guard lock(capture.mutex);
			return std::any_of(capture.messages.begin(), capture.messages.end(), [part](const auto& m) {
				return m.second.find(part) != std::string::npos;
			});
		}

		const RhiVec4 kRed{ 1.f, 0.f, 0.f, 1.f };
		const RhiVec4 kBlue{ 0.f, 0.f, 1.f, 1.f };
		const RhiVec4 kGreen{ 0.f, 1.f, 0.f, 1.f };
		const RhiVec4 kGrey{ 0.5f, 0.5f, 0.5f, 1.f };
		const Rgba kRedTexel{ 255, 0, 0, 255 };
		const Rgba kBlueTexel{ 0, 0, 255, 255 };
		const Rgba kGreenTexel{ 0, 255, 0, 255 };
	}

	// A pass covers from (x, y) the width and height it asks, one of 0 reaching the framebuffer's edge, and its clears
	// cover that alone, colour and depth. OpenGL took a 0 for the whole framebuffer from the origin and cleared the whole
	// attachment whatever the area; Vulkan and Direct3D took a 0 for one pixel; Direct3D 11 cleared a depth whole.
	TEST_P(RhiBackendTest, APassClearsItsAreaAloneAndOneOfNoSizeReachesTheEdge) {
		const auto colour = ruleTexture(rhi(), TextureFormat::RGBA8, kSide, kSide);
		const auto depth = ruleTexture(rhi(), TextureFormat::DEPTH_COMPONENT32, kSide, kSide);
		ASSERT_TRUE(colour);
		ASSERT_TRUE(depth);
		const auto pass = rulePass(rhi(), 1, true);
		ASSERT_TRUE(pass);
		const auto fb = ruleFramebuffer(rhi(), pass, kSide, kSide, { at(colour) }, at(depth));
		ASSERT_TRUE(fb);

		ruleClear(rhi(), pass, fb, 0, 0, 0, 0, { kRed }, 0.25f);   // the whole framebuffer
		ruleClear(rhi(), pass, fb, 2, 1, 3, 2, { kBlue }, 0.75f);  // columns 2..4, rows 1..2
		ruleClear(rhi(), pass, fb, 5, 5, 0, 0, { kGreen }, 0.5f);  // from (5, 5) to the edge

		const auto colours = ruleRead(rhi(), colour, kSide, kSide);
		const auto depths = ruleRead(rhi(), depth, kSide, kSide);
		ASSERT_FALSE(colours.empty());
		ASSERT_FALSE(depths.empty());
		for (uint32_t row = 0; row < kSide; ++row) {
			for (uint32_t col = 0; col < kSide; ++col) {
				const bool blue = col >= 2 && col <= 4 && row >= 1 && row <= 2;
				const bool green = col >= 5 && row >= 5;
				const Rgba expectedColour = green ? kGreenTexel : blue ? kBlueTexel : kRedTexel;
				const Rgba expectedDepth = depthTexel(green ? 0.5f : blue ? 0.75f : 0.25f);
				EXPECT_EQ(texel(colours, kSide, col, row), expectedColour) << "colour at column " << col << ", row " << row;
				EXPECT_EQ(texel(depths, kSide, col, row), expectedDepth) << "depth at column " << col << ", row " << row;
			}
		}

		rhi().destroyFramebuffer(fb);
		rhi().destroyRenderPass(pass);
		rhi().destroyTexture(depth);
		rhi().destroyTexture(colour);
	}

	// cmdBlit takes every colour attachment into the one at its index, each at the level and layer its framebuffer names.
	// Vulkan took the first attachment at level 0, layer 0 whatever was named; OpenGL read the first into every one.
	TEST_P(RhiBackendTest, CmdBlitCarriesEveryColourAttachmentAtItsLevelAndLayer) {
		constexpr uint32_t kHalf = kSide / 2;
		// Level 0 given grey: a blit of the wrong level reads grey, not what the pass cleared level 1 to.
		const std::vector<uint8_t> grey(static_cast<size_t>(kSide) * kSide * 4u, 128);
		const auto sourceLevels = ruleTexture(rhi(), TextureFormat::RGBA8, kSide, kSide, TextureDimension::Tex2D, 1, 2, 1, grey.data());
		const auto sourcePlain = ruleTexture(rhi(), TextureFormat::RGBA8, kHalf, kHalf);
		const auto destLayers = ruleTexture(rhi(), TextureFormat::RGBA8, kHalf, kHalf, TextureDimension::Array, 2);
		const auto destPlain = ruleTexture(rhi(), TextureFormat::RGBA8, kHalf, kHalf);
		ASSERT_TRUE(sourceLevels);
		ASSERT_TRUE(sourcePlain);
		ASSERT_TRUE(destLayers);
		ASSERT_TRUE(destPlain);
		const auto pass = rulePass(rhi(), 2, false);
		ASSERT_TRUE(pass);
		const auto sourceFb = ruleFramebuffer(rhi(), pass, kHalf, kHalf, { at(sourceLevels, 1), at(sourcePlain) });
		const auto destFb = ruleFramebuffer(rhi(), pass, kHalf, kHalf, { at(destLayers, 0, 1), at(destPlain) });
		ASSERT_TRUE(sourceFb);
		ASSERT_TRUE(destFb);

		ruleClear(rhi(), pass, sourceFb, 0, 0, 0, 0, { kRed, kBlue }, 1.f);
		ruleClear(rhi(), pass, destFb, 0, 0, 0, 0, { kGrey, kGrey }, 1.f);
		ruleBlit(rhi(), sourceFb, destFb, BlitMask::Color, BlitFilter::Nearest);

		const auto layer1 = ruleRead(rhi(), destLayers, kHalf, kHalf, 1);
		const auto layer0 = ruleRead(rhi(), destLayers, kHalf, kHalf, 0);
		const auto plain = ruleRead(rhi(), destPlain, kHalf, kHalf);
		ASSERT_FALSE(layer1.empty());
		ASSERT_FALSE(layer0.empty());
		ASSERT_FALSE(plain.empty());
		for (uint32_t row = 0; row < kHalf; ++row) {
			for (uint32_t col = 0; col < kHalf; ++col) {
				EXPECT_EQ(texel(layer1, kHalf, col, row), kRedTexel) << "attachment 0 (level 1 into layer 1) at " << col << ", " << row;
				EXPECT_EQ(texel(layer0, kHalf, col, row), (Rgba{ 0, 0, 0, 0 })) << "layer 0, not the blit's, at " << col << ", " << row;
				EXPECT_EQ(texel(plain, kHalf, col, row), kBlueTexel) << "attachment 1 at " << col << ", " << row;
			}
		}

		rhi().destroyFramebuffer(destFb);
		rhi().destroyFramebuffer(sourceFb);
		rhi().destroyRenderPass(pass);
		rhi().destroyTexture(destPlain);
		rhi().destroyTexture(destLayers);
		rhi().destroyTexture(sourcePlain);
		rhi().destroyTexture(sourceLevels);
	}

	// A multisampled colour into one sample of its size and format is resolved, and a depth scaled is taken by Nearest
	// whatever filter is asked. Vulkan blitted a multisampled image (which Vulkan forbids) and a depth by Linear (which
	// it forbids too); OpenGL refuses a Linear depth blit.
	TEST_P(RhiBackendTest, CmdBlitResolvesMultisampledColourAndScalesDepthByNearest) {
		constexpr uint32_t kHalf = kSide / 2;
		const auto msaa = ruleTexture(rhi(), TextureFormat::RGBA8, kSide, kSide, TextureDimension::Tex2D, 1, 1, 4);
		const auto single = ruleTexture(rhi(), TextureFormat::RGBA8, kSide, kSide);
		ASSERT_TRUE(msaa);
		ASSERT_TRUE(single);
		const auto msaaPass = rulePass(rhi(), 1, false, 4);
		const auto singlePass = rulePass(rhi(), 1, false);
		ASSERT_TRUE(msaaPass);
		ASSERT_TRUE(singlePass);
		const auto msaaFb = ruleFramebuffer(rhi(), msaaPass, kSide, kSide, { at(msaa) });
		const auto singleFb = ruleFramebuffer(rhi(), singlePass, kSide, kSide, { at(single) });
		ASSERT_TRUE(msaaFb);
		ASSERT_TRUE(singleFb);
		ruleClear(rhi(), msaaPass, msaaFb, 0, 0, 0, 0, { kBlue }, 1.f);
		ruleClear(rhi(), singlePass, singleFb, 0, 0, 0, 0, { kRed }, 1.f);
		ruleBlit(rhi(), msaaFb, singleFb, BlitMask::Color, BlitFilter::Nearest);
		const auto resolved = ruleRead(rhi(), single, kSide, kSide);
		ASSERT_FALSE(resolved.empty());
		for (uint32_t row = 0; row < kSide; ++row) {
			for (uint32_t col = 0; col < kSide; ++col) {
				EXPECT_EQ(texel(resolved, kSide, col, row), kBlueTexel) << "resolved at " << col << ", " << row;
			}
		}

		const auto bigColour = ruleTexture(rhi(), TextureFormat::RGBA8, kSide, kSide);
		const auto bigDepth = ruleTexture(rhi(), TextureFormat::DEPTH_COMPONENT32, kSide, kSide);
		const auto smallColour = ruleTexture(rhi(), TextureFormat::RGBA8, kHalf, kHalf);
		const auto smallDepth = ruleTexture(rhi(), TextureFormat::DEPTH_COMPONENT32, kHalf, kHalf);
		ASSERT_TRUE(bigColour && bigDepth && smallColour && smallDepth);
		const auto depthPass = rulePass(rhi(), 1, true);
		ASSERT_TRUE(depthPass);
		const auto bigFb = ruleFramebuffer(rhi(), depthPass, kSide, kSide, { at(bigColour) }, at(bigDepth));
		const auto smallFb = ruleFramebuffer(rhi(), depthPass, kHalf, kHalf, { at(smallColour) }, at(smallDepth));
		ASSERT_TRUE(bigFb);
		ASSERT_TRUE(smallFb);
		ruleClear(rhi(), depthPass, bigFb, 0, 0, 0, 0, { kRed }, 0.25f);
		ruleClear(rhi(), depthPass, smallFb, 0, 0, 0, 0, { kRed }, 0.75f);
		ruleBlit(rhi(), bigFb, smallFb, BlitMask::Depth, BlitFilter::Linear);
		const auto scaled = ruleRead(rhi(), smallDepth, kHalf, kHalf);
		ASSERT_FALSE(scaled.empty());
		for (uint32_t row = 0; row < kHalf; ++row) {
			for (uint32_t col = 0; col < kHalf; ++col) {
				EXPECT_EQ(texel(scaled, kHalf, col, row), depthTexel(0.25f)) << "scaled depth at " << col << ", " << row;
			}
		}
		EXPECT_FALSE(logged("RHI: a blit")) << "a blit the rule takes was refused";

		rhi().destroyFramebuffer(smallFb);
		rhi().destroyFramebuffer(bigFb);
		rhi().destroyRenderPass(depthPass);
		rhi().destroyTexture(smallDepth);
		rhi().destroyTexture(smallColour);
		rhi().destroyTexture(bigDepth);
		rhi().destroyTexture(bigColour);
		rhi().destroyFramebuffer(singleFb);
		rhi().destroyFramebuffer(msaaFb);
		rhi().destroyRenderPass(singlePass);
		rhi().destroyRenderPass(msaaPass);
		rhi().destroyTexture(single);
		rhi().destroyTexture(msaa);
	}

	// Texels given at creation are a 2D texture's or a volume's: an array's are refused aloud on every backend, its layers
	// zero. OpenGL alone took them.
	TEST_P(RhiBackendTest, AnArraysTexelsAtCreationAreRefusedAloud) {
		const std::vector<uint8_t> given(static_cast<size_t>(kSide) * kSide * 4u * 2u, 200);
		const auto array = ruleTexture(rhi(), TextureFormat::RGBA8, kSide, kSide, TextureDimension::Array, 2, 1, 1, given.data());
		ASSERT_TRUE(array);
		EXPECT_TRUE(logged("texels given to createTexture")) << "an array's texels were dropped without a word";
		for (uint32_t layer = 0; layer < 2; ++layer) {
			const auto pixels = ruleRead(rhi(), array, kSide, kSide, layer);
			ASSERT_FALSE(pixels.empty()) << "layer " << layer;
			EXPECT_TRUE(std::all_of(pixels.begin(), pixels.end(), [](const uint8_t b) { return b == 0; })) << "layer " << layer << " is not zero";
		}
		rhi().destroyTexture(array);
	}
}
