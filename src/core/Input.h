#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mathModule/Forward.h"

namespace SFE::CoreModule {
	enum class InputKey;
	enum class MouseButton;
	enum class InputEventType : uint8_t;
}

namespace SFE::Input {
	// What the player does with the keyboard and the mouse, as actions: "use", "jump", "throttle". Code hears an action,
	// never a key; which keys and buttons give it is the controls' file's (EngineConfig::controlsFile), so one key is
	// changed in one place, and two things that want the same key say who has it (Listener::take), not each other's state.

	// What is pressed for an action: a key or a mouse button, with the modifiers to be held with it ("Shift+Tab").
	struct Control {
		enum class Kind : uint8_t { None, Key, Button };
		enum Mod : uint8_t { Shift = 1, Ctrl = 2, Alt = 4 };
		Kind kind = Kind::None;
		int code = 0;      // the key's number (CoreModule::InputKey) or the button's (CoreModule::MouseButton)
		uint8_t mods = 0;  // Mod bits held with it
		bool operator==(const Control&) const = default;
		bool valid() const { return kind != Kind::None; }
	};
	// A control as the controls' file writes it: "E", "Space", "Shift+Tab", "LMB", "Alt+LMB"; the names keyNamed and
	// buttonNamed know, in any case. Kind::None for what names no control.
	Control controlNamed(std::string_view name);
	std::string nameOf(const Control& control);

	using Action = uint16_t;
	constexpr Action kNoAction = 0xFFFF;
	constexpr size_t kMostActions = 256;

	// The action named `name`, the same one for every caller: made the first time, with `controls` for its own, unless the
	// controls' file gives it others. The engine's actions give theirs here; an application's are its file's. Any thread.
	Action declare(std::string_view name, std::initializer_list<std::string_view> controls = {});
	// The action declared by that name, kNoAction for none.
	Action named(std::string_view name);
	std::string nameOf(Action action);
	// Every action declared, in the order they were.
	std::vector<Action> actions();
	// What gives it now; as a hint on the screen writes it, "E" or "W, Up" (empty when nothing does).
	std::vector<Control> controlsOf(Action action);
	std::string controlsText(Action action);
	// Its controls from now on; what is held of the old ones is let go.
	void bind(Action action, std::vector<Control> controls);
	// What gave it before any bind: the controls' file's, or the code's own where the file does not name it. What a
	// player's change of it is put back to.
	std::vector<Control> defaultsOf(Action action);

	// The controls' file, a content path: {"use": ["E"], "next_ball": ["Tab"], "orbit": ["MMB", "Alt+LMB"]}, read now and
	// kept for every action declared after. A name of no control is said in the log and left out. False when it cannot be
	// read. Main thread, before the systems hear anything (Engine::init does it).
	bool readFile(const std::filesystem::path& path);

	// Where the pointer is, in the window's pixels.
	Math::DVec2 pointer();

	enum class Edge : uint8_t { Press, Repeat, Release };

	// The next control the player gives, caught to be bound ("press a key"): told each control as a listener taking
	// everything hears it (Listener::onControl), it gives back a key or a button as it is pressed with the modifiers held
	// with it, "Shift+E"; a modifier alone once it is let go with nothing pressed meanwhile, "Shift", as held it may still
	// be the start of "Shift+E".
	class Catch {
	public:
		std::optional<Control> told(const Control& control, Edge edge);
		// Begun again: a modifier pressed before is no longer the start of anything.
		void clear() { mModifier = {}; }

	private:
		Control mModifier;  // a modifier pressed and nothing since, as it would be bound
	};

	// Something that hears actions: a system, a pass, a menu. A control gives the actions some listener hears, those
	// asking the most modifiers held of them; while no listener takes the control (take, takeAll), every listener that
	// hears one of them is told; when one does, it alone is: the highest of rank that takes one of
	// that control's actions, or the highest taking everything. What one was told pressed it is told let go of, whoever
	// takes it meanwhile; one that loses it to a taker is told let go of it then, and is not told it pressed again when
	// the taker lets go. While the debug windows take typed text, the keys give no action.
	//
	// Made, told and changed on the main thread, as the input is; held and axis from any.
	class Listener {
	public:
		explicit Listener(int rank = 0);
		~Listener();
		Listener(const Listener&) = delete;
		Listener& operator=(const Listener&) = delete;

		// Each action it hears, pressed, repeated as the key repeats, and let go.
		std::function<void(Action, Edge)> onAction;
		// The pointer moved to `at`, by `by` (y up); the wheel turned so many notches. To every listener unless one takes
		// everything.
		std::function<void(Math::DVec2 at, Math::DVec2 by)> onPointer;
		std::function<void(float notches)> onWheel;
		// While it takes everything: each control as it is pressed, before any action of it (a key typed, a key to bind).
		std::function<void(const Control&, Edge)> onControl;
		// While it takes everything: each character typed, as the keyboard's layout and its modifiers give it: a text's, where
		// onControl is the key's.
		std::function<void(char32_t)> onCharacter;

		void hear(std::initializer_list<Action> actions);
		void hear(Action action);
		bool hears(Action action) const;
		// While taken, the controls of `action` are this listener's alone.
		void take(Action action, bool taken = true);
		bool takes(Action action) const;
		// While taken, everything is this listener's: a menu over the game.
		void takeAll(bool taken = true);
		bool takesAll() const { return mTakesAll; }
		// Off, it hears nothing and takes nothing, what it held let go: as a system no longer in use. On when made.
		void setOn(bool on);
		bool on() const { return mOn; }

		// Whether it was told `action` pressed and not yet let go.
		bool held(Action action) const;
		// 1 while `plus` is held, -1 while `minus` is, 0 for both or neither.
		float axis(Action plus, Action minus) const;

	private:
		friend struct Router;
		int mRank = 0;
		bool mOn = true;
		bool mTakesAll = false;
		std::vector<Action> mHeard;
		std::vector<Action> mTaken;
		std::array<std::atomic<uint8_t>, kMostActions> mDown{};
	};

	// The window's input, given by InputHandler (and the bridge's key command through it). Main thread.
	void key(CoreModule::InputKey key, CoreModule::InputEventType type);
	void button(CoreModule::MouseButton button, CoreModule::InputEventType type);
	void moved(Math::DVec2 at, Math::DVec2 by);
	void wheel(float notches);
	void character(char32_t character);
}
