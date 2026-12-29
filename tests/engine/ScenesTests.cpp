#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <json/value.h>

#include "EngineTestFixture.h"
#include "componentsModule/DebugDataComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/Scenes.h"
#include "core/WorldState.h"
#include "propertiesModule/SceneEvents.h"
#include "propertiesModule/SceneOver.h"
#include "runtimeBridge/RuntimeBridge.h"
#include "systemsModule/TasksManager.h"
#include "systemsModule/systems/PhysicsSystem.h"

namespace SFE::EngineTests {
	namespace {
		// What a file keeps of the world beside its systems.
		float gKept = 0.25f;
		std::atomic<int> gCounted{ 3 };
		std::array<std::atomic<bool>, 2> gEach{};
		std::vector<std::string> gList{ "first" };
		struct Alone {
			std::unique_ptr<int> held; // not to be copied: made anew
			int number = 7;
		};
		Alone gAlone;
		std::map<int, std::unique_ptr<int>> gOwned; // a list of what cannot be copied: emptied
		int gTimes = 0;
		const WorldState kOfTheWorld(gKept, gCounted, gEach, gList, gAlone, gOwned);
		const WorldState kByCall = WorldState::by([] { ++gTimes; });

		// The run's, not the world's: named nowhere.
		int gOfTheRun = 0;

		// A scene file of the tests' own: one thing named `thing` and as many more as `others`.
		std::string writeScene(const std::string& name, const std::string& thing, const int others = 0) {
			Json::Value scene;
			scene["id"] = name;
			for (int i = 0; i <= others; ++i) {
				Json::Value child;
				child["id"] = i == 0 ? thing : thing + std::to_string(i);
				child["Properties"]["TransformComponent"]["Pos"].append(4000.f + static_cast<float>(i));
				child["Properties"]["TransformComponent"]["Pos"].append(1.f);
				child["Properties"]["TransformComponent"]["Pos"].append(4000.f);
				scene["Children"].append(child);
			}
			const auto path = "scenes/" + name + ".json";
			EXPECT_TRUE(FileSystem::writeJson(path, scene));
			return path;
		}

		int thingsNamed(const std::string& id) {
			int count = 0;
			for (const auto& [entity, named] : ECSHandler::registry().view<const DebugDataComponent>()) {
				count += named && named->stringId == id ? 1 : 0;
			}
			return count;
		}
		int entities() {
			int count = 0;
			for (const auto& [entity, transform] : ECSHandler::registry().view<const TransformComponent>()) {
				count += transform ? 1 : 0;
			}
			return count;
		}

		// Back in the world every test begins in.
		void backToNone() {
			gWorldStays.clear();
			Scenes::ask(kNoScene);
			step();
		}

		Json::Value node(const std::string& id) {
			Json::Value one;
			one["id"] = id;
			return one;
		}
	}

	TEST(Scenes, AnotherSceneComesInTheRunningOnesPlace) {
		const Finally back(backToNone);
		const auto one = writeScene("scenes_one", "a pine");
		const auto two = writeScene("scenes_two", "a birch");
		Scenes::ask(one);
		EXPECT_EQ(Scenes::current(), kNoScene) << "not at the frame's start but there and then";
		step(3);
		EXPECT_EQ(Scenes::current(), one);
		EXPECT_EQ(thingsNamed("a pine"), 1);
		Scenes::ask(two);
		step(3);
		EXPECT_EQ(Scenes::current(), two);
		EXPECT_EQ(thingsNamed("a pine"), 0) << "the first scene's is left in the second";
		EXPECT_EQ(thingsNamed("a birch"), 1);
		// The one that runs begins anew.
		ECSHandler::registry().takeEntity();
		Scenes::ask(two);
		step();
		EXPECT_EQ(thingsNamed("a birch"), 1);
	}

	TEST(Scenes, WhatAFileKeepsOfTheWorldIsPutBackAndTheRunsIsKept) {
		const Finally back(backToNone);
		gKept = 9.f;
		gCounted = 40;
		gEach[1] = true;
		gList = { "first", "second" };
		gAlone.held = std::make_unique<int>(1);
		gAlone.number = 1;
		gOwned[1] = std::make_unique<int>(1);
		gOfTheRun = 5;
		const int times = gTimes;
		Scenes::ask(writeScene("scenes_one", "a pine"));
		step();
		EXPECT_EQ(gKept, 0.25f);
		EXPECT_EQ(gCounted.load(), 3);
		EXPECT_FALSE(gEach[1].load());
		EXPECT_EQ(gList, std::vector<std::string>{ "first" });
		EXPECT_EQ(gAlone.held, nullptr);
		EXPECT_EQ(gAlone.number, 7);
		EXPECT_TRUE(gOwned.empty());
		EXPECT_EQ(gTimes, times + 1);
		EXPECT_EQ(gOfTheRun, 5);
	}

	// From one to another and back many times: as much in the world each time, each system told once of what changes.
	TEST(Scenes, NothingGathersFromChangeToChange) {
		const Finally back(backToNone);
		const auto one = writeScene("scenes_one", "a pine", 20);
		const auto two = writeScene("scenes_two", "a birch");
		std::vector<int> there;
		int told = 0;
		for (int round = 0; round < 2; ++round) {
			Scenes::ask(two);
			step(2);
			Scenes::ask(one);
			step(2);
			there.push_back(entities());
			// A listener of a world hears of what is done in that world alone.
			struct Ear : SystemsModule::TaskWorker {
				explicit Ear(int& heard) : TaskWorker({ SystemsModule::ENTITY_DESTROYED }), mHeard(heard) { bindWorkers(); }
				void notify(SystemsModule::Task) override { ++mHeard; }
				int& mHeard;
			};
			told = 0;
			{
				const Ear ear(told);
				ECSHandler::destroyEntity(ECSHandler::registry().takeEntity());
			}
			EXPECT_EQ(told, 1) << round;
			ECSHandler::destroyEntity(ECSHandler::registry().takeEntity());
			EXPECT_EQ(told, 1) << round << ": told after it was let go of";
		}
		EXPECT_EQ(std::count(there.begin(), there.end(), there.front()), static_cast<std::ptrdiff_t>(there.size()));
	}

	// The systems made anew answer, and a command of theirs by its name.
	TEST(Scenes, TheNewWorldRunsAsTheFirstDid) {
		const Finally back(backToNone);
		Scenes::ask(writeScene("scenes_one", "a pine"));
		step(2);
		auto* physics = ECSHandler::getSystem<SystemsModule::PhysicsSystem>();
		ASSERT_TRUE(physics);
		EXPECT_FALSE(physics->castRay({ 4000.f, 500.f, 4000.f }, { 0.f, -1000.f, 0.f }).has_value());
		const auto said = RuntimeBridge::RuntimeBridge::instance()->runCommand("scene", Json::Value());
		EXPECT_NE(said.find("scenes/scenes_one.json"), std::string::npos) << said;
	}

	TEST(Scenes, OneThatIsNotThereOrDoesNotReadLeavesTheWorldAsItIs) {
		const Finally back(backToNone);
		const auto one = writeScene("scenes_one", "a pine");
		Scenes::ask(one);
		step();
		Scenes::ask("scenes/of_nowhere.json");
		step();
		EXPECT_EQ(Scenes::current(), one);
		EXPECT_EQ(thingsNamed("a pine"), 1);
		EXPECT_NE(Scenes::said().find("not entered"), std::string::npos) << Scenes::said();
		std::ofstream(FileSystem::root() / "scenes" / "scenes_broken.json") << "{ \"id\": ";
		Scenes::ask("scenes/scenes_broken.json");
		step();
		EXPECT_EQ(Scenes::current(), one);
		std::filesystem::remove(FileSystem::root() / "scenes" / "scenes_broken.json");
	}

	TEST(Scenes, TheApplicationMayHoldTheWorld) {
		const Finally back(backToNone);
		gWorldStays = "others are in it";
		Scenes::ask(writeScene("scenes_one", "a pine"));
		step();
		EXPECT_EQ(Scenes::current(), kNoScene);
		EXPECT_NE(Scenes::said().find("others are in it"), std::string::npos) << Scenes::said();
	}

	TEST(Scenes, TheListHasEveryFileOfTheFolder) {
		const auto one = writeScene("scenes_one", "a pine");
		const auto all = Scenes::listed();
		const auto found = std::find_if(all.begin(), all.end(), [&one](const Scenes::Listed& each) { return each.path == one; });
		ASSERT_NE(found, all.end());
		EXPECT_EQ(found->name, "scenes_one");
		EXPECT_TRUE(found->group.empty());
	}

	// The debug window: the row of a scene pressed with the mouse is a change to it.
	TEST(Scenes, ARowOfTheDebugWindowChangesToItsScene) {
		const Finally back(backToNone);
		const auto one = writeScene("scenes_one", "a pine");
		auto* restore = ImGui::GetCurrentContext();
		auto* context = ImGui::CreateContext();
		ImGui::SetCurrentContext(context);
		const Finally gone([&] {
			ImGui::DestroyContext(context);
			ImGui::SetCurrentContext(restore);
		});
		auto& io = ImGui::GetIO();
		io.IniFilename = nullptr;
		io.DisplaySize = { 600.f, 2000.f };
		io.DeltaTime = 1.f / 60.f;
		io.Fonts->Build();
		ImGuiID row = 0;
		const auto draw = [&] {
			ImGui::NewFrame();
			ImGui::SetNextWindowPos({ 0.f, 0.f });
			ImGui::SetNextWindowSize({ 600.f, 2000.f });
			ImGui::Begin("Scenes under test");
			Scenes::drawPanel();
			ImGui::PushID(one.c_str());
			row = ImGui::GetID("scenes_one");
			ImGui::PopID();
			ImGui::End();
			ImGui::Render();
		};
		draw();
		// The mouse down the window till it is over the row.
		float y = 0.f;
		for (; y < 2000.f && context->HoveredId != row; y += 6.f) {
			io.AddMousePosEvent(300.f, y);
			draw();
		}
		ASSERT_EQ(context->HoveredId, row) << "no such row in the window";
		io.AddMouseButtonEvent(0, true);
		draw();
		io.AddMouseButtonEvent(0, false);
		draw();
		step();
		EXPECT_EQ(Scenes::current(), one);
		EXPECT_EQ(thingsNamed("a pine"), 1);
	}

	// ===== A scene over another (propertiesModule/SceneOver.h) ================================================

	TEST(SceneOver, OnlyWhatDiffersIsSaid) {
		Json::Value under = node("big");
		auto ground = node("ground");
		ground["Properties"]["Ground"]["size"] = 2048;
		ground["Properties"]["Ground"]["seed"] = 7;
		ground["Properties"]["Ground"]["roads"].append(1);
		ground["Properties"]["Plants"]["dense"] = 0.5;
		under["Children"].append(ground);
		under["Children"].append(node("lake"));
		under["Children"].append(node("player"));

		Json::Value small = node("small");
		small["Over"] = "scenes/big.json";
		small["Keep"].append("ground");
		small["Keep"].append("player");
		auto less = node("ground");
		less["Properties"]["Ground"]["size"] = 256;
		less["Properties"]["Ground"]["roads"] = Json::Value();
		small["Children"].append(less);
		small["Children"].append(node("stone"));

		const auto made = PropertiesModule::sceneOver(under, small);
		EXPECT_EQ(made["id"].asString(), "small");
		EXPECT_FALSE(made.isMember("Over"));
		EXPECT_FALSE(made.isMember("Keep"));
		ASSERT_EQ(made["Children"].size(), 3u);
		EXPECT_EQ(made["Children"][0]["id"].asString(), "ground");
		EXPECT_EQ(made["Children"][1]["id"].asString(), "player");
		EXPECT_EQ(made["Children"][2]["id"].asString(), "stone");
		const auto& properties = made["Children"][0]["Properties"];
		EXPECT_EQ(properties["Ground"]["size"].asInt(), 256);
		EXPECT_EQ(properties["Ground"]["seed"].asInt(), 7);
		EXPECT_FALSE(properties["Ground"].isMember("roads"));
		EXPECT_EQ(properties["Plants"]["dense"].asDouble(), 0.5);
	}

	TEST(SceneOver, FilesAreReadThroughAllTheyAreOver) {
		const auto big = writeScene("over_big", "a pine", 2);
		Json::Value middle = node("over_middle");
		middle["Over"] = big;
		middle["Keep"].append("a pine");
		middle["Children"].append(node("a stone"));
		ASSERT_TRUE(FileSystem::writeJson("scenes/over_middle.json", middle));
		Json::Value top = node("over_top");
		top["Over"] = "scenes/over_middle.json";
		ASSERT_TRUE(FileSystem::writeJson("scenes/over_top.json", top));
		const auto made = PropertiesModule::readSceneFile("scenes/over_top.json");
		EXPECT_EQ(made["id"].asString(), "over_top");
		ASSERT_EQ(made["Children"].size(), 2u);
		// Kept by all the files it is made of: the lowest changed, its text is another.
		const auto text = PropertiesModule::sceneFileText("scenes/over_top.json");
		writeScene("over_big", "a pine", 3);
		EXPECT_NE(PropertiesModule::sceneFileText("scenes/over_top.json"), text);
	}

	TEST(SceneOver, OneOverItselfOrOverNothingDoesNotRead) {
		Json::Value one = node("over_one");
		one["Over"] = "scenes/over_other.json";
		Json::Value other = node("over_other");
		other["Over"] = "scenes/over_one.json";
		ASSERT_TRUE(FileSystem::writeJson("scenes/over_one.json", one));
		ASSERT_TRUE(FileSystem::writeJson("scenes/over_other.json", other));
		EXPECT_TRUE(PropertiesModule::readSceneFile("scenes/over_one.json").isNull());
		Json::Value lost = node("over_lost");
		lost["Over"] = "scenes/of_nowhere.json";
		ASSERT_TRUE(FileSystem::writeJson("scenes/over_lost.json", lost));
		EXPECT_TRUE(PropertiesModule::readSceneFile("scenes/over_lost.json").isNull());
		EXPECT_TRUE(PropertiesModule::sceneFileText("scenes/over_lost.json").empty());
	}
}
