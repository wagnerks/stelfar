#include "InputHandler.h"

#include <algorithm>
#include <vector>

#include "Engine.h"
#include "core/InputFocus.h"

namespace SFE::CoreModule {
	namespace {
		// InputFocus.h: the observer that has it all, the keys claimed one by one, and while it is taken the one not to tell.
		InputObserver* gHolder = nullptr;
		InputObserver* gNotTold = nullptr;
		struct Claim {
			InputKey key;
			InputObserver* holder;
		};
		std::vector<Claim> gClaims;
		// What is down, to be told let go when the input is taken.
		std::vector<InputKey> gKeysDown;
		std::vector<MouseButton> gButtonsDown;

		// The only observer this key goes to, or nullptr for all of them.
		InputObserver* onlyFor(const InputKey key) {
			if (gHolder) {
				return gHolder;
			}
			const auto claim = std::find_if(gClaims.begin(), gClaims.end(), [key](const Claim& one) { return one.key == key; });
			return claim == gClaims.end() ? nullptr : claim->holder;
		}

		template <class Thing>
		void track(std::vector<Thing>& down, const Thing thing, const InputEventType type) {
			const auto it = std::find(down.begin(), down.end(), thing);
			if (type == InputEventType::PRESS && it == down.end()) {
				down.push_back(thing);
			}
			else if (type == InputEventType::RELEASE && it != down.end()) {
				down.erase(it);
			}
		}
	}

	void InputProvider::subscribe(InputObserver* observer) {
		const auto it = std::find(mKeyObservers.cbegin(), mKeyObservers.cend(), observer);
		if (it == mKeyObservers.cend()) {
			mKeyObservers.push_back(observer);
		}
	}

	void InputProvider::unsubscribe(InputObserver* observer) {
		erase_if(mKeyObservers, [observer](auto obs) {
			return obs == observer;
		});
		if (gHolder == observer) {
			gHolder = nullptr;
		}
		std::erase_if(gClaims, [observer](const Claim& claim) { return claim.holder == observer; });
	}

	void InputProvider::fireEvent(InputKey key, InputEventType type) const {
		track(gKeysDown, key, type);
		const auto* only = onlyFor(key);
		for (const auto observer : mKeyObservers) {
			if (observer->onKeyEvent && observer != gNotTold && (!only || observer == only)) {
				observer->onKeyEvent(key, type);
			}
		}
	}

	void InputProvider::fireEvent(Math::DVec2 mousePos, MouseButton key, InputEventType type) const {
		track(gButtonsDown, key, type);
		for (const auto observer : mKeyObservers) {
			if (observer->onMouseBtnEvent && observer != gNotTold && (!gHolder || observer == gHolder)) {
				observer->onMouseBtnEvent(mousePos, key, type);
			}
		}
	}

	void InputProvider::fireEvent(Math::DVec2 mousePos, Math::DVec2 mouseOffset) const {
		for (const auto observer : mKeyObservers) {
			if (observer->onMouseEvent && (!gHolder || observer == gHolder)) {
				observer->onMouseEvent(mousePos, mouseOffset);
			}
		}
	}

	void InputProvider::fireEvent(Math::DVec2 scrollOffset) const {
		for (const auto observer : mKeyObservers) {
			if (observer->onScrollEvent && (!gHolder || observer == gHolder)) {
				observer->onScrollEvent(scrollOffset);
			}
		}
	}

	namespace InputFocus {
		void take(InputObserver* holder) {
			if (gHolder == holder) {
				return;
			}
			// Told before it is taken: the others hear what is down let go, the one taking it does not.
			gNotTold = holder;
			gHolder = nullptr;
			for (const auto key : std::vector<InputKey>(gKeysDown)) {
				InputProvider::instance()->fireEvent(key, InputEventType::RELEASE);
			}
			for (const auto button : std::vector<MouseButton>(gButtonsDown)) {
				InputProvider::instance()->fireEvent(Math::DVec2{}, button, InputEventType::RELEASE);
			}
			gNotTold = nullptr;
			gHolder = holder;
		}

		void letGo(InputObserver* holder) {
			if (gHolder == holder) {
				gHolder = nullptr;
			}
		}

		InputObserver* holder() {
			return gHolder;
		}

		void claim(InputObserver* holder, const InputKey key) {
			if (std::none_of(gClaims.begin(), gClaims.end(), [key](const Claim& one) { return one.key == key; })) {
				gClaims.push_back({ key, holder });
			}
		}

		void unclaim(InputObserver* holder, const InputKey key) {
			std::erase_if(gClaims, [&](const Claim& one) { return one.key == key && one.holder == holder; });
		}
	}

	InputObserver::InputObserver(const InputObserver& other) {
		InputProvider::instance()->subscribe(this);
	}

	InputObserver::InputObserver(InputObserver&& other) noexcept {
		InputProvider::instance()->unsubscribe(&other);
		InputProvider::instance()->subscribe(this);
	}

	InputObserver& InputObserver::operator=(const InputObserver& other) {
		if (this == &other)
			return *this;
			
		InputProvider::instance()->subscribe(this);
		return *this;
	}

	InputObserver& InputObserver::operator=(InputObserver&& other) noexcept {
		if (this == &other)
			return *this;

		InputProvider::instance()->unsubscribe(&other);
		InputProvider::instance()->subscribe(this);
		return *this;
	}

	InputObserver::InputObserver() {
		InputProvider::instance()->subscribe(this);
	}

	InputObserver::~InputObserver() {
		InputProvider::instance()->unsubscribe(this);
	}

	void InputHandler::keyCallback(int key, int scancode, int action, int mods) {
		InputProvider::instance()->fireEvent(static_cast<InputKey>(key), static_cast<InputEventType>(action));
	}

	void InputHandler::mouseCallback(double xPos, double yPos) {
		InputProvider::instance()->fireEvent({ xPos, yPos}, { xPos - mMousePos.x, mMousePos.y - yPos });
		mMousePos = { xPos, yPos };
	}

	void InputHandler::scrollCallback(double xOffset, double yOffset) {
		InputProvider::instance()->fireEvent({ xOffset, yOffset });
	}

	void InputHandler::mouseBtnInput(int btn, int act, int mode) {
		InputProvider::instance()->fireEvent(mMousePos, static_cast<MouseButton>(btn), static_cast<InputEventType>(act));
	}

	void InputHandler::init(Render::Window* window) {
		window->setInputMode(Render::CursorType::NORMAL);

		window->keyCallback = &InputHandler::keyCallback; 
		window->mouseButtonCallback = &InputHandler::mouseBtnInput;
		window->cursorPosCallback = &InputHandler::mouseCallback;
		window->scrollCallback = &InputHandler::scrollCallback;
	}

	void InputHandler::injectKey(int key, int action) {
		InputProvider::instance()->fireEvent(static_cast<InputKey>(key), static_cast<InputEventType>(action));
	}

	void InputHandler::injectMouseMove(double x, double y, double dx, double dy) {
		InputProvider::instance()->fireEvent({ x, y }, { dx, dy });
		mMousePos = { x, y };
	}

	void InputHandler::injectMouseBtn(double x, double y, int btn, int action) {
		mMousePos = { x, y };
		InputProvider::instance()->fireEvent(mMousePos, static_cast<MouseButton>(btn), static_cast<InputEventType>(action));
	}

	void InputHandler::injectScroll(double xOffset, double yOffset) {
		InputProvider::instance()->fireEvent({ xOffset, yOffset });
	}
}
