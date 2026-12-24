#include <cmath>

#include "EngineTestFixture.h"
#include "componentsModule/LightSourceComponent.h"
#include "componentsModule/TransformComponent.h"
#include "ecss/Registry.h"
#include "propertiesModule/SceneComponents.h"
#include "renderModule/Particles.h"
#include "renderModule/SceneLights.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::EngineTests {
	// The fields round the camera are kept as given until given again, and handed to the pass one after another, those
	// with no specks left out: each's specks numbered on from the last's, from where the particles' end.
	TEST(Specks, FieldsAreKeptAndLaidOneAfterAnother) {
		namespace P = Render::Particles;
		P::Field dust{ .kind = 3, .count = 10 };
		P::Field rain{ .kind = 5, .count = 4 };
		rain.words[0] = { 1.f, 2.f, 3.f, 4.f };
		P::field(0, dust);
		P::field(2, rain);
		P::field(P::kFields, dust); // past the last: not kept

		Render::Particles::SfeField out[Render::Particles::kSfeFields]{};
		uint32_t specks = 0;
		ASSERT_EQ(P::fields(out, 100, specks), 2u);
		EXPECT_EQ(specks, 14u);
		EXPECT_EQ(out[0].kind[0], 3u);
		EXPECT_EQ(out[0].kind[1], 10u);
		EXPECT_EQ(out[0].kind[2], 100u);
		EXPECT_EQ(out[1].kind[0], 5u);
		EXPECT_EQ(out[1].kind[2], 110u);
		EXPECT_FLOAT_EQ(out[1].words[0][2], 3.f);

		// Given again with none: gone.
		P::field(0, {});
		ASSERT_EQ(P::fields(out, 100, specks), 1u);
		EXPECT_EQ(specks, 4u);
		EXPECT_EQ(out[0].kind[2], 100u);
		P::field(2, {});
		EXPECT_EQ(P::fields(out, 0, specks), 0u);
		EXPECT_EQ(specks, 0u);
	}

	// The key light is the brightest of those that cast shadows: a flash without them, brighter than the moon, lights
	// beside it, and the lights beside the key take it as a directional one past the key.
	TEST(Specks, AFlashWithoutShadowsIsNeverTheKey) {
		using ComponentsModule::LightSourceComponent;
		using ComponentsModule::TransformComponent;
		auto& registry = ECSHandler::registry();
		const auto light = [&](const float intensity, const bool shadows) {
			const auto id = registry.takeEntity();
			registry.addComponent<TransformComponent>(id, id);
			auto* source = registry.addComponent<LightSourceComponent>(id, id, ComponentsModule::eLightType::DIRECTIONAL);
			source->setIntensity(intensity);
			source->mWithShadows = shadows;
			return id;
		};
		const auto moon = light(0.2f, true);
		const auto flash = light(5.f, false);

		const auto lights = Render::gatherDirectionalLights(1.f);
		ASSERT_EQ(lights.size(), 2u);
		EXPECT_EQ(lights[0].id, moon);
		EXPECT_EQ(lights[1].id, flash);

		ECSHandler::destroyEntity(moon);
		ECSHandler::destroyEntity(flash);
	}

	// How big a lamp is: kept with the scene, a point where the scene does not say, and given to what is lit by it.
	TEST(Specks, ALampsSizeIsKeptWithTheSceneAndGivenToWhatItLights) {
		using ComponentsModule::LightSourceComponent;
		using Serializer = PropertiesModule::ComponentSerializer<LightSourceComponent>;
		auto& registry = ECSHandler::registry();
		const auto kept = [&](const Json::Value& fields) {
			const auto id = registry.takeEntity();
			Serializer::load(id, fields);
			Json::Value saved;
			if (auto light = registry.pinComponent<LightSourceComponent>(id)) {
				Serializer::save(*light, saved);
			}
			ECSHandler::destroyEntity(id);
			return saved["size"].asFloat();
		};
		Json::Value lantern;
		lantern["type"] = "point";
		EXPECT_EQ(kept(lantern), 0.f);
		lantern["size"] = 0.25f;
		EXPECT_EQ(kept(lantern), 0.25f);

		Render::PointShadowFrame lamps;
		lamps.lights.emplace_back().size = 0.25f;
		lamps.lights.emplace_back();
		SystemsModule::RenderData data;
		data.frame.setData(Render::FrameId::PointShadow, &lamps);
		Render::SfePointLight out[Render::kSfePointLights]{};
		ASSERT_EQ(Render::sceneLights(data, out), 2);
		EXPECT_EQ(out[0].size, 0.25f);
		EXPECT_EQ(out[1].size, 0.f);
	}
}
