#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "core/FileSystem.h"
#include "renderModule/GpuShared.h"
#include "renderModule/GpuSharedCheck.h"

// Every struct the engine's C++ and its shaders share (renderModule/GpuShared.h), compiled here from the same text, laid
// out as the compiled shaders lay it out: member by member, by std430, and by std140 and HLSL's packing where a block
// holds it. A slip between them shows on screen only.
namespace SFE::EngineTests::Shared {
#include "sfe_ambient_volume.glsl"
#include "sfe_animation.glsl"
#include "sfe_block_blur.glsl"
#include "sfe_cascade_push.glsl"
#include "sfe_cluster_pool.glsl"
#include "sfe_clusters.glsl"
#include "sfe_contact_gi.glsl"
#include "sfe_debug_push.glsl"
#include "sfe_decals.glsl"
#include "sfe_deferred_block.glsl"
#include "sfe_dof_block.glsl"
#include "sfe_environment.glsl"
#include "sfe_fur_shell.glsl"
#include "sfe_gpu_pack.glsl"
#include "sfe_gpu_scene_steps.glsl"
#include "sfe_grid_push.glsl"
#include "sfe_impostor_steps.glsl"
#include "sfe_limb_record.glsl"
#include "sfe_material_table.glsl"
#include "sfe_media_block.glsl"
#include "sfe_medium.glsl"
#include "sfe_particle.glsl"
#include "sfe_particle_light.glsl"
#include "sfe_pixel_cost.glsl"
#include "sfe_point_light.glsl"
#include "sfe_point_shadow_push.glsl"
#include "sfe_post.glsl"
#include "sfe_render_matrices.glsl"
#include "sfe_scatter.glsl"
#include "sfe_scene.glsl"
#include "sfe_scene_tree.glsl"
#include "sfe_scene_walk.glsl"
#include "sfe_sky_cover_push.glsl"
#include "sfe_ssao_block.glsl"
#include "sfe_ssr_block.glsl"
#include "sfe_sss_block.glsl"
#include "sfe_sun_shadow.glsl"
#include "sfe_sun_shadow_pass.glsl"
#include "sfe_taa_block.glsl"
#include "sfe_transparent.glsl"
#include "sfe_view_cull.glsl"
#include "sfe_volumetric_block.glsl"
}

namespace SFE::EngineTests {
	namespace {
		struct SharedType {
			std::string file;
			std::string type;
			size_t size = 0;
		};
#define SFE_SHARED(file, Type) SharedType{ file, #Type, sizeof(Shared::Type) }
		// Every shared struct of bin/shaders, by its file.
		const std::vector<SharedType>& sharedTypes() {
			static const std::vector<SharedType> types = {
			SFE_SHARED("sfe_ambient_volume.glsl", SfeAmbientVolume),
			SFE_SHARED("sfe_animation.glsl", SfeBoneDesc),
			SFE_SHARED("sfe_animation.glsl", SfeVec3Key),
			SFE_SHARED("sfe_animation.glsl", SfeQuatKey),
			SFE_SHARED("sfe_animation.glsl", SfePoseBox),
			SFE_SHARED("sfe_animation.glsl", SfeAnimRecord),
			SFE_SHARED("sfe_animation.glsl", SfeAnimClock),
			SFE_SHARED("sfe_block_blur.glsl", SfeBlockBlur),
			SFE_SHARED("sfe_cascade_push.glsl", SfeCascadePush),
			SFE_SHARED("sfe_cluster_pool.glsl", SfeCluster),
			SFE_SHARED("sfe_cluster_pool.glsl", SfeClusterNode),
			SFE_SHARED("sfe_clusters.glsl", SfeClusterParams),
			SFE_SHARED("sfe_clusters.glsl", SfeClusterCounters),
			SFE_SHARED("sfe_clusters.glsl", SfeClusterBatch),
			SFE_SHARED("sfe_clusters.glsl", SfeClusterDraw),
			SFE_SHARED("sfe_contact_gi.glsl", SfeContactGiBlock),
			SFE_SHARED("sfe_debug_push.glsl", SfeDebugTriangles),
			SFE_SHARED("sfe_debug_push.glsl", SfeDebugLines),
			SFE_SHARED("sfe_decals.glsl", SfeDecal),
			SFE_SHARED("sfe_deferred_block.glsl", SfeDeferredBlock),
			SFE_SHARED("sfe_dof_block.glsl", SfeDofBlock),
			SFE_SHARED("sfe_environment.glsl", SfeLightParams),
			SFE_SHARED("sfe_environment.glsl", SfeEnvironmentBlock),
			SFE_SHARED("sfe_fur_shell.glsl", SfeFurShell),
			SFE_SHARED("sfe_gpu_pack.glsl", SfePackHead),
			SFE_SHARED("sfe_gpu_scene_steps.glsl", SfeHizStep),
			SFE_SHARED("sfe_gpu_scene_steps.glsl", SfeGlassStep),
			SFE_SHARED("sfe_gpu_scene_steps.glsl", SfeNeedStep),
			SFE_SHARED("sfe_grid_push.glsl", SfeGridPush),
			SFE_SHARED("sfe_impostor_steps.glsl", SfeImpostorBake),
			SFE_SHARED("sfe_impostor_steps.glsl", SfeImpostorMeasure),
			SFE_SHARED("sfe_impostor_steps.glsl", SfeImpostorPack),
			SFE_SHARED("sfe_limb_record.glsl", SfeLimb),
			SFE_SHARED("sfe_material_table.glsl", SfeMaterial),
			SFE_SHARED("sfe_media_block.glsl", SfeMediaBlock),
			SFE_SHARED("sfe_medium.glsl", SfeMedium),
			SFE_SHARED("sfe_particle.glsl", SfeParticle),
			SFE_SHARED("sfe_particle.glsl", SfeCatcher),
			SFE_SHARED("sfe_particle.glsl", SfeCaughtHead),
			SFE_SHARED("sfe_particle.glsl", SfeParticleStep),
			SFE_SHARED("sfe_particle.glsl", SfeField),
			SFE_SHARED("sfe_particle_light.glsl", SfeSpriteBlock),
			SFE_SHARED("sfe_particle_light.glsl", SfeLiquidBlock),
			SFE_SHARED("sfe_pixel_cost.glsl", SfePixelCostClear),
			SFE_SHARED("sfe_pixel_cost.glsl", SfePixelCostView),
			SFE_SHARED("sfe_point_light.glsl", SfePointLight),
			SFE_SHARED("sfe_point_shadow_push.glsl", SfePointShadowPush),
			SFE_SHARED("sfe_post.glsl", SfePostBlock),
			SFE_SHARED("sfe_render_matrices.glsl", SfeRenderMatrices),
			SFE_SHARED("sfe_scatter.glsl", SfeScatterPlaced),
			SFE_SHARED("sfe_scatter.glsl", SfeScatterModel),
			SFE_SHARED("sfe_scatter.glsl", SfeScatterShape),
			SFE_SHARED("sfe_scatter.glsl", SfeScatterPose),
			SFE_SHARED("sfe_scatter.glsl", SfeScatterBlock),
			SFE_SHARED("sfe_scatter.glsl", SfeScatterDraw),
			SFE_SHARED("sfe_scatter.glsl", SfeScatterCullHead),
			SFE_SHARED("sfe_scatter.glsl", SfeScatterJob),
			SFE_SHARED("sfe_scene.glsl", SfeInstance),
			SFE_SHARED("sfe_scene.glsl", SfeSceneInstance),
			SFE_SHARED("sfe_scene.glsl", SfeBatch),
			SFE_SHARED("sfe_scene.glsl", SfeDrawCommand),
			SFE_SHARED("sfe_scene_tree.glsl", SfeTreeNode),
			SFE_SHARED("sfe_scene_tree.glsl", SfeTreeItem),
			SFE_SHARED("sfe_scene_tree.glsl", SfeTreeCell),
			SFE_SHARED("sfe_scene_tree.glsl", SfeTreeShape),
			SFE_SHARED("sfe_scene_tree.glsl", SfeTreePart),
			SFE_SHARED("sfe_scene_tree.glsl", SfeTreeModel),
			SFE_SHARED("sfe_scene_tree.glsl", SfeTreeLevel),
			SFE_SHARED("sfe_scene_tree.glsl", SfeTreeImpostor),
			SFE_SHARED("sfe_scene_tree.glsl", SfeSceneNeedStep),
			SFE_SHARED("sfe_scene_walk.glsl", SfeTreeBin),
			SFE_SHARED("sfe_scene_walk.glsl", SfeTreeWalk),
			SFE_SHARED("sfe_scene_walk.glsl", SfeTreeCounters),
			SFE_SHARED("sfe_scene_walk.glsl", SfeTreeFeedbackHead),
			SFE_SHARED("sfe_scene_walk.glsl", SfeTreeStep),
			SFE_SHARED("sfe_sky_cover_push.glsl", SfeSkyCoverEye),
			SFE_SHARED("sfe_sky_cover_push.glsl", SfeSkyCoverMap),
			SFE_SHARED("sfe_ssao_block.glsl", SfeSsaoBlock),
			SFE_SHARED("sfe_ssr_block.glsl", SfeSsrBlock),
			SFE_SHARED("sfe_sss_block.glsl", SfeSssBlock),
			SFE_SHARED("sfe_sun_shadow.glsl", SfeSunCascade),
			SFE_SHARED("sfe_sun_shadow.glsl", SfeSunShadow),
			SFE_SHARED("sfe_sun_shadow_pass.glsl", SfeSunShadowPass),
			SFE_SHARED("sfe_taa_block.glsl", SfeTaaBlock),
			SFE_SHARED("sfe_transparent.glsl", SfeTransparentBlock),
			SFE_SHARED("sfe_view_cull.glsl", SfeCullView),
			SFE_SHARED("sfe_volumetric_block.glsl", SfeVolumetricBlock),
			};
			return types;
		}
#undef SFE_SHARED

		std::string textOf(const std::filesystem::path& path) {
			std::ifstream in(path, std::ios::binary);
			std::stringstream text;
			text << in.rdbuf();
			return text.str();
		}

		// The texts of every shader file in `dir`.
		std::vector<std::pair<std::string, std::string>> shaderFiles(const std::filesystem::path& dir) {
			std::vector<std::pair<std::string, std::string>> out;
			for (const auto& entry : std::filesystem::directory_iterator(dir)) {
				if (entry.is_regular_file()) {
					out.emplace_back(entry.path().filename().string(), textOf(entry.path()));
				}
			}
			return out;
		}
	}

	// The table above holds every struct a shared file of the engine declares: one written and not listed would go
	// unchecked.
	TEST(SharedTypes, EveryEngineStructIsListed) {
		const auto dir = FileSystem::engineRoot() / "shaders";
		ASSERT_TRUE(std::filesystem::is_directory(dir)) << dir;
		std::set<std::pair<std::string, std::string>> listed;
		for (const auto& shared : sharedTypes()) {
			listed.emplace(shared.file, shared.type);
		}
		std::set<std::pair<std::string, std::string>> found;
		for (const auto& [name, text] : shaderFiles(dir)) {
			for (const auto& type : Render::GpuSharedCheck::declared(text)) {
				found.emplace(name, type);
			}
		}
		for (const auto& [file, type] : found) {
			EXPECT_TRUE(listed.contains({ file, type })) << type << " of " << file << " is not in SharedTypesTests' table";
		}
		for (const auto& [file, type] : listed) {
			EXPECT_TRUE(found.contains({ file, type })) << type << " of " << file << " is listed but not declared there";
		}
		EXPECT_GT(found.size(), 50u);
	}

	// The check finds a layout C++ and a shader part over: a vec3 after a scalar (C++ puts it at 4, std430 at 16), an
	// array of scalars in a block (std140 steps it by 16), a vec2 after one scalar (HLSL packs it at 4, the rest at 8), a
	// size C++ does not have. And one they agree on, it passes.
	TEST(SharedTypes, TheCheckFindsAPartedLayout) {
		using Render::GpuSharedCheck::mismatchesIn;
		const std::string head = "#define SFE_INIT(value)\n";
		const auto has = [](const std::vector<std::string>& lines, const std::string& part) {
			return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.find(part) != std::string::npos; });
		};

		const auto vec3 = mismatchesIn(head + "struct SfeProbeA { float a; vec3 b; };", "probe", "SfeProbeA", 16, false);
		EXPECT_TRUE(has(vec3, "SfeProbeA.b: C++ 4, std430 16")) << ::testing::PrintToString(vec3);
		EXPECT_TRUE(has(vec3, "std430's array of it steps 32")) << ::testing::PrintToString(vec3);

		const auto scalars = mismatchesIn(head + "struct SfeProbeB { float a[4]; };", "probe", "SfeProbeB", 16, true);
		EXPECT_TRUE(mismatchesIn(head + "struct SfeProbeB { float a[4]; };", "probe", "SfeProbeB", 16, false).empty());
		EXPECT_TRUE(has(scalars, "SfeProbeB.a stride: C++ 4, std140 16")) << ::testing::PrintToString(scalars);

		const auto packed = mismatchesIn(head + "struct SfeProbeC { float a; vec2 b; float c; };", "probe", "SfeProbeC", 24, true);
		EXPECT_TRUE(has(packed, "SfeProbeC.b: C++ 8, HLSL 4")) << ::testing::PrintToString(packed);
		EXPECT_TRUE(has(packed, "not a multiple of 16")) << ::testing::PrintToString(packed);

		EXPECT_TRUE(has(mismatchesIn(head + "struct SfeProbeD { vec4 a; };", "probe", "SfeProbeD", 32, false), "C++ is 32 bytes"));
		const auto agreed = mismatchesIn(head + "struct SfeProbeE { vec4 a; float b; float c; vec2 d; mat4 m; uvec4 u[2]; };", "probe", "SfeProbeE",
			128, true);
		EXPECT_TRUE(agreed.empty()) << ::testing::PrintToString(agreed);
	}

	TEST(SharedTypes, EveryEngineStructIsLaidOutAsItsShaders) {
		const auto dir = FileSystem::engineRoot() / "shaders";
		std::vector<std::string> texts;
		for (auto& file : shaderFiles(dir)) {
			texts.push_back(std::move(file.second));
		}
		const auto blocks = Render::GpuSharedCheck::inBlocks(texts);
		EXPECT_GT(blocks.size(), 30u) << "the blocks' structs, laid out by std140 and HLSL's packing too";
		for (const auto& shared : sharedTypes()) {
			const auto wrong = Render::GpuSharedCheck::mismatches("shaders/" + shared.file, shared.type, shared.size, blocks.contains(shared.type));
			for (const auto& line : wrong) {
				ADD_FAILURE() << shared.file << ": " << line;
			}
		}
	}
}
