#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "EngineTestFixture.h"
#include "assetsModule/modelModule/HeightfieldCreases.h"
#include "assetsModule/modelModule/Material.h"
#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/Terrain.h"
#include "componentsModule/HeightfieldComponent.h"
#include "componentsModule/ModelComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "systemsModule/Ground.h"

// A heightfield as the engine has it (AssetsModule::heightfieldHeight, heightfieldModel): its height between samples is
// the triangle its mesh draws there, and its mesh is its heights, in chunks, each with the material it was given.
namespace SFE::EngineTests {
	namespace {
		// A tilted plane, y = 0.1 x + 0.2 z + 1, sampled `n` a side over `size` metres centred on the origin, rows along z,
		// as a heightfield holds its heights; with `bumps`, each sample up or down by as much as that, at random.
		std::vector<float> plane(const int n, const float size, const float bumps = 0.f) {
			std::vector<float> heights(static_cast<size_t>(n) * n);
			std::mt19937 random(11);
			std::uniform_real_distribution<float> bump(-bumps, bumps);
			const float step = size / static_cast<float>(n - 1);
			for (int j = 0; j < n; ++j) {
				for (int i = 0; i < n; ++i) {
					const float x = -size * 0.5f + static_cast<float>(i) * step;
					const float z = -size * 0.5f + static_cast<float>(j) * step;
					heights[static_cast<size_t>(j) * n + i] = 0.1f * x + 0.2f * z + 1.f + (bumps > 0.f ? bump(random) : 0.f);
				}
			}
			return heights;
		}

		// The height at x/z of the plane through three points, and whether x/z is inside the triangle they make.
		struct OnTriangle {
			bool inside = false;
			float height = 0.f;
		};
		OnTriangle onTriangle(const Math::Vec3& p0, const Math::Vec3& p1, const Math::Vec3& p2, const float x, const float z) {
			const float det = (p1.x - p0.x) * (p2.z - p0.z) - (p2.x - p0.x) * (p1.z - p0.z);
			if (std::fabs(det) < 1e-12f) {
				return {};
			}
			const float u = ((x - p0.x) * (p2.z - p0.z) - (p2.x - p0.x) * (z - p0.z)) / det;
			const float v = ((p1.x - p0.x) * (z - p0.z) - (x - p0.x) * (p1.z - p0.z)) / det;
			constexpr float kEdge = 1e-5f;
			return { u >= -kEdge && v >= -kEdge && u + v <= 1.f + kEdge, p0.y + u * (p1.y - p0.y) + v * (p2.y - p0.y) };
		}

		// FileSystem's root a folder of this test's own, outside every real one, for as long as it lives, then put back
		// and the folder gone: what a heightfield's mesh keeps on disk is made there. No frame runs meanwhile.
		class ScratchRoot {
		public:
			ScratchRoot() : mWasRoot(FileSystem::root()), mDir(std::filesystem::temp_directory_path()
				/ ("sfe_heightfield_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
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

		// 41 x 41 samples 2 m apart, bumpy: 40 cells a side, so 2 x 2 chunks, of 32 cells and of 8.
		constexpr int kSamples = 41;
		constexpr float kSize = 80.f;
		constexpr uint64_t kKey = 0x100;
		constexpr const char* kAsset = "builtin:heightfield tests:mesh";

		const std::shared_ptr<const std::vector<float>>& bumpyHeights() {
			static const auto heights = std::make_shared<const std::vector<float>>(plane(kSamples, kSize, 0.5f));
			return heights;
		}

		ComponentsModule::HeightfieldComponent bumpyField() {
			return { kSamples, kSize, bumpyHeights(), kKey };
		}

		SFE::Material groundMaterial() {
			SFE::Material material;
			material.roughness = 0.37f;
			material.fragmentShader = AssetsModule::kTerrainFS;
			return material;
		}
	}

	// Anywhere in a cell, on either of its triangles, a plane's heights give the plane and its slopes. With one sample
	// raised: at that sample its height; at the middle of a cell's diagonal from its +x corner to its +z one, the mean
	// of those two; on either side of that diagonal the plane through that triangle's corners. Fewer than 2 samples, or
	// fewer heights than samples squared: 0.
	TEST(Heightfield, TheHeightIsTheDrawnTriangles) {
		constexpr int kN = 9;
		constexpr float kSide = 16.f;
		auto heights = plane(kN, kSide);
		const auto planeAt = [](const float x, const float z) { return 0.1f * x + 0.2f * z + 1.f; };
		for (const auto& [x, z] : { std::pair{ 0.3f, 0.4f }, std::pair{ 1.7f, 1.6f }, std::pair{ -7.9f, 7.9f }, std::pair{ 5.f, -3.f },
			std::pair{ -2.5f, -6.2f } }) {
			float slopeX = 0.f;
			float slopeZ = 0.f;
			EXPECT_NEAR(AssetsModule::heightfieldHeight(heights, kN, kSide, x, z, &slopeX, &slopeZ), planeAt(x, z), 1e-4f) << x << ", " << z;
			EXPECT_NEAR(slopeX, 0.1f, 1e-4f) << x << ", " << z;
			EXPECT_NEAR(slopeZ, 0.2f, 1e-4f) << x << ", " << z;
		}

		// The sample at the origin (4, 4) a metre up. The cell from x 0 to 2 and z -2 to 0 has it for its +z corner.
		heights[4 * kN + 4] += 1.f;
		const auto sample = [&](const int i, const int j) {
			return Math::Vec3{ -8.f + 2.f * static_cast<float>(i), heights[static_cast<size_t>(j) * kN + i], -8.f + 2.f * static_cast<float>(j) };
		};
		EXPECT_NEAR(AssetsModule::heightfieldHeight(heights, kN, kSide, 0.f, 0.f), planeAt(0.f, 0.f) + 1.f, 1e-5f);
		const auto a = sample(4, 3);
		const auto b = sample(5, 3);
		const auto c = sample(4, 4);
		const auto d = sample(5, 4);
		EXPECT_NEAR(AssetsModule::heightfieldHeight(heights, kN, kSide, 1.f, -1.f), (b.y + c.y) * 0.5f, 1e-5f);
		EXPECT_NEAR(AssetsModule::heightfieldHeight(heights, kN, kSide, 0.5f, -1.5f), onTriangle(a, b, c, 0.5f, -1.5f).height, 1e-5f);
		EXPECT_NEAR(AssetsModule::heightfieldHeight(heights, kN, kSide, 1.5f, -0.5f), onTriangle(b, d, c, 1.5f, -0.5f).height, 1e-5f);
		EXPECT_GT(AssetsModule::heightfieldHeight(heights, kN, kSide, 1.5f, -0.5f), planeAt(1.5f, -0.5f) + 0.2f) << "the raised corner's triangle";

		float slopeX = 1.f;
		float slopeZ = 1.f;
		EXPECT_EQ(AssetsModule::heightfieldHeight(heights, 1, kSide, 0.f, 0.f, &slopeX, &slopeZ), 0.f);
		EXPECT_EQ(slopeX, 0.f);
		EXPECT_EQ(slopeZ, 0.f);
		EXPECT_EQ(AssetsModule::heightfieldHeight(std::vector<float>(5), kN, kSide, 0.f, 0.f), 0.f);
	}

	// Its mesh: square chunks of kTerrainChunkCells cells, every vertex a sample where the heights put it, texCoords its
	// x/z and texCoords1.x its height, every chunk with the material given and levels of detail of its own, kept on disk
	// by the field's key with the chunk's cells in it. The model lists the chunks from the middle out, the one round the
	// middle first, so the ground nearer the camera is drawn first. Asked again for the same asset, the same model.
	TEST(Heightfield, TheMeshIsItsHeights) {
		const ScratchRoot root;
		const auto field = bumpyField();
		const auto& heights = *field.heights;
		auto* model = AssetsModule::heightfieldModel(field, groundMaterial(), kAsset);
		ASSERT_NE(model, nullptr);
		const auto& meshes = (*model->getLODs())[0].meshes;
		ASSERT_EQ(meshes.size(), 4u);
		const float step = kSize / static_cast<float>(kSamples - 1);
		const float half = kSize * 0.5f;
		size_t vertices = 0;
		float fromMiddleBefore = -1.f;
		for (const auto* chunk : meshes) {
			ASSERT_NE(chunk, nullptr);
			ASSERT_FALSE(chunk->mesh.vertices.empty());
			EXPECT_FALSE(chunk->mesh.lodIndices.empty()) << "a chunk without levels of detail";
			EXPECT_EQ(chunk->material.roughness, 0.37f);
			EXPECT_EQ(chunk->material.fragmentShader, AssetsModule::kTerrainFS);
			for (const auto& v : chunk->mesh.vertices.read()) {
				const int i = static_cast<int>(std::lround((v.position.x + half) / step));
				const int j = static_cast<int>(std::lround((v.position.z + half) / step));
				ASSERT_TRUE(i >= 0 && i < kSamples && j >= 0 && j < kSamples) << v.position.x << ", " << v.position.z;
				EXPECT_EQ(v.position.x, -half + static_cast<float>(i) * step);
				EXPECT_EQ(v.position.z, -half + static_cast<float>(j) * step);
				EXPECT_EQ(v.position.y, heights[static_cast<size_t>(j) * kSamples + i]);
				EXPECT_EQ(v.texCoords.x, v.position.x);
				EXPECT_EQ(v.texCoords.y, v.position.z);
				EXPECT_EQ(v.texCoords1.x, v.position.y);
			}
			vertices += chunk->mesh.vertices.size();
			// Twice the chunk's middle, from its opposite corners, as the mesh orders its chunks by.
			const float x = chunk->mesh.vertices.read().front().position.x + chunk->mesh.vertices.read().back().position.x;
			const float z = chunk->mesh.vertices.read().front().position.z + chunk->mesh.vertices.read().back().position.z;
			EXPECT_GE(x * x + z * z, fromMiddleBefore) << "the chunks are not listed from the middle out";
			fromMiddleBefore = x * x + z * z;
		}
		// 33 + 9 samples a side, the row between two chunks in both.
		EXPECT_EQ(vertices, static_cast<size_t>(42 * 42));
		EXPECT_EQ(meshes.front()->mesh.vertices.read().front().position.x, -half) << "the chunk round the middle is not the first";
		EXPECT_EQ(meshes.front()->mesh.vertices.read().front().position.z, -half);
		std::error_code ec;
		EXPECT_TRUE(std::filesystem::exists(root.dir() / "cache" / "terrain_chunk_lods4_0000000000000120.bin", ec))
			<< "its levels of detail not kept by the key 0x100 ^ 32";
		EXPECT_EQ(AssetsModule::heightfieldModel(field, groundMaterial(), kAsset), model);
		EXPECT_EQ(AssetsModule::heightfieldModel({ 1, kSize, field.heights, kKey }, groundMaterial(), "builtin:heightfield tests:none"), nullptr);
	}

	// The normal the mesh gives its vertex at sample i/j of `field`, from whichever chunk holds it: the vertex drawn
	// where that sample's place moved by its shift is.
	Math::Vec3 vertexNormal(AssetsModule::Model* model, const ComponentsModule::HeightfieldComponent& field, const int i, const int j) {
		const int n = field.samples;
		const float step = field.size / static_cast<float>(n - 1);
		const float half = field.size * 0.5f;
		float x = -half + static_cast<float>(i) * step;
		float z = -half + static_cast<float>(j) * step;
		if (field.shifts && field.shifts->size() >= 3 * static_cast<size_t>(n) * n) {
			x += (*field.shifts)[3 * (static_cast<size_t>(j) * n + i)];
			z += (*field.shifts)[3 * (static_cast<size_t>(j) * n + i) + 2];
		}
		for (const auto* chunk : (*model->getLODs())[0].meshes) {
			for (const auto& v : chunk->mesh.vertices.read()) {
				if (std::fabs(v.position.x - x) < 1e-4f && std::fabs(v.position.z - z) < 1e-4f) {
					return v.normal;
				}
			}
		}
		ADD_FAILURE() << "no vertex at " << i << ", " << j;
		return {};
	}

	// Laid anew (Ground::relay), a field's mesh is what one made of its heights now would be, vertex for vertex, with the
	// triangles and levels it had, in its pieces that reach there and no others; each piece's box is round it, and each of its
	// levels is known to stray as far as it does from the ground now: the pit a coarse level fills in is told of.
	TEST(Heightfield, LaidAnewItsMeshIsItsHeights) {
		const ScratchRoot root;
		auto& registry = ECSHandler::registry();
		// Flat, so a level of it strays nowhere: 65 x 65 samples 2 m apart, 2 x 2 pieces.
		constexpr int kN = 65;
		constexpr float kAcross = 128.f;
		ComponentsModule::HeightfieldComponent field{ kN, kAcross, std::make_shared<const std::vector<float>>(kN * kN, 3.f), 0x9100 };
		auto* model = AssetsModule::heightfieldModel(field, groundMaterial(), "builtin:heightfield tests:laid anew");
		ASSERT_NE(model, nullptr);
		const auto id = registry.takeEntity();
		registry.addComponent<TransformComponent>(id, id);
		registry.addComponent<ModelComponent>(id, id)->init(model);
		registry.addComponent<ComponentsModule::HeightfieldComponent>(id, field);

		// A pit three metres deep within the first piece's cells, 7 x 7 samples from (10, 12).
		std::vector<float> pit(7 * 7, 3.f);
		for (int j = 1; j < 6; ++j) {
			for (int i = 1; i < 6; ++i) {
				pit[static_cast<size_t>(j) * 7 + i] = j == 3 && i == 3 ? 0.f : 1.5f;
			}
		}
		ASSERT_TRUE(Ground::relay(id, 10, 12, 7, 7, pit));
		step(4);
		ComponentsModule::HeightfieldComponent now{ kN, kAcross, registry.pinComponent<const ComponentsModule::HeightfieldComponent>(id)->heights, 0x9101 };
		auto* fresh = AssetsModule::heightfieldModel(now, groundMaterial(), "builtin:heightfield tests:made of them");
		ASSERT_NE(fresh, nullptr);
		const auto& pieces = (*model->getLODs())[0].meshes;
		const auto& made = (*fresh->getLODs())[0].meshes;
		ASSERT_EQ(pieces.size(), 4u);
		ASSERT_EQ(made.size(), 4u);
		int reached = 0;
		for (size_t p = 0; p < pieces.size(); ++p) {
			const auto& mesh = pieces[p]->mesh;
			const auto& like = made[p]->mesh;
			ASSERT_EQ(mesh.vertices.size(), like.vertices.size());
			for (size_t v = 0; v < mesh.vertices.size(); ++v) {
				for (int axis = 0; axis < 3; ++axis) {
					ASSERT_EQ(mesh.vertices.read()[v].position[axis], like.vertices.read()[v].position[axis]) << "piece " << p << ", vertex " << v;
					ASSERT_EQ(mesh.vertices.read()[v].normal[axis], like.vertices.read()[v].normal[axis]) << "piece " << p << ", vertex " << v;
				}
			}
			EXPECT_NEAR(pieces[p]->aabb.center.y, made[p]->aabb.center.y, 1e-5f);
			EXPECT_NEAR(pieces[p]->aabb.extents.y, made[p]->aabb.extents.y, 1e-5f);
			const bool pitted = pieces[p]->aabb.extents.y > 0.1f;
			reached += pitted ? 1 : 0;
			ASSERT_FALSE(mesh.lodErrors.empty());
			ASSERT_EQ(mesh.lodErrors.size(), mesh.lodIndices.size());
			if (pitted) {
				// A flat piece's coarsest level has a few triangles over it all: the pit's bottom is three metres under them, of the
				// 64 the piece is across.
				EXPECT_NEAR(mesh.lodErrors.back(), 3.f / 64.f, 1.f / 64.f);
			}
			else {
				EXPECT_EQ(mesh.lodErrors, like.lodErrors) << "a piece it does not reach told to stray otherwise";
			}
			for (size_t level = 1; level < mesh.lodErrors.size(); ++level) {
				EXPECT_GE(mesh.lodErrors[level], mesh.lodErrors[level - 1]);
			}
		}
		EXPECT_EQ(reached, 1);
		EXPECT_FALSE(AssetsModule::heightfieldShown(field)) << "taken to be drawn as it was made";
		EXPECT_TRUE(AssetsModule::heightfieldShown({ kN, kAcross, now.heights, field.key }));
		ECSHandler::destroyEntity(id);
		step(2);
	}

	// A pad's wall one cell wide, as the test range has them: 2 m up over 25 cm. Both its rows of vertices are shaded as
	// the wall is, slope 8; central differences gave them 4, half turned to the sky. The rows beside them are flat.
	TEST(Heightfield, AWallsVerticesHaveTheWallsSlope) {
		const ScratchRoot root;
		constexpr int kN = 41;
		constexpr float kStep = 0.25f;
		auto heights = std::make_shared<std::vector<float>>(static_cast<size_t>(kN) * kN, 0.3f);
		for (int j = 0; j < kN; ++j) {
			for (int i = 21; i < kN; ++i) {
				(*heights)[static_cast<size_t>(j) * kN + i] = 2.3f;
			}
		}
		const ComponentsModule::HeightfieldComponent field{ kN, kStep * (kN - 1), heights, 0x200 };
		auto* model = AssetsModule::heightfieldModel(field, groundMaterial(), "builtin:heightfield tests:wall");
		ASSERT_NE(model, nullptr);
		const auto wall = Math::normalize(Math::Vec3{ -8.f, 1.f, 0.f });
		for (const int j : { 5, 20, 35 }) {
			for (const int i : { 20, 21 }) {
				const auto n = vertexNormal(model, field, i, j);
				EXPECT_NEAR(n.x, wall.x, 1e-4f) << "row " << i << " of the wall, at " << j;
				EXPECT_NEAR(n.y, wall.y, 1e-4f) << "row " << i << " of the wall, at " << j;
				EXPECT_NEAR(n.z, 0.f, 1e-4f);
			}
			for (const int i : { 18, 23 }) {
				EXPECT_NEAR(vertexNormal(model, field, i, j).y, 1.f, 1e-6f) << "the flat two rows off the wall, " << i;
			}
		}
	}

	// Ground that bends, however steep -- a bowl 2 m a cell, its slope turning by 0.1 a metre, up to 4 at its rim -- keeps
	// its vertices' normals from the heights a cell either side, its smooth shading as it was.
	TEST(Heightfield, BendingGroundKeepsItsSmoothNormals) {
		const ScratchRoot root;
		constexpr int kN = 41;
		constexpr float kSizeBowl = 80.f;
		const float step = kSizeBowl / (kN - 1);
		auto heights = std::make_shared<std::vector<float>>(static_cast<size_t>(kN) * kN);
		const auto at = [&](const int i, const int j) {
			const float x = -kSizeBowl * 0.5f + static_cast<float>(i) * step;
			const float z = -kSizeBowl * 0.5f + static_cast<float>(j) * step;
			return 0.05f * x * x + 0.02f * z * z;
		};
		for (int j = 0; j < kN; ++j) {
			for (int i = 0; i < kN; ++i) {
				(*heights)[static_cast<size_t>(j) * kN + i] = at(i, j);
			}
		}
		const ComponentsModule::HeightfieldComponent field{ kN, kSizeBowl, heights, 0x300 };
		auto* model = AssetsModule::heightfieldModel(field, groundMaterial(), "builtin:heightfield tests:bowl");
		ASSERT_NE(model, nullptr);
		for (const int j : { 1, 13, 20, 39 }) {
			for (const int i : { 1, 7, 20, 33, 39 }) {
				const float dx = (at(i + 1, j) - at(i - 1, j)) / (2.f * step);
				const float dz = (at(i, j + 1) - at(i, j - 1)) / (2.f * step);
				const auto expected = Math::normalize(Math::Vec3{ -dx, 1.f, -dz });
				const auto n = vertexNormal(model, field, i, j);
				EXPECT_NEAR(n.x, expected.x, 1e-5f) << i << ", " << j;
				EXPECT_NEAR(n.y, expected.y, 1e-5f) << i << ", " << j;
				EXPECT_NEAR(n.z, expected.z, 1e-5f) << i << ", " << j;
			}
		}
	}

	// What it answers between samples is the height of the triangle its mesh draws there: the mesh splits each cell
	// along the diagonal the query does, which the colliders (TerrainCollider) and what stands on the ground go by.
	TEST(Heightfield, TheMeshIsTheHeightItAnswers) {
		const ScratchRoot root;
		const auto field = bumpyField();
		auto* model = AssetsModule::heightfieldModel(field, groundMaterial(), kAsset);
		ASSERT_NE(model, nullptr);
		const auto& meshes = (*model->getLODs())[0].meshes;
		std::mt19937 random(5);
		std::uniform_real_distribution<float> along(-kSize * 0.5f + 0.01f, kSize * 0.5f - 0.01f);
		for (int k = 0; k < 50; ++k) {
			const float x = along(random);
			const float z = along(random);
			bool found = false;
			float drawn = 0.f;
			for (const auto* chunk : meshes) {
				const auto vertices = chunk->mesh.vertices.read();
				const auto& indices = chunk->mesh.indices;
				for (size_t t = 0; t + 2 < indices.size() && !found; t += 3) {
					const auto on = onTriangle(vertices[indices[t]].position, vertices[indices[t + 1]].position, vertices[indices[t + 2]].position, x, z);
					if (on.inside) {
						found = true;
						drawn = on.height;
					}
				}
			}
			ASSERT_TRUE(found) << "no triangle of the mesh under " << x << ", " << z;
			EXPECT_NEAR(AssetsModule::heightfieldHeight(*field.heights, kSamples, kSize, x, z), drawn, 1e-4f) << x << ", " << z;
		}
	}

	// Cells given finer (HeightfieldFine) are left out of the mesh, a model of the application's drawing them, and no other;
	// the ground drawn dense near the camera is told of them (heightfieldShiftTexels), whether they are split across or not.
	TEST(Heightfield, CellsGivenFinerAreNotDrawn) {
		const ScratchRoot root;
		constexpr int kN = 41;
		auto heights = std::make_shared<std::vector<float>>(static_cast<size_t>(kN) * kN, 1.f);
		ComponentsModule::HeightfieldComponent field{ kN, 40.f, heights, 0x401 };
		const auto triangles = [](AssetsModule::Model* model) {
			size_t count = 0;
			for (const auto* chunk : (*model->getLODs())[0].meshes) {
				count += chunk->mesh.indices.size() / 3;
			}
			return count;
		};
		auto* whole = AssetsModule::heightfieldModel(field, groundMaterial(), "builtin:heightfield tests:whole");
		ASSERT_NE(whole, nullptr);
		auto fine = std::make_shared<ComponentsModule::HeightfieldFine>();
		fine->per = 2;
		fine->cells.assign(static_cast<size_t>(kN - 1) * (kN - 1), -1);
		// Two cells, one either side of the chunks' edge (kTerrainChunkCells).
		fine->cells[5 * (kN - 1) + 31] = 0;
		fine->cells[5 * (kN - 1) + 32] = 1;
		fine->heights.assign(2 * 9, 1.5f);
		auto diagonals = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(kN - 1) * (kN - 1), uint8_t{ 0 });
		(*diagonals)[5 * (kN - 1) + 32] = 1;
		field.fine = fine;
		field.diagonals = diagonals;
		field.key = 0x402;
		auto* holed = AssetsModule::heightfieldModel(field, groundMaterial(), "builtin:heightfield tests:finer");
		ASSERT_NE(holed, nullptr);
		EXPECT_EQ(triangles(holed) + 4, triangles(whole));
		for (const auto* chunk : (*holed->getLODs())[0].meshes) {
			const auto& mesh = chunk->mesh;
			for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
				const auto middle = (mesh.vertices.read()[mesh.indices[t]].position + mesh.vertices.read()[mesh.indices[t + 1]].position + mesh.vertices.read()[mesh.indices[t + 2]].position) / 3.f;
				EXPECT_FALSE(middle.x > -20.f + 31.f && middle.x < -20.f + 33.f && middle.z > -20.f + 5.f && middle.z < -20.f + 6.f) << middle.x << ", " << middle.z;
			}
		}
		const auto texels = AssetsModule::heightfieldShiftTexels(field);
		ASSERT_EQ(texels.size(), 4u * kN * kN);
		EXPECT_EQ(texels[4 * (5 * kN + 31) + 3], 2.f);
		EXPECT_EQ(texels[4 * (5 * kN + 32) + 3], 3.f);
		EXPECT_EQ(texels[4 * (5 * kN + 33) + 3], 0.f);
	}

	// A wall's top row pushed out past its foot (HeightfieldComponent::shifts), and down by 10 cm: the moved vertices
	// drawn moved, their texCoords and heights where they are drawn; the foot's vertex, now under the top, faces out and
	// down; the ground a row off unmoved, its normal its heights' as ever. Its height and slopes (what stands on it) its
	// heights' alone.
	TEST(Heightfield, ShiftedVerticesAreDrawnMovedAndAnOverhangFacesDown) {
		const ScratchRoot root;
		constexpr int kN = 41;
		constexpr float kStep = 0.25f;
		auto heights = std::make_shared<std::vector<float>>(static_cast<size_t>(kN) * kN, 2.f);
		auto shifts = std::make_shared<std::vector<float>>(3 * static_cast<size_t>(kN) * kN, 0.f);
		for (int j = 0; j < kN; ++j) {
			for (int i = 21; i < kN; ++i) {
				(*heights)[static_cast<size_t>(j) * kN + i] = 0.f;
			}
			// The top's last row, at i 20, out over the foot (i 21, 25 cm on) by 60 cm.
			(*shifts)[3 * (static_cast<size_t>(j) * kN + 20)] = 0.6f;
			(*shifts)[3 * (static_cast<size_t>(j) * kN + 20) + 1] = -0.1f;
		}
		ComponentsModule::HeightfieldComponent field{ kN, kStep * (kN - 1), heights, 0x400 };
		field.shifts = shifts;
		auto* model = AssetsModule::heightfieldModel(field, groundMaterial(), "builtin:heightfield tests:overhang");
		ASSERT_NE(model, nullptr);
		const float half = field.size * 0.5f;
		const float top = -half + 20.f * kStep + 0.6f;
		bool sawTop = false;
		for (const auto* chunk : (*model->getLODs())[0].meshes) {
			for (const auto& v : chunk->mesh.vertices.read()) {
				EXPECT_NEAR(v.texCoords.x, v.position.x, 1e-6f) << "a vertex's texCoords not where it is drawn";
				EXPECT_NEAR(v.texCoords.y, v.position.z, 1e-6f);
				EXPECT_NEAR(v.texCoords1.x, v.position.y, 1e-6f) << "its height not where it is drawn";
				if (std::fabs(v.position.x - top) < 1e-5f) {
					sawTop = true;
					EXPECT_NEAR(v.position.y, 1.9f, 1e-5f) << "the top's edge not moved down";
				}
			}
		}
		EXPECT_TRUE(sawTop);
		for (const int j : { 5, 20, 35 }) {
			const auto foot = vertexNormal(model, field, 21, j);
			EXPECT_GT(foot.x, 0.9f) << "the foot under the overhang faces out, at " << j;
			EXPECT_LT(foot.y, 0.f) << "and down";
			EXPECT_GT(vertexNormal(model, field, 20, j).x, 0.5f) << "the top's edge faces out";
			EXPECT_NEAR(vertexNormal(model, field, 17, j).y, 1.f, 1e-6f) << "the top three rows back, flat as its heights";
			EXPECT_NEAR(vertexNormal(model, field, 24, j).y, 1.f, 1e-6f) << "the ground three rows out, flat as its heights";
		}
		EXPECT_NEAR(AssetsModule::heightfieldHeight(*heights, kN, field.size, -half + 20.f * kStep + 0.1f, 0.f), 2.f - 0.4f * 2.f, 1e-4f)
			<< "its height between samples is its heights' triangle, unmoved";
	}

	// The drawn height of `model` at x/z: the triangle of its full detail under it; NaN if none is.
	float drawnHeight(AssetsModule::Model* model, const float x, const float z) {
		for (const auto* chunk : (*model->getLODs())[0].meshes) {
			const auto vertices = chunk->mesh.vertices.read();
			const auto& indices = chunk->mesh.indices;
			for (size_t t = 0; t + 2 < indices.size(); t += 3) {
				const auto on = onTriangle(vertices[indices[t]].position, vertices[indices[t + 1]].position, vertices[indices[t + 2]].position, x, z);
				if (on.inside) {
					return on.height;
				}
			}
		}
		return std::nanf("");
	}

	// How far, at the most, `model` is drawn off `ground` over the field's middle (a cell in from its edges), at points
	// 3 cm apart; and whether every triangle of it faces up (none turned over on the ground).
	struct Drawn {
		float most = 0.f;
		float mean = 0.f;
		bool up = true;
	};
	template <class Ground>
	Drawn drawnOff(AssetsModule::Model* model, const ComponentsModule::HeightfieldComponent& field, const Ground& ground) {
		Drawn drawn;
		const float half = field.size * 0.5f;
		const float step = field.size / static_cast<float>(field.samples - 1);
		int points = 0;
		for (float z = -half + step; z <= half - step; z += 0.03f) {
			for (float x = -half + step; x <= half - step; x += 0.03f) {
				const float y = drawnHeight(model, x, z);
				drawn.most = std::isnan(y) ? 1e9f : (std::max)(drawn.most, std::fabs(y - ground(x, z)));
				drawn.mean += std::isnan(y) ? 1e9f : std::fabs(y - ground(x, z));
				++points;
			}
		}
		drawn.mean /= static_cast<float>((std::max)(points, 1));
		for (const auto* chunk : (*model->getLODs())[0].meshes) {
			const auto vertices = chunk->mesh.vertices.read();
			const auto& indices = chunk->mesh.indices;
			for (size_t t = 0; t + 2 < indices.size(); t += 3) {
				const auto& p0 = vertices[indices[t]].position;
				const auto& p1 = vertices[indices[t + 1]].position;
				const auto& p2 = vertices[indices[t + 2]].position;
				drawn.up = drawn.up && Math::cross(p1 - p0, p2 - p0).y > 0.f;
			}
		}
		return drawn;
	}

	// The field of `ground` sampled kN x kN, a quarter metre apart, its creases found (heightfieldCreases) if `creased`.
	template <class Ground>
	ComponentsModule::HeightfieldComponent creasedField(const Ground& ground, const bool creased, const uint64_t key) {
		constexpr int kN = 41;
		constexpr float kStep = 0.25f;
		const float half = kStep * (kN - 1) * 0.5f;
		auto heights = std::make_shared<std::vector<float>>(static_cast<size_t>(kN) * kN);
		for (int j = 0; j < kN; ++j) {
			for (int i = 0; i < kN; ++i) {
				(*heights)[static_cast<size_t>(j) * kN + i] = ground(-half + static_cast<float>(i) * kStep, -half + static_cast<float>(j) * kStep);
			}
		}
		ComponentsModule::HeightfieldComponent field{ kN, kStep * (kN - 1), heights, key };
		if (creased) {
			auto creases = AssetsModule::heightfieldCreases(*heights, kN, field.size, ground);
			if (!creases.shifts.empty()) {
				field.shifts = std::make_shared<std::vector<float>>(std::move(creases.shifts));
				field.diagonals = std::make_shared<std::vector<uint8_t>>(std::move(creases.diagonals));
			}
		}
		return field;
	}

	// Flat ground breaking into a slope of 1 in 1 along a line slantwise over the grid, at five angles to it, as a cut
	// bank's top or a road's edge does. On the grid alone the line is drawn in steps a cell long, the ground off by up
	// to some centimetres either side of it; with its creases found, its vertices on the line and its cells split along
	// it, the ground is drawn as it is to under a centimetre, and no triangle is turned over.
	TEST(Heightfield, ACreaseSlantwiseIsDrawnAlongItsLine) {
		const ScratchRoot root;
		uint64_t key = 0x500;
		for (const float degrees : { 9.f, 27.f, 45.f, 61.f, 80.f }) {
			const float a = degrees * 3.14159265f / 180.f;
			const auto ground = [a](const float x, const float z) { return (std::max)(0.f, x * std::cos(a) + z * std::sin(a) - 0.07f); };
			const auto plain = creasedField(ground, false, ++key);
			const auto creased = creasedField(ground, true, ++key);
			ASSERT_NE(creased.shifts, nullptr) << "no crease found at " << degrees << " degrees";
			auto* plainModel = AssetsModule::heightfieldModel(plain, groundMaterial(), "builtin:heightfield tests:crease plain " + std::to_string(key));
			auto* creasedModel = AssetsModule::heightfieldModel(creased, groundMaterial(), "builtin:heightfield tests:crease " + std::to_string(key));
			ASSERT_NE(plainModel, nullptr);
			ASSERT_NE(creasedModel, nullptr);
			const auto before = drawnOff(plainModel, plain, ground);
			const auto after = drawnOff(creasedModel, creased, ground);
			std::printf("a crease at %.0f degrees: drawn off the ground by %.1f cm on the grid, %.2f cm along its line\n", degrees,
				100.f * before.most, 100.f * after.most);
			EXPECT_LT(after.most, 0.01f) << degrees << " degrees";
			EXPECT_LT(after.most, 0.3f * before.most) << degrees << " degrees";
			EXPECT_TRUE(after.up) << "a triangle turned over at " << degrees << " degrees";
		}
	}

	// A wall a metre high over 25 cm (a pad's, a bridge end's), slantwise over the grid: its top and its foot a cell
	// apart, each with vertices put on it; drawn far nearer the ground than on the grid, none turned over.
	TEST(Heightfield, AWallSlantwiseLosesItsSteps) {
		const ScratchRoot root;
		uint64_t key = 0x600;
		for (const float degrees : { 17.f, 38.f }) {
			const float a = degrees * 3.14159265f / 180.f;
			const auto ground = [a](const float x, const float z) { return std::clamp((x * std::cos(a) + z * std::sin(a) - 0.11f) * 4.f, 0.f, 1.f); };
			const auto plain = creasedField(ground, false, ++key);
			const auto creased = creasedField(ground, true, ++key);
			auto* plainModel = AssetsModule::heightfieldModel(plain, groundMaterial(), "builtin:heightfield tests:wall plain " + std::to_string(key));
			auto* creasedModel = AssetsModule::heightfieldModel(creased, groundMaterial(), "builtin:heightfield tests:wall " + std::to_string(key));
			ASSERT_NE(plainModel, nullptr);
			ASSERT_NE(creasedModel, nullptr);
			const auto before = drawnOff(plainModel, plain, ground);
			const auto after = drawnOff(creasedModel, creased, ground);
			std::printf("a wall at %.0f degrees: drawn off the ground by %.1f cm on the grid, %.1f cm along its lines\n", degrees,
				100.f * before.most, 100.f * after.most);
			EXPECT_LT(after.most, 0.5f * before.most) << degrees << " degrees";
			EXPECT_TRUE(after.up) << "a triangle turned over at " << degrees << " degrees";
		}
	}

	// A pad 2 m high, its walls rising within a cell along the grid's rows and columns, as the test range's are: on the
	// grid they are drawn as they are but at its corners; with its creases found, nowhere worse -- a wall's top and its
	// foot within one cell, a sample put on one of them drew the other in teeth at the wall's ends -- and no triangle
	// turned over.
	TEST(Heightfield, APadAlongTheGridIsDrawnNoWorse) {
		const ScratchRoot root;
		// Its wall over a cell; and a step of half a metre over 3 cm, within a cell, off its samples (the test range's
		// small pads): two creases a hand apart, whose sides' lines never meet.
		const auto pad = [](const float x, const float z) {
			const float inside = (std::min)({ x + 2.f, 1.5f - x, z + 1.75f, 2.25f - z });
			return 2.f * std::clamp(inside / 0.25f + 1.f, 0.f, 1.f);
		};
		const auto step = [](const float x, const float z) {
			const float inside = (std::min)({ x + 2.115f, 1.385f - x, z + 1.865f, 2.135f - z });
			return 0.3f + 0.5f * std::clamp(inside / 0.03f + 1.f, 0.f, 1.f);
		};
		// The same step with its top 5.5 cm off the samples above it, within their reach (as at the test range's pads):
		// those along it are moved alike or not at all.
		const auto near = [](const float x, const float z) {
			const float inside = (std::min)({ x + 2.055f, 1.555f - x, z + 1.805f, 2.055f - z });
			return 0.3f + 0.5f * std::clamp(inside / 0.03f + 1.f, 0.f, 1.f);
		};
		// The test range's pads: 4 m square, half a metre over the ground round, their walls 8 cm wide (a smoothstep, round
		// at the foot of a corner); one pair of sides on the grid's samples, the other 6 cm past them. Put on by its samples
		// one by one, its walls' tops were drawn with a notch at each end, and with every other sample on them.
		const auto range = [](const float x, const float z) {
			const float pastU = std::fabs(x) - 2.f;
			const float pastV = std::fabs(z - 0.06f) - 2.f;
			const float edge = std::hypot((std::max)(pastU, 0.f), (std::max)(pastV, 0.f)) + (std::min)((std::max)(pastU, pastV), 0.f);
			const float e = std::clamp(edge / 0.08f, 0.f, 1.f);
			return 0.8f - 0.5f * e * e * (3.f - 2.f * e);
		};
		uint64_t key = 0x700;
		for (const auto& ground : { std::function<float(float, float)>(pad), std::function<float(float, float)>(step),
				 std::function<float(float, float)>(near), std::function<float(float, float)>(range) }) {
			const auto plain = creasedField(ground, false, ++key);
			const auto creased = creasedField(ground, true, ++key);
			auto* plainModel = AssetsModule::heightfieldModel(plain, groundMaterial(), "builtin:heightfield tests:pad plain " + std::to_string(key));
			auto* creasedModel = AssetsModule::heightfieldModel(creased, groundMaterial(), "builtin:heightfield tests:pad " + std::to_string(key));
			ASSERT_NE(plainModel, nullptr);
			ASSERT_NE(creasedModel, nullptr);
			const auto before = drawnOff(plainModel, plain, ground);
			const auto after = drawnOff(creasedModel, creased, ground);
			std::printf("a pad along the grid: drawn off the ground by %.1f cm (%.2f on the mean) on the grid, %.1f cm (%.2f) with its creases\n",
				100.f * before.most, 100.f * before.mean, 100.f * after.most, 100.f * after.mean);
			EXPECT_LE(after.most, before.most + 1e-3f);
			EXPECT_LE(after.mean, before.mean + 1e-4f);
			EXPECT_TRUE(after.up);
			// Along the middle of each wall the ground is the same from sample to sample, and so are their moves: a wall's
			// top drawn straight, not every other sample on it (teeth).
			if (creased.shifts) {
				const auto& shifts = *creased.shifts;
				const int n = creased.samples;
				const float half = 0.5f * creased.size;
				const float step = creased.size / static_cast<float>(n - 1);
				const auto alike = [&](const int i0, const int j0, const int i1, const int j1) {
					for (int c = 0; c < 3; ++c) {
						if (std::fabs(shifts[3 * (static_cast<size_t>(j0) * n + i0) + c] - shifts[3 * (static_cast<size_t>(j1) * n + i1) + c]) > 1e-4f) {
							return false;
						}
					}
					return true;
				};
				int unlike = 0;
				for (int j = 0; j < n; ++j) {
					for (int i = 0; i + 1 < n; ++i) {
						const float x = -half + static_cast<float>(i) * step;
						unlike += (x >= -1.f && x < 0.5f && !alike(i, j, i + 1, j)) ? 1 : 0;
					}
				}
				for (int i = 0; i < n; ++i) {
					for (int j = 0; j + 1 < n; ++j) {
						const float z = -half + static_cast<float>(j) * step;
						unlike += (z >= -0.75f && z < 1.25f && !alike(i, j, i, j + 1)) ? 1 : 0;
					}
				}
				EXPECT_EQ(unlike, 0) << "samples along a wall moved unlike their neighbours";
			}
		}
	}

	// Ground that bends however steeply but nowhere breaks -- a bowl, a gentle hill -- has no creases: nothing moved.
	TEST(Heightfield, BendingGroundHasNoCreases) {
		const auto bowl = [](const float x, const float z) { return 0.4f * x * x + 0.15f * z * z; };
		const auto hill = [](const float x, const float z) { return 0.8f * std::sin(0.6f * x) * std::cos(0.4f * z); };
		for (const auto& ground : { std::function<float(float, float)>(bowl), std::function<float(float, float)>(hill) }) {
			constexpr int kN = 41;
			constexpr float kStep = 0.25f;
			const float half = kStep * (kN - 1) * 0.5f;
			std::vector<float> heights(static_cast<size_t>(kN) * kN);
			for (int j = 0; j < kN; ++j) {
				for (int i = 0; i < kN; ++i) {
					heights[static_cast<size_t>(j) * kN + i] = ground(-half + static_cast<float>(i) * kStep, -half + static_cast<float>(j) * kStep);
				}
			}
			const auto creases = AssetsModule::heightfieldCreases(heights, kN, kStep * (kN - 1), ground);
			EXPECT_EQ(creases.moved, 0u);
			EXPECT_TRUE(creases.shifts.empty());
		}
	}

	TEST(Heightfield, AskedWhereNoPointIsItAnswersAsWithNoHeights) {
		// A coordinate that is not a number (something gone wrong upstream: a beard's strand once) reads no heights at all,
		// never past them.
		const std::vector<float> heights(16, 2.f);
		float slopeX = 1.f, slopeZ = 1.f;
		EXPECT_EQ(AssetsModule::heightfieldHeight(heights, 4, 10.f, std::nanf(""), 0.f, &slopeX, &slopeZ), 0.f);
		EXPECT_EQ(slopeX, 0.f);
		EXPECT_EQ(slopeZ, 0.f);
		EXPECT_EQ(AssetsModule::heightfieldHeight(heights, 4, 10.f, 0.f, std::numeric_limits<float>::infinity()), 0.f);
		EXPECT_FLOAT_EQ(AssetsModule::heightfieldHeight(heights, 4, 10.f, 1.f, 1.f), 2.f);
	}
}
