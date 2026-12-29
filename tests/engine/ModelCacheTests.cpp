#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <system_error>

#include <gtest/gtest.h>

#include "assetsModule/AssetsManager.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/modelModule/ModelCache.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "core/FileSystem.h"
#include "multithreading/Tasks.h"

// What ModelLoader keeps of a model file comes back as it went in -- every part in its place among its siblings, its
// vertices, levels, material and extras, the armature and the animations -- and stops coming back once a file it was
// read from changes (ModelCache).
namespace SFE::ModelCacheTests {
	using namespace AssetsModule;

	constexpr const char* kPath = "models/tests/model_cache_sample.gltf";

	MeshObject3D part(const std::string& name, const int vertices) {
		MeshObject3D p;
		p.nodeName = name;
		for (int i = 0; i < vertices; ++i) {
			Vertex3D v;
			v.position = { static_cast<float>(i), static_cast<float>(i * 2), static_cast<float>(-i) };
			v.texCoords = { static_cast<float>(i) * 0.1f, static_cast<float>(i) * 0.2f };
			v.normal = { 0.f, 1.f, 0.f };
			v.boneIDs[0] = i % 3;
			v.weights[0] = 1.f;
			p.mesh.vertices.edit().push_back(v);
		}
		for (int i = 0; i + 2 < vertices; ++i) {
			p.mesh.indices.insert(p.mesh.indices.end(), { static_cast<unsigned>(i), static_cast<unsigned>(i + 1), static_cast<unsigned>(i + 2) });
		}
		p.mesh.lodIndices = { { 0, 1, 2 }, { 0, 2, 1 } };
		p.mesh.lodErrors = { 0.25f, 0.5f };
		p.mesh.poseBounds = 3;
		p.mesh.oneSided = vertices % 2 == 1;
		p.material.name = name + " material";
		p.material.fragmentShader = "shaders/" + name + ".fs";
		p.material[DIFFUSE].path = "textures/" + name + ".png";
		p.material[NORMALS].path = "textures/" + name + "_normal.png";
		p.material[NORMALS].uvSet = 1;
		p.material[NORMALS].channels = { 2, { 3, 1 } };
		p.material.alphaCutout = true;
		p.material.roughness = 0.7f;
		p.material.thickness = vertices % 2 == 0 ? 0.02f : 0.f;
		p.material.edgeFade = vertices % 3 == 0;
		p.material.fillLight = vertices % 5 == 0;
		p.material.translucency = static_cast<float>(vertices % 3) * 0.35f;
		p.material.relief.depth = vertices % 2 == 0 ? 0.02f * static_cast<float>(vertices % 7 + 1) : 0.f;
		p.material.relief.mid = 0.25f;
		p.material.relief.displace = vertices % 4 == 0;
		p.material.relief.edgePixels = 6.f;
		p.material.uvScale = { 2.f, 0.5f };
		p.material.fur.length = vertices % 3 == 0 ? 0.01f * static_cast<float>(vertices % 5 + 1) : 0.f;
		p.material.fur.shells = 20.f;
		p.material.fur.droop = -0.25f;
		p.material.fur.far = 12.f;
		p.material.skin = vertices % 2 == 1 ? 0.25f * static_cast<float>(vertices % 4 + 1) : 0.f;
		p.material.transmission = 0.125f * static_cast<float>(vertices % 8);
		p.material.baseColor = { 0.2f, 0.4f, 0.6f };
		p.extras["kind"] = name;
		p.aabb = FrustumModule::AABB(Math::Vec3{ -1.f }, Math::Vec3{ 2.f });
		return p;
	}

	// R -> { A -> { A1 }, B }: addChild puts a child in front, so the parts are walked R B A A1.
	Tree<MeshObject3D> sampleMeshes() {
		Tree<MeshObject3D> root;
		root.value.nodeName = "R";
		root.addChild(part("A", 5)).addChild(part("A1", 4));
		root.addChild(part("B", 7));
		return root;
	}

	Armature sampleArmature() {
		Armature armature;
		armature.name = "rig";
		for (uint32_t i = 0; i < 3; ++i) {
			Bone bone;
			bone.name = "bone" + std::to_string(i);
			bone.id = i;
			bone.pos = { static_cast<float>(i), 0.f, 0.f };
			bone.parentBoneIdx = i == 0 ? std::numeric_limits<uint32_t>::max() : i - 1;
			if (i < 2) {
				bone.childrenBones = { i + 1 };
			}
			armature.bones.push_back(bone);
		}
		return armature;
	}

	std::vector<Animation> sampleAnimations() {
		Animation walk("walk", 2.f, 30.f);
		walk.keysOf("bone0").positions.push_back({ { 1.f, 2.f, 3.f }, 0.5f });
		walk.keysOf("bone1").scales.push_back({ { 2.f, 2.f, 2.f }, 1.5f });
		KeyRotation turn{};
		turn.timeStamp = 1.f;
		walk.keysOf("bone1").rotations.push_back(turn);
		return { walk };
	}

	std::string names(const Tree<MeshObject3D>& meshes) {
		std::string order;
		for (const auto& node : meshes) {
			order += node.value.nodeName + " ";
		}
		return order;
	}

	// A file of its own outside the content, there or not as the test needs.
	std::string tempFile(const std::string& name) {
		const auto file = std::filesystem::temp_directory_path() / ("sfe_model_cache_" + name + ".txt");
		std::filesystem::remove(file);
		return file.string();
	}

	void writeText(const std::string& file, const std::string& text) {
		std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
	}

	TEST(ModelCache, ReadsBackWhatWasWritten) {
		const auto meshes = sampleMeshes();
		const auto armature = sampleArmature();
		const auto animations = sampleAnimations();
		ModelCache::write(kPath, meshes, armature, animations, {});

		Tree<MeshObject3D> readMeshes;
		Armature readArmature;
		std::vector<Animation> readAnimations;
		ASSERT_TRUE(ModelCache::read(kPath, readMeshes, readArmature, readAnimations));

		EXPECT_EQ(names(readMeshes), "R B A A1 ");
		auto was = meshes.begin();
		for (const auto& node : readMeshes) {
			const auto& a = (*was).value;
			const auto& b = node.value;
			ASSERT_EQ(a.mesh.vertices.size(), b.mesh.vertices.size()) << a.nodeName;
			EXPECT_EQ(0, std::memcmp(a.mesh.vertices.read().data(), b.mesh.vertices.read().data(), a.mesh.vertices.size() * sizeof(Vertex3D))) << a.nodeName;
			EXPECT_EQ(a.mesh.indices, b.mesh.indices) << a.nodeName;
			EXPECT_EQ(a.mesh.lodIndices, b.mesh.lodIndices) << a.nodeName;
			EXPECT_EQ(a.mesh.lodErrors, b.mesh.lodErrors) << a.nodeName;
			EXPECT_EQ(a.mesh.poseBounds, b.mesh.poseBounds) << a.nodeName;
			EXPECT_EQ(a.mesh.oneSided, b.mesh.oneSided) << a.nodeName;
			EXPECT_EQ(a.material.name, b.material.name) << a.nodeName;
			EXPECT_EQ(a.material.fragmentShader, b.material.fragmentShader) << a.nodeName;
			EXPECT_EQ(a.material.materialTextures.size(), b.material.materialTextures.size()) << a.nodeName;
			for (const auto& [type, texture] : a.material.materialTextures) {
				ASSERT_TRUE(b.material.materialTextures.contains(type)) << a.nodeName;
				EXPECT_EQ(texture.path, b.material.materialTextures.at(type).path) << a.nodeName;
				EXPECT_EQ(texture.uvSet, b.material.materialTextures.at(type).uvSet) << a.nodeName;
				EXPECT_EQ(texture.channels.letters(), b.material.materialTextures.at(type).channels.letters()) << a.nodeName;
			}
			EXPECT_EQ(a.material.alphaCutout, b.material.alphaCutout) << a.nodeName;
			EXPECT_EQ(a.material.roughness, b.material.roughness) << a.nodeName;
			EXPECT_EQ(a.material.thickness, b.material.thickness) << a.nodeName;
			EXPECT_EQ(a.material.edgeFade, b.material.edgeFade) << a.nodeName;
			EXPECT_EQ(a.material.fillLight, b.material.fillLight) << a.nodeName;
			EXPECT_EQ(a.material.translucency, b.material.translucency) << a.nodeName;
			EXPECT_EQ(a.material.relief.depth, b.material.relief.depth) << a.nodeName;
			EXPECT_EQ(a.material.relief.mid, b.material.relief.mid) << a.nodeName;
			EXPECT_EQ(a.material.relief.displace, b.material.relief.displace) << a.nodeName;
			EXPECT_EQ(a.material.relief.edgePixels, b.material.relief.edgePixels) << a.nodeName;
			EXPECT_EQ(a.material.uvScale.x, b.material.uvScale.x) << a.nodeName;
			EXPECT_EQ(a.material.uvScale.y, b.material.uvScale.y) << a.nodeName;
			EXPECT_EQ(a.material.fur.length, b.material.fur.length) << a.nodeName;
			EXPECT_EQ(a.material.fur.shells, b.material.fur.shells) << a.nodeName;
			EXPECT_EQ(a.material.fur.droop, b.material.fur.droop) << a.nodeName;
			EXPECT_EQ(a.material.fur.far, b.material.fur.far) << a.nodeName;
			EXPECT_EQ(a.material.skin, b.material.skin) << a.nodeName;
			EXPECT_EQ(a.material.transmission, b.material.transmission) << a.nodeName;
			EXPECT_EQ(a.material.baseColor.z, b.material.baseColor.z) << a.nodeName;
			EXPECT_EQ(a.extras, b.extras) << a.nodeName;
			EXPECT_EQ(a.aabb.center.x, b.aabb.center.x) << a.nodeName;
			EXPECT_EQ(a.aabb.extents.y, b.aabb.extents.y) << a.nodeName;
			++was;
		}

		ASSERT_EQ(readArmature.bones.size(), armature.bones.size());
		EXPECT_EQ(readArmature.name, armature.name);
		EXPECT_EQ(readArmature.bones[2].name, "bone2");
		EXPECT_EQ(readArmature.bones[2].parentBoneIdx, 1u);
		EXPECT_EQ(readArmature.bones[1].childrenBones, armature.bones[1].childrenBones);
		EXPECT_EQ(readArmature.bones[1].pos.x, 1.f);

		ASSERT_EQ(readAnimations.size(), 1u);
		const auto& walk = readAnimations[0];
		EXPECT_EQ(walk.getName(), "walk");
		EXPECT_EQ(walk.getDuration(), 2.f);
		EXPECT_EQ(walk.getTicksPerSecond(), 30.f);
		EXPECT_EQ(walk.keys().size(), 2u);
		ASSERT_NE(walk.getBoneAnimationInfo("bone0"), nullptr);
		EXPECT_EQ(walk.getBoneAnimationInfo("bone0")->positions[0].position.z, 3.f);
		ASSERT_NE(walk.getBoneAnimationInfo("bone1"), nullptr);
		EXPECT_EQ(walk.getBoneAnimationInfo("bone1")->scales[0].timeStamp, 1.5f);
		EXPECT_EQ(walk.getBoneAnimationInfo("bone1")->rotations.size(), 1u);
	}

	TEST(ModelCache, IsNotReadOnceAFileItWasReadFromChanges) {
		const auto there = tempFile("there");
		const auto missing = tempFile("missing");
		writeText(there, "first");
		const auto meshes = sampleMeshes();
		const auto armature = sampleArmature();
		const auto animations = sampleAnimations();
		const auto keep = [&] {
			ModelCache::write(kPath, meshes, armature, animations, { ModelCache::source(there), ModelCache::source(missing) });
		};
		const auto readable = [&] {
			Tree<MeshObject3D> m;
			Armature a;
			std::vector<Animation> n;
			return ModelCache::read(kPath, m, a, n);
		};

		keep();
		EXPECT_TRUE(readable());

		writeText(there, "second, longer");
		EXPECT_FALSE(readable()) << "a file it was read from was written since";

		keep();
		EXPECT_TRUE(readable());
		writeText(missing, "now here");
		EXPECT_FALSE(readable()) << "a file it looked for and did not find is there now";

		std::filesystem::remove(there);
		std::filesystem::remove(missing);
	}

	std::string bytesOf(const std::string& file) {
		std::ifstream in(file, std::ios::binary);
		return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
	}

	// Real files of each kind the importer reads -- an FBX and a Collada with a skeleton and animations, a glTF with its
	// buffer and PBR maps, an OBJ with its .mtl and maps beside it -- read and kept by ModelLoader, come back from the
	// cache as they were kept: written again, byte for byte the same. The files are the tests' own, made by
	// engine/tests/data/make_models.py and named from the tests' content root, the engine's assets (engine/bin).
	TEST(ModelCache, RealModelsComeBackAsTheyWereKept) {
		for (const std::string path : { "../tests/data/models/walker/walker.fbx", "../tests/data/models/walker/walker.dae",
			"../tests/data/models/churn/churn.gltf", "../tests/data/models/churn/churn.obj" }) {
			// Read from its files, unless the cache has it already.
			ASSERT_NE(ModelLoader::instance()->load(path), nullptr) << path;
			const auto file = ModelCache::file(path);
			const auto kept = bytesOf(file);
			ASSERT_FALSE(kept.empty()) << path << " was not kept";

			Tree<MeshObject3D> meshes;
			Armature armature;
			std::vector<Animation> animations;
			std::vector<ModelCache::Source> sources;
			ASSERT_TRUE(ModelCache::read(path, meshes, armature, animations, &sources)) << path;
			EXPECT_FALSE(sources.empty()) << path << ": the files it was read from";
			const bool walks = path.find("walker") != std::string::npos;
			EXPECT_EQ(!armature.bones.empty(), walks) << path << ": its skeleton";
			EXPECT_EQ(!animations.empty(), walks) << path << ": its walk";
			ModelCache::write(path, meshes, armature, animations, sources);
			EXPECT_EQ(bytesOf(file), kept) << path;
		}
	}

	TEST(ModelCache, KeepsNoModelWithText) {
		auto meshes = sampleMeshes();
		meshes.value.extras["text"] = "hello";
		ModelCache::write(std::string(kPath) + ".text", meshes, sampleArmature(), sampleAnimations(), {});
		Tree<MeshObject3D> m;
		Armature a;
		std::vector<Animation> n;
		EXPECT_FALSE(ModelCache::read(std::string(kPath) + ".text", m, a, n));
	}

	namespace {
		// FileSystem's root a folder of this test's own for as long as it lives, then put back and the folder gone: the
		// picture, the model's cache and the log of errors (sfe_fatal.log) are made there, apart from every other test's.
		class ScratchRoot {
		public:
			ScratchRoot() : mWasRoot(FileSystem::root()), mDir(std::filesystem::temp_directory_path()
				/ ("sfe_model_cache_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
				Tasks::waitIdle();
				std::filesystem::create_directories(mDir);
				FileSystem::setRoot(mDir.string());
			}
			~ScratchRoot() {
				Tasks::waitIdle();
				FileSystem::setRoot(mWasRoot.string());
				std::error_code ec;
				std::filesystem::remove_all(mDir, ec);
			}
			ScratchRoot(const ScratchRoot&) = delete;
			ScratchRoot& operator=(const ScratchRoot&) = delete;

			const std::filesystem::path& dir() const { return mDir; }

		private:
			std::filesystem::path mWasRoot;
			std::filesystem::path mDir;
		};

		// A 4 x 4 opaque picture as an uncompressed TGA, rows from the top, which the texture reader reads as any image:
		// in colour, or `grey`.
		void writePicture(const std::filesystem::path& file, const bool grey = false) {
			std::filesystem::create_directories(file.parent_path());
			std::string bytes(18, '\0');
			bytes[2] = 2;     // true colour, uncompressed
			bytes[12] = 4;    // width
			bytes[14] = 4;    // height
			bytes[16] = 32;   // bits a pixel, BGRA
			bytes[17] = 0x28; // 8 bits of alpha, rows from the top
			for (int i = 0; i < 16; ++i) {
				const auto level = static_cast<char>(40 + 10 * i);
				bytes += { level, grey ? level : static_cast<char>(200 - 5 * i), grey ? level : static_cast<char>(90), static_cast<char>(255) };
			}
			std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
		}

		// A triangle of a glTF, all of it moved by the last of `joints`, which hang one from another, the others of the skin
		// moving nothing.
		void writeSkinned(const std::filesystem::path& file, const int joints) {
			std::filesystem::create_directories(file.parent_path());
			std::string bytes;
			const auto put = [&bytes](const auto value) { bytes.append(reinterpret_cast<const char*>(&value), sizeof(value)); };
			for (const float x : { 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f }) {
				put(x);
			}
			for (int v = 0; v < 3; ++v) {
				for (const int j : { joints - 1, 0, 0, 0 }) {
					put(static_cast<uint8_t>(j));
				}
			}
			for (int v = 0; v < 3; ++v) {
				for (const float w : { 1.f, 0.f, 0.f, 0.f }) {
					put(w);
				}
			}
			const size_t binds = bytes.size();
			std::string nodes, named;
			for (int j = 0; j < joints; ++j) {
				for (int i = 0; i < 16; ++i) {
					put(i % 5 == 0 ? 1.f : i == 13 ? -static_cast<float>(j) : 0.f);
				}
				nodes += std::format(",{{\"name\":\"joint{}\",\"translation\":[0,{},0]{}}}", j, j == 0 ? 0 : 1,
					j + 1 < joints ? std::format(",\"children\":[{}]", j + 2) : "");
				named += std::format("{}{}", j == 0 ? "" : ",", j + 1);
			}
			auto bin = file;
			bin.replace_extension(".bin");
			std::ofstream(bin, std::ios::binary | std::ios::trunc) << bytes;
			std::ofstream(file, std::ios::binary | std::ios::trunc) << std::format("{{\"asset\":{{\"version\":\"2.0\"}},\"scene\":0,"
				"\"scenes\":[{{\"nodes\":[0,1]}}],\"nodes\":[{{\"name\":\"skinned\",\"mesh\":0,\"skin\":0}}{}],"
				"\"meshes\":[{{\"primitives\":[{{\"attributes\":{{\"POSITION\":0,\"JOINTS_0\":1,\"WEIGHTS_0\":2}}}}]}}],"
				"\"skins\":[{{\"joints\":[{}],\"inverseBindMatrices\":3}}],"
				"\"accessors\":[{{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]}},"
				"{{\"bufferView\":1,\"componentType\":5121,\"count\":3,\"type\":\"VEC4\"}},"
				"{{\"bufferView\":2,\"componentType\":5126,\"count\":3,\"type\":\"VEC4\"}},"
				"{{\"bufferView\":3,\"componentType\":5126,\"count\":{},\"type\":\"MAT4\"}}],"
				"\"bufferViews\":[{{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36}},{{\"buffer\":0,\"byteOffset\":36,\"byteLength\":12}},"
				"{{\"buffer\":0,\"byteOffset\":48,\"byteLength\":48}},{{\"buffer\":0,\"byteOffset\":{},\"byteLength\":{}}}],"
				"\"buffers\":[{{\"uri\":\"{}\",\"byteLength\":{}}}]}}",
				nodes, named, joints, binds, bytes.size() - binds, bin.filename().string(), bytes.size());
		}
	}

	// A skin's joint is a bone of the armature, with its own rest, though it moves no point: an application asks for it by
	// name (a point on a spring, a fingertip). And the points keep the bones that do move them, more such joints before
	// those than a vertex has places.
	TEST(ModelLoading, AJointThatMovesNothingIsABone) {
		const ScratchRoot root;
		constexpr const char* kModel = "models/joints.gltf";
		constexpr int kJoints = 7;
		writeSkinned(root.dir() / kModel, kJoints);
		auto* model = ModelLoader::instance()->load(kModel);
		ASSERT_NE(model, nullptr);
		const auto& bones = model->getArmature().bones;
		const auto boneOf = [&](const int joint) {
			return std::find_if(bones.begin(), bones.end(), [&](const Bone& b) { return b.name == "joint" + std::to_string(joint); });
		};
		for (int j = 0; j < kJoints; ++j) {
			const auto bone = boneOf(j);
			ASSERT_NE(bone, bones.end()) << "joint" << j;
			EXPECT_FLOAT_EQ(bone->offset[3][1], -static_cast<float>(j)) << bone->name;
			if (j > 0) {
				ASSERT_LT(bone->parentBoneIdx, bones.size()) << bone->name;
				EXPECT_EQ(bones[bone->parentBoneIdx].name, "joint" + std::to_string(j - 1));
			}
		}
		const auto& parts = (*model->getLODs())[0].meshes;
		ASSERT_EQ(parts.size(), 1u);
		ASSERT_EQ(parts.front()->mesh.vertices.size(), 3u);
		for (const auto& v : parts.front()->mesh.vertices.read()) {
			EXPECT_EQ(v.boneIDs[0], static_cast<int>(boneOf(kJoints - 1)->id));
			EXPECT_FLOAT_EQ(v.weights[0], 1.f);
			for (int i = 1; i < 4; ++i) {
				EXPECT_FALSE(v.boneIDs[i] >= 0 && v.weights[i] > 0.f) << "place " << i;
			}
		}
	}

	// A texture array's layers are sampled alike, so they are compressed alike: a grey picture among colour ones is
	// compressed as colour with them (were it BC4, as a grey texture of its own is, the layers would be of two formats
	// and the array not made at all, its users drawing the default texture), and an array of grey ones stays grey.
	TEST(TextureArray, AGreyLayerAmongColourOnesIsCompressedAsColour) {
		const ScratchRoot root;
		writePicture(root.dir() / "textures/array_colour.tga");
		writePicture(root.dir() / "textures/array_grey.tga", true);
		auto* mixed = TextureHandler::loadTextureArray("test: colour and grey", { "textures/array_colour.tga", "textures/array_grey.tga" });
		ASSERT_NE(mixed, &TextureHandler::instance()->mDefaultTex) << "the array was not made";
		EXPECT_EQ(mixed->format, Render::TextureFormat::BC7_UNORM);
		auto* grey = TextureHandler::loadTextureArray("test: grey", { "textures/array_grey.tga", "textures/array_grey.tga" });
		ASSERT_NE(grey, &TextureHandler::instance()->mDefaultTex) << "the grey array was not made";
		EXPECT_EQ(grey->format, Render::TextureFormat::BC4_UNORM);
	}

	// An array given other files keeps its handle, so whatever draws with it goes on; one of them missing leaves it as it was.
	TEST(TextureArray, HoldsOtherLayersInPlace) {
		const ScratchRoot root;
		writePicture(root.dir() / "textures/array_first.tga");
		writePicture(root.dir() / "textures/array_second.tga");
		auto* array = TextureHandler::loadTextureArray("test: changed", { "textures/array_first.tga" });
		ASSERT_TRUE(array->isValid());
		const auto handle = array->texture;
		auto none = TextureHandler::makeTextureArray("test: changed", { "textures/array_first.tga", "textures/array_missing.tga" });
		EXPECT_FALSE(none);
		TextureHandler::changeTextureArray(*array, std::move(none));
		EXPECT_EQ(array->texture.id, handle.id);
		auto two = TextureHandler::makeTextureArray("test: changed", { "textures/array_first.tga", "textures/array_second.tga" });
		ASSERT_TRUE(two);
		TextureHandler::changeTextureArray(*array, std::move(two));
		EXPECT_EQ(array->texture.id, handle.id);
		EXPECT_TRUE(array->isValid());
		EXPECT_EQ(TextureHandler::loadTextureArray("test: changed", { "textures/array_first.tga" }), array) << "it is the one of its name still";
	}

	// A model's hold re-takes what its slots name and asks nothing: a texture read already, by whoever read it first and
	// however -- as a text model reads its font's picture raw -- is held as it was read, the one texture of its path, with
	// nothing said of a request that disagrees. The model comes from its cache, whose textures only the hold reads.
	TEST(ModelCache, AHoldTakesATextureAsItIsCached) {
		const ScratchRoot root;
		constexpr const char* kPicture = "textures/held_as_cached.tga";
		constexpr const char* kModel = "models/held_as_cached.gltf";
		writePicture(root.dir() / kPicture);
		auto* picture = TextureHandler::loadTexture(kPicture);
		ASSERT_TRUE(picture->isValid()) << kPicture << " was not read";
		ASSERT_EQ(picture->storage, TextureStorage::Raw);

		Tree<MeshObject3D> meshes;
		MeshObject3D held;
		held.nodeName = "held";
		for (int i = 0; i < 3; ++i) {
			Vertex3D v;
			v.position = { static_cast<float>(i % 2), static_cast<float>(i / 2), 0.f };
			v.normal = { 0.f, 0.f, 1.f };
			held.mesh.vertices.edit().push_back(v);
		}
		held.mesh.indices = { 0, 1, 2 };
		held.material[DIFFUSE].path = kPicture;
		meshes.addChild(std::move(held));
		ModelCache::write(kModel, meshes, Armature{}, {}, {});

		auto* model = ModelLoader::instance()->load(kModel);
		ASSERT_NE(model, nullptr) << kModel << " was not read from its cache";
		EXPECT_EQ(AssetsManager::instance()->getAsset<Texture>(kPicture), picture) << "the path is two textures";
		EXPECT_EQ(picture->storage, TextureStorage::Raw) << "the hold read it again otherwise";
		EXPECT_FALSE(picture->flip);
		const auto& parts = (*model->getLODs())[0].meshes;
		ASSERT_EQ(parts.size(), 1u);
		const auto* slot = parts.front()->material.materialTextures.contains(DIFFUSE) ? &parts.front()->material.materialTextures.at(DIFFUSE) : nullptr;
		ASSERT_NE(slot, nullptr);
		EXPECT_EQ(slot->texture, picture) << "the slot does not draw with the texture of its path";

		const auto log = bytesOf((root.dir() / "sfe_fatal.log").string());
		EXPECT_EQ(log.find("asked for with flip"), std::string::npos) << log;
	}
}
