#include "renderModule/TerrainPatch.h"

#include "logsModule/logger.h"

namespace SFE::Render {
	namespace {
		// The patch as last published, and RenderSystem's stand-ins for its heights and shifts. Main thread.
		struct PatchState {
			TerrainPatch published{};
			RenderHardwareInterface* rhi = nullptr;
			SamplerHandle nearest{};
			TextureHandle flat{};
			TextureHandle still{};
		};

		PatchState& state() {
			static PatchState patch;
			return patch;
		}
	}

	void publishTerrainPatch(const TerrainPatch& patch) {
		state().published = patch;
	}

	const TerrainPatch& terrainPatch() {
		return state().published;
	}

	void createTerrainPatch(RenderHardwareInterface& rhi) {
		auto& patch = state();
		if (patch.rhi) {
			LogsModule::Logger::LOG_ERROR("TerrainPatch: made a second time; the first stands");
			return;
		}
		patch.rhi = &rhi;
		// texelFetch reads a vertex's height as it is: nearest.
		SamplerDesc nearest;
		nearest.minFilter = FilterMode::Nearest;
		nearest.magFilter = FilterMode::Nearest;
		patch.nearest = rhi.createSampler(nearest);
		TextureDesc desc;
		desc.width = 1;
		desc.height = 1;
		desc.format = TextureFormat::R32F;
		desc.usage = TextureUsage::Sampled;
		desc.debugName = "Terrain level patch";
		const float height = 0.f;
		patch.flat = rhi.createTexture(desc, &height);
		desc.format = TextureFormat::RGBA32F;
		const float shift[4] = { 0.f, 0.f, 0.f, 0.f };
		patch.still = rhi.createTexture(desc, shift);
	}

	void destroyTerrainPatch() {
		auto& patch = state();
		if (patch.rhi) {
			// The stand-ins alone: the heights and shifts published are their producer's.
			if (patch.nearest) {
				patch.rhi->destroySampler(patch.nearest);
			}
			if (patch.flat) {
				patch.rhi->destroyTexture(patch.flat);
			}
			if (patch.still) {
				patch.rhi->destroyTexture(patch.still);
			}
		}
		patch = {};
	}

	std::pair<TextureHandle, SamplerHandle> terrainPatchHeights() {
		const auto& patch = state();
		return { patch.published.heights ? patch.published.heights : patch.flat, patch.nearest };
	}

	std::pair<TextureHandle, SamplerHandle> terrainPatchShifts() {
		const auto& patch = state();
		return { patch.published.shifts ? patch.published.shifts : patch.still, patch.nearest };
	}
}
