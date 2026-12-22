#pragma once

#include <atomic>

#include "core/Input.h"
#include "systemsModule/FreeFly.h"
#include "systemsModule/SystemBase.h"

namespace SFE::SystemsModule {
	class CameraSystem;

	// Flies the current camera (CameraSystem) by the actions free_camera_forward, _back, _left, _right, _up and _down held
	// (W, S, A, D, Space and Shift unless the controls' file says others), turns it with the mouse while free_camera_look is
	// held (the middle button, or the left one with Alt) and zooms it with the wheel. In no default module: an application
	// that wants it makes it (Modules::addFreeCamera), right after the camera.
	class FreeCameraController : public ecss::System {
	public:
		FreeCameraController();
		void update(float dt) override;

		// Off: the keyboard and mouse no longer fly the current camera -- something else (an application's character) has
		// it, and the cursor is that one's; its actions take no control from another's (Input::Listener::setOn). On when
		// made. Main thread.
		void setEnabled(bool enabled);
		bool enabled() const { return mEnabled.load(std::memory_order_relaxed); }

	private:
		void initKeyEvents();
		void refreshMouseLook();
		void processKeyboard(ecss::EntityId camera, FreeFly::Move direction, float deltaTime);
		void processMouseMovement(float xoffset, float yoffset, bool constrainPitch = true);
		void processMouseScroll(float yoffset);

		// The cameras it flies the current one of; null when there was no CameraSystem as it was made: it flies nothing.
		CameraSystem* mCameras = nullptr;

		bool processMouse = false;
		Input::Listener mInput;
		std::atomic<bool> mEnabled{ true };
	};
}
