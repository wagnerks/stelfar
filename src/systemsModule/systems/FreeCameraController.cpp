#include "FreeCameraController.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>

#include <GLFW/glfw3.h>
#include <imgui.h>

#include "CameraSystem.h"
#include "componentsModule/CameraComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/DebugPanels.h"
#include "ecss/Registry.h"
#include "logsModule/logger.h"

namespace SFE::SystemsModule {
	namespace {
		// How fast the free flight goes, metres a second (a number of the game's to set: a scene seen from afar wants
		// it fast, a thing looked at close slow), and how far a pixel of the mouse turns it, degrees.
		float& kMovementSpeed = Params::value("Camera", "free flight speed", 100.f,
			{ .help = "How fast the free camera flies, metres a second.", .min = 0.1f, .max = 200.f });
		float& kFast = Params::value("Camera", "free flight fast", 4.f,
			{ .help = "How many times faster the free camera flies while free_camera_fast is held.", .min = 1.f, .max = 20.f });
		// However far the wheel is turned, metres a second.
		constexpr float kSlowest = 0.05f;
		constexpr float kFastest = 1000.f;
		constexpr float kSpeedSaidFor = 2.f; // seconds its speed stays on the screen
		constexpr const char* kOverlay = "free camera";
		constexpr float kMouseSensitivity = 0.1f;

		const Input::Action kForward = Input::declare("free_camera_forward", { "W" });
		const Input::Action kBack = Input::declare("free_camera_back", { "S" });
		const Input::Action kLeft = Input::declare("free_camera_left", { "A" });
		const Input::Action kRight = Input::declare("free_camera_right", { "D" });
		const Input::Action kUp = Input::declare("free_camera_up", { "Space" });
		const Input::Action kDown = Input::declare("free_camera_down", { "Ctrl" });
		const Input::Action kLook = Input::declare("free_camera_look", { "RMB", "MMB", "Alt+LMB" });
		const Input::Action kFaster = Input::declare("free_camera_fast", { "Shift" });
		const Input::Action kZoom = Input::declare("free_camera_zoom", { "Z" });
	}

	FreeCameraController::FreeCameraController() {
		mCameras = ECSHandler::getSystem<CameraSystem>();
		if (!mCameras) {
			LogsModule::Logger::LOG_ERROR("FreeCameraController: no CameraSystem made before it (Modules::addCamera): it flies nothing");
		}
		initKeyEvents();
		DebugPanels::addOverlay(kOverlay, [this] { drawSpeed(); });
	}

	FreeCameraController::~FreeCameraController() {
		DebugPanels::addOverlay(kOverlay, {});
	}

	void FreeCameraController::setEnabled(const bool enabled) {
		if (enabled && !this->enabled()) {
			mSpeedSaid = std::chrono::steady_clock::now();
		}
		mEnabled.store(enabled, std::memory_order_relaxed);
		mInput.setOn(enabled);
		if (!enabled) {
			// The cursor is left as it is: whoever has the camera now has it too.
			processMouse = false;
			mLookFreely = false;
		}
	}

	void FreeCameraController::lookFreely(const bool freely) {
		if (freely == mLookFreely || !enabled()) {
			return;
		}
		mLookFreely = freely;
		refreshMouseLook();
	}

	float FreeCameraController::speed() const {
		return std::clamp(kMovementSpeed * mTimes, kSlowest, kFastest);
	}

	void FreeCameraController::drawSpeed() const {
		if (!enabled() || !mSpeedSaid || Engine::instance()->capturingFrame()) {
			return;
		}
		const float left = kSpeedSaidFor - std::chrono::duration<float>(std::chrono::steady_clock::now() - *mSpeedSaid).count();
		if (left <= 0.f) {
			return;
		}
		const float now = speed();
		char said[32];
		std::snprintf(said, sizeof(said), now < 10.f ? "%.1f m/s" : "%.0f m/s", now);
		// In the picture's middle near its bottom, fading out in the last half second.
		const float shown = (std::min)(left * 2.f, 1.f);
		const ImGuiViewport* screen = ImGui::GetMainViewport();
		const float size = (std::max)(screen->Size.y / 36.f, 16.f);
		const ImVec2 wide = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.f, said);
		const ImVec2 at{ screen->Pos.x + (screen->Size.x - wide.x) * 0.5f, screen->Pos.y + screen->Size.y * 0.86f };
		const float pad = size * 0.4f;
		auto* draw = ImGui::GetForegroundDrawList();
		draw->AddRectFilled({ at.x - pad, at.y - pad * 0.5f }, { at.x + wide.x + pad, at.y + wide.y + pad * 0.5f },
			ImGui::ColorConvertFloat4ToU32({ 0.f, 0.f, 0.f, 0.55f * shown }), pad * 0.5f);
		draw->AddText(ImGui::GetFont(), size, at, ImGui::ColorConvertFloat4ToU32({ 1.f, 1.f, 1.f, shown }), said);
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
				processKeyboard(cam, move, mInput.held(kFaster) ? dt * kFast : dt);
			}
		}
	}

	void FreeCameraController::refreshMouseLook() {
		GLFWwindow* glfwWindow = Engine::instance()->getMainWindow();
		// Only the free camera's: while something else (an application's character) has the camera, the cursor is its.
		if (!enabled()) {
			return;
		}
		const bool want = mLookFreely || mInput.held(kLook);
		if (want == processMouse) {
			return;
		}
		processMouse = want;
		if (glfwWindow) {
			glfwSetInputMode(glfwWindow, GLFW_CURSOR, want ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL);
		}
	}

	void FreeCameraController::initKeyEvents() {
		mInput.hear({ kForward, kBack, kLeft, kRight, kUp, kDown, kLook, kFaster, kZoom });
		// Flown, the keys fly it alone: what the application does by the same ones (a car driven) waits.
		for (const auto action : { kForward, kBack, kLeft, kRight, kUp, kDown, kFaster, kZoom }) {
			mInput.take(action);
		}
		mInput.onAction = [this](Input::Action action, Input::Edge edge) {
			// Pressed over a debug window the button is the window's; let go, it is always heard.
			if (action == kLook && edge != Input::Edge::Repeat && (edge != Input::Edge::Press || !DebugPanels::haveMouse())) {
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

			const float velocity = speed() * deltaTime;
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
		if (!mCameras || Engine::instance()->capturingFrame() || !enabled() || DebugPanels::haveMouse()) {
			return;
		}
		if (!mInput.held(kZoom)) {
			mTimes = FreeFly::faster(mTimes, yoffset);
			// No farther than the slowest and the fastest: a turn back is felt at once.
			mTimes = speed() / (std::max)(kMovementSpeed, 1e-3f);
			mSpeedSaid = std::chrono::steady_clock::now();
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
