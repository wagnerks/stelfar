#include "FreeCameraController.h"

#include <GLFW/glfw3.h>

#include "CameraSystem.h"
#include "componentsModule/CameraComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "ecss/Registry.h"
#include "logsModule/logger.h"

namespace SFE::SystemsModule {
	namespace {
		// How fast the free flight goes, metres a second (a number of the game's to set: a scene seen from afar wants
		// it fast, a thing looked at close slow), and how far a pixel of the mouse turns it, degrees.
		float& kMovementSpeed = Params::value("Camera", "free flight speed", 100.f,
			{ .help = "How fast the free camera flies, metres a second.", .min = 0.1f, .max = 200.f });
		constexpr float kMouseSensitivity = 0.1f;

		const Input::Action kForward = Input::declare("free_camera_forward", { "W" });
		const Input::Action kBack = Input::declare("free_camera_back", { "S" });
		const Input::Action kLeft = Input::declare("free_camera_left", { "A" });
		const Input::Action kRight = Input::declare("free_camera_right", { "D" });
		const Input::Action kUp = Input::declare("free_camera_up", { "Space" });
		const Input::Action kDown = Input::declare("free_camera_down", { "Shift" });
		const Input::Action kLook = Input::declare("free_camera_look", { "MMB", "Alt+LMB" });
	}

	FreeCameraController::FreeCameraController() {
		mCameras = ECSHandler::getSystem<CameraSystem>();
		if (!mCameras) {
			LogsModule::Logger::LOG_ERROR("FreeCameraController: no CameraSystem made before it (Modules::addCamera): it flies nothing");
		}
		initKeyEvents();
	}

	void FreeCameraController::setEnabled(const bool enabled) {
		mEnabled.store(enabled, std::memory_order_relaxed);
		mInput.setOn(enabled);
	}

	void FreeCameraController::update(float dt) {
		// A capture holds the scene still, and its window is visible and takes focus: keys typed into another
		// window while it opens would fly the camera and make the frame depend on the user.
		if (!mCameras || Engine::instance()->capturingFrame() || !enabled()) {
			return;
		}
		auto cam = mCameras->getCurrentCamera();
		constexpr std::pair<const Input::Action*, FreeFly::Move> kMoves[] = { { &kForward, FreeFly::Move::Forward },
			{ &kBack, FreeFly::Move::Backward }, { &kLeft, FreeFly::Move::Left }, { &kRight, FreeFly::Move::Right },
			{ &kUp, FreeFly::Move::Up }, { &kDown, FreeFly::Move::Down } };
		for (const auto& [action, move] : kMoves) {
			if (mInput.held(*action)) {
				processKeyboard(cam, move, dt);
			}
		}
	}

	void FreeCameraController::refreshMouseLook() {
		GLFWwindow* glfwWindow = Engine::instance()->getMainWindow();
		// Only the free camera's: while something else (an application's character) has the camera, the cursor is its.
		if (!enabled()) {
			return;
		}
		const bool want = mInput.held(kLook);
		if (want == processMouse) {
			return;
		}
		processMouse = want;
		if (glfwWindow) {
			glfwSetInputMode(glfwWindow, GLFW_CURSOR, want ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL);
		}
	}

	void FreeCameraController::initKeyEvents() {
		mInput.hear({ kForward, kBack, kLeft, kRight, kUp, kDown, kLook });
		mInput.onAction = [this](Input::Action action, Input::Edge edge) {
			if (action == kLook && edge != Input::Edge::Repeat) {
				refreshMouseLook();
			}
		};
		mInput.onPointer = [this](Math::DVec2, Math::DVec2 by) {
			processMouseMovement(static_cast<float>(by.x), static_cast<float>(by.y));
		};
		mInput.onWheel = [this](float notches) {
			processMouseScroll(notches);
		};
	}

	void FreeCameraController::processKeyboard(ecss::EntityId camera, FreeFly::Move direction, float deltaTime) {
		if (camera == ecss::INVALID_ID) {
			return;
		}

		Math::Mat4 viewMatrix{};
		bool moved = false;
		{
			auto tc = ECSHandler::registry().pinComponent<TransformComponent>(camera);
			if (!tc) {
				return;
			}

			const float velocity = kMovementSpeed * deltaTime;
			const Math::Vec3 dif = FreeFly::offset(direction, tc->getForward(), tc->getRight(), velocity);
			if (dif != Math::Vec3{}) {
				tc->setPos(tc->getPos() + dif);
				tc->reloadTransform();
				viewMatrix = tc->getViewMatrix();
				moved = true;
			}
		}

		if (!moved) {
			return;
		}

		if (auto cameraComp = ECSHandler::registry().pinComponent<CameraComponent>(camera)) {
			cameraComp->updateFrustum(viewMatrix);
		}
		TasksManager::instance()->notify({ camera, CAMERA_UPDATED });
	}

	void FreeCameraController::processMouseMovement(float xoffset, float yoffset, bool constrainPitch) {
		if (!processMouse || !mCameras || Engine::instance()->capturingFrame() || !enabled()) {
			return;
		}
		const auto camera = mCameras->getCurrentCamera();
		Math::Mat4 viewMatrix{};
		{
			auto tc = ECSHandler::registry().pinComponent<TransformComponent>(camera);
			if (!tc) {
				return;
			}
			tc->setRotate(FreeFly::look(tc->getRotate(), xoffset, yoffset, kMouseSensitivity, constrainPitch));
			tc->reloadTransform();
			viewMatrix = tc->getViewMatrix();
		}
		if (auto cameraComp = ECSHandler::registry().pinComponent<CameraComponent>(camera)) {
			cameraComp->updateFrustum(viewMatrix);
		}
	}

	void FreeCameraController::processMouseScroll(float yoffset) {
		if (!mCameras || Engine::instance()->capturingFrame() || !enabled()) {
			return;
		}
		const auto camera = mCameras->getCurrentCamera();
		Math::Mat4 viewMatrix{};
		{
			auto tc = ECSHandler::registry().pinComponent<TransformComponent>(camera);
			if (!tc) {
				return;
			}
			viewMatrix = tc->getViewMatrix();
		}
		auto cameraComp = ECSHandler::registry().pinComponent<CameraComponent>(camera);
		if (!cameraComp) {
			return;
		}
		cameraComp->getProjection().setFOV(FreeFly::zoom(cameraComp->getProjection().getFOV(), yoffset));
		cameraComp->updateFrustum(viewMatrix);
	}
}
