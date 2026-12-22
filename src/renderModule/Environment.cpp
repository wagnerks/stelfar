#include "Environment.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <numeric>

#include "core/Clocks.h"
#include "core/Engine.h"
#include "core/Pending.h"
#include "mathModule/Angles.h"
#include "multithreading/Tasks.h"
#include "renderModule/DeviceLife.h"

namespace SFE::Render::Environment {
	namespace {
		// What set() last gave and its number, the bake under way and the newest done: the main thread's, but for the
		// newest bake handed to other threads under the lock.
		std::shared_ptr<const Radiance> gRadiance;
		std::atomic<uint64_t> gVersion{ 0 };
		std::atomic<bool> gPresent{ false };
		Tasks::Handle gBaking;
		uint64_t gBakingVersion = 0;
		std::shared_ptr<Baked> gBakingInto;
		std::mutex gLock;
		std::shared_ptr<const Baked> gNewest;

		float sign(const float v) {
			return v < 0.f ? -1.f : 1.f;
		}

		// The means over the sphere from a fixed spread of directions (a Fibonacci sphere), each standing for an even share
		// of it, as the octahedral map's texels do not.
		void takeMeans(Baked& baked) {
			constexpr int kDirections = 2048;
			const float golden = Math::kPi * (3.f - std::sqrt(5.f));
			Math::Vec3 upper{}, all{};
			int upperCount = 0;
			for (int i = 0; i < kDirections; ++i) {
				const float y = 1.f - 2.f * (static_cast<float>(i) + 0.5f) / kDirections;
				const float r = std::sqrt((std::max)(0.f, 1.f - y * y));
				const float a = golden * static_cast<float>(i);
				const auto value = baked.sample({ std::cos(a) * r, y, std::sin(a) * r });
				all = all + value;
				if (y > 0.f) {
					upper = upper + value;
					++upperCount;
				}
			}
			baked.mean = all * (1.f / kDirections);
			baked.upperMean = upper * (1.f / (std::max)(upperCount, 1));
		}

		void bake(const Radiance& radiance, Baked& out) {
			out.texels.assign(static_cast<size_t>(kSize) * kSize * 4, 0.f);
			std::vector<uint32_t> rows(kSize);
			std::iota(rows.begin(), rows.end(), 0u);
			Tasks::forEach(rows.begin(), rows.end(), [&](const uint32_t row) {
				for (uint32_t column = 0; column < kSize; ++column) {
					const Math::Vec2 uv{ (static_cast<float>(column) + 0.5f) / kSize, (static_cast<float>(row) + 0.5f) / kSize };
					const auto value = radiance(dirOf(uv));
					const size_t at = (static_cast<size_t>(row) * kSize + column) * 4;
					out.texels[at] = std::isfinite(value.x) ? value.x : 0.f;
					out.texels[at + 1] = std::isfinite(value.y) ? value.y : 0.f;
					out.texels[at + 2] = std::isfinite(value.z) ? value.z : 0.f;
					out.texels[at + 3] = 1.f;
				}
			});
			takeMeans(out);
		}

		void publish(std::shared_ptr<const Baked> baked) {
			std::lock_guard lock(gLock);
			gNewest = std::move(baked);
		}

		void startBake() {
			gBakingVersion = gVersion.load();
			gBakingInto = std::make_shared<Baked>();
			gBakingInto->version = gBakingVersion;
			gBaking = Tasks::run([radiance = gRadiance, into = gBakingInto] { bake(*radiance, *into); },
				Tasks::Priority::Normal, "Environment bake");
		}

		// Whether the environment shown is another than the one last given, and the frame that bake is for, told to what
		// waits for the picture.
		std::atomic<uint32_t> gBehind{ 0 };
		std::atomic<uint64_t> gBehindOn{ 0 };
		const Pending::Source gPending("environment", [] { return size_t{ gBehind.load() }; },
			[] { return Pending::onDevice(gBehindOn.load()); });

		// The device's copies, three written in turn: each by then read by no frame still in flight.
		struct DeviceMaps {
			std::array<TextureHandle, 3> ring{};
			size_t written = 0;
			SamplerHandle sampler;
			Map shown;

			void letGo() {
				auto* rhi = Engine::instance()->rhi();
				if (sampler) {
					rhi->destroySampler(sampler);
				}
				for (auto& texture : ring) {
					if (texture) {
						rhi->destroyTexture(texture);
					}
					texture = {};
				}
				sampler = {};
				shown = {};
				written = 0;
			}
		};

		DeviceMaps& deviceMaps() {
			static DeviceMaps all;
			static DeviceLife::Membership life("environment map", DeviceLife::Layer::Assets, [] { all.letGo(); }, [] {});
			return all;
		}
	}

	Math::Vec2 uvOf(const Math::Vec3& dir) {
		const float size = std::fabs(dir.x) + std::fabs(dir.y) + std::fabs(dir.z);
		if (size <= 0.f) {
			return { 0.5f, 0.5f };
		}
		float x = dir.x / size;
		float z = dir.z / size;
		if (dir.y < 0.f) {
			const float folded = (1.f - std::fabs(z)) * sign(x);
			z = (1.f - std::fabs(x)) * sign(z);
			x = folded;
		}
		return { x * 0.5f + 0.5f, z * 0.5f + 0.5f };
	}

	Math::Vec3 dirOf(const Math::Vec2& uv) {
		float x = uv.x * 2.f - 1.f;
		float z = uv.y * 2.f - 1.f;
		const float y = 1.f - std::fabs(x) - std::fabs(z);
		if (y < 0.f) {
			const float folded = (1.f - std::fabs(z)) * sign(x);
			z = (1.f - std::fabs(x)) * sign(z);
			x = folded;
		}
		return Math::normalize(Math::Vec3{ x, y, z });
	}

	Math::Vec3 Baked::sample(const Math::Vec3& dir) const {
		if (texels.empty()) {
			return {};
		}
		const auto uv = uvOf(dir);
		const float fx = std::clamp(uv.x * kSize - 0.5f, 0.f, static_cast<float>(kSize - 1));
		const float fy = std::clamp(uv.y * kSize - 0.5f, 0.f, static_cast<float>(kSize - 1));
		const uint32_t x0 = static_cast<uint32_t>(fx), y0 = static_cast<uint32_t>(fy);
		const uint32_t x1 = (std::min)(x0 + 1, kSize - 1), y1 = (std::min)(y0 + 1, kSize - 1);
		const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
		const auto at = [this](const uint32_t x, const uint32_t y) {
			const size_t i = (static_cast<size_t>(y) * kSize + x) * 4;
			return Math::Vec3{ texels[i], texels[i + 1], texels[i + 2] };
		};
		const auto top = at(x0, y0) * (1.f - tx) + at(x1, y0) * tx;
		const auto bottom = at(x0, y1) * (1.f - tx) + at(x1, y1) * tx;
		return top * (1.f - ty) + bottom * ty;
	}

	void set(Radiance radiance) {
		if (!radiance) {
			clear();
			return;
		}
		gRadiance = std::make_shared<const Radiance>(std::move(radiance));
		const auto version = gVersion.fetch_add(1) + 1;
		gPresent.store(true);
		gBehind.store(1u);
		gBehindOn.store(Pending::drawn());
		// The first there and then: there is none to show meanwhile.
		if (!baked()) {
			auto first = std::make_shared<Baked>();
			first->version = version;
			bake(*gRadiance, *first);
			publish(std::move(first));
			gBehind.store(0u);
		}
		else if (!gBaking.valid()) {
			startBake();
		}
	}

	void clear() {
		gRadiance.reset();
		gVersion.fetch_add(1);
		gPresent.store(false);
		gBehind.store(0u);
		publish(nullptr);
	}

	bool present() {
		return gPresent.load();
	}

	std::shared_ptr<const Baked> baked() {
		std::lock_guard lock(gLock);
		return gNewest;
	}

	void takeFrame() {
		// A bake done is shown from this frame, waited for where frames step the world (Clocks::ready) so a frame stepped
		// shows the same light on every run; one given meanwhile is baked next.
		if (gBaking.valid() && Clocks::ready(gBaking)) {
			gBaking = {};
			if (gRadiance && gBakingVersion > (baked() ? baked()->version : 0)) {
				publish(std::move(gBakingInto));
			}
			gBakingInto.reset();
		}
		if (gRadiance && !gBaking.valid() && baked() && baked()->version < gVersion.load()) {
			startBake();
		}
		const auto newest = baked();
		gBehind.store(gRadiance && (!newest || newest->version < gVersion.load()) ? 1u : 0u);
		if (gBehind.load()) {
			gBehindOn.store(Pending::drawn());
		}
	}

	Map map() {
		auto& maps = deviceMaps();
		const auto newest = baked();
		if (!newest) {
			return {};
		}
		if (maps.shown.version == newest->version && maps.shown.texture) {
			return maps.shown;
		}
		auto* rhi = Engine::instance()->rhi();
		if (!maps.sampler) {
			SamplerDesc desc;
			desc.addressU = AddressMode::ClampToEdge;
			desc.addressV = AddressMode::ClampToEdge;
			maps.sampler = rhi->createSampler(desc);
		}
		maps.written = (maps.written + 1) % maps.ring.size();
		auto& texture = maps.ring[maps.written];
		if (texture) {
			rhi->updateTexture(texture, 0, 0, kSize, kSize, TextureFormat::RGBA32F, newest->texels.data());
		}
		else {
			TextureDesc desc;
			desc.width = kSize;
			desc.height = kSize;
			desc.format = TextureFormat::RGBA32F;
			desc.debugName = "Environment";
			texture = rhi->createTexture(desc, newest->texels.data());
		}
		maps.shown = { texture, maps.sampler, newest->version, newest->upperMean, newest->mean };
		return maps.shown;
	}
}
