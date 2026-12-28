#include <gtest/gtest.h>

#include "EngineTestFixture.h"
#include "core/NativeLibraries.h"
#include "core/Scenes.h"
#include "logsModule/CrashReport.h"
#include "renderModule/DeviceThread.h"

#include <string_view>

#ifdef _WIN32
namespace SFE::EngineTests {
	int crashForTest(std::string_view way);
}
#endif

namespace SFE::EngineTests {
	extern bool gRanBeforeTheStart; // DeviceThreadTests.cpp
	std::string gWorldStays;

	// One engine for the whole run, put together as an application puts it together but on the None backend: no window,
	// no GPU, a fixed frame step, no numbers file, every module of the engine's. The engine is a process-wide singleton,
	// so it cannot be brought up per test.
	class EngineEnvironment : public testing::Environment {
	public:
		void SetUp() override {
			char arg0[] = "engine_tests";
			char arg1[] = "--backend";
			char arg2[] = "none";
			char* args[] = { arg0, arg1, arg2 };
			ASSERT_TRUE(Render::configureGraphicsBackend(3, args));

			// The engine's own content (engine/bin) only read, behind the tests' own (engine/tests/assets: the models the
			// tests load), which is laid afresh in a folder of the build's: whatever the run writes -- caches, compiled
			// shaders, sfe_fatal.log -- goes there, never into the engine's sources.
			const char* engineContent = std::getenv("STELFAR_ENGINE_CONTENT");
			FileSystem::setEngineRoot(engineContent ? engineContent : SFE_ENGINE_TESTS_ENGINE_CONTENT);
			const std::filesystem::path root = SFE_ENGINE_TESTS_ROOT;
			std::error_code ec;
			std::filesystem::create_directories(root, ec);
			std::filesystem::copy(SFE_ENGINE_TESTS_ASSETS, root,
				std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
			ASSERT_FALSE(ec) << "the tests' assets not laid in " << root.string() << ": " << ec.message();
			FileSystem::setRoot(root.string());

			auto* engine = Engine::instance();
			EngineConfig config;
			config.fixedDeltaTime = kFrameTime;
			engine->init(config);
			engine->createWindow(1280, 720, nullptr, "engine tests");
			// Waited for without end where it does not run at once (DeviceThread.BeforeTheStartItIsTheMainThread).
			Render::DeviceThread::run([] { gRanBeforeTheStart = Render::DeviceThread::here() && Engine::isMainThread(); });
			engine->initThread();
			Scenes::World world;
			world.build = [](const std::string& scene) {
				Modules::addSceneCore();
				Modules::addCamera();
				Modules::addFreeCamera();
				Modules::addRenderer(Render::defaultPasses());
				Modules::addPhysics();
				Modules::addAudio();
				Modules::addNetwork({});
				Modules::schedule();
				if (scene != kNoScene) {
					Modules::loadScene(scene);
				}
			};
			world.stays = [] { return gWorldStays; };
			Scenes::begin(std::move(world), kNoScene);
			engine->start();
			ASSERT_TRUE(engine->isAlive());
		}

		void TearDown() override {
			Engine::terminate();
		}
	};
}

// Own entry point: the native DLLs (assimp, jsoncpp) are delay-loaded out of <exe>/ThirdParty and the loader has to
// be told before anything touches them, and the engine is one per process, so it lives in a global environment.
int main(int argc, char** argv) {
	SFE::NativeLibraries::init();
#ifdef _WIN32
	// A child of the crash report test, there to crash one way.
	if (argc == 3 && std::string_view(argv[1]) == "--crash") {
		return SFE::EngineTests::crashForTest(argv[2]);
	}
#endif
	testing::InitGoogleTest(&argc, argv);
#ifdef _WIN32
	// Run with --gtest_catch_exceptions=0, a crash is the engine's to report: its stack in crash.log under the content root.
	if (!GTEST_FLAG_GET(catch_exceptions)) {
		SFE::LogsModule::CrashReport::install();
	}
#endif
	testing::AddGlobalTestEnvironment(new SFE::EngineTests::EngineEnvironment);
	return RUN_ALL_TESTS();
}
