#include <cmath>
#include <memory>
#include <thread>
#include <vector>

#include "EngineTestFixture.h"
#include "assetsModule/modelModule/Terrain.h"
#include "componentsModule/HeightfieldComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "propertiesModule/SceneEvents.h"
#include "systemsModule/Ground.h"

// The ground of the world (SFE::Ground): the scene's heightfields where they stand, as GroundSystem takes them with each
// scene, and what an application says has moved it.
namespace SFE::EngineTests {
	TEST(Ground, IsTheFieldWhereItStandsAndWhatMovedIt) {
		auto& registry = ECSHandler::registry();
		// A slope, y = 0.5 x, 5 samples over 8 m, its entity at (100, 10, -50).
		constexpr int kSamples = 5;
		constexpr float kSize = 8.f;
		auto heights = std::make_shared<std::vector<float>>(kSamples * kSamples);
		for (int j = 0; j < kSamples; ++j) {
			for (int i = 0; i < kSamples; ++i) {
				(*heights)[j * kSamples + i] = 0.5f * (-kSize * 0.5f + 2.f * static_cast<float>(i));
			}
		}
		const auto id = registry.takeEntity();
		registry.addComponent<TransformComponent>(id, id);
		registry.pinComponent<TransformComponent>(id)->setPos({ 100.f, 10.f, -50.f });
		ComponentsModule::HeightfieldComponent field;
		field.samples = kSamples;
		field.size = kSize;
		field.heights = heights;
		registry.addComponent<ComponentsModule::HeightfieldComponent>(id, field);
		step(2);

		Ground::forget();
		EXPECT_EQ(Ground::laid(100.f, -50.f), -INFINITY) << "no field taken: no ground";
		EXPECT_EQ(Ground::at(100.f, -50.f), -INFINITY);
		EXPECT_EQ(Ground::atOr(100.f, -50.f, 3.f), 3.f);

		// Told of a scene, as GroundSystem is.
		PropertiesModule::emitSceneLoaded({});
		float slopeX = 0.f;
		float slopeZ = 0.f;
		EXPECT_NEAR(Ground::laid(101.f, -49.f, &slopeX, &slopeZ), 10.5f, 1e-5f);
		EXPECT_NEAR(slopeX, 0.5f, 1e-5f);
		EXPECT_NEAR(slopeZ, 0.f, 1e-5f);
		EXPECT_NEAR(Ground::laid(101.f, -49.f), 10.f + AssetsModule::heightfieldHeight(*heights, kSamples, kSize, 1.f, 1.f), 1e-6f);
		EXPECT_NEAR(Ground::laid(110.f, -50.f), 12.f, 1e-3f) << "past its edge, its edge carried out";

		// Pressed in by one, heaped by another: both added, on any thread; the laid ground stays.
		int owners[2];
		Ground::setMoved(&owners[0], [](float x, float) { return x > 100.f ? -0.25f : 0.f; });
		Ground::setMoved(&owners[1], [](float, float) { return 0.05f; });
		EXPECT_NEAR(Ground::at(101.f, -49.f), 10.3f, 1e-5f);
		EXPECT_NEAR(Ground::at(99.f, -49.f), 9.55f, 1e-5f);
		EXPECT_NEAR(Ground::laid(101.f, -49.f), 10.5f, 1e-5f);
		float away = 0.f;
		std::thread([&] { away = Ground::at(101.f, -49.f); }).join();
		EXPECT_NEAR(away, 10.3f, 1e-5f);

		// An owner dropped moves it no more.
		Ground::setMoved(&owners[0], {});
		EXPECT_NEAR(Ground::at(101.f, -49.f), 10.55f, 1e-5f);
		Ground::setMoved(&owners[1], {});
		EXPECT_NEAR(Ground::at(101.f, -49.f), 10.5f, 1e-5f);

		ECSHandler::destroyEntity(id);
		step(2);
		PropertiesModule::emitSceneLoaded({});
		EXPECT_EQ(Ground::laid(100.f, -50.f), -INFINITY) << "the field gone with its entity";
	}
}
