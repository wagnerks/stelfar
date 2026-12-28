#pragma once

#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "core/DefaultSystems.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/EngineConfig.h"
#include "core/FileSystem.h"
#include "multithreading/Tasks.h"
#include "networkModule/NetworkSettings.h"
#include "renderModule/PassList.h"
#include "rhi/GraphicsBackend.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::EngineTests {
	// What a test made in the one engine all tests share, taken out on every way out of the test -- a failed ASSERT's
	// return among them -- so no test leaves anything behind for the tests after it.
	class Finally {
	public:
		explicit Finally(std::function<void()> run) : mRun(std::move(run)) {}
		~Finally() {
			if (mRun) {
				mRun();
			}
		}
		Finally(const Finally&) = delete;
		Finally& operator=(const Finally&) = delete;

	private:
		std::function<void()> mRun;
	};

	// The scene the run begins with: none loaded, the world empty but for what the systems make of it. And why the world is
	// not to be left now (Scenes::World::stays): empty, it is.
	inline constexpr const char* kNoScene = "scenes/none.json";
	extern std::string gWorldStays; // EngineTestMain.cpp

	// Every frame advances exactly this much.
	inline constexpr float kFrameTime = 1.f / 60.f;

	// Runs whole frames with nothing left in flight between them -- the workers' jobs, the frame the device's thread
	// records (RenderSystem gives it over without waiting) -- so what a test reads after step() is the world those
	// frames produced and not a moment in the middle of one.
	inline void step(int frames = 1) {
		auto* engine = Engine::instance();
		for (int i = 0; i < frames; ++i) {
			Tasks::waitIdle();
			engine->update();
			if (auto* render = ECSHandler::getSystem<SystemsModule::RenderSystem>()) {
				render->waitDeviceFrame();
			}
		}
		Tasks::waitIdle();
	}
}
