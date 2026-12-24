#include "Input.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <mutex>
#include <optional>
#include <unordered_map>

#include <imgui.h>
#include <json/value.h>

#include "core/FileSystem.h"
#include "core/InputHandler.h"
#include "core/KeyNames.h"
#include "logsModule/logger.h"

namespace SFE::Input {
	namespace {
		struct Declared {
			std::string name;
			std::vector<Control> own;     // as the code declared it
			std::vector<Control> given;   // as the controls' file gives it, or its own: what it is put back to
			std::vector<Control> bound;   // what gives it now
		};

		// A control pressed and whom it was given to: they, and only they, are told it repeats and is let go.
		struct Told {
			Listener* listener;
			Action action;
		};
		struct Pressed {
			Control::Kind kind;
			int code;
			std::vector<Action> actions;   // what it gave as pressed, for who would have them now (Router::retake)
			std::vector<Told> told;
		};

		uint8_t modOf(const CoreModule::InputKey key) {
			using CoreModule::InputKey;
			switch (key) {
			case InputKey::KEY_LEFT_SHIFT: case InputKey::KEY_RIGHT_SHIFT: return Control::Shift;
			case InputKey::KEY_LEFT_CONTROL: case InputKey::KEY_RIGHT_CONTROL: return Control::Ctrl;
			case InputKey::KEY_LEFT_ALT: case InputKey::KEY_RIGHT_ALT: return Control::Alt;
			default: return 0;
			}
		}

		std::vector<Control> parse(const std::string& owner, const std::vector<std::string>& names) {
			std::vector<Control> controls;
			for (const auto& name : names) {
				const auto control = controlNamed(name);
				if (control.valid()) {
					controls.push_back(control);
				}
				else {
					LogsModule::Logger::LOG_WARNING("Input: \"%s\" of \"%s\" is no key or button", name.c_str(), owner.c_str());
				}
			}
			return controls;
		}

		Edge edgeOf(const CoreModule::InputEventType type) {
			return type == CoreModule::InputEventType::PRESS ? Edge::Press : type == CoreModule::InputEventType::REPEAT ? Edge::Repeat : Edge::Release;
		}
	}

	// Everything the input knows: the actions, the listeners, what is held and whom it went to. One for the program;
	// a recursive lock, as a listener told of an action may take or hear another meanwhile.
	struct Router {
		std::recursive_mutex mutex;
		std::vector<Declared> declared;
		std::unordered_map<std::string, std::vector<std::string>> fromFile;
		std::vector<Listener*> listeners;
		std::vector<Pressed> pressed;
		std::vector<CoreModule::InputKey> keysDown;
		Math::DVec2 pointer{};

		static Router& get() {
			static Router router;
			return router;
		}

		uint8_t mods() const {
			uint8_t held = 0;
			for (const auto key : keysDown) {
				held |= modOf(key);
			}
			return held;
		}

		// The actions `kind`/`code` gives with `mods` held: those bound to it whose modifiers are all held, and of them
		// those that ask the most -- Shift+Tab, not Tab, with Shift held; E with Shift held all the same.
		std::vector<Action> actionsOf(const Control::Kind kind, const int code, const uint8_t mods) const {
			std::vector<Action> found;
			int most = -1;
			for (size_t a = 0; a < declared.size(); ++a) {
				// One no listener hears takes the control from none: Alt+LMB of a camera turned off leaves LMB as it is.
				if (!heard(static_cast<Action>(a))) {
					continue;
				}
				for (const auto& control : declared[a].bound) {
					if (control.kind != kind || control.code != code || (control.mods & ~mods) != 0) {
						continue;
					}
					const int asked = std::popcount(control.mods);
					if (asked > most) {
						found.clear();
						most = asked;
					}
					if (asked == most && std::find(found.begin(), found.end(), static_cast<Action>(a)) == found.end()) {
						found.push_back(static_cast<Action>(a));
					}
				}
			}
			return found;
		}

		bool heard(const Action action) const {
			return std::any_of(listeners.begin(), listeners.end(), [action](const Listener* listener) { return listener->mOn && listener->hears(action); });
		}

		// The highest of rank, the first made of those as high.
		template <class Pick>
		Listener* highest(Pick&& pick) const {
			Listener* best = nullptr;
			for (auto* listener : listeners) {
				if (listener->mOn && pick(*listener) && (!best || listener->mRank > best->mRank)) {
					best = listener;
				}
			}
			return best;
		}

		Listener* allTaker() const {
			return highest([](const Listener& listener) { return listener.mTakesAll; });
		}

		// Who is to be given `actions` of one control now, and which.
		std::vector<Told> receivers(const std::vector<Action>& actions) const {
			std::vector<Told> to;
			const auto give = [&](Listener* listener) {
				if (!listener->mOn) {
					return;
				}
				for (const auto action : actions) {
					if (listener->hears(action)) {
						to.push_back({ listener, action });
					}
				}
			};
			if (auto* all = allTaker()) {
				give(all);
				return to;
			}
			const auto* taker = highest([&](const Listener& listener) {
				return std::any_of(actions.begin(), actions.end(), [&](Action action) { return listener.takes(action); });
			});
			if (taker) {
				give(const_cast<Listener*>(taker));
				return to;
			}
			for (auto* listener : listeners) {
				give(listener);
			}
			return to;
		}

		static void tell(const Told& told, const Edge edge) {
			auto& down = told.listener->mDown[told.action];
			if (edge == Edge::Press) {
				down.fetch_add(1, std::memory_order_relaxed);
			}
			else if (edge == Edge::Release && down.load(std::memory_order_relaxed) > 0) {
				down.fetch_sub(1, std::memory_order_relaxed);
			}
			if (told.listener->onAction) {
				told.listener->onAction(told.action, edge);
			}
		}

		void control(const Control::Kind kind, const int code, const Edge edge) {
			std::lock_guard lock(mutex);
			const auto found = std::find_if(pressed.begin(), pressed.end(), [&](const Pressed& one) { return one.kind == kind && one.code == code; });
			if (auto* all = allTaker(); all && all->onControl) {
				all->onControl({ kind, code, mods() }, edge);
			}
			if (edge != Edge::Press) {
				if (found == pressed.end()) {
					return;
				}
				// Copied: a listener told may take or let go meanwhile, which changes who holds what.
				const auto told = found->told;
				if (edge == Edge::Release) {
					pressed.erase(found);
				}
				for (const auto& one : told) {
					if (alive(one.listener)) {
						tell(one, edge);
					}
				}
				return;
			}
			if (found != pressed.end()) {
				return;
			}
			// Typed into the debug windows: the keys are the text's.
			if (kind == Control::Kind::Key && ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput) {
				return;
			}
			auto actions = actionsOf(kind, code, mods());
			auto told = receivers(actions);
			pressed.push_back({ kind, code, std::move(actions), told });
			for (const auto& one : told) {
				if (alive(one.listener)) {
					tell(one, Edge::Press);
				}
			}
		}

		bool alive(const Listener* listener) const {
			return std::find(listeners.begin(), listeners.end(), listener) != listeners.end();
		}

		// Who takes what changed: those holding something that is no longer theirs are told it let go.
		void retake() {
			std::lock_guard lock(mutex);
			for (auto& one : pressed) {
				const auto now = receivers(one.actions);
				std::vector<Told> lost;
				std::erase_if(one.told, [&](const Told& told) {
					const bool kept = std::any_of(now.begin(), now.end(), [&](const Told& to) { return to.listener == told.listener && to.action == told.action; });
					if (!kept) {
						lost.push_back(told);
					}
					return !kept;
				});
				for (const auto& told : lost) {
					tell(told, Edge::Release);
				}
			}
		}
	};

	Control controlNamed(const std::string_view name) {
		std::string upper(name);
		std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
		Control control;
		std::string_view rest = upper;
		// The modifiers before the last '+': "SHIFT+TAB", "CTRL+ALT+F11". A '+' alone is the key itself.
		while (true) {
			const auto plus = rest.find('+');
			if (plus == std::string_view::npos || plus + 1 >= rest.size()) {
				break;
			}
			const auto word = rest.substr(0, plus);
			if (word == "SHIFT") {
				control.mods |= Control::Shift;
			}
			else if (word == "CTRL") {
				control.mods |= Control::Ctrl;
			}
			else if (word == "ALT") {
				control.mods |= Control::Alt;
			}
			else {
				return {};
			}
			rest = rest.substr(plus + 1);
		}
		if (const auto button = CoreModule::buttonNamed(rest)) {
			control.kind = Control::Kind::Button;
			control.code = static_cast<int>(*button);
			return control;
		}
		const auto key = CoreModule::keyCalled(rest);
		if (key == CoreModule::InputKey::UNKNOWN) {
			return {};
		}
		control.kind = Control::Kind::Key;
		control.code = static_cast<int>(key);
		return control;
	}

	std::string nameOf(const Control& control) {
		std::string name;
		if (control.mods & Control::Ctrl) {
			name += "Ctrl+";
		}
		if (control.mods & Control::Alt) {
			name += "Alt+";
		}
		if (control.mods & Control::Shift) {
			name += "Shift+";
		}
		if (control.kind == Control::Kind::Button) {
			return name + CoreModule::buttonShown(static_cast<CoreModule::MouseButton>(control.code));
		}
		if (control.kind == Control::Kind::Key) {
			return name + CoreModule::keyShown(static_cast<CoreModule::InputKey>(control.code));
		}
		return {};
	}

	Action declare(const std::string_view name, const std::initializer_list<std::string_view> controls) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		if (const auto found = named(name); found != kNoAction) {
			return found;
		}
		if (router.declared.size() >= kMostActions) {
			LogsModule::Logger::LOG_ERROR("Input: more than %d actions, \"%s\" left out", static_cast<int>(kMostActions), std::string(name).c_str());
			return kNoAction;
		}
		Declared one;
		one.name = std::string(name);
		std::vector<std::string> names(controls.begin(), controls.end());
		one.own = parse(one.name, names);
		const auto file = router.fromFile.find(one.name);
		one.given = file == router.fromFile.end() ? one.own : parse(one.name, file->second);
		one.bound = one.given;
		router.declared.push_back(std::move(one));
		return static_cast<Action>(router.declared.size() - 1);
	}

	Action named(const std::string_view name) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		for (size_t a = 0; a < router.declared.size(); ++a) {
			if (router.declared[a].name == name) {
				return static_cast<Action>(a);
			}
		}
		return kNoAction;
	}

	std::string nameOf(const Action action) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		return action < router.declared.size() ? router.declared[action].name : std::string{};
	}

	std::vector<Action> actions() {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		std::vector<Action> all(router.declared.size());
		for (size_t a = 0; a < all.size(); ++a) {
			all[a] = static_cast<Action>(a);
		}
		return all;
	}

	std::vector<Control> controlsOf(const Action action) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		return action < router.declared.size() ? router.declared[action].bound : std::vector<Control>{};
	}

	std::string controlsText(const Action action) {
		std::string text;
		for (const auto& control : controlsOf(action)) {
			text += (text.empty() ? "" : ", ") + nameOf(control);
		}
		return text;
	}

	void bind(const Action action, std::vector<Control> controls) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		if (action >= router.declared.size()) {
			return;
		}
		router.declared[action].bound = std::move(controls);
		// What was held of it is let go: its controls may give it no longer.
		for (auto& one : router.pressed) {
			std::vector<Told> lost;
			std::erase_if(one.told, [&](const Told& told) {
				if (told.action == action) {
					lost.push_back(told);
					return true;
				}
				return false;
			});
			std::erase(one.actions, action);
			for (const auto& told : lost) {
				Router::tell(told, Edge::Release);
			}
		}
	}

	std::vector<Control> defaultsOf(const Action action) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		return action < router.declared.size() ? router.declared[action].given : std::vector<Control>{};
	}

	std::optional<Control> Catch::told(const Control& control, const Edge edge) {
		const uint8_t own = control.kind == Control::Kind::Key ? modOf(static_cast<CoreModule::InputKey>(control.code)) : 0;
		if (edge == Edge::Repeat) {
			return std::nullopt;
		}
		if (edge == Edge::Release) {
			// Let go with nothing pressed since: the modifier alone. It is told held of itself; bound, it asks no other.
			if (own && mModifier.valid() && mModifier.kind == control.kind && mModifier.code == control.code) {
				const auto caught = mModifier;
				clear();
				return caught;
			}
			return std::nullopt;
		}
		if (own) {
			mModifier = { control.kind, control.code, static_cast<uint8_t>(control.mods & ~own) };
			return std::nullopt;
		}
		clear();
		return control;
	}

	bool readFile(const std::filesystem::path& path) {
		Json::Value root;
		if (!FileSystem::readJson(path.string(), root) || !root.isObject()) {
			LogsModule::Logger::LOG_ERROR("Input: the controls' file %s cannot be read", path.string().c_str());
			return false;
		}
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		for (const auto& name : root.getMemberNames()) {
			std::vector<std::string> names;
			const auto& value = root[name];
			if (value.isString()) {
				names.push_back(value.asString());
			}
			for (const auto& one : value.isArray() ? value : Json::Value(Json::arrayValue)) {
				names.push_back(one.asString());
			}
			router.fromFile[name] = names;
			if (const auto action = named(name); action != kNoAction) {
				router.declared[action].given = parse(name, names);
				bind(action, router.declared[action].given);
			}
		}
		return true;
	}

	Math::DVec2 pointer() {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		return router.pointer;
	}

	Listener::Listener(const int rank) : mRank(rank) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		router.listeners.push_back(this);
	}

	Listener::~Listener() {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		std::erase(router.listeners, this);
		for (auto& one : router.pressed) {
			std::erase_if(one.told, [this](const Told& told) { return told.listener == this; });
		}
		// Taking nothing now, what it kept from the others goes on as it is: they are not told it pressed (Listener).
	}

	void Listener::hear(const std::initializer_list<Action> actions) {
		for (const auto action : actions) {
			hear(action);
		}
	}

	void Listener::hear(const Action action) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		if (action < kMostActions && !hears(action)) {
			mHeard.push_back(action);
		}
	}

	bool Listener::hears(const Action action) const {
		return std::find(mHeard.begin(), mHeard.end(), action) != mHeard.end();
	}

	void Listener::take(const Action action, const bool taken) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		if (action >= kMostActions || takes(action) == taken) {
			return;
		}
		if (taken) {
			hear(action);
			mTaken.push_back(action);
		}
		else {
			std::erase(mTaken, action);
		}
		router.retake();
	}

	bool Listener::takes(const Action action) const {
		return std::find(mTaken.begin(), mTaken.end(), action) != mTaken.end();
	}

	void Listener::takeAll(const bool taken) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		if (mTakesAll == taken) {
			return;
		}
		mTakesAll = taken;
		router.retake();
	}

	void Listener::setOn(const bool on) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		if (mOn == on) {
			return;
		}
		mOn = on;
		router.retake();
	}

	bool Listener::held(const Action action) const {
		return action < kMostActions && mDown[action].load(std::memory_order_relaxed) > 0;
	}

	float Listener::axis(const Action plus, const Action minus) const {
		return (held(plus) ? 1.f : 0.f) - (held(minus) ? 1.f : 0.f);
	}

	void key(const CoreModule::InputKey key, const CoreModule::InputEventType type) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		auto& down = router.keysDown;
		if (type == CoreModule::InputEventType::PRESS && std::find(down.begin(), down.end(), key) == down.end()) {
			down.push_back(key);
		}
		router.control(Control::Kind::Key, static_cast<int>(key), edgeOf(type));
		if (type == CoreModule::InputEventType::RELEASE) {
			std::erase(down, key);
		}
	}

	void button(const CoreModule::MouseButton button, const CoreModule::InputEventType type) {
		Router::get().control(Control::Kind::Button, static_cast<int>(button), edgeOf(type));
	}

	void moved(const Math::DVec2 at, const Math::DVec2 by) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		router.pointer = at;
		if (auto* all = router.allTaker()) {
			if (all->onPointer) {
				all->onPointer(at, by);
			}
			return;
		}
		for (auto* listener : std::vector<Listener*>(router.listeners)) {
			if (router.alive(listener) && listener->on() && listener->onPointer) {
				listener->onPointer(at, by);
			}
		}
	}

	void character(const char32_t character) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		// Typed into the debug windows: the text is theirs.
		if (ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput) {
			return;
		}
		if (auto* all = router.allTaker(); all && all->onCharacter) {
			all->onCharacter(character);
		}
	}

	void wheel(const float notches) {
		auto& router = Router::get();
		std::lock_guard lock(router.mutex);
		if (auto* all = router.allTaker()) {
			if (all->onWheel) {
				all->onWheel(notches);
			}
			return;
		}
		for (auto* listener : std::vector<Listener*>(router.listeners)) {
			if (router.alive(listener) && listener->on() && listener->onWheel) {
				listener->onWheel(notches);
			}
		}
	}
}
