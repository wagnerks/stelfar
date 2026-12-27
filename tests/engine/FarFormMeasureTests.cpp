#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/modelModule/VertexStreams.h"
#include "FarFormMeasure.h"
#include "ShapeContent.h"
#include "assetsModule/modelModule/ClusterMesh.h"
#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "renderModule/ImpostorRule.h"

// What a far form strays by, measured the one way for every form (PictureMeasure): pictures alike stray by nothing; an
// edge moved strays by as much, whatever the share, no less than half of it where the squares' grid parts it and never
// more; a speck by its size; faint noise by less than a texel; the colour as the cover; and the most of several pictures
// is the most of each.
namespace SFE::PictureMeasureTests {
	using namespace Render::PictureMeasure;
	constexpr uint32_t kSide = 256;

	struct Picture {
		std::vector<float> texels = std::vector<float>(size_t{ kSide } * kSide * 4, 0.f);
		float& at(const uint32_t x, const uint32_t y, const uint32_t channel) { return texels[(size_t{ y } * kSide + x) * 4 + channel]; }
	};

	float strays(const Picture& p, const float share = 0.25f) {
		std::array<float, kScales> most{};
		gather(p.texels, kSide, most);
		return straysBy(most, 1.f, share);
	}

	TEST(PictureMeasure, PicturesAlikeStrayByNothing) {
		EXPECT_EQ(strays(Picture{}), 0.f);
	}

	TEST(PictureMeasure, AnEdgeMovedStraysByAsMuch) {
		for (const float share : { 0.1f, 0.25f, 0.5f }) {
			for (const uint32_t moved : { 1u, 2u, 3u, 5u, 8u, 13u, 32u }) {
				for (uint32_t from = 60; from < 100; from += 3) {
					Picture p;
					for (uint32_t y = 0; y < kSide; ++y) {
						for (uint32_t x = from; x < from + moved; ++x) {
							p.at(x, y, 0) = 1.f;
						}
					}
					const float s = strays(p, share);
					EXPECT_GE(s, 0.5f * static_cast<float>(moved) - 1e-4f) << moved << " from " << from << ", share " << share;
					EXPECT_LE(s, static_cast<float>(moved) + 1e-4f) << moved << " from " << from << ", share " << share;
				}
			}
		}
	}

	TEST(PictureMeasure, ASpeckStraysByItsSize) {
		for (const uint32_t size : { 1u, 2u, 4u, 8u }) {
			Picture p;
			for (uint32_t y = 64; y < 64 + size; ++y) {
				for (uint32_t x = 32; x < 32 + size; ++x) {
					p.at(x, y, 2) = -0.8f;
				}
			}
			EXPECT_NEAR(strays(p), 0.8f * static_cast<float>(size), 1e-4f) << size;
		}
	}

	TEST(PictureMeasure, FaintNoiseStraysByLessThanATexel) {
		std::mt19937 rng(5);
		std::uniform_real_distribution<float> noise(-0.2f, 0.2f);
		Picture p;
		for (float& t : p.texels) {
			t = noise(rng);
		}
		EXPECT_LE(strays(p), 0.2f + 1e-5f);
	}

	TEST(PictureMeasure, SeveralPicturesGatherTheirMost) {
		Picture a;
		Picture b;
		a.at(3, 3, 1) = 0.6f;
		for (uint32_t y = 0; y < 4; ++y) {
			for (uint32_t x = 0; x < 4; ++x) {
				b.at(100 + x, 100 + y, 3) = 1.f;
			}
		}
		std::array<float, kScales> both{};
		gather(a.texels, kSide, both);
		gather(b.texels, kSide, both);
		std::array<float, kScales> one{};
		gather(b.texels, kSide, one);
		EXPECT_EQ(straysBy(both, 1.f, 0.25f), straysBy(one, 1.f, 0.25f));
		EXPECT_FLOAT_EQ(straysBy(both, 0.5f, 0.25f), 2.f) << "a texel half as wide strays half as far";
	}
}

// An impostor measured against its triangles on the CPU (FarFormMeasure::impostor), drawn by impostor.fs's own code: from
// its frames' own ways it draws what the triangles do -- what the measure finds between them is the frames' parallax, not
// the draw's --; from the ways the engine measures it from (sfeImpostorTestPlace) a box, a sheet at a slant and a crown of
// cut-out leaves stray by a texel of their frames or so and up to three, by no more than a quarter of their radius, and
// the crown by less over its upper half, whose frames lie closer, than over the sphere.
namespace SFE::ImpostorMeasureTests {
	using namespace ShapeContent;
	using namespace Render::ImpostorRule;

	TEST(ImpostorMeasure, FromItsFramesWaysItDrawsWhatTheTrianglesDo) {
		for (const auto& content : { boxContent(), sheetContent() }) {
			const auto m = FarFormMeasure::impostor(content->voxelParts(), content->textures(), false, true);
			ASSERT_GT(m.radius, 0.f) << content->name;
			EXPECT_LE(m.strays, 0.05f * m.texel) << content->name;
			std::printf("%s from its frames' ways: strays %.4f of a texel of %.4f\n", content->name.c_str(), m.strays / m.texel, m.texel);
		}
	}

	TEST(ImpostorMeasure, BetweenItsFramesItStraysByTheirParallax) {
		struct Case {
			std::unique_ptr<ShapeContent::Content> content;
			bool hemi;
		};
		std::vector<Case> cases;
		cases.push_back({ boxContent(), false });
		cases.push_back({ sheetContent(), false });
		cases.push_back({ leavesContent(), false });
		cases.push_back({ leavesContent(), true });
		std::vector<float> strays;
		for (const auto& c : cases) {
			const auto m = FarFormMeasure::impostor(c.content->voxelParts(), c.content->textures(), c.hemi);
			ASSERT_GT(m.radius, 0.f) << c.content->name;
			const float texel = sfeImpostorTexelError(m.radius, 0u);
			strays.push_back(m.strays);
			EXPECT_GT(m.strays, 0.5f * texel) << c.content->name << (c.hemi ? ", hemi" : "");
			EXPECT_LE(m.strays, 0.25f * m.radius) << c.content->name << (c.hemi ? ", hemi" : "");
			std::printf("%s%s: strays %.4f of its radius, %.2f texels of its finest frames\n", c.content->name.c_str(),
				c.hemi ? ", hemi" : "", m.strays / m.radius, m.strays / texel);
		}
		EXPECT_LT(strays[3], strays[2]) << "a crown's frames over its upper half lie closer";
	}

	// The models named in a list (model files or folders of them separated by ';', from the environment variable `name`).
	std::vector<std::filesystem::path> listed(const char* name) {
		std::string all;
#ifdef _WIN32
		char* list = nullptr;
		size_t length = 0;
		if (_dupenv_s(&list, &length, name) == 0 && list) {
			all = list;
			std::free(list);
		}
#else
		const char* list = std::getenv(name);
		all = list ? list : "";
#endif
		std::vector<std::filesystem::path> files;
		for (size_t from = 0; from <= all.size();) {
			const size_t to = (std::min)(all.find(';', from), all.size());
			const std::filesystem::path path = all.substr(from, to - from);
			from = to + 1;
			if (path.empty()) {
				continue;
			}
			if (std::filesystem::is_directory(path)) {
				for (const auto& entry : std::filesystem::recursive_directory_iterator(path)) {
					const auto ext = entry.path().extension().string();
					if (ext == ".gltf" || ext == ".glb" || ext == ".fbx") {
						files.push_back(entry.path());
					}
				}
			}
			else {
				files.push_back(path);
			}
		}
		std::sort(files.begin(), files.end());
		return files;
	}

	// Not a check but a measure, run only when asked: SFE_FAR_FORM_MODELS, model files or folders of them separated by
	// ';', each its far forms measured against its triangles -- its impostor over the whole sphere and the upper half, in
	// texels of its finest frames as the command `impostors` counts the GPU's measure (a shape told there by its radius and
	// its coarsest triangles), and the first level of its voxels a copy is drawn at by itself, made as the loader makes it,
	// over its edge.
	TEST(FarFormReport, Models) {
		const auto files = listed("SFE_FAR_FORM_MODELS");
		if (files.empty()) {
			GTEST_SKIP() << "SFE_FAR_FORM_MODELS names no models";
		}
		std::printf("%-44s %8s %8s %8s %8s %8s %8s %8s\n", "model", "tris", "coarsest", "radius", "full", "hemi", "voxels", "ms");
		std::vector<float> fulls;
		std::vector<float> hemis;
		std::vector<float> voxels;
		for (const auto& file : files) {
			auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
			if (!model || model->getLODs()->empty()) {
				std::printf("%-44s did not read\n", file.filename().string().c_str());
				continue;
			}
			std::vector<VoxelPart> parts;
			VoxelModelOptions options;
			size_t triangles = 0;
			for (auto* part : model->getLODs()->front().meshes) {
				parts.push_back({ &part->mesh, &part->material });
				const auto& mesh = part->mesh;
				triangles += mesh.indices.size() / 3;
				const size_t indices = mesh.clusters && *mesh.clusters ? static_cast<size_t>(mesh.clusters->stats.rootTriangles) * 3
					: !mesh.lodIndices.empty() ? mesh.lodIndices.back().size() : mesh.indices.size();
				options.triangles += static_cast<uint32_t>(indices / 3);
			}
			const auto textures = VoxelTextures::files();
			const auto start = std::chrono::steady_clock::now();
			const auto full = FarFormMeasure::impostor(parts, textures, false);
			const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
			const auto hemi = FarFormMeasure::impostor(parts, textures, true);
			if (!(full.radius > 0.f)) {
				std::printf("%-44s no triangles\n", file.filename().string().c_str());
				continue;
			}
			const float texel = sfeImpostorTexelError(full.radius, 0u);
			const float byFull = full.strays / texel;
			const float byHemi = hemi.strays / texel;
			const VoxelModel made = buildVoxelModel(parts, textures, options);
			float byEdge = 0.f;
			if (made.alone < made.levels.size()) {
				byEdge = FarFormMeasure::voxelLevel(made, made.alone, parts, textures).strays / made.levels[made.alone].edge;
				voxels.push_back(byEdge);
			}
			std::fflush(stdout);
			fulls.push_back(byFull);
			hemis.push_back(byHemi);
			std::printf("%-44s %8zu %8u %8.3f %8.2f %8.2f %8.3f %8.0f\n", file.filename().string().substr(0, 44).c_str(), triangles,
				options.triangles, full.radius, byFull, byHemi, byEdge, ms);
		}
		const auto summary = [](const char* what, std::vector<float> v) {
			if (v.empty()) {
				return;
			}
			std::sort(v.begin(), v.end());
			const auto at = [&](const float q) { return v[(std::min)(v.size() - 1, static_cast<size_t>(q * static_cast<float>(v.size())))]; };
			std::printf("%s: %zu, least %.3f, middle %.3f, 9 in 10 within %.3f, 19 in 20 within %.3f, most %.3f\n", what, v.size(), v.front(), at(0.5f), at(0.9f), at(0.95f), v.back());
		};
		summary("impostors over the sphere, texels of the finest frames", fulls);
		summary("impostors over the upper half, texels of the finest frames", hemis);
		summary("voxels a copy is drawn at by itself, of the edge", voxels);
	}

	// What the meshes of the models named in SFE_MESH_LOD_MODELS hold on the device by their levels of detail: the vertex
	// streams and the index sets as they are kept now, every level over all of a mesh's vertices, against what would be
	// kept of each with only its levels from k on there -- the vertices those reach and their index sets. Whether a
	// coarser level reaches only vertices a finer one does, which a mesh's vertices put in order coarsest first keeps a
	// prefix of, is counted too.
	TEST(MeshLodReport, Levels) {
		const auto files = listed("SFE_MESH_LOD_MODELS");
		if (files.empty()) {
			GTEST_SKIP() << "SFE_MESH_LOD_MODELS names no models";
		}
		constexpr size_t kLevels = 7;
		constexpr double kVertexBytes = sizeof(VertexStreams::Place) + sizeof(VertexStreams::Surface);
		constexpr double kMiB = 1024.0 * 1024.0;
		double now = 0.0;
		std::array<double, kLevels> from{};    // bytes kept with levels k on
		std::array<double, kLevels> vertices{}; // of those the vertices'
		size_t meshes = 0;
		size_t nested = 0;
		size_t models = 0;
		for (const auto& file : files) {
			auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
			if (!model || model->getLODs()->empty()) {
				continue;
			}
			++models;
			for (auto* part : model->getLODs()->front().meshes) {
				const auto& mesh = part->mesh;
				if (mesh.vertices.empty()) {
					continue;
				}
				++meshes;
				std::vector<const std::vector<unsigned int>*> levels{ &mesh.indices };
				for (const auto& level : mesh.lodIndices) {
					levels.push_back(&level);
				}
				double indexBytes = 0.0;
				for (const auto* level : levels) {
					indexBytes += 4.0 * static_cast<double>(level->size());
				}
				now += kVertexBytes * static_cast<double>(mesh.vertices.size()) + indexBytes;
				// From the coarsest up: the vertices levels k on reach, and their indices.
				std::vector<uint8_t> reached(mesh.vertices.size(), 0);
				size_t reachedCount = 0;
				double tailIndexBytes = 0.0;
				bool inside = true;
				std::array<double, kLevels> mine{};
				std::array<double, kLevels> mineVertices{};
				for (size_t k = levels.size(); k-- > 0;) {
					size_t added = 0;
					for (const unsigned int v : *levels[k]) {
						if (v < reached.size() && !reached[v]) {
							reached[v] = 1;
							++added;
						}
					}
					// A level past the coarsest reaching no vertex the coarser ones did not is nested in them the other way;
					// what is asked is the coarser inside the finer: every vertex a coarser level reaches, this one reaches.
					if (k + 1 < levels.size()) {
						std::vector<uint8_t> here(mesh.vertices.size(), 0);
						for (const unsigned int v : *levels[k]) {
							if (v < here.size()) {
								here[v] = 1;
							}
						}
						for (const unsigned int v : *levels[k + 1]) {
							if (v < here.size() && !here[v]) {
								inside = false;
								break;
							}
						}
					}
					reachedCount += added;
					tailIndexBytes += 4.0 * static_cast<double>(levels[k]->size());
					if (k < kLevels) {
						mine[k] = kVertexBytes * static_cast<double>(reachedCount) + tailIndexBytes;
						mineVertices[k] = kVertexBytes * static_cast<double>(reachedCount);
					}
				}
				// Levels it has not: kept as its coarsest.
				for (size_t k = levels.size(); k < kLevels; ++k) {
					mine[k] = mine[levels.size() - 1];
					mineVertices[k] = mineVertices[levels.size() - 1];
				}
				for (size_t k = 0; k < kLevels; ++k) {
					from[k] += mine[k];
					vertices[k] += mineVertices[k];
				}
				nested += inside ? 1 : 0;
			}
		}
		std::printf("%zu models, %zu meshes; kept now %.1f MiB; each coarser level inside the finer in %zu of them\n", models, meshes,
			now / kMiB, nested);
		for (size_t k = 0; k < kLevels; ++k) {
			std::printf("  levels %zu on: %8.1f MiB (%5.1f%% of now), vertices %8.1f MiB\n", k, from[k] / kMiB, 100.0 * from[k] / now,
				vertices[k] / kMiB);
		}
	}
}
