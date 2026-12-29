#include "RhiTestFixture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

// RenderHardwareInterface's thread rule: every backend makes, fills, writes and lets go of its objects from any thread,
// the device's own going on recording meanwhile. These hold it to that with threads that are not the device's (the test's
// main thread is: init binds it).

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

		// A pipeline that covers its target in one colour, by a fragment shader of its own.
		struct Painter {
			ShaderModuleHandle fragment;
			PipelineHandle pipeline;
			Rgba colour;
		};
		Painter makePainter(RenderHardwareInterface& rhi, RenderPassHandle pass, const uint8_t which) {
			Painter painter;
			painter.colour = { which, static_cast<uint8_t>(255 - which), static_cast<uint8_t>(which * 7 % 256), 255 };
			ShaderModuleDesc desc;
			desc.stage = ShaderStage::Fragment;
			desc.name = "rhi_test_painter_" + std::to_string(which) + ".fs";
			desc.source = rhi.host()->loadShaderSource("shaders/rhi_test_depth_only.fs");
			desc.source.resize(desc.source.rfind("void main()"));
			desc.source += "layout(location = 0) out vec4 colour;\nvoid main() {\n    colour = vec4(" + std::to_string(painter.colour.r) + ".0, "
				+ std::to_string(painter.colour.g) + ".0, " + std::to_string(painter.colour.b) + ".0, 255.0) / 255.0;\n}\n";
			painter.fragment = rhi.createShaderModule(desc);
			GraphicsPipelineDesc pipeline;
			pipeline.renderPass = pass;
			pipeline.cullMode = CullMode::None;
			pipeline.depthStencilState = { false, false, CompareOp::Always };
			pipeline.blend = { false };
			pipeline.shaders.vertex = rhi.loadShader(ShaderStage::Vertex, "shaders/rhi_test_fullscreen.vs");
			pipeline.shaders.fragment = painter.fragment;
			painter.pipeline = rhi.createGraphicsPipeline(pipeline);
			return painter;
		}

		// What `pipeline` leaves in a target cleared to nothing.
		Rgba painted(RenderHardwareInterface& rhi, RenderPassHandle pass, PipelineHandle pipeline) {
			const auto target = makeColorArray(rhi, 1);
			const auto framebuffer = makeLayerFramebuffer(rhi, pass, target, UINT32_MAX);
			rhi.beginFrame();
			const auto cmd = rhi.beginCommandList(CommandListType::Graphics);
			RenderPassBeginInfo begin;
			begin.renderPass = pass;
			begin.framebuffer = framebuffer;
			begin.width = 4;
			begin.height = 4;
			rhi.cmdBeginRenderPass(cmd, begin);
			rhi.cmdBindPipeline(cmd, pipeline);
			rhi.cmdDraw(cmd, 3, 1, 0, 0);
			rhi.cmdEndRenderPass(cmd);
			rhi.endCommandList(cmd);
			rhi.submit(cmd);
			rhi.present();
			rhi.waitIdle();
			Rgba out{ 1, 2, 3, 4 };
			EXPECT_TRUE(readPixel(rhi, target, 0, out)) << "readback failed";
			rhi.destroyFramebuffer(framebuffer);
			rhi.destroyTexture(target);
			return out;
		}
	}

	// Sixteen pipelines asked for together, their vertex shader one and their fragment shaders each its own: all there as
	// makeTogether returns, each drawing its own colour.
	TEST_P(RhiBackendTest, PipelinesMadeTogetherEachDrawTheirOwn) {
		const auto pass = makeClearPass(rhi(), { 0.f, 0.f, 0.f, 0.f });
		std::vector<Painter> painters;
		rhi().makeTogether([&] {
			// One of a call within a call: all of them together all the same.
			rhi().makeTogether([&] { painters.push_back(makePainter(rhi(), pass, 10)); });
			for (uint8_t i = 1; i < 16; ++i) {
				painters.push_back(makePainter(rhi(), pass, static_cast<uint8_t>(10 + i * 9)));
			}
		});
		std::unordered_set<uint32_t> handles;
		for (const auto& painter : painters) {
			ASSERT_TRUE(painter.pipeline);
			handles.insert(painter.pipeline.id);
			ASSERT_EQ(rhi().pipelineMade(painter.pipeline), RenderHardwareInterface::PipelineMade::Made);
			EXPECT_EQ(painted(rhi(), pass, painter.pipeline), painter.colour);
		}
		EXPECT_EQ(handles.size(), painters.size());
	}

	// One is drawn by, another let go of and a third's shader and pass let go of before the rest are asked for: each is what
	// it would be made alone, and the rest too.
	TEST_P(RhiBackendTest, APipelineOfThoseMadeTogetherServesAtOnce) {
		const auto pass = makeClearPass(rhi(), { 0.f, 0.f, 0.f, 0.f });
		const auto passing = makeClearPass(rhi(), { 0.f, 0.f, 0.f, 0.f });
		Painter drawn;
		Painter orphan;
		Painter last;
		Rgba within;
		rhi().makeTogether([&] {
			drawn = makePainter(rhi(), pass, 20);
			within = painted(rhi(), pass, drawn.pipeline);
			rhi().destroyGraphicsPipeline(makePainter(rhi(), pass, 30).pipeline);
			orphan = makePainter(rhi(), passing, 40);
			rhi().destroyShaderModule(orphan.fragment);
			rhi().destroyRenderPass(passing);
			last = makePainter(rhi(), pass, 50);
		});
		EXPECT_EQ(within, drawn.colour);
		for (const auto& painter : { drawn, orphan, last }) {
			EXPECT_EQ(painted(rhi(), pass, painter.pipeline), painter.colour);
		}
	}

	// One whose shader does not compile is said to have failed and draws nothing; those asked for beside it are made.
	TEST_P(RhiBackendTest, OneThatDoesNotCompileLeavesThoseMadeWithItWhole) {
		const auto pass = makeClearPass(rhi(), { 0.f, 0.f, 0.f, 0.f });
		Painter before;
		PipelineHandle broken;
		Painter after;
		rhi().makeTogether([&] {
			before = makePainter(rhi(), pass, 60);
			ShaderModuleDesc desc;
			desc.stage = ShaderStage::Fragment;
			desc.name = "rhi_test_broken.fs";
			desc.source = "#version 450 core\nthis is no shader\n";
			GraphicsPipelineDesc pipeline;
			pipeline.renderPass = pass;
			pipeline.shaders.vertex = rhi().loadShader(ShaderStage::Vertex, "shaders/rhi_test_fullscreen.vs");
			pipeline.shaders.fragment = rhi().createShaderModule(desc);
			broken = rhi().createGraphicsPipeline(pipeline);
			after = makePainter(rhi(), pass, 70);
		});
		EXPECT_EQ(rhi().pipelineMade(broken), RenderHardwareInterface::PipelineMade::Failed);
		EXPECT_EQ(painted(rhi(), pass, broken), (Rgba{ 0, 0, 0, 0 }));
		EXPECT_EQ(painted(rhi(), pass, before.pipeline), before.colour);
		EXPECT_EQ(painted(rhi(), pass, after.pipeline), after.colour);
	}

	// Eight threads make textures with their texels at once and let every other one go again, as loaders do; what is
	// kept reads back as each was made, every handle its own.
	TEST_P(RhiBackendTest, TexturesMadeOnManyThreadsAtOnceReadBackAsMade) {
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

	// Writes asked on many threads at once, each copied once by its own thread (RenderHardwareInterface's thread rule):
	// buffers past the size a write gets upload memory of its own for, small writes over them, regions of textures, a
	// cube's faces and a compressed texture's levels smaller than a block, in two rounds with frames between, so upload
	// memory is taken again after the GPU is done with it. Each reads back as the last write left it.
	TEST_P(RhiBackendTest, WritesFromManyThreadsAtOnceLandAsAsked) {
		constexpr uint32_t kThreads = 6;
		constexpr size_t kWords = (3u << 20) / sizeof(uint32_t);
		constexpr uint32_t kTex = 64;
		constexpr uint32_t kTile = 16;

		std::vector<BufferHandle> buffers(kThreads);
		std::vector<TextureHandle> textures(kThreads);
		for (uint32_t t = 0; t < kThreads; ++t) {
			BufferDesc desc;
			desc.size = kWords * sizeof(uint32_t);
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::None;
			buffers[t] = rhi().createBuffer(desc);
			textures[t] = rhi().createTexture(colourDesc(kTex));
			ASSERT_TRUE(buffers[t]);
			ASSERT_TRUE(textures[t]);
		}
		TextureDesc cubeDesc = colourDesc(4);
		cubeDesc.dimension = TextureDimension::Cube;
		cubeDesc.arrayLayers = 6;
		const auto cube = rhi().createTexture(cubeDesc);
		ASSERT_TRUE(cube);
		TextureDesc packedDesc;
		packedDesc.width = 8;
		packedDesc.height = 8;
		packedDesc.mipLevels = 4;
		packedDesc.format = TextureFormat::BC7_UNORM;
		packedDesc.usage = TextureUsage::Sampled | TextureUsage::TransferDst;
		const auto packed = rhi().createTexture(packedDesc);
		ASSERT_TRUE(packed);

		std::vector<std::vector<uint32_t>> wantWords(kThreads);
		std::vector<std::vector<uint8_t>> wantTexels(kThreads, std::vector<uint8_t>(size_t(kTex) * kTex * 4u));
		const auto tileColour = [](uint32_t t, uint32_t round, uint32_t tile) {
			return Rgba{ static_cast<uint8_t>(40 * t + 1), static_cast<uint8_t>(100 * round + 7), static_cast<uint8_t>(tile * 15), 255 };
		};
		for (uint32_t round = 0; round < 2; ++round) {
			std::vector<std::thread> threads;
			for (uint32_t t = 0; t < kThreads; ++t) {
				threads.emplace_back([&, t, round] {
					auto words = counting(kWords, (t << 24) | (round << 20));
					rhi().updateBuffer(buffers[t], 0, kWords * sizeof(uint32_t), words.data());
					for (uint32_t i = 0; i < 64; ++i) {
						const size_t at = (static_cast<size_t>(i) * 4099u + t * 131u) % (kWords - 64);
						const auto piece = counting(64, 0xA0000000u | (t << 16) | (round << 12) | (i << 6));
						rhi().updateBuffer(buffers[t], at * sizeof(uint32_t), piece.size() * sizeof(uint32_t), piece.data());
						std::copy(piece.begin(), piece.end(), words.begin() + static_cast<std::ptrdiff_t>(at));
					}
					wantWords[t] = std::move(words);
					for (uint32_t tile = 0; tile < (kTex / kTile) * (kTex / kTile); ++tile) {
						const uint32_t x = (tile % (kTex / kTile)) * kTile;
						const uint32_t y = (tile / (kTex / kTile)) * kTile;
						const Rgba c = tileColour(t, round, tile);
						const auto texels = solid(kTile, c);
						rhi().updateTexture(textures[t], x, y, kTile, kTile, TextureFormat::RGBA8, texels.data());
						for (uint32_t row = y; row < y + kTile; ++row) {
							for (uint32_t col = x; col < x + kTile; ++col) {
								std::memcpy(wantTexels[t].data() + (size_t(row) * kTex + col) * 4u, &c, 4);
							}
						}
					}
					const auto face = solid(4, tileColour(t, round, 1));
					rhi().updateCubeFace(cube, t, 0, face.data());
					const uint32_t level = t % 4;
					const uint32_t side = (std::max)(1u, 8u >> level);
					const std::vector<uint8_t> blocks(imageBytes(TextureFormat::BC7_UNORM, side, side), static_cast<uint8_t>(t));
					rhi().updateTexture(packed, 0, 0, side, side, TextureFormat::BC7_UNORM, blocks.data(), level);
				});
			}
			for (auto& thread : threads) {
				thread.join();
			}
			for (uint32_t t = 0; t < kThreads; ++t) {
				EXPECT_EQ(copyOut(rhi(), buffers[t], kWords), wantWords[t]) << "thread " << t << " round " << round;
				std::vector<uint8_t> pixels;
				int w = 0;
				int h = 0;
				ASSERT_TRUE(rhi().readbackTexture(textures[t], pixels, w, h));
				ASSERT_EQ(pixels.size(), wantTexels[t].size());
				const size_t rowBytes = size_t(kTex) * 4u;
				for (uint32_t row = 0; row < kTex; ++row) {
					// Rows come back bottom up (TextureMadeWithItsLevelsHoldsTheFirst).
					EXPECT_EQ(0, std::memcmp(pixels.data() + row * rowBytes, wantTexels[t].data() + (kTex - 1 - row) * rowBytes, rowBytes))
						<< "thread " << t << " round " << round << " row " << row;
				}
				Rgba got;
				ASSERT_TRUE(readPixel(rhi(), cube, t, got));
				EXPECT_TRUE(got == tileColour(t, round, 1)) << "cube face " << t << " round " << round;
			}
		}

		for (uint32_t t = 0; t < kThreads; ++t) {
			rhi().destroyBuffer(buffers[t]);
			rhi().destroyTexture(textures[t]);
		}
		rhi().destroyTexture(cube);
		rhi().destroyTexture(packed);
		rhi().waitIdle();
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

	// RenderHardwareInterface::exchangeTextures on the device's thread while another thread makes textures fast enough to
	// send what waits for the device itself (Vulkan sends its pending contents from the thread making more once they pass
	// 64 MiB, sendInits): every pair traded reads back as the other of it was made, whichever list took its texels. A pair
	// is of one size, so a trade landing in the middle of another thread's send gives wrong texels here, never a copy past
	// an image's end -- what it gave in the game, with a whole chain traded for its few levels, was a lost device.
	TEST_P(RhiBackendTest, TexturesExchangedWhileAnotherThreadSendsWhatWasMadeHoldEachOthers) {
		constexpr uint32_t kBig = 1024;        // 4 MiB a texture
		constexpr uint32_t kBigCount = 400;    // 1.6 GiB in all: ~25 sends of 64 MiB
		constexpr size_t kBigKept = 24;        // each let go of once 24 more are made, sent by then or dropped unsent
		constexpr uint32_t kPairsAtMost = 6000;
		// Between making a pair and trading it: long enough for a send to begin in it with the pair's texels in, and for
		// the trade to land while that send is recorded.
		constexpr auto kGap = std::chrono::microseconds(100);

		std::atomic<bool> making{ true };
		std::thread maker([&] {
			const auto texels = solid(kBig, { 9, 9, 9, 255 });
			std::deque<TextureHandle> kept;
			for (uint32_t i = 0; i < kBigCount; ++i) {
				kept.push_back(rhi().createTexture(colourDesc(kBig), texels.data()));
				if (kept.size() > kBigKept) {
					rhi().destroyTexture(kept.front());
					kept.pop_front();
				}
			}
			for (const auto tex : kept) {
				rhi().destroyTexture(tex);
			}
			making = false;
		});

		const auto colourOf = [](uint32_t pair, bool second) {
			return Rgba{ static_cast<uint8_t>(pair), static_cast<uint8_t>(pair >> 8), static_cast<uint8_t>(second ? 200 : 100), 255 };
		};
		struct Pair {
			TextureHandle first;
			TextureHandle second;
		};
		std::vector<Pair> pairs;
		pairs.reserve(kPairsAtMost);
		while (making && pairs.size() < kPairsAtMost) {
			const auto index = static_cast<uint32_t>(pairs.size());
			const auto first = solid(2, colourOf(index, false));
			const auto second = solid(2, colourOf(index, true));
			const Pair pair{ rhi().createTexture(colourDesc(2), first.data()), rhi().createTexture(colourDesc(2), second.data()) };
			const auto until = std::chrono::steady_clock::now() + kGap;
			while (std::chrono::steady_clock::now() < until) {
				std::this_thread::yield();
			}
			rhi().exchangeTextures(pair.first, pair.second);
			pairs.push_back(pair);
		}
		maker.join();

		uint32_t wrong = 0;
		for (uint32_t i = 0; i < pairs.size(); ++i) {
			Rgba first;
			Rgba second;
			ASSERT_TRUE(readPixel(rhi(), pairs[i].first, 0, first));
			ASSERT_TRUE(readPixel(rhi(), pairs[i].second, 0, second));
			if (!(first == colourOf(i, true)) || !(second == colourOf(i, false))) {
				if (++wrong <= 4) {
					ADD_FAILURE() << "pair " << i << " reads " << int(first.b) << " and " << int(second.b)
						<< " instead of 200 and 100 (0: texels never written)";
				}
			}
			rhi().destroyTexture(pairs[i].first);
			rhi().destroyTexture(pairs[i].second);
		}
		EXPECT_EQ(wrong, 0u) << wrong << " of " << pairs.size() << " pairs traded hold other texels than each other's";
		EXPECT_GT(pairs.size(), 100u) << "too few pairs traded while the other thread made its textures to tell";
		rhi().waitIdle();
	}
}
