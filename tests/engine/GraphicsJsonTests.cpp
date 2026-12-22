#include <sstream>
#include <string>

#include <json/reader.h>
#include <json/value.h>

#include "EngineTestFixture.h"
#include "propertiesModule/PropertiesSystem.h"
#include "systemsModule/GraphicsSettingsGui.h"

// The graphics settings as JSON and back (graphicsToJson / graphicsFromJson): what an editor sends with EditorProtocol's
// SetGraphics. Every field by its name, and only GraphicsSettings' own -- not the grass, the vegetation's reach or the
// air life, which are an application's numbers.
namespace SFE::EngineTests {
	namespace {
		Json::Value parsed(const std::string& text) {
			Json::Value root;
			Json::CharReaderBuilder builder;
			std::string errors;
			std::istringstream stream(text);
			EXPECT_TRUE(Json::parseFromStream(builder, stream, &root, &errors)) << errors;
			return root;
		}
	}

	// The engine grades nothing by itself: a picture's look is the application's, in its numbers file.
	TEST(GraphicsSettings, TheCodesOwnLookIsNeutral) {
		const SystemsModule::GraphicsSettings code;
		EXPECT_EQ(code.exposure, 1.f);
		EXPECT_EQ(code.warmth, 0.f);
		EXPECT_EQ(code.saturation, 1.f);
		EXPECT_EQ(code.contrast, 1.f);
		EXPECT_EQ(code.flareStrength, 0.f);
		EXPECT_EQ(code.sunRays, 0.f);
		EXPECT_EQ(code.iblStrength, 1.f);
		EXPECT_EQ(code.shadowAmbient, 1.f) << "the sky's light is dimmed in the sun's shade";
		EXPECT_EQ(code.ssaoIntensity, 1.f);
		EXPECT_EQ(code.ssaoSun, 0.f) << "the ambient occlusion darkens the sun's light";
	}

	// Settings off their defaults, written and read back into defaults, are written the same: no field is lost or
	// changed on the way. A field the settings lack is passed over, and text that is not JSON changes nothing.
	TEST(GraphicsJson, RoundTrips) {
		using SystemsModule::GraphicsSettings;
		GraphicsSettings set;
		set.ssao = false;
		set.dof = true;
		set.exposure = 0.75f;
		set.warmth = -0.3f;
		set.flareStrength = 0.5f;
		set.sssRadius = 0.004f;
		set.lodPixels = 3.5f;
		set.lodLostPixels = 0.75f;
		const std::string json = SystemsModule::graphicsToJson(set);
		GraphicsSettings back;
		ASSERT_TRUE(SystemsModule::graphicsFromJson(json, back));
		EXPECT_EQ(SystemsModule::graphicsToJson(back), json) << "a field did not come back as it went";
		EXPECT_FALSE(back.ssao);
		EXPECT_TRUE(back.dof);
		EXPECT_EQ(back.exposure, 0.75f);
		EXPECT_EQ(back.warmth, -0.3f);
		EXPECT_EQ(back.flareStrength, 0.5f);
		EXPECT_EQ(back.sssRadius, 0.004f);
		EXPECT_EQ(back.lodPixels, 3.5f);
		EXPECT_EQ(back.lodLostPixels, 0.75f);

		const auto root = parsed(json);
		ASSERT_TRUE(root.isObject());
		EXPECT_EQ(root.size(), 46u);
		for (const char* gone : { "grassDensity", "grassDistance", "lodDetail", "airLife", "airLifeAmount", "stylise", "fogStart", "timeGrade", "windStrength" }) {
			EXPECT_FALSE(root.isMember(gone)) << gone << " is written, though GraphicsSettings has it no longer";
		}

		GraphicsSettings unknown;
		ASSERT_TRUE(SystemsModule::graphicsFromJson(std::string(R"({"exposure": 0.5, "grassDensity": 3, "nobody": 1})"), unknown));
		GraphicsSettings expected;
		expected.exposure = 0.5f;
		EXPECT_EQ(SystemsModule::graphicsToJson(unknown), SystemsModule::graphicsToJson(expected))
			<< "a member the settings lack changed them";

		GraphicsSettings untouched;
		untouched.exposure = 2.f;
		EXPECT_FALSE(SystemsModule::graphicsFromJson(std::string(R"({"exposure": 0.3)"), untouched));
		EXPECT_FALSE(SystemsModule::graphicsFromJson(std::string(), untouched));
		EXPECT_EQ(untouched.exposure, 2.f) << "text that is not JSON changed the settings";
	}

	// A place or a way written as a list of numbers; what is not one is what the caller has instead.
	TEST(JsonVectors, AreReadOrLeftAsTheyWere) {
		using namespace PropertiesModule;
		Json::Value list(Json::arrayValue);
		list.append(1.5f);
		list.append(-2);
		const Math::Vec3 otherwise{ 7.f, 8.f, 9.f };
		EXPECT_EQ(JsonUtils::getVec3(list, otherwise).x, 7.f) << "two numbers are no place";
		EXPECT_EQ(JsonUtils::getVec2(list).y, -2.f);
		list.append(3.f);
		const auto read = JsonUtils::getVec3(list, otherwise);
		EXPECT_EQ(read.x, 1.5f);
		EXPECT_EQ(read.y, -2.f);
		EXPECT_EQ(read.z, 3.f);
		EXPECT_EQ(JsonUtils::getVec3(Json::Value(), otherwise).z, 9.f);
	}
}
