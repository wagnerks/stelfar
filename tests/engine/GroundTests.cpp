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

	// Land laid anew: the ground of whoever asks from then on, on any thread, and of the component; told of with what it was
	// and is and where. What was asked before keeps the heights it held; a square past the field's edge changes nothing.
	TEST(Ground, LandIsLaidAnew) {
		auto& registry = ECSHandler::registry();
		constexpr int kSamples = 9;
		constexpr float kSize = 16.f;
		const auto flat = std::make_shared<const std::vector<float>>(kSamples * kSamples, 1.f);
		const auto id = registry.takeEntity();
		registry.addComponent<TransformComponent>(id, id);
		registry.pinComponent<TransformComponent>(id)->setPos({ 200.f, 5.f, 300.f });
		ComponentsModule::HeightfieldComponent field;
		field.samples = kSamples;
		field.size = kSize;
		field.heights = flat;
		field.key = 0x9001;
		registry.addComponent<ComponentsModule::HeightfieldComponent>(id, field);
		step(2);
		PropertiesModule::emitSceneLoaded({});
		ASSERT_NEAR(Ground::laid(200.f, 300.f), 6.f, 1e-5f);

		int owner = 0;
		std::vector<Ground::Relaid> told;
		Ground::onRelaid(&owner, [&](const Ground::Relaid& relaid) {
			EXPECT_NEAR(Ground::laid(200.f, 300.f), 4.f, 1e-5f) << "told before the ground answers by it";
			told.push_back(relaid);
		});
		// The sample at the entity's middle (4, 4), and the ones either side along x, two metres down.
		ASSERT_TRUE(Ground::relay(id, 3, 4, 3, 1, { 0.f, -1.f, 0.f }));
		ASSERT_EQ(told.size(), 1u);
		EXPECT_EQ(flat->at(4 * kSamples + 4), 1.f) << "the heights others hold changed under them";
		EXPECT_EQ(registry.pinComponent<const ComponentsModule::HeightfieldComponent>(id)->heights, told.front().now);
		float slopeX = 0.f;
		float there = 0.f;
		std::thread([&] { there = Ground::at(201.f, 300.f, &slopeX); }).join();
		EXPECT_NEAR(there, 4.5f, 1e-5f);
		EXPECT_NEAR(slopeX, 0.5f, 1e-5f);
		EXPECT_NEAR(Ground::laid(205.f, 300.f), 6.f, 1e-5f) << "moved past where it was laid anew";
		const auto& relaid = told.front();
		EXPECT_NEAR(relaid.raised(200.f, 300.f), -2.f, 1e-5f);
		EXPECT_NEAR(relaid.raised(200.f, 303.f), 0.f, 1e-5f);
		// Its triangles reach a cell past the samples: x from 196 to 204, z from 298 to 302.
		const auto square = relaid.square();
		EXPECT_NEAR(square.x, 196.f, 1e-4f);
		EXPECT_NEAR(square.y, 298.f, 1e-4f);
		EXPECT_NEAR(square.z, 204.f, 1e-4f);
		EXPECT_NEAR(square.w, 302.f, 1e-4f);
		EXPECT_TRUE(relaid.over(203.f, 299.f));
		EXPECT_FALSE(relaid.over(203.f, 303.f));
		EXPECT_TRUE(relaid.over(203.f, 303.f, 1.5f));
		EXPECT_TRUE(relaid.under(6, 2, 1)) << "its ring stands on sample (5, 4)";
		EXPECT_FALSE(relaid.under(7, 2, 1));

		EXPECT_FALSE(Ground::relay(id, 7, 0, 3, 1, { 0.f, 0.f, 0.f })) << "past the field's edge";
		EXPECT_FALSE(Ground::relay(id, 0, 0, 2, 1, { 0.f })) << "fewer heights than samples";
		EXPECT_EQ(told.size(), 1u);
		Ground::onRelaid(&owner, {});
		ASSERT_TRUE(Ground::relay(id, 4, 4, 1, 1, { 1.f }));
		EXPECT_EQ(told.size(), 1u) << "told once its owner let go";
		EXPECT_NEAR(Ground::laid(200.f, 300.f), 6.f, 1e-5f);

		ECSHandler::destroyEntity(id);
		step(2);
		PropertiesModule::emitSceneLoaded({});
	}
}
