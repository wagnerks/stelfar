#include "Fields.h"

#include <cmath>
#include <mutex>
#include <vector>

#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/WorldGuard.h"
#include "mathModule/VectorOperations.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Fields {
	namespace {
		struct Placed {
			ComponentsModule::FieldComponent field;
			Math::Vec3 origin;
		};

		// The fields as the frame being recorded reads them.
		std::mutex gFrameLock;
		std::vector<Placed> gFrame;
		bool gTaken = false;

		std::vector<Placed> live() {
			std::vector<Placed> placed;
			for (const auto& [id, field] : ECSHandler::registry().view<const ComponentsModule::FieldComponent>()) {
				if (!field) {
					continue;
				}
				Math::Vec3 origin{};
				if (auto transform = ECSHandler::registry().pinComponent<const TransformComponent>(id)) {
					origin = transform->getPos(true);
				}
				placed.push_back({ *field, origin });
			}
			return placed;
		}

		std::vector<Placed> fields() {
			if (WorldGuard::tClosed) {
				std::lock_guard lock(gFrameLock);
				return gTaken ? gFrame : std::vector<Placed>{};
			}
			return live();
		}

		float settingsWind() {
			if (WorldGuard::tClosed) {
				return -1.f;
			}
			auto* render = ECSHandler::getSystem<SystemsModule::RenderSystem>();
			return render ? render->getRenderData().graphics.windStrength : -1.f;
		}

		Math::Vec3 valueOf(const Placed& placed, const Math::Vec3& point, const float strengthOverride) {
			const auto& f = placed.field;
			const float strength = strengthOverride >= 0.f ? strengthOverride : f.strength;
			if (f.shape == ComponentsModule::FieldComponent::Shape::Radial) {
				const auto towards = placed.origin - point;
				const float distance = Math::length(towards);
				if (distance <= 1e-6f) {
					return {};
				}
				const float size = strength * std::pow((std::max)(f.reference, 1e-6f) / distance, f.falloff);
				return towards * (size / distance);
			}
			const float length = Math::length(f.direction);
			return length > 1e-6f ? f.direction * (strength / length) : Math::Vec3{};
		}

		Math::Vec3 sum(const std::vector<Placed>& placed, const Role role, const Math::Vec3& point, const float strengthOverride) {
			Math::Vec3 total{};
			for (const auto& one : placed) {
				if (one.field.role == role) {
					total = total + valueOf(one, point, strengthOverride);
				}
			}
			return total;
		}
	}

	Math::Vec3 at(const Role role, const Math::Vec3& point, const bool withSettings) {
		const float wind = withSettings && role == Role::Wind ? settingsWind() : -1.f;
		return sum(fields(), role, point, wind);
	}

	bool any(const Role role) {
		for (const auto& one : fields()) {
			if (one.field.role == role) {
				return true;
			}
		}
		return false;
	}

	Math::Vec3 up(const Math::Vec3& point) {
		const auto gravity = at(Role::Gravity, point);
		const float size = Math::length(gravity);
		return size > 1e-6f ? gravity * (-1.f / size) : Math::Vec3{ 0.f, 1.f, 0.f };
	}

	Level levelWind(const Math::Vec3& point, const bool withSettings) {
		const auto placed = fields();
		const float override = withSettings ? settingsWind() : -1.f;
		const auto gravity = sum(placed, Role::Gravity, point, -1.f);
		const float g = Math::length(gravity);
		const Math::Vec3 upward = g > 1e-6f ? gravity * (-1.f / g) : Math::Vec3{ 0.f, 1.f, 0.f };
		const auto level = [&](const Math::Vec3& v) { return v - upward * Math::dot(v, upward); };
		const auto wind = level(sum(placed, Role::Wind, point, override));
		Level result;
		result.strength = Math::length(wind);
		if (result.strength > 1e-6f) {
			result.direction = wind * (1.f / result.strength);
			return result;
		}
		// Still air keeps the way its fields point, so what turns with the wind does not turn back when it drops.
		for (const auto& one : placed) {
			if (one.field.role == Role::Wind) {
				const auto way = level(valueOf(one, point, 1.f));
				const float size = Math::length(way);
				if (size > 1e-6f) {
					result.direction = way * (1.f / size);
					break;
				}
			}
		}
		return result;
	}

	void takeFrame() {
		auto placed = live();
		std::lock_guard lock(gFrameLock);
		gFrame = std::move(placed);
		gTaken = true;
	}
}
