#include "RhiTestFixture.h"

#include <algorithm>
#include <cstring>
#include <thread>
#include <vector>

// Resource lifecycle: create, use, destroy, create again. No pipeline and no shaders, so this is
// the part of the interface that can be pinned down before the drawing half has anything to stand
// on. Every expectation is written once and checked on both backends.
namespace SFE::Render::Tests {
	namespace {

		BufferDesc uniformBufferDesc(size_t size, CpuAccess access) {
			BufferDesc desc;
			desc.size = size;
			desc.usage = BufferUsage::Uniform;
			desc.cpuAccess = access;
			return desc;
		}
	}

	TEST_P(RhiBackendTest, TextureHandleSurvivesDestroyAndRecreate) {
		const auto first = makeColorArray(rhi(), 1);
		ASSERT_TRUE(first);
		rhi().destroyTexture(first);

		// A destroyed slot must be handed out again. Vulkan once reset the slot before recycling it,
		// which made recycling a no-op: every texture and buffer id leaked and the pools only grew.
		// The id itself may differ in its generation bits, so a cache keyed by id sees a new resource.
		const auto second = makeColorArray(rhi(), 1);
		EXPECT_TRUE(second);
		EXPECT_EQ(handleSlot(second.id), handleSlot(first.id));
		rhi().destroyTexture(second);

		BufferDesc bufferDesc;
		bufferDesc.size = 16;
		bufferDesc.usage = BufferUsage::Uniform;
		bufferDesc.cpuAccess = CpuAccess::Write;
		const auto firstBuffer = rhi().createBuffer(bufferDesc);
		ASSERT_TRUE(firstBuffer);
		rhi().destroyBuffer(firstBuffer);
		const auto secondBuffer = rhi().createBuffer(bufferDesc);
		EXPECT_TRUE(secondBuffer);
		EXPECT_EQ(handleSlot(secondBuffer.id), handleSlot(firstBuffer.id));
		if (GetParam() == GraphicsBackend::Vulkan) {
			// Vulkan sets hold the native object: a pass that skips rewriting a set because the buffer id did
			// not change would keep the freed buffer bound.
			EXPECT_NE(secondBuffer.id, firstBuffer.id);
		}
		rhi().destroyBuffer(secondBuffer);
	}

	// Past the generation counter's range (4096) on one slot: an id must still never repeat on any backend, or a cache
	// keyed by id (Vulkan's written sets, a list replayed by id) would take a new buffer for the one it held long ago.
	TEST_P(RhiBackendTest, HandleIdsNeverRepeatPastTheGenerationRange) {
		BufferDesc desc;
		desc.size = 16;
		desc.usage = BufferUsage::Uniform;
		desc.cpuAccess = CpuAccess::Write;
		std::vector<uint32_t> ids;
		for (int i = 0; i < 5000; ++i) {
			const auto buffer = rhi().createBuffer(desc);
			ASSERT_TRUE(buffer);
			ids.push_back(buffer.id);
			rhi().destroyBuffer(buffer);
		}
		std::sort(ids.begin(), ids.end());
		EXPECT_EQ(std::adjacent_find(ids.begin(), ids.end()), ids.end()) << "a buffer id was handed out twice";
	}

	TEST_P(RhiBackendTest, DestroyingATextureTwiceIsHarmless) {
		const auto tex = makeColorArray(rhi(), 1);
		ASSERT_TRUE(tex);
		rhi().destroyTexture(tex);
		// Shutdown paths double-free by accident often enough that this must not be a crash.
		rhi().destroyTexture(tex);
		SUCCEED();
	}

	// A loader thread creates a texture with its texels; the device's thread then reads it (the thread rule: what is made
	// is there, contents and all, for whatever the device's thread does after the call returns).
	TEST_P(RhiBackendTest, TextureCreatedOnAWorkerThreadIsUsableOnTheMainThread) {
		const std::vector<uint8_t> source = {
			255,   0,   0, 255,    0, 255,   0, 255,
			  0,   0, 255, 255,  255, 255, 255, 255,
		};
		TextureHandle tex;
		std::thread loader([&] {
			TextureDesc desc;
			desc.width = 2;
			desc.height = 2;
			desc.format = TextureFormat::RGBA8;
			desc.usage = TextureUsage::Sampled | TextureUsage::TransferSrc;
			tex = rhi().createTexture(desc, source.data());
		});
		loader.join();
		ASSERT_TRUE(tex);

		std::vector<uint8_t> pixels;
		int w = 0;
		int h = 0;
		ASSERT_TRUE(rhi().readbackTexture(tex, pixels, w, h));
		ASSERT_EQ(pixels.size(), source.size());
		// Readback rows are top-down, the upload's first row is the bottom one.
		std::vector<uint8_t> flipped(source.size());
		const size_t rowBytes = 2u * 4u;
		std::memcpy(flipped.data(), source.data() + rowBytes, rowBytes);
		std::memcpy(flipped.data() + rowBytes, source.data(), rowBytes);
		EXPECT_EQ(pixels, flipped);

		rhi().destroyTexture(tex);
	}

	TEST_P(RhiBackendTest, TextureInitialDataReadsBackUnchanged) {
		// Four pixels, four different colours, so a transposed or flipped upload cannot pass by
		// accident the way a uniform fill would.
		const std::vector<uint8_t> source = {
			255,   0,   0, 255,    0, 255,   0, 255,
			  0,   0, 255, 255,  255, 255, 255, 255,
		};
		TextureDesc desc;
		desc.width = 2;
		desc.height = 2;
		desc.depth = 1;
		desc.arrayLayers = 1;
		desc.dimension = TextureDimension::Tex2D;
		desc.format = TextureFormat::RGBA8;
		desc.usage = TextureUsage::Sampled | TextureUsage::TransferSrc | TextureUsage::TransferDst;
		const auto tex = rhi().createTexture(desc, source.data());
		ASSERT_TRUE(tex);

		std::vector<uint8_t> pixels;
		int w = 0;
		int h = 0;
		ASSERT_TRUE(rhi().readbackTexture(tex, pixels, w, h));
		EXPECT_EQ(w, 2);
		EXPECT_EQ(h, 2);
		ASSERT_EQ(pixels.size(), source.size());

		// The two halves of the interface disagree about row order, and they disagree the same way
		// on both backends: an upload treats the first row as the bottom one, a readback hands rows
		// back top down. So the round trip comes back vertically flipped. That is a wart worth
		// straightening out, but it is the behaviour every existing capture and pass dump is built
		// on, so pin it here rather than let it drift unnoticed.
		std::vector<uint8_t> flipped(source.size());
		const size_t rowBytes = 2u * 4u;
		std::memcpy(flipped.data(), source.data() + rowBytes, rowBytes);
		std::memcpy(flipped.data() + rowBytes, source.data(), rowBytes);
		EXPECT_EQ(pixels, flipped);

		rhi().destroyTexture(tex);
	}

	TEST_P(RhiBackendTest, BufferInitialDataAndUpdateAreVisibleThroughMap) {
		const uint32_t initial[4] = { 1u, 2u, 3u, 4u };
		const auto buffer = rhi().createBuffer(uniformBufferDesc(sizeof(initial), CpuAccess::ReadWrite), initial);
		ASSERT_TRUE(buffer);

		if (auto* mapped = static_cast<const uint32_t*>(rhi().mapBuffer(buffer, MapMode::Read))) {
			EXPECT_EQ(mapped[0], 1u);
			EXPECT_EQ(mapped[3], 4u);
			rhi().unmapBuffer(buffer);
		}
		else {
			GTEST_SKIP() << "backend does not expose a readable mapping for uniform buffers";
		}

		const uint32_t replacement[4] = { 9u, 8u, 7u, 6u };
		rhi().updateBuffer(buffer, 0, sizeof(replacement), replacement);

		auto* mapped = static_cast<const uint32_t*>(rhi().mapBuffer(buffer, MapMode::Read));
		ASSERT_NE(mapped, nullptr);
		EXPECT_EQ(mapped[0], 9u);
		EXPECT_EQ(mapped[3], 6u);
		rhi().unmapBuffer(buffer);

		rhi().destroyBuffer(buffer);
	}

	// RenderHardwareInterface::createBuffer: made without data, a buffer reads as zeros, as a readback ring is read
	// before the GPU's first pass over it. OpenGL's glBufferData(nullptr) leaves the store undefined (a driver handed the
	// particles' caught ring a freed shader source), so a buffer of the size is filled and let go of first: a backend
	// that hands that memory on shows it.
	TEST_P(RhiBackendTest, BufferMadeWithoutDataReadsAsZeros) {
		for (const auto access : { CpuAccess::Read, CpuAccess::ReadWrite }) {
			BufferDesc desc;
			desc.size = 32784;
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = access;
			const std::vector<uint8_t> filled(desc.size, 0xAB);
			rhi().destroyBuffer(rhi().createBuffer(desc, filled.data()));

			const auto buffer = rhi().createBuffer(desc);
			ASSERT_TRUE(buffer);
			const auto* mapped = static_cast<const uint8_t*>(rhi().mapBuffer(buffer, MapMode::Read));
			ASSERT_NE(mapped, nullptr);
			const auto nonzero = std::count_if(mapped, mapped + desc.size, [](uint8_t b) { return b != 0; });
			EXPECT_EQ(nonzero, 0) << "bytes not zero in a buffer made without data, CpuAccess " << static_cast<int>(access);
			rhi().unmapBuffer(buffer);
			rhi().destroyBuffer(buffer);
		}
	}

	TEST_P(RhiBackendTest, SamplerCreateAndDestroy) {
		SamplerDesc desc;
		desc.minFilter = FilterMode::Linear;
		desc.magFilter = FilterMode::Linear;
		desc.addressU = AddressMode::ClampToEdge;
		desc.addressV = AddressMode::ClampToEdge;
		const auto sampler = rhi().createSampler(desc);
		EXPECT_TRUE(sampler);
		rhi().destroySampler(sampler);
	}

	TEST_P(RhiBackendTest, RenderPassAndFramebufferOutliveEachOtherSafely) {
		const auto tex = makeColorArray(rhi(), 1);
		ASSERT_TRUE(tex);
		const auto pass = makeClearPass(rhi(), { 0.f, 0.f, 1.f, 1.f });
		ASSERT_TRUE(pass);
		const auto fb = makeLayerFramebuffer(rhi(), pass, tex, UINT32_MAX);
		ASSERT_TRUE(fb);

		// Teardown order is the interesting part: a framebuffer holds a reference to its pass on
		// Vulkan, and passes are destroyed before framebuffers in more than one place in the engine.
		rhi().destroyRenderPass(pass);
		rhi().destroyFramebuffer(fb);
		rhi().destroyTexture(tex);
		SUCCEED();
	}

	TEST_P(RhiBackendTest, DescriptorSetLifecycle) {
		DescriptorSetLayoutDesc layoutDesc;
		layoutDesc.bindings.push_back({ 0, DescriptorType::UniformBuffer, ShaderStage::Fragment });
		const auto layout = rhi().createDescriptorSetLayout(layoutDesc);
		ASSERT_TRUE(layout);

		const auto set = rhi().allocateDescriptorSet(layout);
		EXPECT_TRUE(set);

		const uint32_t contents[4] = { 0u, 0u, 0u, 0u };
		const auto buffer = rhi().createBuffer(uniformBufferDesc(sizeof(contents), CpuAccess::Write), contents);
		ASSERT_TRUE(buffer);

		WriteDescriptor write{};
		write.set = set;
		write.binding = 0;
		write.buffers.push_back({ buffer });
		rhi().updateDescriptorSets({ write });

		rhi().destroyBuffer(buffer);
		rhi().freeDescriptorSet(set);
		rhi().destroyDescriptorSetLayout(layout);
		SUCCEED();
	}

	TEST_P(RhiBackendTest, FramesInFlightIsSane) {
		// Anything that sizes per-frame arrays trusts these two, and a backend reporting zero
		// frames or an index past the count would corrupt every one of them.
		EXPECT_GE(rhi().framesInFlight(), 1u);
		EXPECT_LT(rhi().frameInFlight(), rhi().framesInFlight());
	}

	// RenderHardwareInterface::bufferGroups: the buffers counted by their names and where they lie, and in gpuMemory, a
	// vertex or an index buffer as a mesh; let go of, what they took is gone from both.
	TEST_P(RhiBackendTest, BuffersAreCountedByTheirNames) {
		using Role = RenderHardwareInterface::BufferRole;
		const auto group = [&](const std::string& name, const Role role) {
			for (const auto& one : rhi().bufferGroups()) {
				if (one.name == name && one.role == role) {
					return one;
				}
			}
			return RenderHardwareInterface::BufferGroup{};
		};
		const auto make = [&](const std::string& name, const size_t size, const BufferUsage usage) {
			BufferDesc desc;
			desc.size = size;
			desc.usage = usage;
			desc.cpuAccess = CpuAccess::None;
			const std::string text = name; // gone when this returns
			desc.debugName = text.c_str();
			return rhi().createBuffer(desc);
		};
		const auto before = rhi().gpuMemory();
		const auto a = make("rhi_test_named_buffer", 4096, BufferUsage::Storage);
		const auto b = make("rhi_test_named_buffer", 8192, BufferUsage::Storage);
		const auto c = make("rhi_test_named_mesh", 1024, BufferUsage::Vertex);
		ASSERT_TRUE(a && b && c);
		EXPECT_EQ(group("rhi_test_named_buffer", Role::Buffer).count, 2u);
		EXPECT_EQ(group("rhi_test_named_buffer", Role::Buffer).bytes, 4096u + 8192u);
		EXPECT_EQ(group("rhi_test_named_mesh", Role::Mesh).bytes, 1024u);
		EXPECT_EQ(rhi().gpuMemory().buffers, before.buffers + 4096 + 8192);
		EXPECT_EQ(rhi().gpuMemory().meshes, before.meshes + 1024);

		rhi().destroyBuffer(b);
		const auto frameTarget = makeColorArray(rhi(), 1);
		const auto pass = makeClearPass(rhi(), { 0.f, 0.f, 0.f, 1.f });
		const auto framebuffer = makeLayerFramebuffer(rhi(), pass, frameTarget, 0);
		const auto frames = [&] {
			for (uint32_t frame = 0; frame < rhi().framesInFlight() + 2; ++frame) {
				runClearPass(rhi(), pass, framebuffer);
			}
		};
		frames();
		EXPECT_EQ(group("rhi_test_named_buffer", Role::Buffer).bytes, 4096u);
		rhi().destroyBuffer(a);
		rhi().destroyBuffer(c);
		frames();
		EXPECT_EQ(group("rhi_test_named_buffer", Role::Buffer).count, 0u);
		EXPECT_EQ(group("rhi_test_named_mesh", Role::Mesh).count, 0u);
		EXPECT_EQ(rhi().gpuMemory().buffers, before.buffers);
		EXPECT_EQ(rhi().gpuMemory().meshes, before.meshes);
	}

	// A frame's transient memory given more than it had room for: what it took over is counted as it is made as it is
	// when it is let go of, so the count never drifts, frame after frame.
	TEST_P(RhiBackendTest, TransientMemoryIsCountedBothWays) {
		const auto frameTarget = makeColorArray(rhi(), 1);
		const auto pass = makeClearPass(rhi(), { 0.f, 0.f, 0.f, 1.f });
		const auto framebuffer = makeLayerFramebuffer(rhi(), pass, frameTarget, 0);
		const auto sum = [&] {
			const auto memory = rhi().gpuMemory();
			return memory.meshes + memory.buffers + memory.host;
		};
		for (int frame = 0; frame < 6; ++frame) {
			rhi().allocTransient(3u << 20);
			runClearPass(rhi(), pass, framebuffer);
		}
		const auto settled = sum();
		for (int frame = 0; frame < 6; ++frame) {
			rhi().allocTransient(3u << 20);
			runClearPass(rhi(), pass, framebuffer);
		}
		EXPECT_EQ(sum(), settled);
		EXPECT_LT(settled, uint64_t{ 1 } << 40) << "more was taken off the count than was put on it";
	}

	// What keeps a texture or a buffer on the device is said by its group: the reason it was made with, or that it is let go
	// of when idle; nothing once one of the name was made with neither.
	TEST_P(RhiBackendTest, WhatIsMadeSaysWhatKeepsIt) {
		const auto kept = [&](const auto& groups, const std::string& name) -> std::string {
			for (const auto& one : groups) {
				if (one.name == name) {
					return one.kept;
				}
			}
			return "no such";
		};
		BufferDesc desc;
		desc.size = 256;
		desc.usage = BufferUsage::Storage;
		desc.debugName = "kept test";
		desc.always = "read every frame";
		const auto always = rhi().createBuffer(desc);
		EXPECT_EQ(kept(rhi().bufferGroups(), "kept test"), "read every frame");
		desc.always = nullptr;
		BufferHandle idle;
		{
			const ReleasedWhenIdle released;
			idle = rhi().createBuffer(desc);
		}
		EXPECT_EQ(kept(rhi().bufferGroups(), "kept test"), "released when idle");
		const auto unsaid = rhi().createBuffer(desc);
		EXPECT_EQ(kept(rhi().bufferGroups(), "kept test"), "");
		TextureDesc picture;
		picture.width = picture.height = 4;
		picture.debugName = "kept test picture";
		const auto texture = rhi().createTexture(picture);
		EXPECT_EQ(kept(rhi().textureGroups(), "kept test picture"), "");
		rhi().destroyTexture(texture);
		for (const auto buffer : { always, idle, unsaid }) {
			rhi().destroyBuffer(buffer);
		}
	}

	// RenderHardwareInterface::textureGroups: the textures counted by their names and uses, the name kept by the RHI
	// though the caller's text is gone; two traded (exchangeTextures) still counted each by its own; a group gone once its
	// last texture is let go of.
	TEST_P(RhiBackendTest, TexturesAreCountedByTheirNames) {
		const auto group = [&](const std::string& name, const RenderHardwareInterface::TextureRole role) {
			for (const auto& one : rhi().textureGroups()) {
				if (one.name == name && one.role == role) {
					return one;
				}
			}
			return RenderHardwareInterface::TextureGroup{};
		};
		const auto make = [&](const std::string& name, const uint32_t size, const TextureUsage usage) {
			TextureDesc desc;
			desc.width = size;
			desc.height = size;
			desc.format = TextureFormat::RGBA8;
			desc.usage = usage;
			const std::string text = name; // gone when this returns
			desc.debugName = text.c_str();
			return rhi().createTexture(desc);
		};
		const std::string sampled = "rhi_test_named_sampled";
		const std::string drawn = "rhi_test_named_target";
		const auto a = make(sampled, 8, TextureUsage::Sampled | TextureUsage::TransferDst);
		const auto b = make(sampled, 16, TextureUsage::Sampled | TextureUsage::TransferDst);
		const auto c = make(drawn, 8, TextureUsage::ColorAttachment | TextureUsage::Sampled);
		ASSERT_TRUE(a && b && c);
		const uint64_t bytes8 = 8 * 8 * 4;
		const uint64_t bytes16 = 16 * 16 * 4;

		const auto mine = group(sampled, RenderHardwareInterface::TextureRole::Sampled);
		EXPECT_EQ(mine.count, 2u);
		EXPECT_EQ(mine.bytes, bytes8 + bytes16);
		const auto target = group(drawn, RenderHardwareInterface::TextureRole::Target);
		EXPECT_EQ(target.count, 1u);
		EXPECT_EQ(target.bytes, bytes8);

		// Traded, each handle holds the other's and its name with it: the groups are as they were, and they come out even
		// when the handles are let go of.
		rhi().exchangeTextures(a, b);
		EXPECT_EQ(group(sampled, RenderHardwareInterface::TextureRole::Sampled).bytes, bytes8 + bytes16);
		rhi().destroyTexture(a);
		rhi().destroyTexture(b);
		rhi().destroyTexture(c);

		// Let go of for good once no frame in flight may read them.
		const auto frameTarget = makeColorArray(rhi(), 1);
		const auto pass = makeClearPass(rhi(), { 0.f, 0.f, 0.f, 1.f });
		const auto framebuffer = makeLayerFramebuffer(rhi(), pass, frameTarget, 0);
		for (uint32_t frame = 0; frame < rhi().framesInFlight() + 2; ++frame) {
			runClearPass(rhi(), pass, framebuffer);
		}
		EXPECT_EQ(group(sampled, RenderHardwareInterface::TextureRole::Sampled).count, 0u);
		EXPECT_EQ(group(drawn, RenderHardwareInterface::TextureRole::Target).count, 0u);
		const auto unnamed = group("unnamed 4x4 format " + std::to_string(static_cast<int>(TextureFormat::RGBA8)), RenderHardwareInterface::TextureRole::Target);
		EXPECT_GE(unnamed.count, 1u) << "a texture made with no name is counted by its size and format";
		rhi().destroyFramebuffer(framebuffer);
		rhi().destroyRenderPass(pass);
		rhi().destroyTexture(frameTarget);
	}
}
