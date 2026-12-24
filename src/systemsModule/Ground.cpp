#include "Ground.h"

#include <atomic>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "assetsModule/modelModule/Terrain.h"
#include "componentsModule/HeightfieldComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "mathModule/Forward.h"

namespace SFE::Ground {
	namespace {
		struct Field {
			std::shared_ptr<const std::vector<float>> heights;
			int samples = 0;
			float size = 0.f;
			Math::Vec3 centre;
		};

		// What the ground is made of now. Replaced whole, never changed: a thread reads the one it holds.
		struct State {
			std::vector<Field> fields;
			std::vector<std::pair<const void*, Moved>> moved;
		};

		std::mutex gLock;
		std::shared_ptr<const State> gState = std::make_shared<const State>();
		// Raised with each new state: a thread takes the state again only when it has moved on.
		std::atomic<uint64_t> gGeneration{ 1 };

		// The state as this thread last took it, taken again when it has been replaced: no shared count touched per question.
		const State& state() {
			thread_local std::shared_ptr<const State> tHeld;
			thread_local uint64_t tGeneration = 0;
			if (gGeneration.load(std::memory_order_acquire) != tGeneration) {
				std::lock_guard lock(gLock);
				tHeld = gState;
				tGeneration = gGeneration.load(std::memory_order_relaxed);
			}
			return *tHeld;
		}

		template <class Change>
		void replace(Change&& change) {
			std::lock_guard lock(gLock);
			auto next = std::make_shared<State>(*gState);
			change(*next);
			gState = std::move(next);
			gGeneration.fetch_add(1, std::memory_order_release);
		}

		float surface(const State& s, const float x, const float z, float* slopeX, float* slopeZ) {
			const Field* chosen = nullptr;
			for (const auto& field : s.fields) {
				const float half = field.size * 0.5f;
				if (std::fabs(x - field.centre.x) <= half && std::fabs(z - field.centre.z) <= half) {
					chosen = &field;
					break;
				}
			}
			if (!chosen && !s.fields.empty()) {
				chosen = &s.fields.front();
			}
			if (!chosen) {
				if (slopeX) {
					*slopeX = 0.f;
				}
				if (slopeZ) {
					*slopeZ = 0.f;
				}
				return -std::numeric_limits<float>::infinity();
			}
			return chosen->centre.y
				+ AssetsModule::heightfieldHeight(*chosen->heights, chosen->samples, chosen->size, x - chosen->centre.x, z - chosen->centre.z, slopeX, slopeZ);
		}
	}

	float laid(const float x, const float z, float* slopeX, float* slopeZ) {
		return surface(state(), x, z, slopeX, slopeZ);
	}

	float at(const float x, const float z, float* slopeX, float* slopeZ) {
		const auto& s = state();
		float height = surface(s, x, z, slopeX, slopeZ);
		if (!std::isfinite(height)) {
			return height;
		}
		for (const auto& [owner, moved] : s.moved) {
			height += moved(x, z);
		}
		return height;
	}

	float atOr(const float x, const float z, const float otherwise) {
		const float ground = at(x, z);
		return std::isfinite(ground) ? ground : otherwise;
	}

	void setMoved(const void* owner, Moved moved) {
		replace([&](State& s) {
			std::erase_if(s.moved, [owner](const auto& one) { return one.first == owner; });
			if (moved) {
				s.moved.emplace_back(owner, std::move(moved));
			}
		});
	}

	void take() {
		std::vector<Field> fields;
		auto& registry = ECSHandler::registry();
		for (const auto& [id, field] : registry.view<const ComponentsModule::HeightfieldComponent>()) {
			if (!field || field->samples < 2 || !field->heights
				|| field->heights->size() < static_cast<size_t>(field->samples) * static_cast<size_t>(field->samples)) {
				continue;
			}
			Math::Vec3 centre{};
			if (auto transform = registry.pinComponent<const TransformComponent>(id)) {
				centre = transform->getPos(true);
			}
			fields.push_back({ field->heights, field->samples, field->size, centre });
		}
		replace([&](State& s) { s.fields = std::move(fields); });
	}

	void forget() {
		replace([](State& s) { s.fields.clear(); });
	}
}
