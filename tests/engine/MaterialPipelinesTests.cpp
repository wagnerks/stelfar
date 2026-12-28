#include <atomic>
#include <thread>

#include "EngineTestFixture.h"
#include "renderModule/MaterialPipelines.h"

// The pipelines a pass makes as materials call for them (Render::MaterialPipelines): at once while the world loads, on a
// worker after, the pass told meanwhile that it is on its way.
namespace SFE::EngineTests {
	using namespace Render;

	namespace {
		MaterialPipelines::Made one() {
			return { {}, own(Engine::instance()->rhi()->createGraphicsPipeline({})) };
		}
	}

	TEST(MaterialPipelines, WhileTheWorldLoadsOneAskedForIsMadeAtOnce) {
		const Finally back([was = MaterialPipelines::inBackground()] { MaterialPipelines::setInBackground(was); });
		MaterialPipelines::setInBackground(false);
		MaterialPipelines pipelines;
		std::thread::id madeOn;
		const auto got = pipelines.get("a", [&] { madeOn = std::this_thread::get_id(); return one(); });
		EXPECT_TRUE(got.pipeline);
		EXPECT_FALSE(got.making);
		EXPECT_EQ(madeOn, std::this_thread::get_id());
		EXPECT_EQ(pipelines.made("a").id, got.pipeline.id);
	}

	TEST(MaterialPipelines, AfterItIsMadeOnAWorkerOnceAndTheFrameGoesOn) {
		const Finally back([was = MaterialPipelines::inBackground()] { MaterialPipelines::setInBackground(was); });
		MaterialPipelines::setInBackground(true);
		MaterialPipelines pipelines;
		std::atomic<bool> let{ false };
		std::atomic<int> times{ 0 };
		const auto make = [&] {
			++times;
			let.wait(false);
			return one();
		};
		EXPECT_TRUE(pipelines.get("a", make).making);
		pipelines.frame();
		const auto still = pipelines.get("a", make);
		EXPECT_TRUE(still.making);
		EXPECT_FALSE(still.pipeline);
		EXPECT_FALSE(pipelines.made("a"));
		EXPECT_EQ(pipelines.making(), 1u);
		let = true;
		let.notify_all();
		Tasks::waitIdle();
		pipelines.frame();
		const auto got = pipelines.get("a", make);
		EXPECT_TRUE(got.pipeline);
		EXPECT_FALSE(got.making);
		EXPECT_EQ(pipelines.making(), 0u);
		EXPECT_EQ(times, 1);
	}

	TEST(MaterialPipelines, OneThatCannotBeMadeIsNotTriedAgain) {
		const Finally back([was = MaterialPipelines::inBackground()] { MaterialPipelines::setInBackground(was); });
		MaterialPipelines::setInBackground(true);
		MaterialPipelines pipelines;
		std::atomic<int> times{ 0 };
		const auto make = [&] { ++times; return MaterialPipelines::Made{}; };
		pipelines.get("broken", make);
		Tasks::waitIdle();
		pipelines.frame();
		const auto got = pipelines.get("broken", make);
		EXPECT_FALSE(got.pipeline);
		EXPECT_FALSE(got.making);
		EXPECT_EQ(times, 1);
	}
}
