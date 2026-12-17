#include "KeyNames.h"

#include <cctype>
#include <utility>

#include "InputHandler.h"

namespace SFE::CoreModule {
	namespace {
		// The keys named by a word, and as a hint on the screen shows each (keyShown). A shift, control or alt is the left
		// one, as a script means whichever; the right ones are R before it.
		struct Word {
			std::string_view word;
			InputKey key;
			std::string_view shown;
		};
		constexpr Word kWords[] = {
			{ "SHIFT", InputKey::KEY_LEFT_SHIFT, "Shift" }, { "CTRL", InputKey::KEY_LEFT_CONTROL, "Ctrl" }, { "ALT", InputKey::KEY_LEFT_ALT, "Alt" },
			{ "SPACE", InputKey::KEY_SPACE, "Space" }, { "TAB", InputKey::KEY_TAB, "Tab" }, { "ENTER", InputKey::KEY_ENTER, "Enter" },
			{ "ESCAPE", InputKey::KEY_ESCAPE, "Esc" }, { "BACKSPACE", InputKey::KEY_BACKSPACE, "Backspace" },
			{ "UP", InputKey::KEY_UP, "Up" }, { "DOWN", InputKey::KEY_DOWN, "Down" }, { "LEFT", InputKey::KEY_LEFT, "Left" },
			{ "RIGHT", InputKey::KEY_RIGHT, "Right" }, { "PAGEUP", InputKey::KEY_PAGE_UP, "PageUp" },
			{ "PAGEDOWN", InputKey::KEY_PAGE_DOWN, "PageDown" }, { "HOME", InputKey::KEY_HOME, "Home" }, { "END", InputKey::KEY_END, "End" },
			{ "RSHIFT", InputKey::KEY_RIGHT_SHIFT, "RShift" }, { "RCTRL", InputKey::KEY_RIGHT_CONTROL, "RCtrl" },
			{ "RALT", InputKey::KEY_RIGHT_ALT, "RAlt" }, { "INSERT", InputKey::KEY_INSERT, "Insert" }, { "DELETE", InputKey::KEY_DELETE, "Delete" },
			{ "EQUAL", InputKey::KEY_EQUAL, "=" }, { "MINUS", InputKey::KEY_MINUS, "-" }, { "KPADD", InputKey::KEY_KP_ADD, "Num+" },
			{ "KPSUBTRACT", InputKey::KEY_KP_SUBTRACT, "Num-" }, { "KPENTER", InputKey::KEY_KP_ENTER, "NumEnter" },
		};
		constexpr int kFunctionKeys = 12;
		constexpr std::pair<std::string_view, MouseButton> kButtons[] = {
			{ "LMB", MouseButton::MOUSE_BUTTON_LEFT }, { "RMB", MouseButton::MOUSE_BUTTON_RIGHT },
			{ "MMB", MouseButton::MOUSE_BUTTON_MIDDLE },
		};

		// A key some way along a run of keys numbered one after another (A to Z, 0 to 9, F1 to F12, as GLFW numbers them).
		InputKey after(InputKey first, int steps) {
			return static_cast<InputKey>(static_cast<int>(first) + steps);
		}
	}

	InputKey keyNamed(std::string_view name) {
		if (name.size() == 1 && name[0] >= 'A' && name[0] <= 'Z') {
			return after(InputKey::KEY_A, name[0] - 'A');
		}
		if (name.size() == 1 && name[0] >= '0' && name[0] <= '9') {
			return after(InputKey::KEY_0, name[0] - '0');
		}
		// F and a number with no leading zero, 1 to 12.
		if ((name.size() == 2 || name.size() == 3) && name[0] == 'F' && name[1] >= '1' && name[1] <= '9') {
			int number = name[1] - '0';
			if (name.size() == 3) {
				if (name[2] < '0' || name[2] > '9') {
					return InputKey::UNKNOWN;
				}
				number = number * 10 + (name[2] - '0');
			}
			return number <= kFunctionKeys ? after(InputKey::KEY_F1, number - 1) : InputKey::UNKNOWN;
		}
		for (const auto& word : kWords) {
			if (word.word == name) {
				return word.key;
			}
		}
		return InputKey::UNKNOWN;
	}

	std::optional<MouseButton> buttonNamed(std::string_view name) {
		for (const auto& [word, button] : kButtons) {
			if (word == name) {
				return button;
			}
		}
		return std::nullopt;
	}

	std::string keyNames() {
		std::string names = "A-Z, 0-9, F1-F" + std::to_string(kFunctionKeys);
		for (const auto& named : kWords) {
			names += ", ";
			names += named.word;
		}
		return names;
	}

	InputKey keyCalled(std::string_view name) {
		std::string upper(name);
		for (auto& c : upper) {
			c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
		}
		for (const auto& word : kWords) {
			std::string shown(word.shown);
			for (auto& c : shown) {
				c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
			}
			if (shown == upper) {
				return word.key;
			}
		}
		return keyNamed(upper);
	}

	std::string keyShown(const InputKey key) {
		const int code = static_cast<int>(key);
		if (key >= InputKey::KEY_A && key <= InputKey::KEY_Z) {
			return std::string(1, static_cast<char>('A' + code - static_cast<int>(InputKey::KEY_A)));
		}
		if (key >= InputKey::KEY_0 && key <= InputKey::KEY_9) {
			return std::string(1, static_cast<char>('0' + code - static_cast<int>(InputKey::KEY_0)));
		}
		if (key >= InputKey::KEY_F1 && code < static_cast<int>(InputKey::KEY_F1) + kFunctionKeys) {
			return "F" + std::to_string(code - static_cast<int>(InputKey::KEY_F1) + 1);
		}
		for (const auto& word : kWords) {
			if (word.key == key) {
				return std::string(word.shown);
			}
		}
		return "#" + std::to_string(code);
	}

	std::string buttonShown(const MouseButton button) {
		for (const auto& [word, which] : kButtons) {
			if (which == button) {
				return std::string(word);
			}
		}
		return "MB" + std::to_string(static_cast<int>(button) + 1);
	}
}
