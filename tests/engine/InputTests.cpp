#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "EngineTestFixture.h"
#include "core/Input.h"
#include "core/InputHandler.h"

namespace SFE {
	namespace {
		using CoreModule::InputEventType;
		using CoreModule::InputKey;
		using CoreModule::MouseButton;

		// Says what it was told: "name down", "name held", "name up".
		struct Heard : Input::Listener {
			explicit Heard(const int rank = 0) : Input::Listener(rank) {
				onAction = [this](Input::Action action, Input::Edge edge) {
					said.push_back(Input::nameOf(action) + (edge == Input::Edge::Press ? " down" : edge == Input::Edge::Repeat ? " held" : " up"));
				};
			}
			std::vector<std::string> told() {
				auto was = std::move(said);
				said.clear();
				return was;
			}
			std::vector<std::string> said;
		};

		void key(const InputKey which, const InputEventType type) {
			CoreModule::InputHandler::injectKey(static_cast<int>(which), static_cast<int>(type));
		}
		void press(const InputKey which) { key(which, InputEventType::PRESS); }
		void letGo(const InputKey which) { key(which, InputEventType::RELEASE); }

		using Said = std::vector<std::string>;
		using EngineTests::Finally;
	}

	// A name is a key or a button with the modifiers before it, in any case; the name given back is the one shown.
	TEST(Input, ControlsAreNamedAsTheFileWritesThem) {
		const auto e = Input::controlNamed("e");
		EXPECT_EQ(e.kind, Input::Control::Kind::Key);
		EXPECT_EQ(e.code, static_cast<int>(InputKey::KEY_E));
		EXPECT_EQ(e.mods, 0);
		const auto back = Input::controlNamed("Shift+Tab");
		EXPECT_EQ(back.code, static_cast<int>(InputKey::KEY_TAB));
		EXPECT_EQ(back.mods, Input::Control::Shift);
		const auto look = Input::controlNamed("Alt+LMB");
		EXPECT_EQ(look.kind, Input::Control::Kind::Button);
		EXPECT_EQ(look.code, static_cast<int>(MouseButton::MOUSE_BUTTON_LEFT));
		EXPECT_EQ(look.mods, Input::Control::Alt);
		EXPECT_EQ(Input::controlNamed("Ctrl+Alt+F11").mods, Input::Control::Ctrl | Input::Control::Alt);
		for (const char* name : { "Esc", "Space", "PageUp", "RShift", "Insert", "=", "-", "Num+", "Num-", "NumEnter", "F1", "1", "MMB" }) {
			const auto control = Input::controlNamed(name);
			EXPECT_TRUE(control.valid()) << name;
			EXPECT_EQ(Input::nameOf(control), name) << "shown otherwise";
		}
		EXPECT_EQ(Input::nameOf(Input::controlNamed("shift+tab")), "Shift+Tab");
		for (const char* none : { "", "Hyper+E", "E+", "Wheel", "F13" }) {
			EXPECT_FALSE(Input::controlNamed(none).valid()) << none;
		}
	}

	// A control gives its action to every listener that hears it, held from the press to the letting go; one that does
	// not hear it is told nothing. An action is one by its name, whoever declares it.
	TEST(Input, AnActionGoesToEveryoneWhoHearsIt) {
		const auto act = Input::declare("test_every", { "F5" });
		EXPECT_EQ(Input::declare("test_every", { "F6" }), act) << "declared again, a second action";
		EXPECT_EQ(Input::controlsText(act), "F5") << "the second declaration's controls taken";
		Heard first;
		Heard second;
		Heard deaf;
		first.hear(act);
		second.hear(act);
		press(InputKey::KEY_F5);
		EXPECT_TRUE(first.held(act));
		EXPECT_TRUE(second.held(act));
		EXPECT_FALSE(deaf.held(act));
		key(InputKey::KEY_F5, InputEventType::REPEAT);
		letGo(InputKey::KEY_F5);
		EXPECT_FALSE(first.held(act));
		EXPECT_EQ(first.told(), (Said{ "test_every down", "test_every held", "test_every up" }));
		EXPECT_EQ(second.told(), (Said{ "test_every down", "test_every held", "test_every up" }));
		EXPECT_TRUE(deaf.said.empty());
	}

	// Taken, an action's control is the taker's alone, with every other action it gives; the highest of rank among
	// takers has it. Who held it before is told let go of it then, and not told it pressed again when it is given back.
	TEST(Input, ATakenControlGoesToTheTakerAlone) {
		const auto kick = Input::declare("test_kick", { "F7" });
		const auto tie = Input::declare("test_tie", { "F7" });
		Heard body;
		Heard bag;
		Heard higher(5);
		body.hear(kick);
		bag.hear(tie);
		press(InputKey::KEY_F7);
		letGo(InputKey::KEY_F7);
		EXPECT_EQ(body.told(), (Said{ "test_kick down", "test_kick up" }));
		EXPECT_EQ(bag.told(), (Said{ "test_tie down", "test_tie up" })) << "one key, both actions, while none takes it";

		press(InputKey::KEY_F7);
		bag.take(tie);
		EXPECT_EQ(body.told(), (Said{ "test_kick down", "test_kick up" })) << "not told let go as the bag took the key";
		EXPECT_FALSE(body.held(kick));
		EXPECT_EQ(bag.told(), (Said{ "test_tie down" }));
		letGo(InputKey::KEY_F7);
		press(InputKey::KEY_F7);
		letGo(InputKey::KEY_F7);
		EXPECT_TRUE(body.said.empty()) << "the body kicked with the key taken";
		EXPECT_EQ(bag.told(), (Said{ "test_tie up", "test_tie down", "test_tie up" }));

		higher.take(kick);
		press(InputKey::KEY_F7);
		letGo(InputKey::KEY_F7);
		EXPECT_EQ(higher.told(), (Said{ "test_kick down", "test_kick up" })) << "the higher taker did not have it";
		EXPECT_TRUE(bag.said.empty());

		higher.take(kick, false);
		bag.take(tie, false);
		press(InputKey::KEY_F7);
		bag.take(tie);
		bag.take(tie, false);
		letGo(InputKey::KEY_F7);
		EXPECT_EQ(body.told(), (Said{ "test_kick down", "test_kick up" })) << "given back, it was told pressed again";
	}

	// Taking everything, a menu hears every control, the pointer and the wheel alone, each control first as itself;
	// what the rest held they are told let go of.
	TEST(Input, TakingEverythingIsAMenusOverTheGame) {
		const auto walk = Input::declare("test_walk", { "F8" });
		const auto pick = Input::declare("test_pick", { "F9" });
		Heard world;
		Heard menu(10);
		world.hear({ walk, pick });
		menu.hear(pick);
		std::vector<std::string> controls;
		int pointed = 0;
		int turned = 0;
		menu.onControl = [&](const Input::Control& control, Input::Edge edge) {
			if (edge == Input::Edge::Press) {
				controls.push_back(Input::nameOf(control));
			}
		};
		world.onPointer = [&](Math::DVec2, Math::DVec2) { ++pointed; };
		world.onWheel = [&](float) { ++turned; };
		press(InputKey::KEY_F8);
		menu.takeAll();
		const Finally done([&] { menu.takeAll(false); });
		EXPECT_EQ(world.told(), (Said{ "test_walk down", "test_walk up" }));
		press(InputKey::KEY_F9);
		letGo(InputKey::KEY_F9);
		CoreModule::InputHandler::injectMouseMove(10.0, 10.0, 1.0, 1.0);
		CoreModule::InputHandler::injectScroll(0.0, 1.0);
		EXPECT_TRUE(world.said.empty()) << "the world heard under the menu";
		EXPECT_EQ(pointed + turned, 0) << "the pointer or the wheel reached the world under the menu";
		EXPECT_EQ(menu.told(), (Said{ "test_pick down", "test_pick up" }));
		EXPECT_EQ(controls, (std::vector<std::string>{ "F9" }));
		menu.takeAll(false);
		letGo(InputKey::KEY_F8);
		EXPECT_TRUE(world.said.empty()) << "told let go twice";
		CoreModule::InputHandler::injectScroll(0.0, 1.0);
		EXPECT_EQ(turned, 1);
	}

	// With modifiers held a control gives the actions that ask the most of them: Shift+Tab, not Tab; and E all the same.
	TEST(Input, TheModifiersHeldPickTheActionThatAsksForThem) {
		const auto next = Input::declare("test_next", { "F10" });
		const auto previous = Input::declare("test_previous", { "Shift+F10" });
		const auto plain = Input::declare("test_plain", { "F11" });
		Heard heard;
		heard.hear({ next, previous, plain });
		press(InputKey::KEY_F10);
		letGo(InputKey::KEY_F10);
		press(InputKey::KEY_RIGHT_SHIFT);
		press(InputKey::KEY_F10);
		letGo(InputKey::KEY_F10);
		press(InputKey::KEY_F11);
		letGo(InputKey::KEY_F11);
		letGo(InputKey::KEY_RIGHT_SHIFT);
		EXPECT_EQ(heard.told(), (Said{ "test_next down", "test_next up", "test_previous down", "test_previous up", "test_plain down",
			"test_plain up" }));
	}

	// An action no listener hears takes a control from none, and a listener turned off hears nothing, what it held let go.
	TEST(Input, WhatNoOneHearsTakesNothing) {
		const auto turn = Input::declare("test_turn", { "Alt+F12" });
		const auto press12 = Input::declare("test_press", { "F12" });
		Heard camera;
		Heard hands;
		camera.hear(turn);
		hands.hear(press12);
		camera.setOn(false);
		press(InputKey::KEY_LEFT_ALT);
		press(InputKey::KEY_F12);
		letGo(InputKey::KEY_F12);
		EXPECT_EQ(hands.told(), (Said{ "test_press down", "test_press up" })) << "a camera turned off took Alt+F12";
		camera.setOn(true);
		press(InputKey::KEY_F12);
		EXPECT_EQ(camera.told(), (Said{ "test_turn down" }));
		camera.setOn(false);
		EXPECT_EQ(camera.told(), (Said{ "test_turn up" })) << "turned off, not told let go";
		letGo(InputKey::KEY_F12);
		letGo(InputKey::KEY_LEFT_ALT);
		EXPECT_TRUE(camera.said.empty());
		EXPECT_TRUE(hands.said.empty());
	}

	// The controls' file gives an action its controls, declared before it is read or after; a control of no key is left
	// out. Bound anew, what was held of it is let go.
	TEST(Input, TheFileGivesTheControls) {
		const auto before = Input::declare("test_file_before", { "F1" });
		const auto dir = std::filesystem::temp_directory_path() / "sfe_input_test";
		std::filesystem::create_directories(dir);
		const auto file = dir / "controls.json";
		{
			std::ofstream out(file);
			out << R"({"test_file_before": ["Num+", "Hyper+Q"], "test_file_after": "Shift+Insert"})";
		}
		ASSERT_TRUE(Input::readFile(file));
		EXPECT_EQ(Input::controlsText(before), "Num+");
		const auto after = Input::declare("test_file_after", { "F2" });
		EXPECT_EQ(Input::controlsText(after), "Shift+Insert");
		EXPECT_EQ(Input::named("test_file_after"), after);
		EXPECT_EQ(Input::named("test_no_such"), Input::kNoAction);

		Heard heard;
		heard.hear(before);
		press(InputKey::KEY_KP_ADD);
		EXPECT_TRUE(heard.held(before));
		Input::bind(before, { Input::controlNamed("F3") });
		EXPECT_FALSE(heard.held(before)) << "bound anew, still held";
		letGo(InputKey::KEY_KP_ADD);
		press(InputKey::KEY_F3);
		letGo(InputKey::KEY_F3);
		EXPECT_EQ(heard.told(), (Said{ "test_file_before down", "test_file_before up", "test_file_before down", "test_file_before up" }));
		std::filesystem::remove_all(dir);
	}
	// What an action is put back to is what gave it before any bind: the file's where it names it, the code's own where
	// not; a bind changes what gives it, never that.
	TEST(Input, AnActionIsPutBackToWhatTheFileGaveIt) {
		const auto own = Input::declare("test_default_own", { "F7" });
		const auto dir = std::filesystem::temp_directory_path() / "sfe_input_default_test";
		std::filesystem::create_directories(dir);
		const auto file = dir / "controls.json";
		{
			std::ofstream out(file);
			out << R"({"test_default_filed": ["F9", "Shift+F9"]})";
		}
		ASSERT_TRUE(Input::readFile(file));
		const auto filed = Input::declare("test_default_filed", { "F10" });
		EXPECT_EQ(Input::defaultsOf(own), (std::vector<Input::Control>{ Input::controlNamed("F7") }));
		EXPECT_EQ(Input::defaultsOf(filed), (std::vector<Input::Control>{ Input::controlNamed("F9"), Input::controlNamed("Shift+F9") }));
		Input::bind(filed, { Input::controlNamed("F11") });
		EXPECT_EQ(Input::controlsText(filed), "F11");
		EXPECT_EQ(Input::defaultsOf(filed).size(), 2u) << "a bind is no default";
		Input::bind(filed, Input::defaultsOf(filed));
		EXPECT_EQ(Input::controlsText(filed), "F9, Shift+F9");
		EXPECT_TRUE(Input::defaultsOf(Input::kNoAction).empty());
		std::filesystem::remove_all(dir);
	}

	// A control caught to be bound: a key or a button as pressed, with the modifiers held with it; a modifier alone
	// once let go with nothing pressed meanwhile. Told as a menu taking everything hears it.
	TEST(Input, TheNextControlIsCaughtWithItsModifiers) {
		Input::Listener menu(100);
		Input::Catch caught;
		std::vector<std::string> got;
		menu.onControl = [&](const Input::Control& control, Input::Edge edge) {
			if (const auto one = caught.told(control, edge)) {
				got.push_back(Input::nameOf(*one));
			}
		};
		menu.takeAll();
		const Finally away([&] { menu.takeAll(false); });

		press(InputKey::KEY_LEFT_SHIFT);
		EXPECT_TRUE(got.empty()) << "a modifier held may still be the start of more";
		press(InputKey::KEY_TAB);
		letGo(InputKey::KEY_TAB);
		letGo(InputKey::KEY_LEFT_SHIFT);
		EXPECT_EQ(got, (std::vector<std::string>{ "Shift+Tab" })) << "the modifier let go after is nothing of its own";

		got.clear();
		press(InputKey::KEY_RIGHT_CONTROL);
		key(InputKey::KEY_RIGHT_CONTROL, InputEventType::REPEAT);
		letGo(InputKey::KEY_RIGHT_CONTROL);
		EXPECT_EQ(got, (std::vector<std::string>{ "RCtrl" })) << "a modifier alone asks no other";

		got.clear();
		press(InputKey::KEY_LEFT_ALT);
		CoreModule::InputHandler::mouseBtnInput(static_cast<int>(MouseButton::MOUSE_BUTTON_LEFT), static_cast<int>(InputEventType::PRESS), 0);
		CoreModule::InputHandler::mouseBtnInput(static_cast<int>(MouseButton::MOUSE_BUTTON_LEFT), static_cast<int>(InputEventType::RELEASE), 0);
		letGo(InputKey::KEY_LEFT_ALT);
		press(InputKey::KEY_E);
		letGo(InputKey::KEY_E);
		EXPECT_EQ(got, (std::vector<std::string>{ "Alt+LMB", "E" }));

		got.clear();
		press(InputKey::KEY_LEFT_SHIFT);
		caught.clear();
		letGo(InputKey::KEY_LEFT_SHIFT);
		EXPECT_TRUE(got.empty()) << "held before the catch began, it is nothing caught";
	}

	// What is typed is a text's own: the character the keyboard's layout gives, told to whoever takes everything alone.
	TEST(Input, CharactersTypedGoToWhoeverTakesEverything) {
		Heard game, menu(10);
		std::u32string text;
		game.onCharacter = [&](const char32_t) { ADD_FAILURE() << "the game takes no text"; };
		menu.onCharacter = [&](const char32_t character) { text += character; };
		CoreModule::InputHandler::injectCharacter(U'a');
		EXPECT_TRUE(text.empty()) << "nobody asked for a text";
		menu.takeAll();
		const Finally away([&] { menu.takeAll(false); });
		CoreModule::InputHandler::injectCharacter(U'\u0416');
		CoreModule::InputHandler::characterCallback(U'z');
		EXPECT_EQ(text, U"\u0416z");
	}
}
