#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <string>
#include <vector>

#include <json/value.h>

#include "renderModule/Environment.h"
#include "EngineTestFixture.h"
#include "componentsModule/DebugDataComponent.h"
#include "componentsModule/Hierarchy.h"
#include "propertiesModule/PropertiesSystem.h"
#include "renderModule/DeviceLife.h"
#include "rhi/RhiSwitch.h"
#include "systemsModule/systems/OcTreeSystem.h"
#include "systemsModule/systems/RenderSystem.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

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

		// A scene of a root with a directional light and a layer of mist, as an application's scene has them, loaded, and
		// an environment given: its root.
		ecss::EntityId loadSky() {
			Json::Value file;
			file["id"] = "device life scene";
			file["Properties"]["TransformComponent"]["Rotate"].append(-40.f);
			file["Properties"]["TransformComponent"]["Rotate"].append(30.f);
			file["Properties"]["TransformComponent"]["Rotate"].append(0.f);
			file["Properties"]["LightSourceComponent"]["type"] = "directional";
			file["Properties"]["MediumComponent"]["scattering"] = 0.01f;
			const auto path = std::filesystem::temp_directory_path() / "sfe_device_life_sky.json";
			{
				std::ofstream out(path);
				out << file.toStyledString();
			}
			const auto root = PropertiesModule::PropertiesSystem::loadScene(path.string());
			std::filesystem::remove(path);
			Render::Environment::set([](const Math::Vec3& dir) { return Math::Vec3{ 0.3f, 0.4f, 0.6f + 0.3f * dir.y }; });
			return root;
		}

		void takeOutScene(const ecss::EntityId root) {
			Render::Environment::clear();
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
		root = loadSky();
		ASSERT_NE(root, ecss::INVALID_ID) << "the scene did not load";
		step(3);
		ASSERT_TRUE(renderer().passOn("Environment")) << "the sky did not make its pass";
		const auto names = Render::DeviceLife::names();
		ASSERT_FALSE(names.empty()) << "no part keeps anything on the device";
		const auto sunBefore = suns();
		ASSERT_EQ(sunBefore.size(), 1u) << "not one sun before the change";

		// Refused with what was left, had any part kept something: then the device is the old one, and so said.
		const auto first = remake();
		EXPECT_EQ(first.rfind("None -> None", 0), 0u) << "the device was not made anew: " << first;
		EXPECT_FALSE(Render::DeviceLife::ended());
		step(kSettle);
		EXPECT_TRUE(renderer().passOn("Environment")) << "the sky's pass was not made again";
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

namespace SFE::EngineTests {
	namespace {
		// What the device holds, by kind and name, the ids left out: the same parts holding the same things read the same
		// whichever device made them.
		std::map<std::string, size_t> holdings() {
			std::map<std::string, size_t> out;
			for (const auto& one : static_cast<Render::RhiSwitch*>(Engine::instance()->rhi())->live()) {
				out[std::regex_replace(one, std::regex("#[0-9]+"), "#")]++;
			}
			return out;
		}

		// The process's private memory, in MiB; 0 where it cannot be read.
		double privateMiB() {
#ifdef _WIN32
			PROCESS_MEMORY_COUNTERS_EX counters{};
			if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))) {
				return static_cast<double>(counters.PrivateUsage) / (1024.0 * 1024.0);
			}
#endif
			return 0.0;
		}

		// Each part's memory summed over every change, by name.
		std::map<std::string, int64_t> partBytes() {
			std::map<std::string, int64_t> out;
			for (const auto& cost : Render::DeviceLife::costs()) {
				out[cost.name] = cost.bytesSoFar;
			}
			return out;
		}

		// What one holding has that the other has not, a line each.
		std::string differences(const std::map<std::string, size_t>& was, const std::map<std::string, size_t>& now) {
			std::string text;
			for (const auto& [name, count] : now) {
				const auto it = was.find(name);
				const size_t before = it == was.end() ? 0 : it->second;
				if (count != before) {
					text += "\n  " + name + ": " + std::to_string(before) + " -> " + std::to_string(count);
				}
			}
			for (const auto& [name, count] : was) {
				if (!now.contains(name)) {
					text += "\n  " + name + ": " + std::to_string(count) + " -> 0";
				}
			}
			return text;
		}
	}

	// The device made anew a hundred times, a frame apart: what every part holds after it is what it held after the first
	// times, by kind and name, at every count of changes it is looked at (frames enough first for what is made as frames go);
	// a part that makes something again and keeps the old one, or makes one more each time, shows as a name that grows.
	// On None no driver keeps anything: what the process's memory gains past the first changes is the engine's own, and
	// each part's letting go and making again says how much of it is that part's.
	TEST(DeviceLife, AHundredChangesAFrameApartHoldTheSame) {
		ecss::EntityId root = ecss::INVALID_ID;
		const Finally takeOut([&] {
			takeOutScene(root);
			step(2);
		});
		root = loadSky();
		ASSERT_NE(root, ecss::INVALID_ID) << "the scene did not load";
		step(3);
		constexpr int kChanges = 100;
		constexpr int kLookEvery = 25;
		std::map<std::string, size_t> first;
		double memoryFirst = 0.0;
		std::map<std::string, int64_t> partsFirst;
		for (int change = 1; change <= kChanges; ++change) {
			Engine::instance()->askBackend(Render::activeGraphicsBackend());
			step(1);
			const auto said = Engine::instance()->lastBackendChange();
			ASSERT_EQ(said.rfind("None -> None", 0), 0u) << "change " << change << " was not made: " << said;
			if (change % kLookEvery != 0) {
				continue;
			}
			step(kSettle);
			const auto now = holdings();
			if (first.empty()) {
				first = now;
				memoryFirst = privateMiB();
				partsFirst = partBytes();
				continue;
			}
			EXPECT_EQ(now, first) << "after " << change << " changes the device holds otherwise than after " << kLookEvery << ":"
				<< differences(first, now);
		}
		EXPECT_TRUE(renderer().passOn("Environment")) << "the sky's pass was not made again";
		// The engine's own memory per change, past the first looks: a few hundred KiB of a heap's own growth at most.
		constexpr int kCounted = kChanges - kLookEvery;
		const double perChange = (privateMiB() - memoryFirst) / kCounted;
		std::string byPart;
		for (const auto& [name, bytes] : partBytes()) {
			const double part = (bytes - partsFirst[name]) / (1024.0 * 1024.0) / kCounted;
			char line[256];
			std::snprintf(line, sizeof(line), "\n  %s: %+.3f MiB a change", name.c_str(), part);
			byPart += line;
		}
		EXPECT_LT(perChange, 0.5) << "the process keeps " << perChange << " MiB more at each change; by part:" << byPart;
		std::printf("memory per change %+.3f MiB; by part:%s\n", perChange, byPart.c_str());
	}
}
