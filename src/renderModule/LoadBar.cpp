#include "LoadBar.h"

#include <cmath>
#include <cstdint>
#include <vector>

#include "core/Engine.h"
#include "core/LoadProgress.h"
#include "logsModule/logger.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render::LoadBar {
	namespace {
		// The picture, stretched over the window: 16:9, wide enough that the bar's ends are not seen as steps.
		constexpr uint32_t kWidth = 640;
		constexpr uint32_t kHeight = 360;
		// The bar: its ends in from the picture's sides, and how high it is, in the picture's pixels, across its middle.
		constexpr uint32_t kBarIn = 96;
		constexpr uint32_t kBarHigh = 6;
		// A load of no known share: a block of this share of the bar going from end to end and back over kSweep seconds.
		constexpr double kBlock = 0.2;
		constexpr double kSweep = 1.6;

		struct Colour {
			uint8_t r, g, b;
		};
		constexpr Colour kBack{ 18, 18, 20 };
		constexpr Colour kTrack{ 52, 52, 56 };
		constexpr Colour kFill{ 214, 212, 204 };

		struct Shown {
			bool on = false;
			TextureHandle texture{};
			SamplerHandle sampler{};
			std::vector<uint8_t> pixels;
			int frames = 0;      // drawn since start
			double first = -1.0; // the load's seconds at the first
		};
		Shown& shown() {
			static Shown one;
			return one;
		}

		RenderHardwareInterface* device() {
			return Singleton<Engine>::isAlive() ? Engine::instance()->rhi() : nullptr;
		}

		void fill(std::vector<uint8_t>& pixels, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1, Colour colour) {
			for (uint32_t y = y0; y < y1; ++y) {
				for (uint32_t x = x0; x < x1; ++x) {
					uint8_t* texel = &pixels[(static_cast<size_t>(y) * kWidth + x) * 4];
					texel[0] = colour.r;
					texel[1] = colour.g;
					texel[2] = colour.b;
					texel[3] = 255;
				}
			}
		}

		// The picture for `state`: the back, the bar's track, and what is done of it.
		void paint(std::vector<uint8_t>& pixels, const LoadProgress::State& state) {
			pixels.resize(static_cast<size_t>(kWidth) * kHeight * 4);
			fill(pixels, 0, kWidth, 0, kHeight, kBack);
			const uint32_t left = kBarIn;
			const uint32_t right = kWidth - kBarIn;
			const uint32_t top = (kHeight - kBarHigh) / 2;
			const uint32_t bottom = top + kBarHigh;
			fill(pixels, left, right, top, bottom, kTrack);
			const double span = static_cast<double>(right - left);
			double from = 0.0;
			double to = 0.0;
			if (state.share >= 0.0) {
				to = state.share;
			}
			else {
				const double phase = std::fmod(state.seconds / kSweep, 2.0);
				from = (1.0 - kBlock) * (phase < 1.0 ? phase : 2.0 - phase);
				to = from + kBlock;
			}
			fill(pixels, left + static_cast<uint32_t>(from * span), left + static_cast<uint32_t>(to * span), top, bottom, kFill);
		}

		void draw(const LoadProgress::State& state) {
			auto& bar = shown();
			auto* rhi = device();
			if (!bar.on || !rhi) {
				return;
			}
			if (!bar.texture) {
				TextureDesc desc;
				desc.width = kWidth;
				desc.height = kHeight;
				desc.format = TextureFormat::RGBA8;
				desc.usage = TextureUsage::Sampled | TextureUsage::TransferSrc | TextureUsage::TransferDst;
				desc.debugName = "Load bar";
				desc.always = "goes with the load";
				bar.texture = rhi->createTexture(desc);
				SamplerDesc sampler;
				sampler.minFilter = FilterMode::Nearest;
				sampler.magFilter = FilterMode::Nearest;
				bar.sampler = rhi->createSampler(sampler);
			}
			if (!bar.texture) {
				return;
			}
			// A frame as the renderer's are: begun, a list, presented. The list is empty, but it is what takes what the load
			// has written to the device and not sent yet (and the bar's own picture) to it: a frame presented without one
			// went on to the next with those writes let go of -- the ground and the bodies' skin missing once loaded.
			rhi->beginFrame();
			paint(bar.pixels, state);
			rhi->updateTexture(bar.texture, 0, 0, kWidth, kHeight, TextureFormat::RGBA8, bar.pixels.data());
			rhi->setPresentBlitSource(bar.texture, bar.sampler);
			const auto list = rhi->beginCommandList(CommandListType::Graphics);
			rhi->endCommandList(list);
			rhi->submit(list);
			rhi->present();
			if (bar.frames++ == 0) {
				bar.first = state.seconds;
			}
		}
	}

	void start() {
		auto* rhi = device();
		if (!rhi || !Engine::instance()->presentToScreen()) {
			return;
		}
		shown().on = true;
		LoadProgress::onProgress(draw);
	}

	void stop() {
		auto& bar = shown();
		if (!bar.on) {
			return;
		}
		LoadProgress::onProgress({});
		bar.on = false;
		LogsModule::Logger::LOG_INFO("load bar: %d frames shown, the first %.1f s into the load", bar.frames, bar.first);
		bar.frames = 0;
		bar.first = -1.0;
		if (auto* rhi = device(); rhi && (bar.texture || bar.sampler)) {
			// What the bar's frames read done with before it goes, and nothing put on the window till the renderer puts its own
			// picture there, before its first present.
			rhi->waitIdle();
			rhi->setPresentBlitSource({}, {});
			if (bar.texture) {
				rhi->destroyTexture(bar.texture);
			}
			if (bar.sampler) {
				rhi->destroySampler(bar.sampler);
			}
		}
		bar.texture = {};
		bar.sampler = {};
		bar.pixels.clear();
		bar.pixels.shrink_to_fit();
	}
}
