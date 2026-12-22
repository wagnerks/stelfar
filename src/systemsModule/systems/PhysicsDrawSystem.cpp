#include "PhysicsDrawSystem.h"

#include <vector>

#include <Jolt/Jolt.h>
#include <Jolt/Geometry/AABox.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/Shape/Shape.h>
#include <Jolt/Physics/Collision/TransformedShape.h>
#include <Jolt/Physics/PhysicsSystem.h>

#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Params.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/CameraSystem.h"
#include "systemsModule/systems/PhysicsSystem.h"

namespace SFE::SystemsModule {
	namespace {
		// Jolt hands triangles over in batches, and asks for at least this many at a time.
		constexpr int kBatch = 64;

		// How far round the camera, either way, the worlds are drawn: a terrain's field is kilometres of triangles.
		static float& kReach = Params::value("Physics draw", "reach", 20.f,
			{ .help = "How far round the camera, metres either way, F3 draws what the physics worlds hold.", .min = 5.f, .max = 1000.f });
		const Input::Action kShow = Input::declare("physics_view", { "F3" });

		Math::Vec3 point(const JPH::Float3& from) {
			return { from.x, from.y, from.z };
		}
	}

	PhysicsDrawSystem::PhysicsDrawSystem() {
		mInput.hear(kShow);
		mInput.onAction = [](Input::Action, Input::Edge edge) {
			if (edge == Input::Edge::Press) {
				sShow.store(!sShow.load(std::memory_order_relaxed), std::memory_order_relaxed);
			}
		};
	}

	void PhysicsDrawSystem::edges(const JPH::Body& body, const JPH::AABox& within, const std::function<void(const Math::Vec3&, const Math::Vec3&)>& edge) {
		if (!body.GetShape() || !within.IsValid()) {
			return;
		}
		// The shapes it is made of, where each stands; their triangles come back already standing there.
		JPH::AllHitCollisionCollector<JPH::TransformedShapeCollector> leaves;
		body.GetTransformedShape().CollectTransformedShapes(within, leaves);
		JPH::Float3 corners[kBatch * 3];
		for (const auto& leaf : leaves.mHits) {
			JPH::Shape::GetTrianglesContext walk;
			leaf.GetTrianglesStart(walk, within, JPH::RVec3::sZero());
			for (int got; (got = leaf.GetTrianglesNext(walk, kBatch, corners)) > 0;) {
				for (int i = 0; i < got; ++i) {
					const auto a = point(corners[i * 3 + 0]);
					const auto b = point(corners[i * 3 + 1]);
					const auto c = point(corners[i * 3 + 2]);
					edge(a, b);
					edge(b, c);
					edge(c, a);
				}
			}
		}
	}

	void PhysicsDrawSystem::drawWorld(PhysicsSystem* physics, const Math::Vec4& stops, const Math::Vec4& loose) const {
		if (!physics) {
			return;
		}
		// Round the camera, where there is one.
		JPH::AABox reach = JPH::AABox::sBiggest();
		if (auto* cameras = ECSHandler::getSystem<CameraSystem>()) {
			if (auto at = ECSHandler::registry().pinComponent<const ComponentsModule::TransformComponent>(cameras->getCurrentCamera())) {
				const auto pos = at->getPos(true);
				reach = JPH::AABox::sFromTwoPoints(JPH::Vec3(pos.x - kReach, pos.y - kReach, pos.z - kReach), JPH::Vec3(pos.x + kReach, pos.y + kReach, pos.z + kReach));
			}
		}
		auto& world = physics->world();
		JPH::BodyIDVector ids;
		world.GetBodies(ids);
		const auto& locks = world.GetBodyLockInterfaceNoLock();
		for (const auto id : ids) {
			JPH::BodyLockRead hold(locks, id);
			if (!hold.Succeeded()) {
				continue;
			}
			const JPH::Body& body = hold.GetBody();
			const auto& colour = PhysicsLayers::WalkBodies{}.ShouldCollideLocked(body) ? stops : loose;
			if (const JPH::AABox bounds = body.GetWorldSpaceBounds(); bounds.Overlaps(reach)) {
				edges(body, bounds.Intersect(reach), [&colour](const Math::Vec3& a, const Math::Vec3& b) { Render::Utils::renderLine(a, b, colour, 1.f); });
			}
		}
	}

	void PhysicsDrawSystem::update(float) {
		if (!sShow.load(std::memory_order_relaxed)) {
			return;
		}
		drawWorld(ECSHandler::getSystem<PhysicsSystem>(), { 0.35f, 0.8f, 1.f, 0.6f }, { 1.f, 0.55f, 0.15f, 0.6f });
	}
}
