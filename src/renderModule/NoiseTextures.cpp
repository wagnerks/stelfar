#include "NoiseSampling.h"
#include "NoiseTextures.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <type_traits>

#include "assetsModule/AssetsManager.h"
#include "assetsModule/TextureHandler.h"
#include "core/Engine.h"
#include "multithreading/Tasks.h"

namespace SFE::Render::NoiseTextures {
	using namespace SFE::Render::NoiseSampling;

	std::vector<uint8_t> periodicSlopes(const uint32_t n, const double width, const double shortest, const double longest,
		const uint32_t waveCount, const uint32_t seed) {
		if (!n || !waveCount || !(width > 0.0 && shortest > 0.0 && longest >= shortest)) {
			return {};
		}
		struct Wave {
			float kx, kz, amplitude, phase;
		};
		std::vector<Wave> waves;
		Random random(seed);
		for (uint32_t w = 0; w < waveCount; ++w) {
			const double length = std::exp(std::log(shortest) + random.uniform() * (std::log(longest) - std::log(shortest)));
			const double angle = random.uniform() * 2.0 * std::numbers::pi;
			const double steepness = 0.05 * (0.6 + 0.8 * random.uniform());
			const double phase = random.uniform() * 2.0 * std::numbers::pi;
			// Whole waves to a tile, both ways: anything else leaves a seam.
			const long cycles = (std::max)(1l, std::lround(width / length));
			const long nx = std::lround(static_cast<double>(cycles) * std::cos(angle));
			const long nz = std::lround(static_cast<double>(cycles) * std::sin(angle));
			if (nx == 0 && nz == 0) {
				continue;
			}
			const double kx = 2.0 * std::numbers::pi * static_cast<double>(nx) / width;
			const double kz = 2.0 * std::numbers::pi * static_cast<double>(nz) / width;
			// The same steepness at every size, so the slope each wave adds does not depend on how long it is.
			waves.push_back({ static_cast<float>(kx), static_cast<float>(kz), static_cast<float>(steepness / std::hypot(kx, kz)),
				static_cast<float>(phase) });
		}
		// cos(kx x + kz z + phase) as cos(kx x) cos(kz z + phase) - sin(kx x) sin(kz z + phase): the x half once a column.
		std::vector<float> across(waves.size() * n * 2);
		for (size_t w = 0; w < waves.size(); ++w) {
			for (uint32_t i = 0; i < n; ++i) {
				const double a = static_cast<double>(waves[w].kx) * width * i / n;
				across[(w * n + i) * 2] = static_cast<float>(std::cos(a));
				across[(w * n + i) * 2 + 1] = static_cast<float>(std::sin(a));
			}
		}
		const size_t count = static_cast<size_t>(n) * n;
		std::vector<float> slopeX(count, 0.f), slopeZ(count, 0.f);
		Tasks::forEach(n, [&](const size_t row) {
			for (size_t w = 0; w < waves.size(); ++w) {
				const auto& wave = waves[w];
				const double b = static_cast<double>(wave.kz) * width * static_cast<double>(row) / n + wave.phase;
				const float cb = static_cast<float>(std::cos(b)) * wave.amplitude;
				const float sb = static_cast<float>(std::sin(b)) * wave.amplitude;
				const float* x = &across[w * n * 2];
				float* sx = &slopeX[row * n];
				float* sz = &slopeZ[row * n];
				for (uint32_t i = 0; i < n; ++i) {
					const float common = x[i * 2] * cb - x[i * 2 + 1] * sb;
					sx[i] += wave.kx * common;
					sz[i] += wave.kz * common;
				}
			}
		}, 0, "Noise texture");
		// The steepest slope the map holds, at the 99.5th percentile of either: the shader scales it back to what the
		// waves it left out would have had.
		std::vector<float> steep;
		steep.reserve(count * 2);
		for (size_t i = 0; i < count; ++i) {
			steep.push_back(std::abs(slopeX[i]));
			steep.push_back(std::abs(slopeZ[i]));
		}
		const float scale = 1.f / (std::max)(percentile(std::move(steep), 99.5), 1e-6f);
		for (size_t i = 0; i < count; ++i) {
			slopeX[i] = std::clamp(slopeX[i] * scale, -1.f, 1.f) * 0.5f + 0.5f;
			slopeZ[i] = std::clamp(slopeZ[i] * scale, -1.f, 1.f) * 0.5f + 0.5f;
		}
		return interleaved({ &slopeX, &slopeZ, nullptr, nullptr }, count);
	}

	::AssetsModule::Texture& texture2D(const char* name, const uint32_t side, std::vector<uint8_t> (*make)()) {
		static std::mutex making;
		std::lock_guard lock(making);
		auto* assets = ::AssetsModule::AssetsManager::instance();
		if (auto* texture = assets->getAsset<::AssetsModule::Texture>(name)) {
			return *texture;
		}
		auto* texture = assets->createAsset<::AssetsModule::Texture>(name);
		::AssetsModule::TextureHandler::madeBy(*texture, [side, make](::AssetsModule::Texture& made) {
			// Worked out again for each device: kept, they took more of the computer's memory than any model, for a device
			// that is hardly ever lost.
			const auto texels = make();
			auto* rhi = Engine::instance()->rhi();
			TextureDesc desc;
			desc.width = side;
			desc.height = side;
			desc.format = TextureFormat::RGBA8;
			desc.dimension = TextureDimension::Tex2D;
			desc.mipLevels = mipLevelsFor(side, side);
			desc.debugName = "Noise textures";
			desc.always = "the ground and the sky are drawn by them every frame";
			const auto chain = ::AssetsModule::TextureHandler::buildMipChain(texels.data(), static_cast<int>(side), static_cast<int>(side));
			std::vector<const void*> levels{ texels.data() };
			for (const auto& level : chain) {
				levels.push_back(level.data());
			}
			made.texture = rhi->createTextureLevels(desc, levels);
			SamplerDesc sampler;
			sampler.minFilter = FilterMode::LinearMipmapLinear;
			sampler.magFilter = FilterMode::Linear;
			sampler.addressU = AddressMode::Repeat;
			sampler.addressV = AddressMode::Repeat;
			sampler.addressW = AddressMode::Repeat;
			sampler.maxAnisotropy = 16.f;
			made.sampler = rhi->createSampler(sampler);
			made.width = static_cast<int>(side);
			made.height = static_cast<int>(side);
			made.format = TextureFormat::RGBA8;
		});
		return *texture;
	}
}
