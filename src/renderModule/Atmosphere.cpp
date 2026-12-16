#include "Atmosphere.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <numeric>
#include <vector>

#include "core/Clocks.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/Pending.h"
#include "mathModule/MatrixOperations.h"
#include "multithreading/Tasks.h"
#include "renderModule/DeviceLife.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Render::Atmosphere {
	namespace {
		EnvironmentModel gModel;

	}

	void setEnvironmentModel(const EnvironmentModel& model) {
		gModel = model;
	}

	float brightness() {
		return gModel.brightness;
	}

	Math::Vec3 radiance(const Math::Vec3& dir, const Math::Vec3& light) {
		return gModel.shade ? gModel.shade(dir, light) : Math::Vec3{ 1.f, 1.f, 1.f };
	}

	Math::Vec3 sunTransmittance(const Math::Vec3& light) {
		return gModel.transmission ? gModel.transmission(light) : Math::Vec3{ 1.f, 1.f, 1.f };
	}

	namespace {
		std::optional<ComponentsModule::EnvironmentComponent> liveSky(float time) {
			if (gModel.sample) {
				if (auto env = gModel.sample(time)) {
					return env;
				}
			}
			for (const auto& [id, sky] : ECSHandler::registry().view<const ComponentsModule::EnvironmentComponent>()) {
				if (sky) {
					return *sky;
				}
			}
			return std::nullopt;
		}

		std::optional<ComponentsModule::VectorFieldComponent> liveField() {
			if (gModel.field) {
				if (auto field = gModel.field()) {
					return field;
				}
			}
			for (const auto& [id, wind] : ECSHandler::registry().view<const ComponentsModule::VectorFieldComponent>()) {
				if (wind) {
					return *wind;
				}
			}
			return std::nullopt;
		}

		// The sky and wind as the frame being recorded reads them (takeFrame).
		struct FrameScene {
			std::optional<Environment> sky, resolved;
			std::optional<ComponentsModule::VectorFieldComponent> wind;
			bool taken = false;
		} gFrameScene;

		bool sceneFromFrame() {
			return WorldGuard::tClosed && gFrameScene.taken;
		}
	}

	namespace {
		float timeOverride() {
			auto* render = ECSHandler::getSystem<SystemsModule::RenderSystem>();
			return render ? render->getRenderData().graphics.timeOfDay : -1.f;
		}
	}

	void takeFrame() {
		const auto source = liveSky(-1.f);
		const float time = timeOverride();
		gFrameScene = { source, time >= 0.f ? liveSky(time) : source, liveField(), true };
	}

	std::optional<Environment> sceneSky(const bool withSettings) {
		if (sceneFromFrame()) {
			return withSettings ? gFrameScene.resolved : gFrameScene.sky;
		}
		return liveSky(withSettings ? timeOverride() : -1.f);
	}

	std::optional<ComponentsModule::VectorFieldComponent> sceneField(const bool withSettings) {
		auto result = sceneFromFrame() ? gFrameScene.wind : liveField();
		auto* renderSystem = result && withSettings ? ECSHandler::getSystem<SystemsModule::RenderSystem>() : nullptr;
		if (renderSystem && renderSystem->getRenderData().graphics.windStrength >= 0.f) {
			result->strength = renderSystem->getRenderData().graphics.windStrength;
		}
		return result;
	}

	bool skyParams(const SystemsModule::RenderData& renderData, SkyParams& out) {
		const auto sky = sceneSky();
		if (!sky) {
			return false;
		}
		const auto toSun = sky->toSun();
		const auto sun = sunTransmittance(toSun) * renderData.graphics.sunIntensity * sky->directTransmission;
		// Unjittered on the CPU side, and of the camera's turn and projection alone: what it gives back is a point from the
		// eye. With the eye's place in it too, a thousand metres from the world's middle, the floats' rounding of its
		// inverse turned the sky's direction another way by up to half a pixel each frame the eye moved: the sky trembled
		// as one walked.
		{
			auto turned = renderData.current.view;
			turned[3][0] = turned[3][1] = turned[3][2] = 0.f;
			out.invViewProj = Math::inverse(renderData.current.projection * turned);
		}
		out.toSun[0] = toSun.x;
		out.toSun[1] = toSun.y;
		out.toSun[2] = toSun.z;
		out.toSun[3] = 0.f;
		out.sunColor[0] = sun.x;
		out.sunColor[1] = sun.y;
		out.sunColor[2] = sun.z;
		// Wrapped so the float keeps its precision in a long session; the drift jumps once a day.
		out.sunColor[3] = static_cast<float>(std::fmod(Engine::instance()->animationClock(), 3600.0)); // as RenderSystem wraps the wind clock: the cloud drift must match between the sky and the shadows it casts
		out.cameraPos[0] = renderData.mCameraPos.x;
		out.cameraPos[1] = renderData.mCameraPos.y;
		out.cameraPos[2] = renderData.mCameraPos.z;
		out.cameraPos[3] = brightness() * renderData.graphics.sunIntensity;
		out.wind[0] = renderData.current.wind.x;
		out.wind[1] = renderData.current.wind.y;
		out.wind[2] = renderData.current.wind.z;
		out.wind[3] = 0.f;
		return true;
	}

	namespace {
		// What the sky's tables hold on the device, made as they are first asked for. Let go of with the device (Render::DeviceLife)
		// and made again on demand.
		struct SkyTables {
			// The sky seen every way round, three written in turn (skyTexture).
			SkyTexture sky;
			std::array<TextureHandle, 3> ring{};
			size_t written = 0;
			Math::Vec3 bakedFor{ 0.f, -2.f, 0.f };

			void letGo() {
				auto* rhi = Engine::instance()->rhi();
				if (sky.sampler) {
					rhi->destroySampler(sky.sampler);
				}
				for (auto& texture : ring) {
					if (texture) {
						rhi->destroyTexture(texture);
					}
					texture = {};
				}
				sky = {};
				written = 0;
				bakedFor = { 0.f, -2.f, 0.f };
			}
		};

		SkyTables& tables() {
			static SkyTables all;
			static Render::DeviceLife::Membership life("sky tables", Render::DeviceLife::Layer::Assets, [] { all.letGo(); }, [] {});
			return all;
		}

	}

	namespace {
		constexpr uint32_t kSkyWidth = 128;
		constexpr uint32_t kSkyHeight = 32;

		// The sky's colour seen every way round and up, for the sun `toSun`, a row on each core.
		void bakeSky(const Math::Vec3& toSun, std::vector<float>& texels) {
			texels.resize(static_cast<size_t>(kSkyWidth) * kSkyHeight * 4);
			std::vector<uint32_t> rows(kSkyHeight);
			std::iota(rows.begin(), rows.end(), 0u);
			SFE::Tasks::forEach(rows.begin(), rows.end(), [&](const uint32_t row) {
				const float v = (static_cast<float>(row) + 0.5f) / kSkyHeight;
				const float height = v * v;
				const float across = std::sqrt((std::max)(1.f - height * height, 0.f));
				for (uint32_t column = 0; column < kSkyWidth; ++column) {
					const float azimuth = ((static_cast<float>(column) + 0.5f) / kSkyWidth - 0.5f) * 6.2831853f;
					const auto color = radiance({ std::cos(azimuth) * across, height, std::sin(azimuth) * across }, toSun);
					const size_t at = (static_cast<size_t>(row) * kSkyWidth + column) * 4;
					texels[at] = color.x;
					texels[at + 1] = color.y;
					texels[at + 2] = color.z;
					texels[at + 3] = 1.f;
				}
			});
		}
	}

	bool sunMoved(const Math::Vec3& bakedFor, const Math::Vec3& toSun) {
		const float apart = Math::dot(Math::normalize(bakedFor), Math::normalize(toSun));
		return !(apart >= 0.99984770f); // cos 1 degree; any not a number moved
	}

	namespace {
		// Whether the sky shown was baked for another sun than the scene's now, or none is yet, and the frame whose sun that is
		// (the device's thread writes them, the first first), told to what waits for the picture.
		std::atomic<uint32_t> gSkyBehind{ 0 };
		std::atomic<uint64_t> gSkyOn{ 0 };
		const Pending::Source gSkyPending("sky", [] { return size_t{ gSkyBehind.load() }; }, [] { return Pending::onDevice(gSkyOn.load()); });
	}

	SkyTexture skyTexture() {
		// Three written in turn, each by then read by no frame still in flight: made anew each time (and the old freed),
		// or written over while frames still read it, it held the driver up for seconds at a time.
		auto& sky = tables().sky;
		auto& ring = tables().ring;
		auto& written = tables().written;
		auto& bakedFor = tables().bakedFor;
		// When it was last baked, on the simulation's clock: a sun on the move is baked again at most every 0.1 s of the
		// world's time, so a frame stepped shows the same sky on every run.
		static double bakedAt = 0.0;
		// A bake on the workers, for the sun `bakingFor` at `bakingAt`: taken in once done (Clocks::ready: waited for when
		// frames step the world). Baked on the main thread, a sun on the move held it up a couple of milliseconds every
		// tenth of a second.
		static Tasks::Handle baking;
		static std::vector<float> baked;
		static Math::Vec3 bakingFor;
		static double bakingAt = 0.0;

		auto* rhi = Engine::instance()->rhi();
		const double now = Clocks::simulation();
		if (!sky.sampler) {
			SamplerDesc desc;
			desc.addressU = AddressMode::Repeat;
			sky.sampler = rhi->createSampler(desc);
		}
		const auto upload = [&](const std::vector<float>& texels) {
			written = (written + 1) % ring.size();
			if (ring[written]) {
				rhi->updateTexture(ring[written], 0, 0, kSkyWidth, kSkyHeight, TextureFormat::RGBA32F, texels.data());
			}
			else {
				TextureDesc desc;
				desc.width = kSkyWidth;
				desc.height = kSkyHeight;
				desc.format = TextureFormat::RGBA32F;
				desc.debugName = "Atmosphere sky";
				ring[written] = rhi->createTexture(desc, texels.data());
			}
			sky.texture = ring[written];
		};
		if (baking.valid() && Clocks::ready(baking)) {
			baking = {};
			upload(baked);
			bakedFor = bakingFor;
			bakedAt = bakingAt;
		}

		const auto scene = sceneSky();
		const Math::Vec3 toSun = scene ? scene->toSun() : Math::Vec3{ 0.f, 1.f, 0.f };
		const bool moved = toSun.x != bakedFor.x || toSun.y != bakedFor.y || toSun.z != bakedFor.z;
		gSkyBehind.store(!sky.texture || sunMoved(bakedFor, toSun) ? 1u : 0u);
		gSkyOn.store(Pending::drawn());
		if (sky.texture && (!moved || baking.valid() || (now >= bakedAt && now - bakedAt < 0.1))) {
			return sky;
		}
		// The first one there and then: there is none to show meanwhile.
		if (!sky.texture) {
			bakeSky(toSun, baked);
			upload(baked);
			bakedFor = toSun;
			bakedAt = now;
			return sky;
		}
		bakingFor = toSun;
		bakingAt = now;
		baking = Tasks::run([toSun] { bakeSky(toSun, baked); }, Tasks::Priority::Normal, "Sky bake");
		return sky;
	}
}
