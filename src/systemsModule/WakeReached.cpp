#include "systemsModule/WakeReached.h"

#include <vector>

#include <Jolt/Geometry/AABox.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseQuery.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>

namespace SFE::SystemsModule {
	void wakeReached(JPH::PhysicsSystem& world, float dt) {
		const float margin = world.GetPhysicsSettings().mSpeculativeContactDistance;
		JPH::BodyIDVector active;
		world.GetActiveBodies(JPH::EBodyType::RigidBody, active);
		const auto& locks = world.GetBodyLockInterface();
		std::vector<JPH::BodyID> wake;
		JPH::AllHitCollisionCollector<JPH::CollideShapeBodyCollector> reached;
		for (const auto id : active) {
			JPH::AABox swept;
			JPH::ObjectLayer layer = 0;
			JPH::CollisionGroup group;
			{
				const JPH::BodyLockRead lock(locks, id);
				if (!lock.Succeeded()) {
					continue;
				}
				const JPH::Body& body = lock.GetBody();
				if (body.IsStatic() || body.IsSensor()) {
					continue;
				}
				// How far any of it goes in the step: its middle's going, and its turning at the furthest it reaches.
				const JPH::AABox bounds = body.GetWorldSpaceBounds();
				const JPH::Vec3 move = body.GetLinearVelocity() * dt;
				const float turn = body.GetAngularVelocity().Length() * dt * bounds.GetExtent().Length();
				if (move.Length() + turn <= margin) {
					continue;
				}
				swept = bounds;
				swept.Encapsulate(JPH::AABox(bounds.mMin + move, bounds.mMax + move));
				swept.ExpandBy(JPH::Vec3::sReplicate(turn + margin));
				layer = body.GetObjectLayer();
				group = body.GetCollisionGroup();
			}
			// Looked for with its lock let go of: the broad phase's query takes no body's lock, the reads below each their own.
			reached.Reset();
			world.GetBroadPhaseQuery().CollideAABox(swept, reached, world.GetDefaultBroadPhaseLayerFilter(layer), world.GetDefaultLayerFilter(layer));
			for (const auto other : reached.mHits) {
				if (other == id) {
					continue;
				}
				const JPH::BodyLockRead lock(locks, other);
				if (lock.Succeeded() && lock.GetBody().IsDynamic() && !lock.GetBody().IsActive() && group.CanCollide(lock.GetBody().GetCollisionGroup())) {
					wake.push_back(other);
				}
			}
		}
		if (!wake.empty()) {
			world.GetBodyInterface().ActivateBodies(wake.data(), static_cast<int>(wake.size()));
		}
	}
}
