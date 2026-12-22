#pragma once

#include <Jolt/Jolt.h>
#include <Jolt/Physics/PhysicsSystem.h>

namespace SFE::SystemsModule {
	// Before a step of `world`, `dt` long: each sleeping body that a body going faster than Jolt's speculative contact
	// distance a step can reach in it, woken as the step begins. Jolt wakes a body it finds touched only partway through the
	// step, and the joints it solves in a step are those of what was awake as the step began (its
	// JobDetermineActiveConstraints): so a body woken by a hit took the hit without its joints. A boom asleep on its hinge,
	// struck by a car at 6 m/s, went along with the car for that step and stood inside it after. A body going slower comes
	// only against what it is touching already, which Jolt wakes as before. The engine's worlds call it before every step
	// (PhysicsSystem::update); a world stepped elsewhere calls it so too.
	void wakeReached(JPH::PhysicsSystem& world, float dt);
}
