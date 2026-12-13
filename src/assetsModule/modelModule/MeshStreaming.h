#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Json { class Value; }

namespace SFE::MeshStreaming {
	// Models' finer levels of detail held on the device only as the screen asks, inside a budget (Params "Geometry",
	// stream...): a chain of levels keeps its coarsest level on the device for good, and its finer ones from the finest any
	// of its copies asks for on, sent up from the mesh the CPU keeps as its copies come near and let go of as they go far
	// (MeshVaoRegistry, its "streamed" chains; the rule apart in MeshStreamingPlan.h).
	//
	// What is asked: the scene's culls measure it on the GPU every few frames, with what the textures ask
	// (GpuScene::measureNeed): for each chain, the most pixels across any of its copies covers at the nearest it stands in
	// every direction, less a lead for how fast the camera moves, and apart from that of the copies drawn on the last
	// frame; the level the culls draw a copy of that size at is the level asked (sfe_lod.glsl, the camera's pixels). Until
	// it is there, a copy is drawn whole at the finest level held (GpuMesh::lodHeld). Past the budget the copies not seen
	// give way first, then all of them alike: each chain a level coarser as soon as its copies, scaled down so, are small
	// enough for it. Memory let go of is given back once no frame in flight reads it.

	// Whether chains put up from now on are streamed (Params Geometry/stream). Any thread.
	bool on();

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

	// Chains a pass draws by itself, not through the scene's culls (an impostor's bake), each held at a level or finer, as
	// it is, while this is. Any thread.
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
