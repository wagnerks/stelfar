#pragma once

#include <atomic>
#include <chrono>
#include <optional>

#include "core/Input.h"
#include "systemsModule/FreeFly.h"
#include "systemsModule/SystemBase.h"

namespace SFE::SystemsModule {
	class CameraSystem;

	// Flies the current camera (CameraSystem) by the actions free_camera_forward, _back, _left, _right, _up and _down held
	// (W, S, A, D, Space and Ctrl unless the controls' file says others), several times faster while free_camera_fast is
	// (Shift), and turns it with the mouse while free_camera_look is held (the right or the middle button, or the left one
	// with Alt) or the application has it look freely (lookFreely). The wheel makes it fly faster or slower, a share of its
	// speed a notch, and shows how fast for a moment; with free_camera_zoom held (Z) it zooms. In no default module: an
	// application that wants it makes it (Modules::addFreeCamera), right after the camera.
	class FreeCameraController : public ecss::System {
	public:
		FreeCameraController();
		~FreeCameraController() override;
		void update(float dt) override;

		// Off: the keyboard and mouse no longer fly the current camera -- something else (an application's character) has
		// it, and the cursor is that one's; its actions take no control from another's (Input::Listener::setOn), as they do
		// while it is on. On when
		// made. Main thread.
		void setEnabled(bool enabled);
		bool enabled() const { return mEnabled.load(std::memory_order_relaxed); }

		// The mouse turns it with nothing held, the cursor kept in the window meanwhile: for an application that gives the
		// cursor back itself (a key of its own, its panels up). Off when made and each time it is turned off. Main thread.
		void lookFreely(bool freely);

		// How fast it flies now, metres a second (free_camera_fast aside): its set speed as the wheel has changed it.
		float speed() const;

	private:
		void initKeyEvents();
		void refreshMouseLook();
		void processKeyboard(ecss::EntityId camera, FreeFly::Move direction, float deltaTime);
		void processMouseMovement(float xoffset, float yoffset, bool constrainPitch = true);
		void processMouseScroll(float yoffset);
		void drawSpeed() const;

		// The cameras it flies the current one of; null when there was no CameraSystem as it was made: it flies nothing.
		CameraSystem* mCameras = nullptr;

		bool processMouse = false;
		bool mLookFreely = false;
		float mTimes = 1.f; // its set speed, as the wheel has made it faster or slower
		std::optional<std::chrono::steady_clock::time_point> mSpeedSaid; // when its speed was last put on the screen
		Input::Listener mInput;
		std::atomic<bool> mEnabled{ true };
	};
}
