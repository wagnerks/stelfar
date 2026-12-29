#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/AssetsManager.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "assetsModule/modelModule/ModelRelease.h"
#include "assetsModule/modelModule/VoxelModel.h"
#include "core/FileSystem.h"
#include "multithreading/Tasks.h"

// A scene's models are loaded and put on the device side by side (ModelLoader::loadAll): each comes out as it does loaded
// alone, whatever it shares with the others and whoever else is loading it.
namespace SFE::ModelsTogetherTests {
	using namespace AssetsModule;

	// A folder of its own for the content, named afresh each time, so nothing in it is loaded or cached yet.
	class Folder {
	public:
		Folder() : mWasRoot(FileSystem::root()), mDir(std::filesystem::temp_directory_path()
			/ ("sfe_models_together_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
			Tasks::waitIdle();
			std::filesystem::create_directories(mDir);
			FileSystem::setRoot(mDir.string());
		}
		~Folder() {
			Tasks::waitIdle();
			FileSystem::setRoot(mWasRoot.string());
			std::error_code ec;
			std::filesystem::remove_all(mDir, ec);
		}
		Folder(const Folder&) = delete;
		Folder& operator=(const Folder&) = delete;

		const std::filesystem::path& dir() const { return mDir; }

	private:
		std::filesystem::path mWasRoot;
		std::filesystem::path mDir;
	};

	// An opaque picture of 8 x 8 as an uncompressed TGA, `tint` telling one from another.
	void writePicture(const std::filesystem::path& file, const int tint) {
		std::string bytes(18, '\0');
		bytes[2] = 2;     // true colour, uncompressed
		bytes[12] = 8;    // width
		bytes[14] = 8;    // height
		bytes[16] = 32;   // bits a pixel, BGRA
		bytes[17] = 0x28; // 8 bits of alpha, rows from the top
		for (int i = 0; i < 64; ++i) {
			bytes += { static_cast<char>(tint), static_cast<char>(3 * i), static_cast<char>(255 - tint), static_cast<char>(255) };
		}
		std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
	}

	constexpr int kModels = 24;
	constexpr int kPictures = 3;

	std::string nameOf(const std::string& set, const int i) { return std::format("{}_{}.obj", set, i); }

	// `kModels` models, the i-th a ball of its own size and roundness in two parts: the smallest held whole, the
	// largest with levels of detail. They share kPictures pictures between them.
	void writeModels(const std::filesystem::path& dir, const std::string& set) {
		for (int i = 0; i < kPictures; ++i) {
			writePicture(dir / std::format("{}_{}.tga", set, i), 40 + 60 * i);
		}
		for (int i = 0; i < kModels; ++i) {
			const auto name = std::format("{}_{}", set, i);
			std::ofstream(dir / (name + ".mtl")) << std::format("newmtl one\nKd 1 1 1\nmap_Kd {0}_{1}.tga\n\nnewmtl two\nKd 1 1 1\nmap_Kd {0}_{2}.tga\n",
				set, i % kPictures, (i + 1) % kPictures);
			std::ofstream out(dir / (name + ".obj"));
			out << "mtllib " << name << ".mtl\n";
			const int rings = 3 + 2 * i;
			const float radius = 0.2f + 0.1f * static_cast<float>(i);
			for (int r = 0; r <= rings; ++r) {
				for (int s = 0; s <= 2 * rings; ++s) {
					const float down = 3.14159265f * static_cast<float>(r) / static_cast<float>(rings);
					const float round = 3.14159265f * static_cast<float>(s) / static_cast<float>(rings);
					out << std::format("v {:.6f} {:.6f} {:.6f}\nvt {:.6f} {:.6f}\n", radius * std::sin(down) * std::cos(round), radius * std::cos(down),
						radius * std::sin(down) * std::sin(round), static_cast<float>(s) / static_cast<float>(2 * rings), static_cast<float>(r) / static_cast<float>(rings));
				}
			}
			for (int part = 0; part < 2; ++part) {
				out << (part ? "o lower\nusemtl two\n" : "o upper\nusemtl one\n");
				for (int r = part ? rings / 2 : 0; r < (part ? rings : rings / 2); ++r) {
					for (int s = 0; s < 2 * rings; ++s) {
						const int a = r * (2 * rings + 1) + s + 1;
						const int b = a + 2 * rings + 1;
						out << std::format("f {0}/{0} {1}/{1} {2}/{2}\nf {0}/{0} {2}/{2} {3}/{3}\n", a, b, b + 1, a + 1);
					}
				}
			}
		}
	}

	std::vector<std::string> pathsOf(const std::string& set) {
		std::vector<std::string> paths;
		for (int i = 0; i < kModels; ++i) {
			paths.push_back(nameOf(set, i));
		}
		return paths;
	}

	// What the device was given of each of a model's parts, but for where in the shared buffers it lies.
	std::vector<GpuMesh> entriesOf(Model& model) {
		std::vector<GpuMesh> entries;
		for (auto* part : (*model.getLODs())[0].meshes) {
			auto* registry = MeshVaoRegistry::instance();
			auto entry = registry->meshEntry(registry->get(&part->mesh).meshId);
			entry.firstIndex = entry.firstVertex = 0;
			entry.clusterRoot = entry.clusterRoot == GpuMesh{}.clusterRoot ? 0u : 1u;
			entry.clusterSkin = 0;
			entries.push_back(entry);
		}
		return entries;
	}

	// The picture each part is drawn with, by its file's own number.
	std::vector<std::string> picturesOf(Model& model) {
		std::vector<std::string> pictures;
		for (auto* part : (*model.getLODs())[0].meshes) {
			const auto found = part->material.materialTextures.find(DIFFUSE);
			if (found == part->material.materialTextures.end() || !found->second.texture || !found->second.texture->isValid()) {
				pictures.emplace_back("none");
				continue;
			}
			EXPECT_EQ(AssetsManager::instance()->getAsset<Texture>(found->second.path), found->second.texture) << found->second.path << " is two textures";
			const auto& path = found->second.path;
			pictures.push_back(path.substr(path.rfind('_')));
		}
		return pictures;
	}

	void expectSame(Model& together, Model& alone, const std::string& name) {
		SCOPED_TRACE(name);
		EXPECT_EQ(picturesOf(together), picturesOf(alone));
		const auto one = entriesOf(together);
		const auto other = entriesOf(alone);
		ASSERT_EQ(one.size(), other.size());
		for (size_t i = 0; i < one.size(); ++i) {
			EXPECT_GT(one[i].indexCount, 0u);
			EXPECT_EQ(one[i].lodCount, other[i].lodCount);
			EXPECT_EQ(one[i].uvMetres, other[i].uvMetres);
			EXPECT_EQ(std::memcmp(&one[i], &other[i], sizeof(GpuMesh)), 0) << "part " << i << " is not what it is loaded alone";
		}
		ASSERT_TRUE(alone.voxels());
		ASSERT_TRUE(together.voxels());
		EXPECT_EQ(together.voxels()->levels.size(), alone.voxels()->levels.size());
	}

	// Two sets alike, one loaded all together, the other a model at a time: each model the same in both.
	TEST(ModelsTogether, EachIsWhatItIsLoadedAlone) {
		const Folder folder;
		writeModels(folder.dir(), "all");
		writeModels(folder.dir(), "one");
		ModelLoader::instance()->loadAll(pathsOf("all"));
		int streamed = 0;
		for (int i = 0; i < kModels; ++i) {
			auto* together = AssetsManager::instance()->getAsset<Model>(nameOf("all", i));
			ASSERT_NE(together, nullptr) << nameOf("all", i);
			auto* alone = ModelLoader::instance()->load(nameOf("one", i));
			ASSERT_NE(alone, nullptr) << nameOf("one", i);
			expectSame(*together, *alone, nameOf("all", i));
			streamed += entriesOf(*together).front().lodCount > 1 ? 1 : 0;
		}
		EXPECT_GT(streamed, 0) << "none has levels: the test does not reach them";
		EXPECT_LT(streamed, kModels) << "all have levels: the test does not reach those without";
	}

	// Loaded without their own pictures, drawn with the small copies, then each loaded in earnest: its own are there.
	TEST(ModelsTogether, FarOnesComeWithTheCopiesAndThenTheirOwn) {
		const Folder folder;
		writeModels(folder.dir(), "far");
		const auto paths = pathsOf("far");
		loadAllReleased(paths, 4);
		for (const auto& path : paths) {
			auto* model = AssetsManager::instance()->getAsset<Model>(path);
			ASSERT_NE(model, nullptr) << path;
			EXPECT_EQ(modelAsItIs(path), model);
			for (auto* part : (*model->getLODs())[0].meshes) {
				const auto& slot = part->material.materialTextures.at(DIFFUSE);
				ASSERT_NE(slot.texture, nullptr) << path;
				EXPECT_TRUE(slot.texture->isValid()) << path;
				EXPECT_NE(slot.texture, AssetsManager::instance()->getAsset<Texture>(slot.path)) << path << " is drawn with its own";
			}
		}
		for (const auto& path : paths) {
			auto* model = ModelLoader::instance()->load(path);
			ASSERT_NE(model, nullptr);
			EXPECT_EQ(AssetsManager::instance()->getAsset<Model>(path), model) << path << " is two models";
			for (const auto& picture : picturesOf(*model)) {
				EXPECT_NE(picture, "none") << path;
			}
		}
	}

	// Many threads asking for the same models at once, all together and one by one: each path one model, whole, for all.
	TEST(ModelsTogether, AskedForByManyThreadsEachIsOne) {
		const Folder folder;
		writeModels(folder.dir(), "race");
		writeModels(folder.dir(), "calm");
		const auto paths = pathsOf("race");
		constexpr int kThreads = 6;
		std::vector<std::vector<Model*>> got(kThreads);
		{
			std::vector<std::jthread> threads;
			for (int t = 0; t < kThreads; ++t) {
				threads.emplace_back([&, t] {
					if (t % 2) {
						ModelLoader::instance()->loadAll(paths);
					}
					for (size_t i = 0; i < paths.size(); ++i) {
						got[t].push_back(ModelLoader::instance()->load(paths[(i + 5 * t) % paths.size()]));
					}
				});
			}
		}
		for (size_t i = 0; i < paths.size(); ++i) {
			auto* model = AssetsManager::instance()->getAsset<Model>(paths[i]);
			ASSERT_NE(model, nullptr) << paths[i];
			for (int t = 0; t < kThreads; ++t) {
				EXPECT_EQ(got[t][(i + paths.size() - 5 * t % paths.size()) % paths.size()], model) << paths[i] << ", thread " << t;
			}
			auto* alone = ModelLoader::instance()->load(nameOf("calm", static_cast<int>(i)));
			ASSERT_NE(alone, nullptr);
			expectSame(*model, *alone, paths[i]);
		}
	}

	// Nobody is given a texture that is not on the device yet, however many ask for it as it is being made.
	TEST(ModelsTogether, ATextureIsWholeAsSoonAsItIsSeen) {
		const Folder folder;
		constexpr int kFiles = 40;
		std::vector<std::string> paths;
		for (int i = 0; i < kFiles; ++i) {
			paths.push_back(std::format("seen_{}.tga", i));
			writePicture(folder.dir() / paths.back(), 5 * i);
		}
		std::atomic<bool> over{ false };
		std::atomic<int> half{ 0 };
		std::jthread looks([&] {
			while (!over.load()) {
				for (const auto& path : paths) {
					const auto* texture = AssetsManager::instance()->getAsset<Texture>(path);
					half.fetch_add(texture && !(texture->isValid() && texture->width == 8 && texture->assetPath == path) ? 1 : 0);
				}
			}
		});
		{
			std::vector<std::jthread> threads;
			for (int t = 0; t < 4; ++t) {
				threads.emplace_back([&] { TextureHandler::loadTextures(paths); });
			}
		}
		over = true;
		looks.join();
		EXPECT_EQ(half.load(), 0);
		for (const auto& path : paths) {
			EXPECT_NE(AssetsManager::instance()->getAsset<Texture>(path), nullptr) << path;
		}
	}

	// The key of a picture a model's voxels are kept by is of what is in the file: the same while it is the same, another
	// once it is written again, back when it is what it was, and a file not there is told from any that is.
	TEST(ModelsTogether, APictureIsKnownByWhatIsInItNow) {
		const Folder folder;
		const auto file = folder.dir() / "known.tga";
		const auto textures = VoxelTextures::files();
		const auto none = textures.key("known.tga");
		writePicture(file, 10);
		const auto first = textures.key("known.tga");
		EXPECT_NE(first, none);
		EXPECT_EQ(textures.key("known.tga"), first);
		const auto written = std::filesystem::last_write_time(file);
		writePicture(file, 90); // as many bytes
		std::filesystem::last_write_time(file, written + std::chrono::seconds(2));
		const auto second = textures.key("known.tga");
		EXPECT_NE(second, first);
		writePicture(file, 10);
		std::filesystem::last_write_time(file, written + std::chrono::seconds(4));
		EXPECT_EQ(textures.key("known.tga"), first);
		std::filesystem::remove(file);
		EXPECT_EQ(textures.key("known.tga"), none);
	}
}
