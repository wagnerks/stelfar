#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "assetsModule/RenderMeshData.h"
#include "assetsModule/modelModule/BoundingVolume.h"
#include "componentsModule/MaterialComponent.h"
#include "core/Paged.h"
#include "mathModule/Affine.h"
#include "renderModule/GeometryBudget.h"
#include "renderModule/GpuShared.h"
#include "renderModule/WhileUsed.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE {
	struct VoxelModel;
}

namespace SFE::Render {
#include "../../bin/shaders/sfe_scene.glsl"
#include "../../bin/shaders/sfe_view_cull.glsl"
	class GpuMaterialTable;
	class SceneCopies;
	struct SceneCopiesView;
	class SceneClusters;
	struct SceneClustersView;

	// What the GPU needs to cull and draw the scene without the CPU touching it per frame: every drawable
	// submesh as an instance. One draw group is one indirect call and one batch (a mesh inside a group) is
	// one command in it. Instances are added and removed per entity as events report changes; per frame a
	// pass hands over the view's planes or spheres and nothing else.
	class GpuScene {
	public:
		enum class List : uint8_t {
			GBuffer, // opaque surfaces, grouped by pipeline and textures
			Shadow,  // every caster, grouped by cutout and mask texture
			Outline, // entities with OutlineComponent, one group
			Transparent, // transparent surfaces, a group and one batch a fragment shader, each drawn sorted by sortTransparent
			Count
		};

		struct DrawGroup {
			// GBuffer
			std::string vertexShader;
			std::string fragmentShader;
			ComponentsModule::Materials textures;
			uint64_t textureKey = 0;
			bool oneSided = false;     // its meshes' back faces culled (Mesh::oneSided)
			ComponentsModule::DrawClass drawClass = ComponentsModule::DrawClass::Solid; // the turn it is drawn in (MaterialRules::drawClass)
			bool tessellated = false;  // its mesh cut finer and moved by its relief (MaterialComponent::tessellated); a caster's too
			uint32_t furShells = 0;    // its fur's shells, drawn over it after it (MaterialComponent::furred); 0 none
			// Its meshes hang from bones (RenderMeshData::skinned): drawn by the vertex shaders' skinning variant, the
			// rest by the one without it (vertexVariant). Glass and outlines always: one group whatever their meshes.
			bool skinned = false;
			// Drawn by its meshes' clusters (SceneClusters): each copy's clusters as many and as fine as its size on screen asks,
			// cluster by cluster, those out of the view, facing away or hidden left out. Its batches' copies are the cluster
			// pass's jobs, the batches left drawing nothing; its batch clusterBatch (inside it) draws them all, over the view's
			// cluster indices (bindGeometry), its vertex shader the variant that pulls its vertices (VertexKind::Clustered,
			// ClusteredSkinned: a skinned copy's clusters placed and skinned by its bones). Its meshes' clusters in the
			// registry's pool (RenderMeshData::clustered), neither relief nor fur, the ground's own levels none of it, the
			// engine's vertex shader (a material's own reads its vertices as it will); G-buffer and shadows, while Params
			// Geometry/clusterDraw is on.
			bool clustered = false;
			uint32_t clusterBatch = UINT32_MAX;
			// Words reach its fragment shader (sfe_words.glsl): its entities hold some (EntityUser), or its vertex shader
			// is the material's own, which may make its own; the rest drawn by the variant that reads none
			// (fragmentVariant). Any group but the G-buffer's as it is.
			bool worded = true;
			// Its entities' boxes come near enough the camera for the near fade (sfeNearFaded) to reach them, or they have
			// no box yet to tell: drawn by the fragment shader as it is, its fade's discard in it; the
			// rest by the variant without (fragmentVariant), which keeps the early depth test. G-buffer only.
			bool nearFade = true;
			// Shadow
			TextureHandle maskTexture; // empty: no mask, bind the default
			TextureHandle reliefTexture; // a tessellated caster's heights, the map its relief's channel names; empty: grey
			bool cutout = false;       // needs the fragment shader: alpha cutout, mask or dithered opacity
			bool transparent = false;  // drawn as the glass shadow proxy; point lights skip it
			// Glass
			bool solid = false;        // its nearest surface alone (MaterialComponent::solidGlass)
			bool bends = false;        // the engine's glass, a body of it among it (MaterialComponent::thickness): it bends what is behind

			uint32_t firstBatch = 0;
			uint32_t batchCount = 0;
		};

		// What a View holds, apart from it so that a View moves all of it at once.
		struct ViewState {
			// Levels of detail coarser than the size on screen picks, for a view whose image is seen blurred or small.
			uint32_t lodBias = 0;
			BufferHandle visible;   // SfeInstance records, bound at 3 by the draw
			BufferHandle commands;  // one DrawIndexedArgs per batch, packed (gpu_pack.cs); glass: per sorted instance
			BufferHandle culled;    // the cull's DrawIndexedArgs per batch, which the pack reads
			size_t culledCapacity = 0;
			BufferHandle keys;      // glass only: the sort keys
			size_t visibleCapacity = 0;
			size_t commandCapacity = 0;
			size_t keyCapacity = 0;
			// Per frame slot: the view parameters are written from the CPU while an earlier frame may still
			// be reading its own copy.
			// Two per slot: with occlusion each phase writes its own before either runs.
			std::vector<BufferHandle> params;
			std::vector<DescriptorSetHandle> sets;
			std::vector<std::array<uint32_t, 12>> boundIds;

			// Occlusion (cullVisibleLastFrame / cullOccluded)
			BufferHandle lastVisible; // per instance slot, kept across frames
			size_t lastVisibleCapacity = 0;
			uint32_t secondPhaseOffset = 0; // the second phase's commands follow the first's
			BufferHandle pyramid;
			uint32_t depthWidth = 0;
			uint32_t depthHeight = 0;
			uint32_t levels = 0;
			std::array<uint32_t, 16> levelOffsets{};
			std::vector<DescriptorSetHandle> pyramidSets;
			std::vector<std::array<uint32_t, 3>> pyramidBoundIds;

			// The commands packed after the cull (gpu_pack_count.cs, gpu_pack.cs): a group's commands with instances at
			// the start of its range, how many in `counts`, a group's (and phase's) each, which the draw takes its count
			// from; `stretchSums` the live ones of each stretch of 256, both phases'.
			List list = List::GBuffer;
			BufferHandle counts;
			uint32_t countCapacity = 0;
			BufferHandle stretchSums;
			uint32_t stretchCapacity = 0;
			uint32_t packCapacity = 0; // groups the pack parameters have room for
			std::vector<BufferHandle> packParams;
			std::vector<DescriptorSetHandle> packSets;
			std::vector<std::array<uint32_t, 5>> packBoundIds;

			// The pixels the last cull's visible instances cover (cullFrustum with a ScreenBox), per frame slot as the
			// parameters, and the last one's: least x and y, most x and y as uints, then the screen's width and height.
			std::vector<BufferHandle> screenBoxes;
			BufferHandle screenBox;

			// The walk of the copies in the scene's tree (SceneCopies) for this view: its lists and sets.
			std::shared_ptr<SceneCopiesView> tree;
			// The cluster pass of the view (SceneClusters): its lists, and the indices its clustered groups are drawn by. Its
			// first phase tests the clusters against the pyramid the view kept (made from the last frame's first phase), by
			// the matrix that frame's second phase was culled by, pyramidViewProj, set while pyramidKept.
			std::shared_ptr<SceneClustersView> clusters;
			bool pyramidKept = false;
			float pyramidViewProj[16]{};
		};
		// The output of culling one list for one view, drawn from the same frame's command list. Its buffers and sets,
		// which the culls make as they need them, go with it: a pass's views go with the pass. Moved, not copied.
		// Those of a view nothing has culled for a while are let go of, and made again by the next cull (IdleKept): a lamp's
		// gone out, a cascade's not drawn any more.
		struct View : ViewState, IdleKept {
			View() : IdleKept(kViewName) {}
			~View() override;
			View(View&& other) noexcept;
			View& operator=(View&& other) noexcept;
			View(const View&) = delete;
			View& operator=(const View&) = delete;

			void touched() { used(); }

		private:
			static constexpr const char* kViewName = "Views' lists";
			bool made() const override { return static_cast<bool>(visible) || static_cast<bool>(pyramid); }
			void letGoOf() override;
			void release();
		};

		GpuScene();
		~GpuScene();
		GpuScene(const GpuScene&) = delete;
		GpuScene& operator=(const GpuScene&) = delete;

		// What it draws with made on the device: main thread, before the first update and again after letGoOfDevice.
		void init();
		// Everything it has on the device let go of (Render::DeviceLife), the scene it was told of kept: init makes it again,
		// and the next update builds every list and the tree anew from the world and the copies placed. Device idle.
		void letGoOfDevice();
		// Any thread. Rebuilds every list from the registry on the next update.
		void markDirty() { mDirty.store(true, std::memory_order_release); }
		// Any thread. The entity's instances are read again from its components on the next update, or dropped
		// when it no longer has any.
		void markEntity(ecss::EntityId entity);
		// Any thread. The entity's armature has a new pose or a new set of bones: read again only where the bone offset
		// its instances carry is no longer the one its range has (RenderSystem::boneRange; bones it had none of when it
		// was added), not at every pose -- every animated entity tells of one every frame.
		void markBones(ecss::EntityId entity);
		// Any thread. The entity's box in the world (AABBComponent) is new: where it stands is read again for the near fade.
		void markBounds(ecss::EntityId entity);
		// Copies of a model drawn without an entity each: many of a few models (a forest's trees, its bushes), each at an id
		// of the registry's that holds no components, drawn by the same culls, groups and shaders as an entity of the model
		// with those materials would be, for a small part of an entity's cost to put in and take away. A shape is the
		// model's meshes and their materials, taken once; a copy is a shape, a transform, and how far from the player's
		// camera it is drawn.
		//
		// A copy drawn at any distance (reach 0) with no glass part goes in the scene's tree instead (SceneCopies), not in
		// the lists: walked by the GPU for every view a cell at a time, drawn as its model's voxels or its cell's where those
		// show within the screen's error, else by its triangles, each part in a bin of the group it would be in -- a batch of
		// that group the walk writes the command of. Params Geometry/tree off puts them in the lists as the rest.
		//
		// Two kinds of copy are the lists' while they are so, back in the tree after: one posed by bones of its own
		// (posePlaced: its parts hung from bones drawn by them, which the tree's walk has none of), and one that moves
		// (movePlaced), until it has lain still for Params Geometry/stillSeconds -- the tree's cells are not made again
		// under it every frame, the lists taking its transform as an entity's.
		struct ShapePart {
			RenderMeshData mesh;
			ComponentsModule::MaterialComponent material;
		};
		// Main thread. A shape of `parts` (one whose material is hidden left out, as an entity's), `boundsMin` and
		// `boundsMax` the box round all of them in the model's own space: its number, for place. `voxels`: its model's far
		// representation (Model::voxels), its parts numbered as `parts` are given (Voxel::part); null for none. A part hung
		// from bones (RenderMeshData::skinned) is drawn only by a copy with a pose of its own (posePlaced), and has no voxels.
		uint32_t addShape(std::vector<ShapePart> parts, const Math::Vec3& boundsMin, const Math::Vec3& boundsMax,
			std::shared_ptr<const VoxelModel> voxels = nullptr);
		// Main thread. A copy of `shape` at `transform`, drawn while the player's camera is no farther than `reach` metres
		// from its origin across the ground (x and z alone); with 0 at any distance, the scene's tree drawing it as far as
		// it shows, by its triangles near and as its model's voxels or its cell's further (README, "Copies drawn at any
		// distance"). Its id, its own until unplace; drawn from the frame whose scene update takes it, its transform with
		// it. Words an application writes for the id (EntityUser) are the copy's own as an entity's are: read by its
		// shaders near and far, its voxels' included.
		ecss::EntityId place(uint32_t shape, const Math::Mat4& transform, float reach);
		// Main thread. The copy taken away with the next update, its words with it (as an entity's go when it does); its id
		// is given to a later copy after that.
		void unplace(ecss::EntityId id);
		// Main thread. The copy moved: its transform from the next frame, the last frame's as it was (the motion's). Many
		// moved at once (a heap's pieces tumbling) go up together with the next update, the transforms in runs of ids.
		void movePlaced(ecss::EntityId id, const Math::Mat4& transform);
		// Main thread. The copy posed by bones of its own from the next frame: `bones` its shape's skin's, in its model's
		// space, as an ArmatureBonesComponent's are; its parts hung from bones drawn by them. Empty takes the pose away, and
		// with it those parts. A pose of another count of bones takes room for them anew.
		void posePlaced(ecss::EntityId id, std::vector<Math::Mat4> bones);
		// Main thread. The copy drawn as another shape, or out to another reach.
		void reshapePlaced(ecss::EntityId id, uint32_t shape);
		void setPlacedReach(ecss::EntityId id, float reach);
		// RenderSystem: a copy's transform as the last update left it; nothing for an id that is none.
		std::optional<Math::Mat4> placedTransform(ecss::EntityId id) const;
		// RenderSystem: every copy's id, sorted; and those the last update moved (added() has those it placed).
		std::vector<ecss::EntityId> placedIds() const;
		const std::vector<ecss::EntityId>& moved() const { return mMoved; }
		size_t placedCount() const { return mPlaced.size(); }
		// RenderSystem: a copy's pose as the last update left it, nullptr for none; and the room before its bones the cull
		// reads its parts' pose boxes from (MeshVaoRegistry's skinned - 1, its shape's most). Those whose pose the last
		// update gave or changed, sorted, for their bones to go up with this frame, and those whose pose it took away,
		// their room to be given back.
		const std::vector<Math::Mat4>* placedPose(ecss::EntityId id) const;
		uint32_t placedPoseBounds(ecss::EntityId id) const;
		const std::vector<ecss::EntityId>& posed() const { return mPosed; }
		const std::vector<ecss::EntityId>& unposed() const { return mUnposed; }

		// Transparent casters draw this mesh into the cascades instead of their own.
		void setGlassShadowProxy(const RenderMeshData& mesh) { mGlassShadowProxy = mesh; markDirty(); }
		// Main thread, under the world read lock, before the frame is recorded: what changed of the scene read into the
		// lists kept here. Nothing of the device.
		void update(GpuMaterialTable& materials);
		// The lists as update left them put on the device: the device's thread, the frame's update over.
		void upload();
		// Record the culling dispatch into `view`. Outside a render pass. False when there is nothing to draw.
		bool cullFrustum(CommandListHandle cmd, List list, View& view, const FrustumModule::Frustum& frustum);
		// A screen the visible instances are measured on: their bounds' corners by viewProj, the pixels they cover on a
		// screen texture of width x height (its uv, ndc * 0.5 + 0.5, times the size).
		struct ScreenBox {
			Math::Mat4 viewProj;
			uint32_t width = 0;
			uint32_t height = 0;
		};
		// As cullFrustum, and the pixels the visible instances cover on `screen` written into view.screenBox for what is
		// drawn after it to read: a pass over them alone (g_outline.vs) rather than the whole screen. None in view leaves
		// its least past its most; an instance reaching behind the eye covers the screen.
		bool cullFrustum(CommandListHandle cmd, List list, View& view, const FrustumModule::Frustum& frustum, const ScreenBox& screen);
		// The light a shadow view is seen from, where a closed caster (Mesh::oneSided) is drawn by its side away from the
		// light alone: its clusters whose every triangle faces the light are left out before they are drawn (SceneClusters),
		// as the cascades' opaque pipelines leave out a caster's faces facing the light (CascadedShadowPass). The light at a
		// point (a point light's faces), or travelling along a way from afar (the sun's cascades); none, both sides drawn.
		struct ShadowSide {
			enum class Light : uint8_t { None, Point, Way };
			Light light = Light::None;
			Math::Vec3 at{}; // the point, or the way the light travels
		};

		// Several views each against its own frustum, as cullFrustum each, at once: the culls run side by side, then the
		// packs, a barrier between and one after, where a view at a time waits twice on the GPU emptying. `sides`: each
		// view's light, when they are shadows drawn by a closed caster's side away from it alone; none, both sides.
		bool cullFrusta(CommandListHandle cmd, List list, const std::vector<View*>& views, const std::vector<FrustumModule::Frustum>& frusta,
			const std::vector<ShadowSide>& sides = {});
		// Visible when the bounds touch any sphere (xyz centre, w radius). At most kMaxSpheres.
		bool cullSpheres(CommandListHandle cmd, List list, View& view, const std::vector<Math::Vec4>& spheres);

		// A shadow cascade's casters: those inside `volume`, the cascade's own, and when `camera` is given only those
		// whose shadow, cast along `lightTravel`, can reach inside the camera's frustum -- for a cascade redrawn every
		// frame, whose map is never read from another view. `texelsPerMetre` is the cascade's resolution: casters
		// smaller than a texel are left out, and levels of detail finer than a texel are not drawn.
		bool cullShadowCasters(CommandListHandle cmd, View& view, const FrustumModule::Frustum& volume, const FrustumModule::Frustum* camera,
			const Math::Vec3& lightTravel, float texelsPerMetre);
		// Several cascades' casters at once, each as cullShadowCasters: the culls side by side, then the packs, a barrier
		// between and one after (as cullFrusta), where a cascade at a time waited twice on the GPU emptying -- 0.09 ms
		// each, nearly all of the cost of a cascade with nothing in it.
		struct ShadowCasters {
			View* view = nullptr;
			FrustumModule::Frustum volume;
			const FrustumModule::Frustum* camera = nullptr;
			float texelsPerMetre = 0.f;
			// A closed caster drawn by its side away from the light alone (ShadowSide): a view whose pipelines draw such a
			// caster's back faces alone.
			bool sideAway = false;
		};
		bool cullShadowCasters(CommandListHandle cmd, const std::vector<ShadowCasters>& cascades, const Math::Vec3& lightTravel);

		// Occlusion culling in two phases, for a view that renders its own depth. Phase one keeps what passed the
		// occlusion test last frame; draw it with draw(..., false). Then build the depth pyramid from that depth,
		// and phase two tests everything else against it; draw that with draw(..., true) into the same targets.
		// Nothing visible is lost: an instance hidden last frame is tested against this frame's depth.
		// Outside a render pass, like cullFrustum.
		bool cullVisibleLastFrame(CommandListHandle cmd, List list, View& view, const FrustumModule::Frustum& frustum);
		// `layer` names a layer of a depth array (a shadow cascade); leave it out for a plain depth texture.
		void buildDepthPyramid(CommandListHandle cmd, View& view, TextureHandle depth, SamplerHandle sampler, uint32_t width, uint32_t height,
			uint32_t layer = UINT32_MAX);
		bool cullOccluded(CommandListHandle cmd, List list, View& view, const FrustumModule::Frustum& frustum, const Math::Mat4& viewProj);

		// Culls one group of the glass list and sorts the sides of what is left far to near into `view`, two of each copy:
		// command i draws the i-th farthest, culled ones trail with no instances. Draw with drawSorted. Outside a render pass.
		bool sortTransparent(CommandListHandle cmd, View& view, uint32_t group, const FrustumModule::Frustum& frustum, const Math::Vec3& cameraPos,
			const Math::Vec3& viewDir);
		void drawSorted(CommandListHandle cmd, const View& view, uint32_t group) const;

		// What the copies drawn into the G-buffer and as glass ask of their materials' textures (TextureStreaming), and what
		// those and the casters ask of their meshes' levels of detail (MeshStreaming), measured round `eye` in every direction
		// (gpu_need.cs, and the tree's scene_need.cs). For the first `materials` entries of the material table, the most
		// pixels a unit of a mesh's UV covers on a screen whose metre a metre away covers `pixelsPerMetre`, and the most a
		// metre covers, every distance less `lead` metres and no less than `nearest`; for the chains of the first `meshes`
		// ids of the mesh table, the most pixels across a copy covers on the screen its levels are picked by (sfe_lod.glsl),
		// every distance less `lead` -- a caster's scaled to the camera's pixels by the shadow views' own, glass asking for
		// its full level --; and the same of the G-buffer's copies `seen` drew on its last frame (its occlusion cull's
		// lastVisible; glass counts as seen, a caster alone never). Recorded into `cmd` outside a render pass, before `seen`
		// is culled again; what a frame slot measured handed to TextureStreaming::measured and MeshStreaming::measured as the
		// slot comes round again. Both 0: nothing measured this frame, only that read back.
		void measureNeed(CommandListHandle cmd, const View& seen, const Math::Vec3& eye, float pixelsPerMetre, float lead, float nearest,
			uint32_t materials, uint32_t meshes);
		// At the end of the frame's list, after every pass: what its passes wrote for the CPU copied out of the device's
		// memory into memory the CPU reads fast (SceneCopies::endFrame). The device's thread.
		void endFrame(CommandListHandle cmd);

		// The variant of a vertex shader that draws a group's meshes: as it is for meshes hanging from bones, SFE_RIGID
		// for the rest (sfe_skin.glsl), which leaves the skin's code out, and with it the registers it holds.
		static std::string vertexVariant(const std::string& shader, bool skinned);
		// The kinds of vertex a group is drawn by, a pipeline each: from the streams, as they are (Rigid) or hung from bones
		// (Skinned); or pulled by the cluster's record and the corner's number (sfe_vertex_input.glsl's SFE_CLUSTERED), no
		// vertex input of the pipeline's, as they are (Clustered) or hung from the copy's bones (ClusteredSkinned).
		enum class VertexKind : uint8_t { Rigid, Skinned, Clustered, ClusteredSkinned };
		static constexpr size_t kVertexKinds = 4;
		static VertexKind vertexKind(const DrawGroup& group) {
			if (group.clustered) {
				return group.skinned ? VertexKind::ClusteredSkinned : VertexKind::Clustered;
			}
			return group.skinned ? VertexKind::Skinned : VertexKind::Rigid;
		}
		static bool pulled(const VertexKind kind) {
			return kind == VertexKind::Clustered || kind == VertexKind::ClusteredSkinned;
		}
		static std::string vertexVariant(const std::string& shader, VertexKind kind);
		// The vertex input of a pipeline of the kind: the registry's streams (VertexStreams::layout), none for the clusters'.
		static VertexLayoutDesc vertexLayout(VertexKind kind);
		// The variant of a fragment shader that draws a group's entities: as it is where words reach it
		// (DrawGroup::worded), SFE_NO_WORDS for the rest (sfe_words.glsl), which leaves out what reads them; and
		// SFE_NO_NEAR_FADE where none of them comes near the camera (DrawGroup::nearFade), which leaves out the near
		// fade's discard (sfe.glsl).
		static std::string fragmentVariant(const std::string& shader, bool worded, bool nearFade);

		const std::vector<DrawGroup>& groups(List list) const { return mLists[static_cast<size_t>(list)].groups; }
		// The instances the list holds now. Its groups outlast their last instance until the list is built again.
		uint32_t instances(List list) const { return mLists[static_cast<size_t>(list)].liveInstances; }
		// The largest entity id any instance has referred to: the culls read its transform.
		ecss::EntityId maxEntity() const { return mMaxEntity; }
		// The entities the last update gave instances, sorted: their transforms have to be on the GPU before this
		// frame draws them, or a reused id draws with whatever its slot held.
		const std::vector<ecss::EntityId>& added() const { return mAdded; }

		// For tests: every entity's references lead to instances it owns, and the ownership counters match the
		// layout. Between updates only.
		bool validate() const;
		uint64_t compactions() const { return mCompactions; }
		// For tests: keep a copy of every upload, so validate() also checks the GPU buffers hold the layout.
		// For tests: batches holding instances of `mesh`, and the most instances in one batch.
		size_t batchesOfMesh(List list, uint32_t mesh) const;
		// The groups of `list` the entity's instances are in, each once, in the order they were added: the dense patch's
		// host's (GeometryPass draws the patch with its first), and for tests.
		std::vector<uint32_t> groupsOf(List list, ecss::EntityId entity) const;
		uint32_t largestBatch(List list) const;
		void trackUploads(bool track) {
			mTrackUploads = track;
			for (auto& data : mLists) {
				data.instanceDirty.all();
				data.batchDirty.all();
			}
		}
		// The group's indirect call. Pipeline, descriptor sets and the vertex and index buffers (bindGeometry) are the
		// caller's.
		void draw(CommandListHandle cmd, const View& view, const DrawGroup& group, bool secondPhase = false) const;
		// The vertex and index buffers the group's draws read, bound after its pipeline (OpenGL keeps them on the pipeline's
		// vertex array): the registry's streams and indices, or a clustered group's the view's cluster indices alone (its
		// vertices pulled). Rebound with each pipeline: a clustered group's pipeline is never another's.
		void bindGeometry(CommandListHandle cmd, const View& view, const DrawGroup& group) const;
		// The voxels the view's last cull listed of the copies in the scene's tree (its second phase's with occlusion), drawn
		// by `pipeline`: voxel.vs and voxel.fs, or their variants for a depth map; its set 0 the pass's, bound already, its
		// set 1 voxelLayout() and set 3 the application's (UserFrameSet) bound here. Outside the cull, after its barrier, in
		// the pass's render pass.
		void drawVoxels(CommandListHandle cmd, const View& view, PipelineHandle pipeline) const;
		// Those of copies with words of their own (`worded`), or of those without: the G-buffer draws each part by its own
		// variant of voxel.fs, those without by SFE_NO_WORDS (SceneCopies::kWithoutWords), as the triangles' bins are.
		void drawVoxels(CommandListHandle cmd, const View& view, PipelineHandle pipeline, bool worded) const;
		DescriptorSetLayoutHandle voxelLayout() const;
		// The pipeline a pass draws the scene's voxels with, made from its own (its render pass, depth, push constants):
		// voxel.vs and voxel.fs with `variant` defined (SFE_VOXEL_CASCADE, SFE_VOXEL_POINT; empty for the G-buffer), set 0
		// `passSet`, the pass's, set 1 voxelLayout(), set 3 the application's (UserFrameSet); no vertex buffer, both sides.
		// Null where any of them is missing.
		PipelineHandle voxelPipeline(GraphicsPipelineDesc desc, DescriptorSetLayoutHandle passSet, std::string_view variant) const;
		// The copies the view's last cull listed as their shapes' impostors (SceneImpostors), drawn by `pipeline` as
		// drawVoxels draws the voxels, with the same sets; and the pipeline a pass draws them with, as voxelPipeline's:
		// impostor.vs and impostor.fs with `variant` defined (SFE_IMPOSTOR_CASCADE, SFE_IMPOSTOR_POINT; empty for the
		// G-buffer).
		void drawImpostors(CommandListHandle cmd, const View& view, PipelineHandle pipeline) const;
		void drawImpostors(CommandListHandle cmd, const View& view, PipelineHandle pipeline, bool worded) const;
		PipelineHandle impostorPipeline(GraphicsPipelineDesc desc, DescriptorSetLayoutHandle passSet, std::string_view variant) const;
		// The device's thread, once a frame before any view is drawn, outside any render pass: the impostors set to be made
		// this frame, made (ImpostorBakePass).
		void bakeImpostors(CommandListHandle cmd);
		// The device's thread, once a frame before its culls: the GPU's milliseconds over the passes that draw the scene's
		// views as last measured (negative for none), for the error budget (GeometryBudget, Params Geometry/budget*), which
		// every error the views pick their levels and voxels by is then multiplied by.
		void stepBudget(float ms);
		const GeometryBudget& budget() const { return mBudget; }
		// The copies in the scene's tree.
		const SceneCopies& copies() const { return *mCopies; }

		static constexpr uint32_t kMaxSpheres = kSfeViewShapes;
		// Instances per batch before another batch of the same mesh is started. Glass stays one batch: it is sorted as one.
		// The cull walks a batch's instances in one GPU invocation, so this is its serial loop: at 1024 one cull of
		// 1284 skinned instances took 0.42 ms of GPU time, at 64 0.055 ms, at 16 0.02 ms.
		static constexpr uint32_t kMaxBatchInstances = 16;


	private:
		// Who owns an instance slot: the entity and the index of the slot's reference in mEntityRefs.
		struct Owner {
			ecss::EntityId entity = 0;
			uint32_t ref = 0;
		};
		struct BatchState {
			uint32_t capacity = 0;
			std::vector<Owner> owners; // one per live instance, in slot order
		};
		struct GroupState {
			uint32_t batchCapacity = 0;
			// mesh (glass: 0) -> its batches inside the group. A mesh with many instances is split into several, so
			// the cull, one invocation per batch, still runs in parallel.
			std::unordered_map<uint32_t, std::vector<uint32_t>> batchesByKey;
		};
		struct InstanceRef {
			List list = List::GBuffer;
			uint32_t group = 0;
			uint32_t batch = 0; // inside the group
			uint32_t slot = 0;  // inside the batch
		};

		// Slot ranges to upload. A few separate ranges, so an edit near the start and a batch growing at the end do
		// not upload everything between them; ranges close together are merged to keep the list short.
		struct DirtyRanges {
			std::vector<std::pair<uint32_t, uint32_t>> ranges; // [lo, hi), sorted, disjoint
			void add(uint32_t lo, uint32_t hi);
			void all() { ranges.assign(1, { 0, UINT32_MAX }); }
		};

		// Batches keep spare slots, and so do groups: an instance or a batch is appended in place, and only a full
		// one moves to the end with twice the room. What that leaves behind is reclaimed by a full rebuild.
		struct ListData {
			std::vector<DrawGroup> groups;
			BufferHandle instances;
			BufferHandle batches;
			uint32_t instanceCount = 0; // slots on the GPU, holes included
			uint32_t batchCount = 0;

			std::vector<GroupState> groupStates;
			std::unordered_map<std::string, uint32_t> groupByKey;
			std::vector<SfeSceneInstance> instanceMirror;
			std::vector<SfeBatch> batchMirror;
			std::vector<BatchState> batchStates;
			uint32_t liveInstances = 0;
			// Slots some batch or group still owns, spare room included; the rest were left behind by moves.
			size_t ownedInstances = 0;
			size_t ownedBatches = 0;
			size_t instanceGpuCapacity = 0;
			size_t batchGpuCapacity = 0;
			DirtyRanges instanceDirty;
			DirtyRanges batchDirty;
			// What was uploaded, when tracking.
			std::vector<SfeSceneInstance> uploadedInstances;
			std::vector<SfeBatch> uploadedBatches;

			// The bins of the copies in the scene's tree: a batch each (SfeBatch::pad 1), a group's batch `local` drawing
			// `mesh`, whole chains of a mesh's levels side by side; by (group, chain's first mesh) the chain's first. `layout`
			// is raised by whatever moves batches (growGroup, compact) or adds bins: the tree is told their places again.
			struct BinPlace {
				uint32_t group = 0;
				uint32_t local = 0;
				uint32_t mesh = 0;
			};
			std::vector<BinPlace> bins;
			std::unordered_map<uint64_t, uint32_t> binByKey;
			uint64_t layout = 0;
			uint64_t layoutSent = UINT64_MAX;
			// The cluster pass's tables as last sent (SceneClusters::setTables): sent again when the layout or a batch changed.
			uint64_t clusterLayoutSent = UINT64_MAX;
		};

		// A shape as place took it, and what its parts resolve to in the lists as they are now (forgotten by a rebuild, which
		// makes the groups and the materials anew): each part's material, which the shape holds a hold of, and its groups.
		struct Shape {
			std::vector<ShapePart> parts;
			Math::Vec3 boundsMin;
			Math::Vec3 boundsMax;
			// Its model's voxels, and for each part as they number them (the order addShape was given) its index in `parts`;
			// UINT32_MAX for one left out.
			std::shared_ptr<const VoxelModel> voxels;
			std::vector<uint32_t> voxelParts;
			// The most room before a posed copy's bones its parts hung from bones read their pose boxes from (MeshVaoRegistry's
			// skinned - 1); 0 for none.
			uint32_t poseBounds = 0;
			// As resolved: whether a part is glass, and the lists its parts are drawn into (1 << List each); whether its
			// parts' bins are made and the tree told of them (SceneCopies::setShape). Whether a copy of it has had words of
			// its own (EntityUser): its parts' groups that read them made too, kept from then on.
			bool glass = false;
			uint32_t kinds = 0;
			bool binned = false;
			bool worded = false;
			struct Resolved {
				uint32_t material = 0;
				uint32_t shadow = UINT32_MAX; // its group in the shadow list, UINT32_MAX for none
				uint32_t glass = UINT32_MAX;  // its group in the glass list, for a transparent one
				// In the G-buffer's, at 2 x worded + near fade: without the near fade and with it, then the two that read
				// the copy's words (UINT32_MAX until the shape is worded).
				uint32_t gbuffer[4]{ UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
			};
			std::vector<Resolved> resolved; // empty until resolved
		};
		// All that is kept of a copy: there are as many as a map has trees, bushes and litter, so whatever follows from this
		// -- its box (spotOf), its model -- is worked out where it is wanted, and whoever needs where it stands asks here.
		struct Placed {
			Math::Affine place;
			uint32_t shape = 0;
			float reach = 0.f;
			bool inTree = false; // in the scene's tree, not the lists
			bool moving = false; // moved within Geometry/stillSeconds: the lists'
			bool posed = false;  // with bones of its own (posePlaced): the lists'
		};
		struct PlacedChange {
			enum class Kind : uint8_t { Place, Unplace, Move, Reshape, Reach, Pose } kind = Kind::Place;
			ecss::EntityId id = 0;
			uint32_t shape = 0;
			float reach = 0.f;
			Math::Affine place;
			std::vector<Math::Mat4> bones; // a pose's
		};
		// The groups a mesh of `material` is drawn in, as addEntity and resolveShape both put it: into the cascades (none:
		// UINT32_MAX), as glass, into the G-buffer. `caster` the mesh it casts with (the glass proxy for glass that has one).
		const RenderMeshData& casterOf(const RenderMeshData& mesh, const ComponentsModule::MaterialComponent& material) const;
		uint32_t shadowGroupOf(const RenderMeshData& caster, const RenderMeshData& mesh, const ComponentsModule::MaterialComponent& material);
		uint32_t transparentGroupOf(const ComponentsModule::MaterialComponent& material);
		uint32_t gbufferGroupOf(const RenderMeshData& mesh, const ComponentsModule::MaterialComponent& material, bool worded, bool nearFade);
		void resolveShape(Shape& shape, GpuMaterialTable& materials);
		void addPlaced(ecss::EntityId id, const Placed& placed, GpuMaterialTable& materials);
		void applyPlacedChanges(GpuMaterialTable& materials);
		// Whether a copy goes in the scene's tree: drawn at any distance, no part of it glass, the tree on.
		bool treeWanted(const Placed& placed, GpuMaterialTable& materials);
		// The first of a chain of `levels` bins in `group` of `list` drawing `mesh` and the levels after it: made the first
		// time it is asked for.
		uint32_t binChain(List list, uint32_t group, uint32_t mesh, uint32_t levels);
		// A shape's parts' bins made and the tree told of them, once while its groups stand.
		void binShape(uint32_t shape, GpuMaterialTable& materials);
		// voxelPipeline's and impostorPipeline's: `shaders` (a path with no extension) .vs and .fs.
		PipelineHandle treePipeline(GraphicsPipelineDesc desc, DescriptorSetLayoutHandle passSet, std::string_view variant,
			const std::string& shaders) const;
		// The copies put in, moved in or taken out of the tree since (mTreeTouched) told to it.
		void flushTree();
		// The bins' batches told to the tree where a list laid its batches out anew.
		void sendBins();
		void setReachOf(ecss::EntityId id, float reach);
		void uploadReach();

		void rebuildAll(GpuMaterialTable& materials);
		void addEntity(ecss::EntityId entity, GpuMaterialTable& materials);
		void removeEntity(ecss::EntityId entity);
		// The copies, entities and placed alike, whose boxes come within reach of the near fade round `camera`, sorted:
		// those already near while within twice the reach, so one at its edge is not moved between groups every frame.
		std::vector<ecss::EntityId> nearFadeEntities(const Math::Vec3& camera, float cameraNear) const;
		// A copy's box in the world, and the squares of the ground it covers (mSquares); a box over more squares than a few
		// (kWideSquares), or that is not a number, is a wide one's (mWide).
		struct Spot {
			Math::Vec3 centre{ 0.f };
			Math::Vec3 half{ 0.f };
		};
		struct Squares {
			int x0 = 0, z0 = 0, x1 = -1, z1 = -1; // none while x1 < x0
			bool wide = false;
			bool operator==(const Squares&) const = default;
		};
		static Squares squaresOf(const Spot& spot);
		// Where a copy placed stands: its shape's box, turned as it is.
		Spot spotOf(const Placed& placed) const;
		// The copy, entity or placed, out of the squares it stood in and into those it stands in; null for nowhere.
		void moveSpot(ecss::EntityId id, const Spot* was, const Spot* now);
		// An entity's box kept (mSpots); dropped with its instances.
		void setSpot(ecss::EntityId id, const Spot& spot);
		void dropSpot(ecss::EntityId id);
		// An entity's spot from its box in the world (AABBComponent, its meshes' boxes together); dropped where it has none.
		void spotEntity(ecss::EntityId entity);
		uint32_t groupFor(List list, const std::string& key, DrawGroup&& prototype);
		void addInstance(std::vector<InstanceRef>& refs, ecss::EntityId entity, List list, uint32_t group, uint32_t batchKey, const SfeSceneInstance& record);
		void removeInstance(const InstanceRef& ref);
		void growBatch(ListData& data, uint32_t batch, uint32_t capacity);
		void growGroup(ListData& data, uint32_t group, uint32_t capacity);
		void compact(ListData& data);
		void uploadList(ListData& data, const char* name);
		// First slot and count of a glass group's one batch.
		std::pair<uint32_t, uint32_t> transparentRange(uint32_t group) const;
		SfeCullView frustumParams(const FrustumModule::Frustum& frustum) const;
		bool cull(CommandListHandle cmd, List list, View& view, SfeCullView& params);
		// The cull's dispatch alone, without the pack after it: the slot of its params, or -1 when nothing is drawn.
		int dispatchCull(CommandListHandle cmd, List list, View& view, SfeCullView& params, const ShadowSide& side);
		// The cull's commands of one phase packed, a group's live ones first, for each view with the slot of its cull:
		// every view's stretches counted, a barrier, then every view's written. After a barrier on the culls.
		void pack(CommandListHandle cmd, const ListData& data, const std::vector<std::pair<View*, uint32_t>>& views, bool secondPhase);
		// Grows the view's output buffers to `instances` / `commands` entries and writes its parameters. Returns the
		// index of this frame's (and phase's) params and set.
		static void fillLodOrigin(SfeCullView& params);
		uint32_t prepareView(View& view, uint32_t instances, uint32_t commands, const SfeCullView& params);

		std::atomic<bool> mDirty{ true };
		std::array<ListData, static_cast<size_t>(List::Count)> mLists;
		std::unordered_map<ecss::EntityId, std::vector<InstanceRef>> mEntityRefs;
		std::vector<ecss::EntityId> mAdded;
		GeometryBudget mBudget;
		double mBudgetAt = -1.0; // seconds, when it was last stepped
		ecss::EntityId mMaxEntity = 0;
		uint64_t mCompactions = 0;
		// The table instances hold references in, for removals; set by update.
		GpuMaterialTable* mMaterials = nullptr;
		bool mTrackUploads = false;
		std::mutex mPendingMutex;
		std::vector<ecss::EntityId> mPending;
		std::vector<ecss::EntityId> mPendingBones; // markBones', under mPendingMutex
		std::vector<ecss::EntityId> mPendingBounds; // markBounds', under mPendingMutex
		std::vector<ecss::EntityId> mOutlined;
		// The entities near the camera, sorted: drawn by the near fade's groups (DrawGroup::nearFade, nearFadeEntities).
		std::vector<ecss::EntityId> mNearFade;
		RenderMeshData mGlassShadowProxy;

		// The scene's tree, asking where a copy stands of mPlaced.
		std::unique_ptr<SceneCopies> makeCopies();
		// The copies in the scene's tree, and those whose place in it changed this update.
		std::unique_ptr<SceneCopies> mCopies;
		std::vector<ecss::EntityId> mTreeTouched;
		bool mTreeOn = true; // Params Geometry/tree as the lists were last built, where the walk's pipelines are made
		bool mTreeRefusalSaid = false;

		// The cluster pass (DrawGroup::clustered), and Params Geometry/clusterDraw as the lists were last built.
		std::unique_ptr<SceneClusters> mClusters;
		bool mClustersOn = true;
		bool mClustersRefusalSaid = false;
		// Whether a group of the mesh, of the list, drawn by the material's shaders, is drawn by the mesh's clusters.
		bool clusteredGroup(List list, const RenderMeshData& mesh, const ComponentsModule::MaterialComponent& material) const;
		// A mesh's levels a group puts copies under: its chain's, or its first alone for a clustered group (the clusters
		// are its levels).
		static uint32_t levelsIn(const DrawGroup& group, const RenderMeshData& mesh);
		// The cluster pass's tables of the list, as its clustered groups' batches lie now.
		void sendClusterTables(ListData& data, List list);

		// The copies placed without an entity (place).
		std::vector<Shape> mShapes;
		Paged<Placed> mPlaced; // by id
		std::vector<PlacedChange> mPlacedChanges; // main thread, applied by update
		std::vector<ecss::EntityId> mMoved;
		// The copies' poses (posePlaced), and those the last update gave or took away.
		std::unordered_map<ecss::EntityId, std::vector<Math::Mat4>> mPoses;
		std::vector<ecss::EntityId> mPosed;
		std::vector<ecss::EntityId> mUnposed;
		// When each copy that moves last moved, steady seconds: the lists' until it has lain still (Placed::moving).
		std::unordered_map<ecss::EntityId, double> mMoving;
		// Ids unplaced by an update, taken again by later copies (place).
		std::vector<ecss::EntityId> mFreed;
		std::mutex mFreedMutex;
		// Where every copy drawn stands, for the near fade: the entities' boxes in the world, by id (a placed copy's is worked
		// out, spotOf), and the ids of both by the 16 m squares of the ground each one's box covers, every square it covers; a
		// wide one in a list of its own, which every look round goes through.
		std::unordered_map<ecss::EntityId, Spot> mSpots;
		std::unordered_map<int64_t, std::vector<ecss::EntityId>> mSquares;
		std::vector<ecss::EntityId> mWide;
		// How far from the player's camera each id is drawn (place's reach; 0 any distance), by id, bound to the culls at 34.
		std::vector<float> mReach;
		DirtyRanges mReachDirty;
		BufferHandle mReachBuffer;
		size_t mReachCapacity = 0;

		// The registry's mesh table as it went up for the frame (MeshVaoRegistry::sendTable).
		BufferHandle mMeshes;

		DescriptorSetLayoutHandle mCullLayout;
		PipelineHandle mCullPipeline;
		DescriptorSetLayoutHandle mPackLayout;
		PipelineHandle mPackCountPipeline;
		PipelineHandle mPackPipeline;
		DescriptorSetLayoutHandle mHizLayout;
		PipelineHandle mHizPipeline;
		BufferHandle mEmptyBuffer; // bound where a cull without occlusion has no buffer
		// The pyramid's layout has both a plain depth texture and a depth array; whichever the build does not read
		// gets one of these, since every binding of a set has to hold something.
		TextureHandle mEmptyDepth;
		TextureHandle mEmptyDepthArray;
		SamplerHandle mEmptySampler;
		DescriptorSetLayoutHandle mGlassLayout;
		PipelineHandle mGlassPipeline;
		// measureNeed's: per frame slot the buffer measured into on the device -- a material's four words, then from meshBase
		// a mesh id's two --, the one it is copied into to be read back as the slot comes round, and its sets, one a list
		// measured.
		struct NeedSlot {
			BufferHandle work;
			BufferHandle need;
			size_t capacity = 0;        // words
			uint32_t words = 0;         // measured into it and not read yet; 0 none
			uint32_t materialWords = 0; // of them the materials', from the start
			uint32_t meshBase = 0;      // and the meshes', from here
			uint32_t meshWords = 0;
			uint64_t frame = 0;         // the frame (SFE::Pending's) whose world it measured
			std::array<DescriptorSetHandle, 3> sets{};
			std::array<std::array<uint32_t, 8>, 3> boundIds{};
		};
		DescriptorSetLayoutHandle mNeedLayout;
		PipelineHandle mNeedPipeline;
		std::vector<NeedSlot> mNeedSlots;
		// Its own pipelines' shaders, let go of with them.
		std::vector<ShaderModuleHandle> mModules;
		ShaderModuleHandle keepModule(ShaderModuleHandle module);
	};
}
