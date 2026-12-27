#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <thread>

#include <gtest/gtest.h>

#include "assetsModule/TextureHandler.h"
#include "assetsModule/TextureStreaming.h"
#include "assetsModule/modelModule/ModelRelease.h"
#include "core/FileSystem.h"
#include "multithreading/Tasks.h"

// How a texture read from a file is held on the device, by what reads it (TextureStorage, a far copy), and what a pass
// drawing copies of its own materials tells of them (TextureStreaming::Copies): the engine on the None backend, its
// textures counted as TextureStreaming counts them.
namespace SFE::EngineTests {
	using namespace AssetsModule;

	namespace {
		// FileSystem's root a folder of this test's own while it lives: the picture and its caches are made there.
		class PictureRoot {
		public:
			PictureRoot() : mWasRoot(FileSystem::root()), mDir(std::filesystem::temp_directory_path()
				/ ("sfe_texture_kinds_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
				Tasks::waitIdle();
				std::filesystem::create_directories(mDir);
				FileSystem::setRoot(mDir.string());
			}
			~PictureRoot() {
				Tasks::waitIdle();
				FileSystem::setRoot(mWasRoot.string());
				std::error_code ec;
				std::filesystem::remove_all(mDir, ec);
			}
			PictureRoot(const PictureRoot&) = delete;
			PictureRoot& operator=(const PictureRoot&) = delete;

			// A `width` x `height` (`width` x `width` without it) opaque colour picture, an uncompressed TGA (rows from
			// the top), at `path` under the root.
			void picture(const std::string& path, const int width, int height = 0) const {
				if (height == 0) {
					height = width;
				}
				const auto file = mDir / path;
				std::filesystem::create_directories(file.parent_path());
				std::string bytes(18, '\0');
				bytes[2] = 2; // true colour, uncompressed
				bytes[12] = static_cast<char>(width & 0xff);
				bytes[13] = static_cast<char>(width >> 8);
				bytes[14] = static_cast<char>(height & 0xff);
				bytes[15] = static_cast<char>(height >> 8);
				bytes[16] = 32;   // BGRA
				bytes[17] = 0x28; // 8 bits of alpha, rows from the top
				bytes.reserve(bytes.size() + static_cast<size_t>(width) * height * 4);
				for (int y = 0; y < height; ++y) {
					for (int x = 0; x < width; ++x) {
						bytes += { static_cast<char>(x * 255 / width), static_cast<char>(y * 255 / height), static_cast<char>((x ^ y) & 0xff), static_cast<char>(255) };
					}
				}
				std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
			}

		private:
			std::filesystem::path mWasRoot;
			std::filesystem::path mDir;
		};

		// How the device holds the texture read from `path` (or its far copy's name, `path@most`).
		std::optional<TextureStreaming::Row> rowOf(const std::string& path) {
			for (auto& row : TextureStreaming::rows()) {
				if (row.path == path) {
					return row;
				}
			}
			return std::nullopt;
		}

		// The pixels a metre covers a metre away on a screen 1080 lines high, 60 degrees from top to bottom.
		constexpr float kPixelsPerMetre = 935.3f;
		constexpr float kEye[3] = { 0.f, 0.f, 0.f };

		// The first level the last plan asks of the texture at `path` once it is `want`: plans are made on a worker every
		// Params Textures/plan seconds, from what was measured and told; up to five seconds of frames' measures.
		uint32_t askedOnce(const std::string& path, const uint32_t want) {
			uint32_t asked = UINT32_MAX;
			for (int frame = 0; frame < 500; ++frame) {
				TextureStreaming::measure(kEye, kPixelsPerMetre);
				if (const auto row = rowOf(path)) {
					asked = row->wanted;
					if (asked == want) {
						break;
					}
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			return asked;
		}
	}

	// TextureStorage: a picture read Compressed is block compressed and whole, every level of it on the device and none
	// streamed (a pass's atlas); one read Streamed (a model's material texture) is made with its tail alone, the levels no
	// larger than Params Textures/tail texels (128), and streamed from there.
	TEST(TextureStreaming, ACompressedPictureIsWholeAStreamedOneHoldsItsTail) {
		const PictureRoot root;
		root.picture("textures/whole.tga", 512);
		root.picture("textures/streamed.tga", 512);

		auto* whole = TextureHandler::loadTexture("textures/whole.tga", false, TextureStorage::Compressed);
		auto* streamed = TextureHandler::loadTexture("textures/streamed.tga", false, TextureStorage::Streamed);
		ASSERT_TRUE(whole->isValid());
		ASSERT_TRUE(streamed->isValid());
		EXPECT_EQ(whole->format, Render::TextureFormat::BC7_UNORM);
		EXPECT_EQ(streamed->format, Render::TextureFormat::BC7_UNORM);

		const auto wholeRow = rowOf("textures/whole.tga");
		const auto streamedRow = rowOf("textures/streamed.tga");
		ASSERT_TRUE(wholeRow && streamedRow);
		EXPECT_EQ(wholeRow->kind, TextureStreaming::Kind::Whole);
		EXPECT_FALSE(wholeRow->streamed);
		EXPECT_EQ(wholeRow->first, 0u);
		EXPECT_EQ(wholeRow->levels, 10u);
		EXPECT_EQ(wholeRow->bytes, wholeRow->wholeBytes);
		EXPECT_EQ(streamedRow->kind, TextureStreaming::Kind::Model);
		EXPECT_TRUE(streamedRow->streamed);
		EXPECT_EQ(streamedRow->first, 2u) << "512 texels' tail starts at 128, two levels down";
		EXPECT_LT(streamedRow->bytes, streamedRow->wholeBytes / 8);
	}

	// A far copy of a model's texture (distantTexture, what a model let go of is drawn with) has the levels no larger than
	// `most` for its chain and streams within them as a model's texture does: made with its tail, its finer levels read
	// from its own cache as they are asked for.
	TEST(TextureStreaming, AFarCopyStreamsItsLevelsUpToItsMost) {
		const PictureRoot root;
		root.picture("textures/far.tga", 512);

		auto* copy = distantTexture("textures/far.tga", 256);
		ASSERT_TRUE(copy->isValid());
		const auto row = rowOf("textures/far.tga@256");
		ASSERT_TRUE(row);
		EXPECT_EQ(row->kind, TextureStreaming::Kind::Distant);
		EXPECT_EQ(row->width, 256u);
		EXPECT_EQ(row->levels, 9u);
		EXPECT_TRUE(row->streamed);
		EXPECT_EQ(row->first, 1u) << "256 texels' tail starts at 128, a level down";
		EXPECT_EQ(distantTexture("textures/far.tga", 256), copy) << "one copy a path and size";
	}

	// A picture whose sides are not whole 4x4 blocks is drawn down to the nearest that are, and kept in blocks as any other;
	// so its far copy is, from its first level no wider or higher than its most. A small one keeps its pixels as they are.
	TEST(TextureStreaming, APictureNotWholeBlocksIsFittedToThem) {
		const PictureRoot root;
		root.picture("textures/narrow.tga", 98, 555);
		root.picture("textures/small.tga", 30, 555);

		ASSERT_TRUE(distantTexture("textures/narrow.tga", 256)->isValid());
		const auto row = rowOf("textures/narrow.tga@256");
		ASSERT_TRUE(row) << "made from the picture, not the default texture";
		EXPECT_EQ(row->kind, TextureStreaming::Kind::Distant);
		EXPECT_EQ(row->format, SFE::Render::TextureFormat::BC7_UNORM);
		EXPECT_EQ(row->width, 24u) << "96 halved twice";
		EXPECT_EQ(row->height, 138u) << "552 halved to 276, still over 256, then 138";

		ASSERT_TRUE(distantTexture("textures/small.tga", 256)->isValid());
		const auto small = rowOf("textures/small.tga@256");
		ASSERT_TRUE(small);
		EXPECT_EQ(small->format, SFE::Render::TextureFormat::RGBA8);
		EXPECT_EQ(small->width, 7u);
		EXPECT_FALSE(small->streamed) << "not in the cache: held whole";
	}

	// TextureStreaming::Copies: a pass drawing copies of materials by itself, holding them measured, tells the nearest of
	// each, and its textures are asked for as a scene's copy there would ask (copyNeed); told nothing of, a material asks
	// for its tail; one held by anything unmeasured as well holds its textures whole. Told once every Params
	// Textures/measure every frames (due).
	TEST(TextureStreaming, APassCopiesAskAsTheScenesDo) {
		const PictureRoot root;
		root.picture("textures/copied.tga", 512);
		auto* texture = TextureHandler::loadTexture("textures/copied.tga", false, TextureStorage::Streamed);
		ASSERT_TRUE(texture->isValid());
		ASSERT_EQ(rowOf("textures/copied.tga")->first, 2u);

		// A material index of this test's own, far past any a scene of the other tests holds.
		constexpr uint32_t kMaterial = 50000;
		TextureStreaming::material(kMaterial, { { texture->texture.id, 1.f, 0.f } });
		TextureStreaming::materialHeld(kMaterial, 1, 1);

		TextureStreaming::Copies copies;
		TextureStreaming::measure(kEye, kPixelsPerMetre);
		EXPECT_TRUE(copies.due()) << "never told: due at once";
		// Half a metre off, a UV unit a metre: 1870 texels across asked, more than the whole 512.
		copies.tell({ { kMaterial, 1.f, 1.f, 0.5f, 0.5f } });
		EXPECT_FALSE(copies.due());
		EXPECT_EQ(askedOnce("textures/copied.tga", 0u), 0u) << "a near copy asks for the whole chain";

		// Twenty metres off: 47 texels, under the tail's 128.
		copies.tell({ { kMaterial, 1.f, 1.f, 20.f, -1.f } });
		EXPECT_EQ(askedOnce("textures/copied.tga", 2u), 2u) << "a far copy asks for no more than the tail";

		copies.tell({});
		EXPECT_EQ(askedOnce("textures/copied.tga", 2u), 2u) << "a copy told of no more asks for nothing";

		// Held once more by something that tells nothing of its copies: whole.
		TextureStreaming::materialHeld(kMaterial, 2, 1);
		EXPECT_EQ(askedOnce("textures/copied.tga", 0u), 0u) << "held unmeasured, it is held whole";
		EXPECT_TRUE(rowOf("textures/copied.tga")->pinned);

		TextureStreaming::materialHeld(kMaterial, 0, 0);
	}
}
