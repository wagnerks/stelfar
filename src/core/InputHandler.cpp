#include "InputHandler.h"

#include "Engine.h"
#include "core/Input.h"

namespace SFE::CoreModule {
	void InputHandler::keyCallback(int key, int scancode, int action, int mods) {
		Input::key(static_cast<InputKey>(key), static_cast<InputEventType>(action));
	}

	void InputHandler::mouseCallback(double xPos, double yPos) {
		const Math::DVec2 by{ xPos - mMousePos.x, mMousePos.y - yPos };
		mMousePos = { xPos, yPos };
		Input::moved(mMousePos, by);
	}

	void InputHandler::scrollCallback(double xOffset, double yOffset) {
		Input::wheel(static_cast<float>(yOffset));
	}

	void InputHandler::mouseBtnInput(int btn, int act, int mode) {
		Input::button(static_cast<MouseButton>(btn), static_cast<InputEventType>(act));
	}

	void InputHandler::characterCallback(unsigned int character) {
		Input::character(static_cast<char32_t>(character));
	}

	void InputHandler::init(Render::Window* window) {
		window->setInputMode(Render::CursorType::NORMAL);

		window->keyCallback = &InputHandler::keyCallback; 
		window->mouseButtonCallback = &InputHandler::mouseBtnInput;
		window->cursorPosCallback = &InputHandler::mouseCallback;
		window->scrollCallback = &InputHandler::scrollCallback;
		window->characterCallback = &InputHandler::characterCallback;
	}

	void InputHandler::injectKey(int key, int action) {
		Input::key(static_cast<InputKey>(key), static_cast<InputEventType>(action));
	}

	void InputHandler::injectMouseMove(double x, double y, double dx, double dy) {
		mMousePos = { x, y };
		Input::moved(mMousePos, { dx, dy });
	}

	void InputHandler::injectMouseBtn(double x, double y, int btn, int action) {
		mMousePos = { x, y };
		Input::moved(mMousePos, {});
		Input::button(static_cast<MouseButton>(btn), static_cast<InputEventType>(action));
	}

	void InputHandler::injectScroll(double xOffset, double yOffset) {
		Input::wheel(static_cast<float>(yOffset));
	}

	void InputHandler::injectCharacter(char32_t character) {
		Input::character(character);
	}
}
