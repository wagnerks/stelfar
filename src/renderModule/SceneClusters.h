#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "mathModule/Forward.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// A view's cluster pass: its lists, counters and sets, kept with the view (GpuScene::ViewState::clusters).
	struct SceneClustersView;

	// The cluster pass (sfe_clusters.glsl): a clustered draw group (GpuScene::DrawGroup::clustered) draws each copy of its
	// meshes by the clusters the copy's size on screen asks for (ClusterMesh, the rule of sfe_cluster_lod.glsl), its own
	// level of detail cluster by cluster -- the near side of a large mesh finer than its far side, a cluster out of the view,
	// facing away or hidden left out -- where a mesh's level is chosen for the whole of it. For one view of a list and one
	// phase of its occlusion: what the cull (gpu_cull.cs) and the tree's walk (scene_copies.cs) gave the group's batches
	// taken as jobs, those batches left drawing nothing; each job's clusters picked; each group's one command written over a
	// run of the view's indices, which say for each corner the cluster's record among the view's visible instances and the
	// vertex it is (sfe_vertex_input.glsl). Recorded after the cull and the walk of the view, before the pack
	// (GpuScene::dispatchCull); the views of a batch of culls a step at a time together (beginViews, endViews), as the walks
	// are.
	//
	// The lists grow to what the view's phases asked for, read back a few frames later; until then what is past them is
	// left out (a cluster, a job), for a frame or two.
	class SceneClusters {
	public:
		// GpuScene's G-buffer and shadow lists, SceneCopies' numbers.
		static constexpr uint32_t kGBuffer = 0;
		static constexpr uint32_t kShadow = 1;
		static constexpr uint32_t kLists = 2;
		// A list's batch of a clustered group (sfe_clusters.glsl's sfeClusterBatches): the batch, its group's draw, the mesh
		// its copies are of.
		struct BatchRecord {
			uint32_t batch = 0;
			uint32_t draw = 0;
			uint32_t mesh = 0;
			uint32_t pad = 0;
		};
		// A list's clustered group's draw (sfeClusterDraws): the batch its command goes to, and 1 where its clusters may be
		// left out by their cones (CullInputs::cones).
		struct DrawRecord {
			uint32_t batch = 0;
			uint32_t cones = 0;
		};

		SceneClusters();
		~SceneClusters();
		SceneClusters(const SceneClusters&) = delete;
		SceneClusters& operator=(const SceneClusters&) = delete;

		void init();
		// Whether its pipelines are there to dispatch by (RenderHardwareInterface::pipelinesMade), and the shader of the first
		// that is not: a group is drawn by its clusters only once they are.
		RenderHardwareInterface::PipelineMade made(const char** notMade = nullptr) const;
		// The list's batches of clustered groups and their draws, as its groups and batches lie now.
		void setTables(uint32_t list, const std::vector<BatchRecord>& batches, const std::vector<DrawRecord>& draws);
		uint32_t drawCount(uint32_t list) const { return list < kLists ? mDrawCount[list] : 0u; }

		// The room the view's clusters take among its visible instances, as its last frames asked: grown only at its first
		// phase (or its only one), the same for its second, which writes after the first.
		uint32_t prepare(std::shared_ptr<SceneClustersView>& state, uint32_t frameSlot, bool firstPhase);

		enum class Cones : uint32_t { None = 0, FacingAway = 1, FacingLight = 2 };
		struct CullInputs {
			uint32_t list = 0;
			uint32_t frameSlot = 0;
			uint32_t phase = 0;       // 0 a view without occlusion, 1 its first phase, 2 its second
			BufferHandle transforms;
			BufferHandle meshes;
			BufferHandle bones;       // the copies' bones (RenderSystem::bonesBuffer), a skinned copy's clusters placed by them
			BufferHandle cullView;    // the cull's CullView of the view: its frustum
			BufferHandle visible;     // the view's visible instances: the copies read, the clusters' records written
			BufferHandle commands;    // the view's culled commands
			BufferHandle pyramid;     // the view's depth pyramid (or an empty buffer)
			uint32_t region = 0;      // the first of the visible instances the clusters are given
			uint32_t phaseOffset = 0; // where the phase's commands start among the culled ones
			// Where the errors are measured from and how (sfeClusterViewPixels): the player's camera.
			Math::Vec3 eye{};
			float pixelsPerUnit = 540.f;
			float nearPlane = 0.1f;
			float threshold = 1.f;
			float lostThreshold = 1.f; // the pixels what a group has lost may show as
			float texelsPerMetre = 0.f;
			uint32_t lodBias = 0;
			// A one-sided mesh's clusters left out by their cones, in a group whose draw allows it: none, those wholly facing
			// away from `coneEye` (a view of the camera's), or those wholly facing it (a shadow view's light, where a closed
			// caster is drawn by its side away from it). `coneEye` a point, or with coneWay the way a light from afar travels.
			Cones cones = Cones::None;
			Math::Vec3 coneEye{};
			bool coneWay = false;
			// Tested against the pyramid made by occlusionViewProj, of the size the view's pyramid is.
			bool occlusion = false;
			float occlusionViewProj[16]{};
			uint32_t depthWidth = 0;
			uint32_t depthHeight = 0;
			uint32_t levels = 0;
			std::array<uint32_t, 16> levelOffsets{};
		};
		// The view's phase: recorded now, or with the batch's (beginViews).
		void cull(CommandListHandle cmd, std::shared_ptr<SceneClustersView>& state, const CullInputs& in);
		void beginViews();
		void endViews(CommandListHandle cmd);

		// The view's indices of its clusters, which its clustered groups are drawn by; none before its first cull.
		static BufferHandle indices(const SceneClustersView* state);

	private:
		struct Step;
		void record(CommandListHandle cmd, const std::vector<Step>& steps);

		DescriptorSetLayoutHandle mLayout;
		PipelineHandle mGather;
		PipelineHandle mWalk;
		PipelineHandle mWriteDraws;
		PipelineHandle mExpand;
		BufferHandle mEmpty;
		std::vector<ShaderModuleHandle> mModules; // its pipelines' shaders, let go of with it
		// Each list's tables, and the counts of them.
		BufferHandle mBatchBuffers[kLists];
		BufferHandle mDrawBuffers[kLists];
		size_t mBatchCapacity[kLists]{};
		size_t mDrawCapacity[kLists]{};
		uint32_t mBatches[kLists]{};
		uint32_t mDrawCount[kLists]{};
		bool mBatching = false;
		std::vector<Step> mSteps;
	};
}
