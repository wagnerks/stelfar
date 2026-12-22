#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "EngineTestFixture.h"
#include "assetsModule/modelModule/Armature.h"
#include "assetsModule/modelModule/Extras.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "mathModule/Placing.h"
#include "propertiesModule/SceneEvents.h"

// What a model's file says, and nothing it does not: its materials, its extras, its skeleton at rest.
namespace SFE::EngineTests {
	// What a mesh, a material or a file is called says nothing of how it is drawn: only what the file gives does.
	TEST(EngineTest, AModelIsNotDrawnByItsNames) {
		const auto folder = std::filesystem::temp_directory_path() / "sfe_hair_glass_leaves";
		std::filesystem::create_directories(folder);
		const Finally clean([folder] {
			std::error_code ignored;
			std::filesystem::remove_all(folder, ignored);
		});
		{
			std::ofstream(folder / "leaf_hair.mtl") << "newmtl eyelash_hair_card\nKd 0.5 0.5 0.5\nd 1\n\nnewmtl window_glass\nKd 0.5 0.5 0.5\nd 1\n";
			std::ofstream(folder / "leaf_hair.obj") << "mtllib leaf_hair.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nv 0 0 1\nvt 0 0\nvt 1 0\nvt 0 1\n"
				"o hair_cards\nusemtl eyelash_hair_card\nf 1/1 2/2 3/3\no eye_glass\nusemtl window_glass\nf 1/1 3/2 4/3\n";
		}
		auto* model = AssetsModule::ModelLoader::instance()->load((folder / "leaf_hair.obj").string());
		ASSERT_TRUE(model && model->getLODs() && !model->getLODs()->empty());
		const auto& meshes = model->getLODs()->front().meshes;
		ASSERT_EQ(meshes.size(), 2u);
		for (const auto* mesh : meshes) {
			EXPECT_FALSE(mesh->material.alphaCutout) << mesh->nodeName;
			EXPECT_FALSE(mesh->material.transparent) << mesh->nodeName;
			EXPECT_EQ(mesh->material.translucency, 0.f) << mesh->nodeName;
		}
	}

	TEST(ModelExtras, AreReadAsTheyAreAskedFor) {
		const AssetsModule::Extras extras{ { "one", "2.5" }, { "size", "1 2 3" }, { "pair", "4 5" }, { "word", "left hand" }, { "mixed", "7 kg" } };
		EXPECT_FLOAT_EQ(AssetsModule::extraNumber(extras, "one", 9.f), 2.5f);
		EXPECT_FLOAT_EQ(AssetsModule::extraNumber(extras, "none", 9.f), 9.f);
		EXPECT_FLOAT_EQ(AssetsModule::extraNumber(extras, "word", 9.f), 9.f);
		EXPECT_FLOAT_EQ(AssetsModule::extraNumber(extras, "mixed", 9.f), 7.f);
		EXPECT_EQ(AssetsModule::extraNumbers(extras, "size"), (std::vector<float>{ 1.f, 2.f, 3.f }));
		EXPECT_TRUE(AssetsModule::extraNumbers(extras, "none").empty());
		const auto size = AssetsModule::extraVector(extras, "size");
		ASSERT_TRUE(size);
		EXPECT_EQ(*size, (Math::Vec3{ 1.f, 2.f, 3.f }));
		EXPECT_FALSE(AssetsModule::extraVector(extras, "pair"));
		EXPECT_EQ(AssetsModule::extraText(extras, "word"), "left hand");
		EXPECT_EQ(AssetsModule::extraText(extras, "none"), "");
	}

	// The bones are in no promised order: a child before its parent stands where it does all the same, and what is under
	// nothing that can be reached (a ring) is left out.
	TEST(Skeleton, RestsParentsFirst) {
		const auto moved = [](const float x) { return Math::translate(Math::Mat4{ 1.f }, Math::Vec3{ x, 0.f, 0.f }); };
		AssetsModule::Armature armature;
		armature.transform = moved(100.f);
		armature.bones.resize(5);
		const char* const names[] = { "tip", "root", "middle", "ring_a", "ring_b" };
		const uint32_t parents[] = { 2, std::numeric_limits<uint32_t>::max(), 1, 4, 3 };
		for (uint32_t i = 0; i < 5; ++i) {
			auto& bone = armature.bones[i];
			bone.id = i;
			bone.name = names[i];
			bone.parentBoneIdx = parents[i];
			bone.transform = moved(static_cast<float>(i + 1));
		}
		const auto rest = AssetsModule::restPose(armature);
		EXPECT_EQ(rest.order, (std::vector<size_t>{ 1, 2, 0 }));
		ASSERT_EQ(rest.bones.size(), 5u);
		EXPECT_FLOAT_EQ(Math::pointOf(rest.bones[1]).x, 102.f);
		EXPECT_FLOAT_EQ(Math::pointOf(rest.bones[2]).x, 105.f);
		EXPECT_FLOAT_EQ(Math::pointOf(rest.bones[0]).x, 106.f);

		EXPECT_EQ(AssetsModule::findBone(armature.bones, "middle"), 2u);
		EXPECT_EQ(AssetsModule::findBone(armature.bones, "tail"), armature.bones.size());
		EXPECT_EQ(AssetsModule::boneNamed(armature.bones, "tip"), 0);
		EXPECT_EQ(AssetsModule::boneNamed(armature.bones, "tail"), -1);
	}

	// A point goes with the frame, a direction only turns and scales with it.
	TEST(Placing, APointMovesAndADirectionTurns) {
		auto frame = Math::translate(Math::Mat4{ 1.f }, Math::Vec3{ 5.f, 6.f, 7.f });
		frame = Math::scale(frame, Math::Vec3{ 2.f, 2.f, 2.f });
		EXPECT_EQ(Math::pointOf(frame), (Math::Vec3{ 5.f, 6.f, 7.f }));
		EXPECT_EQ(Math::movedBy(frame, { 1.f, 0.f, 0.f }), (Math::Vec3{ 7.f, 6.f, 7.f }));
		EXPECT_EQ(Math::turnedBy(frame, { 1.f, 0.f, 0.f }), (Math::Vec3{ 2.f, 0.f, 0.f }));
	}

	// The one world rule in one call: taken at once, then with each scene loaded, till its owner is forgotten.
	TEST(EngineTest, TheWorldIsTakenNowAndWithEachScene) {
		int owner = 0;
		int taken = 0;
		PropertiesModule::takeWorld(&owner, "TheWorldIsTaken", [&taken] { ++taken; });
		EXPECT_EQ(taken, 1);
		PropertiesModule::emitSceneLoaded({ "a", ecss::INVALID_ID, {} });
		EXPECT_EQ(taken, 2);
		PropertiesModule::forgetSceneListeners(&owner);
		PropertiesModule::emitSceneLoaded({ "b", ecss::INVALID_ID, {} });
		EXPECT_EQ(taken, 2);
	}
}
