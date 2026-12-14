#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <json/value.h>

#include "EngineTestFixture.h"
#include "componentsModule/DebugDataComponent.h"
#include "componentsModule/Hierarchy.h"
#include "propertiesModule/PropertiesSystem.h"
#include "renderModule/DeviceLife.h"
#include "rhi/RhiSwitch.h"
#include "systemsModule/systems/OcTreeSystem.h"
#include "systemsModule/systems/RenderSystem.h"

// Every graphics part of the engine ends its life on the device and begins it again with the world going on as it was
// (renderModule/DeviceLife.h): the device is made anew on the backend it is on (Engine::askBackend), which on None runs
// the whole of a change of backend but the window. Before the new device is made the old one holds nothing made through
// the RHI's front (RhiSwitch::live), or the change is refused and says what is left; after it, the parts hold what they
// held before, a second time as the first.
namespace SFE::EngineTests {
	namespace {
		Render::RhiSwitch& front() {
			return *static_cast<Render::RhiSwitch*>(Engine::instance()->rhi());
		}

		SystemsModule::RenderSystem& renderer() {
			return *ECSHandler::getSystem<SystemsModule::RenderSystem>();
		}

		// A scene of a root with a sky and a lake under it, as a game's scene has them, loaded: its root.
		ecss::EntityId loadLake() {
			Json::Value file;
			file["id"] = "device life scene";
			file["Properties"]["SkyComponent"]["sun_elevation"] = 40.f;
			Json::Value lake;
			lake["id"] = "lake";
			lake["Properties"]["TransformComponent"]["Pos"] = Json::arrayValue;
			for (int i = 0; i < 3; ++i) {
				lake["Properties"]["TransformComponent"]["Pos"].append(0.f);
			}
			lake["Properties"]["WaterComponent"]["size"] = 40.f;
			file["Children"].append(lake);
			const auto path = std::filesystem::temp_directory_path() / "sfe_device_life_lake.json";
			{
				std::ofstream out(path);
				out << file.toStyledString();
			}
			const auto root = PropertiesModule::PropertiesSystem::loadScene(path.string());
			std::filesystem::remove(path);
			return root;
		}

		void takeOutScene(const ecss::EntityId root) {
			if (root == ecss::INVALID_ID) {
				return;
			}
			auto made = Hierarchy::descendants(root);
			made.insert(made.begin(), root);
			if (auto* octree = ECSHandler::getSystem<SystemsModule::OcTreeSystem>()) {
				octree->detach(made);
			}
			ECSHandler::destroyEntities(made);
		}

		// Frames after a change for every part to have made what it makes as frames go: the scene's measures of what the
		// screen needs, one a frame in flight, every few frames.
		constexpr int kSettle = 16;

		// The device made anew on the backend it is on, at the start of the next frame: what the change said.
		std::string remake() {
			Engine::instance()->askBackend(Render::activeGraphicsBackend());
			step(1);
			return Engine::instance()->lastBackendChange();
		}

		// The suns the shadows are cast from, as the shadow pass marks the one it casts from.
		std::vector<ecss::EntityId> suns() {
			std::vector<ecss::EntityId> found;
			for (const auto& [id, debug] : ECSHandler::registry().view<const DebugDataComponent>()) {
				if (debug && debug->stringId == "cascadeShadows") {
					found.push_back(id);
				}
			}
			return found;
		}

		std::string joined(const std::vector<std::string>& lines) {
			std::string text;
			for (const auto& line : lines) {
				text += "\n  " + line;
			}
			return text;
		}
	}

	TEST(DeviceLife, TheDeviceIsMadeAnewAndEveryPartWithIt) {
		ecss::EntityId root = ecss::INVALID_ID;
		const Finally takeOut([&] {
			takeOutScene(root);
			step(2);
		});
		root = loadLake();
		ASSERT_NE(root, ecss::INVALID_ID) << "the scene did not load";
		step(3);
		ASSERT_TRUE(renderer().passOn("Water")) << "the lake did not make its pass";
		const auto names = Render::DeviceLife::names();
		ASSERT_FALSE(names.empty()) << "no part keeps anything on the device";
		const auto sunBefore = suns();
		ASSERT_EQ(sunBefore.size(), 1u) << "not one sun before the change";

		// Refused with what was left, had any part kept something: then the device is the old one, and so said.
		const auto first = remake();
		EXPECT_EQ(first.rfind("None -> None", 0), 0u) << "the device was not made anew: " << first;
		EXPECT_FALSE(Render::DeviceLife::ended());
		step(kSettle);
		EXPECT_TRUE(renderer().passOn("Water")) << "the lake's pass was not made again";
		const auto heldFirst = front().live();

		// Again: what every part makes again is what it made the first time, nothing more.
		const auto second = remake();
		EXPECT_EQ(second.rfind("None -> None", 0), 0u) << "the device was not made anew the second time: " << second;
		step(kSettle);
		const auto heldSecond = front().live();
		EXPECT_EQ(heldSecond.size(), heldFirst.size()) << "made again the second time:" << joined(heldSecond) << "\nthe first:" << joined(heldFirst);
		// The world as it was: the sun the shadows are cast from the same one, none made beside it.
		EXPECT_EQ(suns(), sunBefore) << "the world's sun made again with the device";
	}
}
