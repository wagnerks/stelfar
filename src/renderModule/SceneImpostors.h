#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "assetsModule/RenderMeshData.h"
#include "componentsModule/MaterialComponent.h"
#include "mathModule/Forward.h"
#include "multithreading/Tasks.h"
#include "renderModule/BufferRoom.h"
#include "renderModule/Held.h"
#include "renderModule/PictureMeasure.h"
#include "renderModule/SceneTree.h"
#include "renderModule/WhileUsed.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The impostors of the shapes the scene's copies are of (SceneCopies): for a shape, pictures of it from
	// kSfeImpostorFrames x kSfeImpostorFrames ways round it (sfe_impostor.glsl) -- over the upper half of the sphere for a
	// shape every copy of which stands upright, else over all of it --, each a frame of one layer of three pictures: the
	// albedo and how much is covered, the normal and the depth towards the frame's eye, the roughness, the metalness, the
	// occlusion map's openness and the part. Made on the GPU from the shape's parts as the G-buffer's default surface draws
	// them at rest (impostor_bake.vs and .fs, then impostor_pack.cs every level at once, block compressed), with nothing of a copy's or a
	// moment's in them: the application's own look goes over them where they are drawn (impostor.fs), as over a voxel.
	//
	// A copy is drawn as its shape's impostor where what the impostor strays from the shape by shows within the screen's
	// error (sfeImpostorErrorAt, sfeImpostorShows): a texel of its frames, or what it was measured to stray by, whichever is
	// more. Each impostor made is measured as it is made, against its shape's triangles from the middle of each cell of the
	// frames' grid (kSfeImpostorTests), the ways furthest from the frames it is drawn from: the bake draws the triangles from
	// there too, and impostor_measure.cs draws the impostor from there as impostor.fs does and finds how far the two parted
	// (renderModule/PictureMeasure.h) -- what the parallax between its frames leaves, what a frame misses, a crown's depth
	// a single frame cannot hold. What a shape's impostor was measured to is kept with it, so Params
	// Geometry/measureShare changed judges it again at once; it is drawn from once measured, a few frames after it is made
	// (the device's word comes back with its frame's slot), and till then its copies drawn as before. A shape whose
	// coarsest triangles are no more than Params
	// Geometry/impostorTriangles has none: drawing them is as cheap. A shape's place in the atlas is a whole layer, a
	// quarter of one or a sixteenth (kSfeImpostorSizes), its frames as fine as the place is large: the walks tell, a shape a
	// word, the finest any copy of it wants -- the coarsest whose error shows within the threshold there -- and the nearest
	// any view would draw one at, and how many copies wanted it whose coarsest place that would do is each size (SceneCopies'
	// feedback). The atlas's cells (Geometry/impostorLayers layers of 4 x 4) are shared out by the drawing they save, a
	// copy served saving the triangles of its shape's coarsest level (ImpostorShare): every shape wanted lately starts with
	// none, and the step that makes some shape's place finer for the most drawing saved a cell is taken, and the next,
	// while the atlas has cells for it -- so a large tree many copies want far off and near has a whole layer, a small
	// piece a few want far off a sixteenth, one no copy wants none (a step to the size a shape has made counted a little
	// cheaper, so it is not made again for a few copies come or gone). The cells left make the places given finer by the
	// pixels of the picture they make as sharp as it a cell: the walks tell too how many copies have each size the coarsest
	// whose texel shows no wider than a pixel of the picture. Shared out again every 30 frames.
	// Those wanted finer than they are made are made so, those whose share saves most first, then the nearest, a few a
	// frame (Geometry/impostorBakes), once their textures are on the device whole, each in a free place of its size -- in
	// the layer most taken, so whole layers are left for the shapes that need them --, else in one whose shapes were wanted
	// longest ago, none of them in the last few frames, else in one of a shape's made finer than its share. A shape keeps
	// what it has till the finer one is made; while it has none fine enough, its copies are drawn as they would be without
	// (their voxels, their triangles).
	//
	// Main thread: setShape, clearShapes, placed, frame. Device's thread: init, told, upload, bake, and what the draws
	// bind. The two one after the other, as SceneCopies' own.
	class SceneImpostors {
	public:
		static constexpr uint32_t kNone = UINT32_MAX;

		// A shape's part as its impostor is made of it: its mesh (its chain's first level), its material and that
		// material's entry in the material table, and its number as the shape's voxels number its parts.
		struct Part {
			RenderMeshData mesh;
			ComponentsModule::MaterialComponent material;
			uint32_t entry = 0;
			uint32_t part = 0;
		};
		// What a shape's impostor is made of: the parts the G-buffer draws of it (none hung from bones, hidden, or drawn only
		// into the shadows) and the box round all of them, in the shape's own space.
		struct Source {
			std::vector<Part> parts;
			Math::Vec3 lo{ 0.f };
			Math::Vec3 hi{ 0.f };
		};
		// A shape's impostor as the GPU reads it: SfeTreeImpostor (sfe_scene_tree.glsl).

		SceneImpostors();
		~SceneImpostors();
		SceneImpostors(const SceneImpostors&) = delete;
		SceneImpostors& operator=(const SceneImpostors&) = delete;

		// Device's thread, once: the atlas (a layer to begin with), the bake's targets, the pack's pipeline. The bake's
		// pipeline is made with the first impostor made, the frame's set being there by then.
		void init();

		// Main thread.
		// A shape's impostor's source, as its parts are now: what was made of other parts or materials let go of.
		void setShape(uint32_t shape, Source source);
		// Every shape's parts forgotten (the groups made anew): none drawn as its impostor till told of again. What was
		// made of them is kept for when they are, of the same parts.
		void clearShapes();
		// A copy of `shape` placed at `transform`: a shape all of whose copies have stood upright is made over the upper half
		// of the sphere alone; one copy that does not, and it is made again over all of it.
		void placed(uint32_t shape, const Math::Mat4& transform);
		// What the walks told of last (told) taken, and what the device made since: those wanted finer than made given a place
		// of the size wanted and their textures held, the nearest first; those whose textures are whole set to be made (bake).
		void frame();

		// Device's thread.
		// The feedback's words of the shapes, a word a shape (sfe_scene_walk.glsl's TreeFeedback): the size of place its
		// copies want and the nearest depth a view would draw one as its impostor at (sfeImpostorWanted), 0xFFFFFFFF for none;
		// and, kSfeImpostorCounts words a shape, how many copies the views wanted it for whose coarsest place that would do is
		// each size, then whose coarsest place as sharp as the picture is. `frame` the one (SFE::Pending's) whose world the
		// walks that wrote them looked at.
		void told(std::span<const uint32_t> words, std::span<const uint32_t> counts, uint64_t frame);
		// The records as they changed, and the atlas as many layers as places are taken in, with some to spare.
		void upload();
		// The impostors set to be made, made: outside any render pass, before the frame's views draw.
		void bake(CommandListHandle cmd);
		uint32_t shapeCount() const { return static_cast<uint32_t>(mSent.size()); }
		// Main thread: what frame() left to make for the views as they want it, and the frame (SFE::Pending's) of the walks
		// that count rests on -- those the places were last shared out by.
		size_t left() const { return mLeft; }
		uint64_t leftTakesIn() const { return mLeftTakesIn; }
		BufferHandle records() const { return mRecordBuffer; }
		// The atlas's three pictures (impostor.fs's sfeImpostorColour, sfeImpostorShape, sfeImpostorSurface) and the sampler
		// they are read with.
		TextureHandle colour() const { return mAtlas.colour; }
		TextureHandle shape() const { return mAtlas.shape; }
		TextureHandle surface() const { return mAtlas.surface; }
		SamplerHandle sampler() const { return mSampler; }
		// The records as last uploaded: what the walks of this frame read (the CPU's check of them).
		const std::vector<SfeTreeImpostor>& sent() const { return mSent; }

	private:
		struct ShapeState;
		struct Job;
		// A job's impostor made and measured: the place it was made in, the job, and the most a square of its difference from
		// the shape's triangles differs by at each scale over the ways measured from.
		struct Measured {
			uint32_t shape = 0;
			uint32_t layer = kNone;
			uint32_t size = 0;
			uint32_t x = 0;
			uint32_t y = 0;
			uint64_t job = 0;
			std::array<float, PictureMeasure::kScales> most{};
		};
		// A frame slot's measures, read when the slot comes round again: the buffer impostor_measure.cs writes, its set, and
		// the jobs it holds, in order.
		struct MeasureSlot {
			BufferHandle buffer;
			DescriptorSetHandle set;
			std::vector<Measured> jobs;
		};
		// A place in the atlas: its layer (kNone: none), its size (kSfeImpostorSizes) and its first cell along x and y of
		// the layer's kSfeImpostorCells x kSfeImpostorCells.
		struct Slot {
			uint32_t layer = kNone;
			uint32_t size = 0;
			uint32_t x = 0;
			uint32_t y = 0;
			bool operator==(const Slot&) const = default;
		};

		void judge(uint32_t shape);
		void refresh(uint32_t shape);
		// Each shape wanted lately given the size of place it is to have (its share), as the class says.
		void plan();
		// Its places let go of, and its job if it has one.
		void dropSlots(uint32_t shape);
		// A place of `size` taken, as the class says; a slot of no layer where none can be.
		Slot takeSlot(uint32_t size);
		void mark(const Slot& slot, uint32_t shape);
		Job jobOf(uint32_t shape) const;
		bool bakePipeline();
		// The atlas's three pictures, each `layers` layers.
		struct Atlas {
			Held<TextureHandle> colour;
			Held<TextureHandle> shape;
			Held<TextureHandle> surface;
			uint32_t layers = 0;
		};
		static Atlas makeAtlas(uint32_t layers);
		// The atlas made as large as the places taken ask (upload); what the one before it held copied into it (bake).
		void fitAtlas();
		void carryAtlas(CommandListHandle cmd);

		// Main thread.
		std::vector<std::unique_ptr<ShapeState>> mShapes;
		std::vector<SfeTreeImpostor> mRecords;
		std::vector<std::pair<uint32_t, uint32_t>> mDirty;
		bool mAllDirty = true;
		std::vector<uint32_t> mCells; // by layer, its cells' shapes, row by row; kNone free
		uint32_t mLayerCount = 0;     // how many layers the places are shared out over, whatever of them the device holds
		uint64_t mFrame = 0;
		uint64_t mJobIds = 0;
		int mTriangles = -1;
		// What frame left to make for the views as they want it: the shapes given a place and not yet made in it, and those
		// wanted finer than they are made that a place is free for but the frame's few did not reach; till the bake can
		// begin, every shape wanted. Told to what waits for the picture, with the frame of the walks it rests on.
		size_t mLeft = 0;
		uint64_t mLeftTakesIn = 0;
		uint64_t mTakenOn = 0;   // the walks' frame of what frame took last
		uint64_t mPlannedOn = 0; // and of what the places were last shared out by
		// Handed between the two threads.
		std::vector<uint32_t> mWords; // as told last, taken by frame
		std::vector<uint32_t> mCounts; // the copies that wanted each by size, the same
		uint64_t mToldOn = 0;          // the frame whose world the walks that told them looked at
		uint64_t mPlanned = 0; // the frame the places were last shared out at (plan)
		bool mTold = false;
		std::vector<Job> mJobs;       // set to be made, made by bake
		std::vector<Measured> mMade;  // made and measured, read back by bake, taken by frame
		std::vector<SfeTreeImpostor> mSent;

		// Device's thread.
		BufferHandle mRecordBuffer;
		size_t mRecordCapacity = 0;
		SamplerHandle mSampler;
		// The atlas holds the layers up to the last a place is taken in and some to spare (mRoom), one layer where there is
		// nothing far to draw. Another size is made on a worker (mNext, mMaking), its memory taken off the frame's thread, and
		// traded with what the atlas's handles hold, so the sets that bind them stay; what the first held is then in
		// mBefore, till the bake copies it over ahead of the frame's draws. A job whose layer is not there yet waits for it.
		Atlas mAtlas;
		Atlas mBefore;
		BufferRoom mRoom;
		std::shared_ptr<Atlas> mNext;
		SFE::Tasks::Handle mMaking;
		// What a bake is drawn into and packed in: a layer a frame, each frame's picture whole, and then a layer a way it is
		// measured from; a place's texels packed, on their way into the atlas (impostor_pack.cs); the set the packing reads
		// the one and writes the other by.
		struct Workshop {
			Held<TextureHandle> colour;
			Held<TextureHandle> shape;
			Held<TextureHandle> surface;
			Held<TextureHandle> depth;
			Held<FramebufferHandle> target;
			Held<TextureHandle> blocks;
			Held<DescriptorSetHandle> pack;
		};
		Workshop makeWorkshop() const;
		WhileUsed<Workshop> mWorkshop{ "Impostors' workshop" };
		RenderPassHandle mBakePass;
		DescriptorSetLayoutHandle mTextureLayout;
		DescriptorSetLayoutHandle mPackLayout;
		SamplerHandle mPackSampler;
		PipelineHandle mBakePipeline;
		PipelineHandle mPackPipeline;
		DescriptorSetLayoutHandle mMeasureLayout;
		SamplerHandle mMeasureSampler;
		PipelineHandle mMeasurePipeline;
		std::vector<MeasureSlot> mMeasureSlots;
		// The parts' texture sets of the frames made lately, freed once no frame in flight reads them.
		std::vector<std::pair<uint64_t, DescriptorSetHandle>> mSpentSets;
		// Its pipelines' shaders, let go of with it.
		std::vector<ShaderModuleHandle> mModules;
		ShaderModuleHandle keepModule(const ShaderModuleHandle module) {
			if (module) {
				mModules.push_back(module);
			}
			return module;
		}
		uint64_t mDeviceFrame = 0;
		bool mReady = false;
	};
}
