#include "Ground.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/Terrain.h"
#include "componentsModule/HeightfieldComponent.h"
#include "componentsModule/ModelComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/WorldState.h"
#include "debugModule/Profiler.h"
#include "systemsModule/TasksManager.h"
#include "mathModule/Forward.h"

namespace SFE::Ground {
	namespace {
		struct Field {
			ecss::EntityId entity = ecss::INVALID_ID;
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

		std::mutex gListening;
		std::vector<std::pair<const void*, std::function<void(const Relaid&)>>> gListeners;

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

		const WorldState kOfTheWorld = WorldState::by([] { replace([](State& s) { s = {}; }); });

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

		// What is drawn of an entity's field made to show its heights over the samples given anew: its textures, and the mesh its
		// model is, whose pieces' boxes are the entity's.
		void show(const ecss::EntityId entity, const ComponentsModule::HeightfieldComponent& field, const int x, const int z, const int width, const int depth) {
			auto& registry = ECSHandler::registry();
			std::vector<SFE::MeshObject3D*> pieces;
			if (const auto model = registry.pinComponent<const ModelComponent>(entity)) {
				pieces = model->getModel(0).meshes;
			}
			AssetsModule::heightfieldRelaid(field, pieces, x, z, width, depth);
			if (pieces.empty()) {
				return;
			}
			if (auto bounds = registry.pinComponent<ComponentsModule::AABBComponent>(entity)) {
				std::unique_lock lock(bounds->mtx);
				bounds->defaultAabbs.clear();
			}
			if (auto transform = registry.pinComponent<TransformComponent>(entity)) {
				SystemsModule::TasksManager::instance()->notify({ entity, SystemsModule::TRAHSFORM_RELOADED, transform.get() });
			}
		}
	}

	Math::Vec4 Relaid::square(const float margin) const {
		return { corner.x + static_cast<float>(x - 1) * step - margin, corner.z + static_cast<float>(z - 1) * step - margin,
			corner.x + static_cast<float>(x + width) * step + margin, corner.z + static_cast<float>(z + depth) * step + margin };
	}

	bool Relaid::over(const float worldX, const float worldZ, const float margin) const {
		const auto in = square(margin);
		return worldX >= in.x && worldZ >= in.y && worldX <= in.z && worldZ <= in.w;
	}

	bool Relaid::under(const int cellX, const int cellZ, const int cells) const {
		return cellX - 1 < x + width && cellX + cells + 1 >= x && cellZ - 1 < z + depth && cellZ + cells + 1 >= z;
	}

	float Relaid::raised(const float worldX, const float worldZ) const {
		if (!was || !now) {
			return 0.f;
		}
		const float size = step * static_cast<float>(samples - 1);
		const float inX = worldX - corner.x - size * 0.5f;
		const float inZ = worldZ - corner.z - size * 0.5f;
		return AssetsModule::heightfieldHeight(*now, samples, size, inX, inZ) - AssetsModule::heightfieldHeight(*was, samples, size, inX, inZ);
	}

	bool relay(const ecss::EntityId entity, const int x, const int z, const int width, const int depth, const std::vector<float>& heights) {
		SFE_PROFILE_ZONE("Ground relaid");
		auto& registry = ECSHandler::registry();
		Relaid relaid{ entity, x, z, width, depth };
		ComponentsModule::HeightfieldComponent field;
		{
			auto held = registry.pinComponent<ComponentsModule::HeightfieldComponent>(entity);
			if (!held || held->samples < 2 || !held->heights || width < 1 || depth < 1 || x < 0 || z < 0 || x + width > held->samples || z + depth > held->samples
				|| heights.size() != static_cast<size_t>(width) * static_cast<size_t>(depth)
				|| held->heights->size() < static_cast<size_t>(held->samples) * static_cast<size_t>(held->samples)) {
				return false;
			}
			relaid.was = held->heights;
			auto now = std::make_shared<std::vector<float>>(*held->heights);
			for (int row = 0; row < depth; ++row) {
				std::copy_n(heights.begin() + static_cast<std::ptrdiff_t>(row) * width, width,
					now->begin() + static_cast<std::ptrdiff_t>(z + row) * held->samples + x);
			}
			held->heights = now;
			relaid.now = std::move(now);
			relaid.samples = held->samples;
			relaid.step = held->size / static_cast<float>(held->samples - 1);
			field = *held;
		}
		Math::Vec3 centre{};
		if (const auto transform = registry.pinComponent<const TransformComponent>(entity)) {
			centre = transform->getPos(true);
		}
		relaid.corner = { centre.x - field.size * 0.5f, centre.y, centre.z - field.size * 0.5f };
		replace([&](State& s) {
			for (auto& one : s.fields) {
				if (one.entity == entity) {
					one.heights = relaid.now;
				}
			}
		});
		show(entity, field, x, z, width, depth);
		std::vector<std::pair<const void*, std::function<void(const Relaid&)>>> told;
		{
			std::lock_guard lock(gListening);
			told = gListeners;
		}
		for (const auto& [owner, listener] : told) {
			listener(relaid);
		}
		return true;
	}

	void onRelaid(const void* owner, std::function<void(const Relaid&)> listener) {
		std::lock_guard lock(gListening);
		std::erase_if(gListeners, [owner](const auto& one) { return one.first == owner; });
		if (listener) {
			gListeners.emplace_back(owner, std::move(listener));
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
		// Those drawn as they were laid anew, their entity made again since with the heights it is made of.
		std::vector<std::pair<ecss::EntityId, ComponentsModule::HeightfieldComponent>> stale;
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
			fields.push_back({ id, field->heights, field->samples, field->size, centre });
			if (!AssetsModule::heightfieldShown(*field)) {
				stale.emplace_back(id, *field);
			}
		}
		replace([&](State& s) { s.fields = std::move(fields); });
		for (const auto& [id, field] : stale) {
			show(id, field, 0, 0, field.samples, field.samples);
		}
	}

	void forget() {
		replace([](State& s) { s.fields.clear(); });
	}
}
