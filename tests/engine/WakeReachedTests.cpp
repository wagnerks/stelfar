#include <algorithm>
#include <memory>
#include <cstdio>

#include <gtest/gtest.h>

#include "systemsModule/PhysicsLayers.h"
#include "systemsModule/WakeReached.h"

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Constraints/HingeConstraint.h>
#include <Jolt/RegisterTypes.h>

namespace SFE::EngineTests {
	namespace {
		constexpr float kDt = 1.f / 60.f;
		// The boom's face toward what comes at it, and how fast that comes: 11 cm a step, more than the boom is thick.
		constexpr float kFace = 0.025f;
		constexpr float kSpeed = 6.4f;

		// A world with no gravity, the engine's layers; a boom 2 m long and 5 cm thick on a hinge at its end fixed to the
		// world, its axis along z, as heavy as a gate's and asleep as a lowered barrier's stands (or `awake`); and a box as
		// heavy as a laden car coming at its face along -z.
		struct Struck {
			SystemsModule::PhysicsLayers::BroadPhase broad;
			SystemsModule::PhysicsLayers::ObjectVsBroadPhase objectVsBroad;
			SystemsModule::PhysicsLayers::ObjectPairs pairs;
			std::unique_ptr<JPH::PhysicsSystem> physics;
			JPH::TempAllocatorImpl temp{ 4 * 1024 * 1024 };
			JPH::JobSystemSingleThreaded jobs{ JPH::cMaxPhysicsJobs };
			JPH::BodyID boom;
			JPH::BodyID box;

			// The box's front `gap` off the boom's face.
			explicit Struck(float gap, bool awake = false) {
				if (!JPH::Factory::sInstance) {
					JPH::RegisterDefaultAllocator();
					JPH::Factory::sInstance = new JPH::Factory();
					JPH::RegisterTypes();
				}
				physics = std::make_unique<JPH::PhysicsSystem>();
				physics->Init(16, 0, 16, 16, broad, objectVsBroad, pairs);
				physics->SetGravity(JPH::Vec3::sZero());
				auto& bodies = physics->GetBodyInterface();
				JPH::BodyCreationSettings arm(new JPH::BoxShape(JPH::Vec3(1.f, 0.025f, kFace)), JPH::RVec3::sZero(), JPH::Quat::sIdentity(),
					JPH::EMotionType::Dynamic, SystemsModule::PhysicsLayers::kMoving);
				arm.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
				arm.mMassPropertiesOverride.mMass = 70.f;
				boom = bodies.CreateAndAddBody(arm, awake ? JPH::EActivation::Activate : JPH::EActivation::DontActivate);
				JPH::HingeConstraintSettings hinge;
				hinge.mPoint1 = hinge.mPoint2 = JPH::RVec3(-1.f, 0.f, 0.f);
				hinge.mHingeAxis1 = hinge.mHingeAxis2 = JPH::Vec3::sAxisZ();
				hinge.mNormalAxis1 = hinge.mNormalAxis2 = JPH::Vec3::sAxisX();
				// Solved over more steps than the world's few, as a gate's is (DoorLeaf::Law): a light boom a heavy car is driven
				// into holds on its hinge only so.
				hinge.mNumVelocityStepsOverride = 40;
				hinge.mNumPositionStepsOverride = 10;
				JPH::BodyLockWrite lock(physics->GetBodyLockInterface(), boom);
				physics->AddConstraint(hinge.Create(JPH::Body::sFixedToWorld, lock.GetBody()));
				lock.ReleaseLock();
				JPH::BodyCreationSettings car(new JPH::BoxShape(JPH::Vec3(0.9f, 0.7f, 2.f)), JPH::RVec3(0.f, 0.f, kFace + gap + 2.f), JPH::Quat::sIdentity(),
					JPH::EMotionType::Dynamic, SystemsModule::PhysicsLayers::kMoving);
				car.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
				car.mMassPropertiesOverride.mMass = 1800.f;
				car.mFriction = 0.f;
				car.mLinearVelocity = JPH::Vec3(0.f, 0.f, -kSpeed);
				box = bodies.CreateAndAddBody(car, JPH::EActivation::Activate);
			}
			void step(bool woken) {
				if (woken) {
					SystemsModule::wakeReached(*physics, kDt);
				}
				physics->Update(kDt, 1, &temp, &jobs);
			}
			// How far the box's front has gone past the boom's face.
			float past() const { return kFace - static_cast<float>(physics->GetBodyInterface().GetPosition(box).GetZ() - 2.f); }
		};
	}

	// Struck while asleep, the boom holds on its hinge as one awake does: woken as the step begins in which the box can
	// reach it, it meets it on its hinge. Left to Jolt, woken by the hit partway through the step, it took the hit without
	// its hinge, went along with the box for that step, and the box went 10 cm further into it.
	TEST(WakeReached, AJointedBodyAsleepHoldsOnItsJointWhenStruck) {
		const auto furthest = [](bool awake, bool woken) {
			Struck struck(0.083f, awake);
			EXPECT_EQ(struck.physics->GetBodyInterface().IsActive(struck.boom), awake);
			float most = 0.f;
			for (int i = 0; i < 60; ++i) {
				struck.step(woken);
				most = (std::max)(most, struck.past());
			}
			EXPECT_GT(struck.physics->GetBodyInterface().GetLinearVelocity(struck.box).GetZ(), 0.f); // thrown back
			return most;
		};
		const float awake = furthest(true, false), woken = furthest(false, true), left = furthest(false, false);
		std::printf("the box went %.3f m into the boom awake, %.3f asleep woken before the step, %.3f asleep left to Jolt\n", awake, woken, left);
		EXPECT_NEAR(woken, awake, 0.005f);
		EXPECT_GT(left, awake + 0.05f);
	}

	// What a body cannot reach in the step stays asleep; what it can is woken before it; one going no faster than the
	// speculative contact distance a step wakes nothing.
	TEST(WakeReached, OnlyWhatCanBeReachedInTheStepIsWoken) {
		{
			Struck far(kSpeed * kDt + 0.1f);
			SystemsModule::wakeReached(*far.physics, kDt);
			EXPECT_FALSE(far.physics->GetBodyInterface().IsActive(far.boom));
		}
		{
			Struck near(kSpeed * kDt - 0.01f);
			SystemsModule::wakeReached(*near.physics, kDt);
			EXPECT_TRUE(near.physics->GetBodyInterface().IsActive(near.boom));
		}
		{
			Struck slow(0.015f);
			slow.physics->GetBodyInterface().SetLinearVelocity(slow.box, JPH::Vec3(0.f, 0.f, -0.01f / kDt));
			SystemsModule::wakeReached(*slow.physics, kDt);
			EXPECT_FALSE(slow.physics->GetBodyInterface().IsActive(slow.boom));
		}
	}
}
