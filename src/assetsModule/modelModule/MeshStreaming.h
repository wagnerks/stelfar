#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Json { class Value; }

namespace SFE::MeshStreaming {
	// Models' levels of detail held on the device only as the screen asks, inside a budget (Params "Geometry", stream...):
	// a chain of levels holds its coarsest level, and its finer ones from the finest any of its copies asks for on, made
	// ready by the workers from the mesh the CPU keeps as its copies come near and let go of as they go far
	// (MeshVaoRegistry, its "streamed" chains; the rule apart in MeshStreamingPlan.h).
	//
	// What is asked: the scene's culls measure it on the GPU every few frames, with what the textures ask
	// (GpuScene::measureNeed): for each chain, the most pixels across any of its copies covers at the nearest it stands in
	// every direction, less a lead for how fast the camera moves, and apart from that of the copies drawn on the last
	// frame; the level the culls draw a copy of that size at is the level asked (sfe_lod.glsl, the camera's pixels). A copy
	// in the scene's tree drawn by its model's voxels wherever the camera stands within the lead asks for none
	// (scene_need.cs), and a list's copy past its reach and the lead none. Until the level asked is there, a copy is drawn
	// whole at the finest level held (GpuMesh::lodHeld); a copy in the tree whose chain holds none by its impostor or its
	// voxels whatever their size, a list's not at all.
	//
	// Past the budget the copies not seen give way first, then all of them alike: each chain a level coarser as soon as its
	// copies, scaled down so, are small enough for it; then the coarsest levels of the chains none asks for, taken back once
	// all that is asked fits well inside. Where even the coarsest levels asked for are past it, they are held all the same
	// and the log says so once. Memory let go of is given back once no frame in flight reads it.

	// Whether chains put up from now on are streamed (Params Geometry/stream). Any thread.
	bool on();
	// How much more of its error the scene's far forms may show than its threshold says (1: as it says): raised while what
	// the copies ask of the meshes at the least is past the budget (Geometry/streamBudgetMiB), so more of them are drawn by
	// their impostors and voxels and ask for no level, up to Geometry/streamPressureMost; let down once that fits well
	// inside. GpuScene scales the threshold of its perspective views' walks by it, and the measure of what is asked with
	// them. Any thread.
	float pressure();

	// What GpuScene::measureNeed is to measure of the meshes this frame: the mesh table's entries, 0 for none (streaming
	// off, or a frame between two measures). `lodPixels` and `lodLostPixels` the camera's (GraphicsSettings), what the
	// measured pixels are read by. The device's thread, once a frame.
	uint32_t measure(float lodPixels, float lodLostPixels);
	// GpuScene::measureNeed: what a measure gave, two words a mesh id (gpu_need.cs, scene_need.cs), of the world
	// of `frame` (SFE::Pending's). What to hold next is planned from it on a worker. The device's thread.
	void measured(const uint32_t* words, uint32_t count, uint64_t frame);
	// A measure asked for that could not be made on `frame`: what is asked stays as the last told.
	void unmeasured(uint64_t frame);
	// Once a frame on the device's thread, before the mesh table goes up (GpuScene::upload): the last plan's changes made
	// as far as Params Geometry/streamFrameMiB allows, and what no frame in flight reads any more let go of.
	void frame(uint32_t framesInFlight);

	// Chains a pass draws by itself, not through the scene's culls (an impostor's bake), each held at a level or finer while
	// this is: never coarser, finer as the plan asks -- what draws it reads the level's entry as the frame's table has it
	// (MeshVaoRegistry::drawnEntry), wherever the piece is. Any thread.
	class Held {
	public:
		Held() = default;
		// Each a chain's full level's mesh id (RenderMeshData::meshId) and the level.
		explicit Held(std::vector<std::pair<uint32_t, uint32_t>> levels);
		~Held();
		Held(Held&& other) noexcept;
		Held& operator=(Held&& other) noexcept;
		Held(const Held&) = delete;
		Held& operator=(const Held&) = delete;
		// Whether every one is held that fine, since a frame before this one (what was sent up with it is on the device).
		bool ready() const;

	private:
		void release();
		std::vector<std::pair<uint32_t, uint32_t>> mLevels;
	};

	// The chains the last plan asks to be held finer than they are: none once every one is as asked (levels no longer
	// asked for are let go of later, and not counted).
	size_t pending();

	// What the bridge's "geometry" tells of the streaming: the pool's bytes, the chains by the level held, the last plan.
	Json::Value report();
}
