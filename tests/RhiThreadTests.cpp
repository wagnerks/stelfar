#include "RhiTestFixture.h"

#include <algorithm>
#include <cstring>
#include <thread>
#include <unordered_set>
#include <vector>

// RenderHardwareInterface::anyThread: a backend that says so makes, fills, writes and lets go of its objects from any
// thread, the device's own going on recording meanwhile. These hold it to that with threads that are not the device's
// (the test's main thread is: init binds it). A backend that does not say so is skipped, except where the call is one
// every backend has (createTextureLevels).

namespace SFE::Render::Tests {
	namespace {
		TextureDesc colourDesc(uint32_t size) {
			TextureDesc desc;
			desc.width = size;
			desc.height = size;
			desc.format = TextureFormat::RGBA8;
			desc.usage = TextureUsage::Sampled | TextureUsage::TransferSrc | TextureUsage::TransferDst;
			return desc;
		}

		std::vector<uint8_t> solid(uint32_t size, const Rgba& c) {
			std::vector<uint8_t> texels(size_t(size) * size * 4u);
			for (size_t i = 0; i < texels.size(); i += 4) {
				texels[i] = c.r;
				texels[i + 1] = c.g;
				texels[i + 2] = c.b;
				texels[i + 3] = c.a;
			}
			return texels;
		}

		// The first `count` words of `source` as the GPU has them: copied in a frame into a buffer the host reads.
		std::vector<uint32_t> copyOut(RenderHardwareInterface& rhi, BufferHandle source, size_t count) {
			BufferDesc desc;
			desc.size = count * sizeof(uint32_t);
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::Read;
			const auto readable = rhi.createBuffer(desc);
			rhi.beginFrame();
			const auto cmd = rhi.beginCommandList(CommandListType::Graphics);
			rhi.cmdCopyBuffer(cmd, source, readable, 0, 0, desc.size);
			rhi.cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Host, AccessMask::TransferWrite, AccessMask::HostRead });
			rhi.endCommandList(cmd);
			rhi.submit(cmd);
			rhi.present();
			rhi.waitIdle();
			std::vector<uint32_t> words;
			if (const auto* mapped = static_cast<const uint32_t*>(rhi.mapBuffer(readable, MapMode::Read))) {
				words.assign(mapped, mapped + count);
				rhi.unmapBuffer(readable);
			}
			rhi.destroyBuffer(readable);
			return words;
		}

		std::vector<uint32_t> counting(size_t count, uint32_t from) {
			std::vector<uint32_t> words(count);
			for (size_t i = 0; i < count; ++i) {
				words[i] = from + static_cast<uint32_t>(i);
			}
			return words;
		}
	}

	// Eight threads make textures with their texels at once and let every other one go again, as loaders do; what is
	// kept reads back as each was made, every handle its own.
	TEST_P(RhiBackendTest, TexturesMadeOnManyThreadsAtOnceReadBackAsMade) {
		if (!rhi().anyThread()) {
			GTEST_SKIP() << "the backend makes its objects on the device's thread only";
		}
		constexpr uint32_t kThreads = 8;
		constexpr uint32_t kEach = 24;
		auto colourOf = [](uint32_t thread, uint32_t i) {
			return Rgba{ static_cast<uint8_t>(thread * 30u), static_cast<uint8_t>(i * 10u), 77, 255 };
		};
		std::vector<std::vector<TextureHandle>> kept(kThreads);
		std::vector<std::thread> threads;
		for (uint32_t t = 0; t < kThreads; ++t) {
			threads.emplace_back([&, t] {
				for (uint32_t i = 0; i < kEach; ++i) {
					const auto texels = solid(4, colourOf(t, i));
					const auto tex = rhi().createTexture(colourDesc(4), texels.data());
					if (i % 2) {
						rhi().destroyTexture(tex);
					}
					else {
						kept[t].push_back(tex);
					}
				}
			});
		}
		for (auto& thread : threads) {
			thread.join();
		}

		std::unordered_set<uint32_t> ids;
		for (uint32_t t = 0; t < kThreads; ++t) {
			ASSERT_EQ(kept[t].size(), kEach / 2);
			for (uint32_t k = 0; k < kept[t].size(); ++k) {
				const auto tex = kept[t][k];
				ASSERT_TRUE(tex);
				EXPECT_TRUE(ids.insert(tex.id).second) << "a handle handed out twice";
				Rgba got;
				ASSERT_TRUE(readPixel(rhi(), tex, 0, got));
				const Rgba want = colourOf(t, k * 2);
				EXPECT_TRUE(got == want) << "thread " << t << " texture " << k * 2 << ": " << int(got.r) << "," << int(got.g)
					<< "," << int(got.b) << " instead of " << int(want.r) << "," << int(want.g) << "," << int(want.b);
			}
		}

		std::thread releaser([&] {
			for (auto& textures : kept) {
				for (const auto tex : textures) {
					rhi().destroyTexture(tex);
				}
			}
		});
		releaser.join();
		rhi().waitIdle();
	}

	// Samplers and descriptor-set layouts made and let go of on many threads at once: none handed out twice, none lost.
	TEST_P(RhiBackendTest, HandlesMadeOnManyThreadsAtOnceAreAllDistinct) {
		if (!rhi().anyThread()) {
			GTEST_SKIP() << "the backend makes its objects on the device's thread only";
		}
		constexpr uint32_t kThreads = 8;
		constexpr uint32_t kEach = 200;
		std::vector<std::vector<SamplerHandle>> samplers(kThreads);
		std::vector<std::thread> threads;
		for (uint32_t t = 0; t < kThreads; ++t) {
			threads.emplace_back([&, t] {
				for (uint32_t i = 0; i < kEach; ++i) {
					SamplerDesc desc;
					const auto sampler = rhi().createSampler(desc);
					if (i % 3 == 0) {
						rhi().destroySampler(sampler);
					}
					else {
						samplers[t].push_back(sampler);
					}
				}
			});
		}
		for (auto& thread : threads) {
			thread.join();
		}
		std::unordered_set<uint32_t> ids;
		for (const auto& made : samplers) {
			for (const auto sampler : made) {
				ASSERT_TRUE(sampler);
				EXPECT_TRUE(ids.insert(sampler.id).second) << "a handle handed out twice";
			}
		}
		for (const auto& made : samplers) {
			for (const auto sampler : made) {
				rhi().destroySampler(sampler);
			}
		}
		rhi().waitIdle();
	}

	// A buffer in the GPU's own memory made on another thread with its contents, and one made there without: the first
	// holds them, the second zeros, by the first list the device's thread sends after.
	TEST_P(RhiBackendTest, DeviceBuffersMadeOnAnotherThreadHoldTheirContents) {
		if (!rhi().anyThread()) {
			GTEST_SKIP() << "the backend makes its objects on the device's thread only";
		}
		constexpr size_t kWords = (2u << 20) / sizeof(uint32_t); // past the size a storage buffer is kept in the GPU's memory
		const auto contents = counting(kWords, 0x51000000u);
		BufferHandle filled;
		BufferHandle empty;
		std::thread maker([&] {
			BufferDesc desc;
			desc.size = kWords * sizeof(uint32_t);
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::Write;
			filled = rhi().createBuffer(desc, contents.data());
			desc.cpuAccess = CpuAccess::None;
			empty = rhi().createBuffer(desc);
		});
		maker.join();
		ASSERT_TRUE(filled);
		ASSERT_TRUE(empty);

		const auto read = copyOut(rhi(), filled, kWords);
		ASSERT_EQ(read.size(), kWords);
		EXPECT_EQ(read, contents);
		const auto zeros = copyOut(rhi(), empty, kWords);
		ASSERT_EQ(zeros.size(), kWords);
		EXPECT_EQ(std::count(zeros.begin(), zeros.end(), 0u), static_cast<long long>(kWords));

		std::thread releaser([&] {
			rhi().destroyBuffer(filled);
			rhi().destroyBuffer(empty);
		});
		releaser.join();
		rhi().waitIdle();
	}

	// A texture and a buffer the device's thread made, written from another thread: the writes are in place by the next
	// list (or readback) the device's thread makes.
	TEST_P(RhiBackendTest, WritesFromAnotherThreadLandByTheNextList) {
		if (!rhi().anyThread()) {
			GTEST_SKIP() << "the backend makes its objects on the device's thread only";
		}
		const auto red = solid(4, { 255, 0, 0, 255 });
		const auto tex = rhi().createTexture(colourDesc(4), red.data());
		ASSERT_TRUE(tex);
		constexpr size_t kWords = 256;
		BufferDesc desc;
		desc.size = kWords * sizeof(uint32_t);
		desc.usage = BufferUsage::Storage;
		desc.cpuAccess = CpuAccess::None;
		const auto buffer = rhi().createBuffer(desc);
		ASSERT_TRUE(buffer);

		const auto green = solid(4, { 0, 255, 0, 255 });
		const auto words = counting(kWords, 0x7E000000u);
		std::thread writer([&] {
			rhi().updateTexture(tex, 0, 0, 4, 4, TextureFormat::RGBA8, green.data());
			rhi().updateBuffer(buffer, 0, desc.size, words.data());
		});
		writer.join();

		Rgba got;
		ASSERT_TRUE(readPixel(rhi(), tex, 0, got));
		EXPECT_TRUE(got == (Rgba{ 0, 255, 0, 255 })) << int(got.r) << "," << int(got.g) << "," << int(got.b);
		EXPECT_EQ(copyOut(rhi(), buffer, kWords), words);

		rhi().destroyTexture(tex);
		rhi().destroyBuffer(buffer);
	}

	// RenderHardwareInterface::createTextureLevels: a texture made with each of its levels' texels has them; the first
	// reads back as it was given (rows bottom up, as every upload).
	TEST_P(RhiBackendTest, TextureMadeWithItsLevelsHoldsTheFirst) {
		TextureDesc desc = colourDesc(4);
		desc.mipLevels = 3;
		std::vector<uint8_t> first(4u * 4u * 4u);
		for (size_t i = 0; i < first.size(); ++i) {
			first[i] = static_cast<uint8_t>(i * 7u + 3u);
		}
		const auto second = solid(2, { 10, 20, 30, 255 });
		const auto third = solid(1, { 40, 50, 60, 255 });
		const auto tex = rhi().createTextureLevels(desc, { first.data(), second.data(), third.data() });
		ASSERT_TRUE(tex);

		std::vector<uint8_t> pixels;
		int w = 0;
		int h = 0;
		ASSERT_TRUE(rhi().readbackTexture(tex, pixels, w, h));
		ASSERT_EQ(w, 4);
		ASSERT_EQ(h, 4);
		ASSERT_EQ(pixels.size(), first.size());
		const size_t rowBytes = 4u * 4u;
		for (size_t row = 0; row < 4; ++row) {
			EXPECT_EQ(0, std::memcmp(pixels.data() + row * rowBytes, first.data() + (3 - row) * rowBytes, rowBytes)) << "row " << row;
		}
		rhi().destroyTexture(tex);
	}
}
