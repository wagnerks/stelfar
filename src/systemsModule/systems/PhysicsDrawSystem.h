#pragma once

#include <atomic>
#include <functional>

#include "core/Input.h"
#include "mathModule/Forward.h"
#include "systemsModule/SystemBase.h"

namespace JPH {
	class AABox;
	class Body;
}

namespace SFE::SystemsModule {
	class PhysicsSystem;

	// What the physics worlds actually hold, drawn over the picture: every body's own shape in wireframe, fed to the
	// engine's debug pass, as far round the camera as Physics draw / reach. The action physics_view (F3) turns it on and off.
	//
	// The shapes are asked for their triangles rather than guessed at, so a hull, a box, a sphere and a capsule all
	// come out right, whatever the world was given, and a compound or a turned, moved or scaled shape is taken apart
	// into the shapes it is made of first. The main world is drawn in one colour and the loose one -- the many small
	// bodies strewn about (LoosePhysicsSystem) -- in another, so it is plain which world a body belongs to.
	class PhysicsDrawSystem : public ecss::System {
	public:
		PhysicsDrawSystem();
		void update(float dt) override;

		// Whether the drawing is on, for anything else that wants to show its own workings alongside.
		static bool shown() { return sShow.load(std::memory_order_relaxed); }

		// Each edge of the triangles of `body`'s shape where it stands, as much of it as is inside `within` (world): a
		// compound's and a decorated shape's taken from the shapes they are made of (Jolt gives triangles of those
		// alone). On whatever thread may read the body.
		static void edges(const JPH::Body& body, const JPH::AABox& within, const std::function<void(const Math::Vec3& from, const Math::Vec3& to)>& edge);

	private:
		void drawWorld(PhysicsSystem* physics, const Math::Vec4& colour) const;

		inline static std::atomic_bool sShow{ false };
		Input::Listener mInput;
	};
}
