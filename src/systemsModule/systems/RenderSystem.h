#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

#include "assetsModule/modelModule/BoundingVolume.h"
#include "componentsModule/ArmatureComponent.h"
#include "componentsModule/OutlineComponent.h"
#include "componentsModule/TransformComponent.h"
#include "systemsModule/SystemBase.h"
#include "renderModule/renderPasses/RenderPass.h"
#include "renderModule/DeviceLife.h"
#include "renderModule/FrameBlackboard.h"
#include "renderModule/AmbientVolumes.h"
#include "renderModule/SceneLights.h"
#include "renderModule/GpuMaterialTable.h"
#include "renderModule/GpuScene.h"

namespace SFE {
	namespace Render {
		class Renderer;
		class PassList;
		class Resources;
		struct PassEntry;
	}
}

namespace SFE::SystemsModule {

	enum class RenderMode {
		DEFAULT,
		WIREFRAME,
		NORMALS,
	};

	struct RenderMatrices {
		Math::Mat4 projection = {};
		Math::Mat4 view = {};
		Math::Mat4 PV = {}; // jittered, what the rasterizer uses
		// Unjittered, this frame and the last: the G-buffer's motion vectors are the difference of the two, and
		// the jitter would show up in them as a wobble that TAA then chases.
		Math::Mat4 PVNoJitter = {};
		Math::Mat4 prevPVNoJitter = {};
		// The scene's wind for the vertex shaders: xz the unit direction it blows along, y its strength, w the clock in
		// seconds. The one before is last frame's, so a swaying leaf's motion vector is right too.
		Math::Vec4 wind = {};
		Math::Vec4 windBefore = {};
		// Of the matrices above, as the GPU gets them: screen passes put world positions back together from depth.
		Math::Mat4 invProjection = {};
		Math::Mat4 invView = {};
		// The ground drawn dense near the camera (TerrainPatch) as its producer published it in prepare: x how deep it is
		// lowered at most, w its host (a float, -1 none), its mesh's grid and its square; its heights are binding 35 of the
		// frame set. Written after every pass's prepare (updateTerrainPatch). Mirrors SFE_SHARED_MATRICES (sfe.glsl) member
		// for member.
		Math::Vec4 patchDeepest = {};
		Math::Vec4 patchGrid = {};
		Math::Vec4 patchSquare = {};
		// The picture drawn: width and height in pixels, then one over each. Written with the three above.
		Math::Vec4 screen = {};
		// The way towards the sun, of unit length, w 1 (0 with no sun this frame: then straight up). Written with them.
		Math::Vec4 sun = {};
		// x the levels the surfaces' textures are read finer by, where the temporal resolve draws the render up (-1 at
		// half). Written with them.
		Math::Vec4 detail = {};
	};

	struct GraphicsSettings {
		bool ssao = true;
		bool ssr = true;
		bool volumetric = true;
		bool taa = true;
		bool dof = false;
		bool bloom = true;
		bool sheen = true;
		bool sss = true;
		bool contactGi = false;

		float ssrDistance = 12.f;

		float volumetricDensity = 0.004f;
		float volumetricIntensity = 1.5f;
		float volumetricAnisotropy = 0.68f;
		float volumetricDistance = 90.f;

		// History weight. Must stay high enough that the jitter pattern averages out over its 8
		// phases -- at 0.72 the resolve settles in ~3.6 frames and the pattern shows as shimmer.
		float taaBlend = 0.92f;

		float dofFocus = 18.f;
		float dofRange = 28.f;
		float dofBlur = 3.5f;

		float bloomStrength = 0.12f;
		float exposure = 1.12f;
		float chromaticAberration = 0.f;
		// Contrast adaptive sharpening after the tonemap: 0 leaves the image as TAA resolved it, 1 is as far
		// as the filter goes before it starts ringing.
		float sharpness = 0.5f;
		// The eye following the scene's brightness: exposure then only nudges it.
		bool autoExposure = true;
		float adaptationSpeed = 1.5f; // per second
		float flareStrength = 0.6f;
		// The grade: -1 cool .. 1 warm, and saturation and contrast around 1; none by default.
		float warmth = 0.f;
		float saturation = 1.f;
		float contrast = 1.f;

		float fogStart = 0.82f;
		// Metres the camera sees at most: its far plane. Past it the scene fades into the haze, and nothing further
		// out is drawn at all.
		float viewDistance = 3000.f;
		// 0 still air, 1 a strong breeze; below 0 the scene's own wind.
		float windStrength = -1.f;
		float glassRoughness = 0.02f;

		float sheenStrength = 0.85f;
		float rimStrength = 0.7f;
		float sssWrap = 0.85f;
		float sssStrength = 0.65f;
		// Metres a tap of the light spread under the skin (sss.fs), the red reaching three taps.
		float sssRadius = 0.003f;
		float contactStrength = 0.55f;
		float contactDistance = 8.f;
		float contactThickness = 0.12f;
		float giStrength = 0.12f;
		float giRadius = 0.45f;

		float sunIntensity = 3.2f;
		float iblStrength = 1.f;
		float shadowAmbient = 0.42f;
		// The ambient occlusion (ssao.fs, horizon based): how far round a point it looks for what covers it and how thick
		// it takes what stands in front to be, in metres; the power its visibility is raised to, and the share of it the
		// sun's light takes as well (painted: a crease is dark in the sun too); the least of it foliage keeps (a leaf, a
		// blade of grass).
		float ssaoRadius = 1.5f;
		float ssaoThickness = 0.5f;
		float ssaoIntensity = 1.5f;
		float ssaoSun = 0.7f;
		float ssaoFoliageFloor = 0.85f;
		// The sun's shadow (deferred_shading.fs): sharp where it leaves what casts it, wider the further it falls -- the
		// sun's width, as the penumbra's metres a metre from the caster -- up to the widest penumbra, metres.
		float shadowSunWidth = 0.04f;
		float shadowPenumbraMost = 0.5f;
		// The casters' depth pushed off the sun by this many times their own depth's change across a texel, up to the
		// most, metres (CascadedShadowPass): a triangle of a coarse mesh just turned from the sun is in the map, and lit
		// beside it compared with itself, it shadowed itself in facets along the edge the light leaves.
		float shadowSlopeBias = 3.f;
		float shadowSlopeBiasMost = 0.02f;
		// The share of the sun a tree's or a plant's leaves let through to what lies under them (cascadeShadowMap.fs).
		float shadowLeafLight = 0.f;
		// How many times a second each cascade of the sun's shadow is drawn anew at most, 0 every frame
		// (CascadedShadowPass).
		float shadowRefreshRate = 0.f;

		// The pixels on screen a coarser level of a model may change from the full one (its simplifier's error, a share of
		// its extent, times the extent in pixels) for it to be drawn: smaller keeps the detail further.
		float lodPixels = 2.f;
		// And the widest a piece of it may look, in the same pixels, for a coarser level that has none of it left: a twig
		// gone leaves a stroke out of the picture where an edge moved as far keeps its shape.
		float lodLostPixels = 1.f;
		// Metres from the eye to a chunk of the ground past which it is drawn a level coarser (about half its triangles):
		// far off its triangles are a few pixels and shading wastes most of each 2x2 quad; past the view, never.
		float terrainLodDistance = 200.f;
		// The foliage's cut-out leaves drawn for their depth alone before they are shaded, so each pixel of them is shaded
		// once (GeometryPass): 1 on, 0 off.
		float foliagePrepass = 1.f;

		// How much the time of day grades the picture (warm low sun, blue night), 0 none.
		float timeGrade = 0.f;
		// Shafts of light from the sun through the gaps in the clouds and the trees, gathered over the bloom pass; 0 none.
		float sunRays = 0.f;
	};

	struct RenderData {
		Render::AmbientVolumes ambient;
		// The scene's directional lights this frame, brightest first (Render::gatherDirectionalLights): the first is the key.
		std::vector<Render::DirectionalLight> directional;
		// The exposure the scene asks for over the settings' (a dull day the eye does not adapt to): 1 each frame before the
		// frame inputs, which may scale it.
		float exposure = 1.f;
		FrustumModule::Frustum mCamFrustum;
		FrustumModule::Frustum mNextCamFrustum;

		RenderMatrices current;
		RenderMatrices next;
		Math::Mat4 prevPV = {};

		Math::Vec3 mCameraPos = {};
		Math::Vec3 mViewDir = {};
		Math::Vec3 mNextCameraPos = {};
		Math::Vec3 mNextViewDir = {};

		MathModule::PerspectiveProjection cameraProjection = {};
		MathModule::PerspectiveProjection nextCameraProjection =  {};

		Render::FrameBlackboard frame;

		Render::BufferHandle transformsSSBO;
		Render::BufferHandle bonesSSBO;
		// What the same entities and bones held last frame, for the motion vectors.
		Render::BufferHandle prevTransformsSSBO;
		Render::BufferHandle prevBonesSSBO;
		Render::BufferHandle cameraMatricesUBO;
		// The camera block for the passes from the temporal resolve on where it draws the picture up to a larger size: the
		// matrices without this frame's jitter, the screen lane the resolved picture's size (ViewportData::postW, postH).
		// TAAPass puts it in cameraMatricesUBO's place for the passes after it; RenderSystem puts the jittered one back
		// each frame.
		Render::BufferHandle cameraMatricesPostUBO;
		Render::DescriptorSetLayoutHandle frameSetLayout;

		RenderMode mRenderType = RenderMode::DEFAULT;
		GraphicsSettings graphics;
		// A sphere the nearest cascade of the sun's shadow is fitted round instead of its slice of the view: xyz its
		// centre, w its radius, 0 for none. The player's own body, so its shadows on itself -- a chin on the throat, the
		// hands on what they hold -- are as fine seen from beside it as from its eyes (CascadeShadowComponent).
		Math::Vec4 shadowFocus = {};

		int taaFrame = 0;
		// This frame's jitter, in the render's pixels: a point drawn where it would be at uv u is at u + jitter / render size.
		float taaJitterX = 0.f;
		float taaJitterY = 0.f;

		// The screen targets the passes hold, by name (Render::Resources): RenderSystem's.
		Render::Resources* resources = nullptr;
		// The scene the passes draw (RenderSystem's). What a pass makes of it in its init it takes from here: while the
		// render system makes its passes it is not yet among the systems, and ECSHandler::getSystem finds none.
		Render::GpuScene* scene = nullptr;
		// Counts up whenever the set of the frame's targets may have changed -- the picture drawn at a new size, a pass
		// made or let go -- so what a pass builds over them and keeps by their ids is built again rather than taken for a
		// texture that has gone. The framebuffers over the lit picture (FinalDepthTargets) the renderer lets go of itself,
		// at the same moment (Resources::targetsChanged).
		uint64_t targetsVersion = 0;
	};

		class RenderDebugInfo : public Singleton<RenderDebugInfo>
	{
	public:
		struct PassTime {
			const char* name = "";
			float cpuMs = 0.f;
			float gpuMs = 0.f; // of the latest frame the GPU finished, where the backend times passes
		};

		size_t objectsRendered = 0;
		size_t verticesRendered = 0;
		size_t cullConsidered = 0;
		size_t cullVisible = 0;
		size_t cullShadow = 0;
		size_t shadowMeshes = 0;
		size_t shadowFbos = 0;
		size_t shadowFbosTotal = 0;
		uint32_t shadowPipeline = 0;
		float shadowIntensity = 0.f;

		static constexpr int kMaxPasses = 64;
		PassTime passTimes[kMaxPasses]{};
		int passCount = 0;
		// The GPU's time of the latest frame it finished, by pass and, where it was marked by pipeline
		// (RenderHardwareInterface::gpuShaderMarks), by the pipelines drawn in the pass: a pass's whole has no shader, and
		// what of a marked pass no pipeline drew is its "other".
		struct GpuTime {
			const char* pass = "";
			const char* shader = nullptr;
			float ms = 0.f;
		};
		std::vector<GpuTime> gpuTimes;
		// gpuTimes made from the spans the RHI read back.
		void takeGpuSpans(const std::vector<Render::RenderHardwareInterface::GpuSpan>& spans);
		// A pass's whole in gpuTimes; 0 if it is not there.
		float gpuMsOf(const char* pass) const;
		float cpuMs = 0.f;
		float prepareMs = 0.f; // the passes' prepare(), before the command list
		float waitMs = 0.f;    // beginning the command list: on Vulkan, waiting for the frame in flight to finish
		float submitMs = 0.f;
		float presentMs = 0.f;
		float gpuMs = 0.f;
		// false: the device has no timestamps (RenderHardwareInterface::timesGpu), so gpuMs and gpuTimes are no time.
		bool gpuTimed = true;
		// The scene's error budget (GeometryBudget): the GPU's time over the passes that draw the scene's views as it judges
		// it (negative before any), what every error they pick by is multiplied by, and whether it gave growth back.
		float geometryMs = -1.f;
		float errorScale = 1.f;
		bool errorHeld = false;

		// The last few seconds of frames, oldest at `historyCursor`, for the graph in the settings window.
		static constexpr int kHistory = 240;
		float frameMsHistory[kHistory]{};
		float gpuMsHistory[kHistory]{};
		int historyCursor = 0;
		void pushFrame(float frameMs, float gpu) {
			frameMsHistory[historyCursor] = frameMs;
			gpuMsHistory[historyCursor] = gpu;
			historyCursor = (historyCursor + 1) % kHistory;
		}

		// instance() is the device's thread's, written as it records a frame. The main thread's copy of it, taken as
		// RenderSystem waits a frame off the device's thread (waitDeviceFrame): what the profiler and the debug windows
		// read while the device's thread writes the next frame's.
		static const RenderDebugInfo& shown();
		static void takeShown();
	};

	class RenderSystem : public ecss::System {
	public:
		explicit RenderSystem(Render::PassList passes);
		~RenderSystem() override;

		void update(float_t dt) override;
		void debugUpdate(float dt) override;
		inline void setRenderType(RenderMode type) { mRenderData.mRenderType = type; }
		inline RenderData& getRenderData() { return mRenderData; }
		Render::DescriptorSetHandle frameSetHandle() const { return frameSet; }
		int renderedFrames() const { return mRenderedFrames; }
		Render::DescriptorSetLayoutHandle frameSetLayoutHandle() const { return frameSetLayout; }

		Render::GpuMaterialTable& materials() { return mMaterials; }
		Render::GpuScene& scene() { return mScene; }
		// The graphics settings as they are set (Params, the Graphics panel, the menu): each frame draws with the copy of
		// them taken as it begins (RenderData::graphics), so what is changed while the device's thread records a frame
		// reaches the next one whole.
		GraphicsSettings& graphicsSettings() { return mGraphics; }
		// The frame the device's thread was given last, if it is still recording it: waited for, the calling thread running
		// what is queued for it meanwhile (Tasks::Handle::wait). Main thread.
		void waitDeviceFrame();
		// Its place in the bone buffer let go, to be found again at the size its skeleton is now (a model read again).
		void forgetBones(ecss::EntityId entity) { releaseBones(entity); }
		Render::BufferHandle transformsBuffer() const { return transforms; }
		Render::BufferHandle bonesBuffer() const { return bones; }
		Render::BufferHandle prevBonesBuffer() const { return prevBones; }

		// Where an entity's bone matrices live in the bone buffer, as many as its armature has. Allocated on first
		// use for an entity with an armature and kept until it is destroyed; count 0 for one without. Main thread.
		// The `bounds` matrices before `offset` hold the pose bounds of its skinned meshes (Armature::poseBoundsCount),
		// written by AnimationComputePass and read by the cull: column 0 xyz the minimum, column 1 the maximum, a
		// minimum above the maximum when there are none.
		struct BoneRange {
			uint32_t offset = 0;
			uint32_t count = 0;
			uint32_t bounds = 0;
		};
		BoneRange boneRange(ecss::EntityId entity);

		// Entities whose animation state may have changed since the last call (sent ANIMATION_UPDATED or
		// ARMATURE_UPDATED, or were destroyed), duplicates possible. Main thread.
		std::vector<ecss::EntityId> takeDirtyAnimations();

		// `entry` put in the list while the renderer runs, right after the entry named `after` (made or not): a pass that
		// is to exist (PassEntry::on, needs) made and initialised at once, and drawn from the next frame in list order;
		// one that is not, made the first frame it is. Refused (false, logged) for an anchor no entry has, a name already
		// in the list, an entry that is disabled or cannot be made. Main thread, between frames.
		bool addRenderPass(Render::PassEntry entry, std::string_view after);
		// Takes the named entry out of the list, its pass let go of first (settlePasses' way: its keys emptied); false
		// when there is none. Main thread, between frames.
		bool removeRenderPass(std::string_view name);
		// The picture drawn at a new size (ViewportData::renderW, renderH): once the device is idle, every pass made makes
		// its targets of the screen's size again (RenderPass::resize). Main thread, between frames.
		void resize();
		// The resolved picture's size (ViewportData::postW, postH) as the frame has it now: the window's where the temporal
		// resolve is on and the render is drawn at another size (Graphics "scale"), the render's otherwise. True when it
		// changed (the passes' targets then to be made again).
		bool settlePostSize();
		// Every entry of the list, made or not, in draw order.
		std::vector<std::string> renderPassNames() const { return mPassNames; }
		// Whether the named pass exists now (PassEntry::on): made, and not let go of since.
		bool passOn(std::string_view name) const;
		// Every entry's pass in draw order, null where it does not exist now, for whoever needs to ask them all something.
		const std::vector<std::unique_ptr<Render::RenderPass>>& renderPasses() const { return mRenderPasses; }
		// The screen targets the passes hold, by name.
		const Render::Resources& resources() const;

		// Readers (AABBSystem, OcTreeSystem) skip a frame while the world is changed off the main thread (a scene reload
		// destroying entities). Mutate sets the flag first, then waits for in-flight readers, so a waiting mutate never
		// blocks readers already running.
		class WorldReadGuard {
		public:
			WorldReadGuard() = default;
			~WorldReadGuard() { reset(); }
			WorldReadGuard(WorldReadGuard&& other) noexcept : mSys(other.mSys) { other.mSys = nullptr; }
			WorldReadGuard& operator=(WorldReadGuard&& other) noexcept {
				if (this != &other) {
					reset();
					mSys = other.mSys;
					other.mSys = nullptr;
				}
				return *this;
			}
			WorldReadGuard(const WorldReadGuard&) = delete;
			WorldReadGuard& operator=(const WorldReadGuard&) = delete;
			explicit operator bool() const noexcept { return mSys != nullptr; }
		private:
			friend class RenderSystem;
			explicit WorldReadGuard(RenderSystem* sys) : mSys(sys) {}
			void reset() {
				if (mSys) {
					mSys->mWorldReaders.fetch_sub(1, std::memory_order_acq_rel);
					mSys = nullptr;
				}
			}
			RenderSystem* mSys = nullptr;
		};

		class WorldMutateGuard {
		public:
			WorldMutateGuard() = default;
			~WorldMutateGuard() { reset(); }
			WorldMutateGuard(WorldMutateGuard&& other) noexcept : mSys(other.mSys) { other.mSys = nullptr; }
			WorldMutateGuard& operator=(WorldMutateGuard&& other) noexcept {
				if (this != &other) {
					reset();
					mSys = other.mSys;
					other.mSys = nullptr;
				}
				return *this;
			}
			WorldMutateGuard(const WorldMutateGuard&) = delete;
			WorldMutateGuard& operator=(const WorldMutateGuard&) = delete;
			explicit operator bool() const noexcept { return mSys != nullptr; }
		private:
			friend class RenderSystem;
			explicit WorldMutateGuard(RenderSystem* sys) : mSys(sys) {}
			void reset() {
				if (mSys) {
					mSys->mWorldMutating.store(false, std::memory_order_release);
					mSys = nullptr;
				}
			}
			RenderSystem* mSys = nullptr;
		};

		WorldReadGuard tryLockWorldRead() {
			if (mWorldMutating.load(std::memory_order_acquire)) {
				return {};
			}
			mWorldReaders.fetch_add(1, std::memory_order_acq_rel);
			if (mWorldMutating.load(std::memory_order_acquire)) {
				mWorldReaders.fetch_sub(1, std::memory_order_acq_rel);
				return {};
			}
			return WorldReadGuard{ this };
		}

		WorldMutateGuard lockWorldMutate() {
			mWorldMutating.store(true, std::memory_order_release);
			while (mWorldReaders.load(std::memory_order_acquire) != 0) {
				std::this_thread::yield();
			}
			return WorldMutateGuard{ this };
		}

		bool isShadowsDebugData() const {
			return mShadowsDebugDataDraw;
		}

		void notify(Task task) override;

		bool mShadowsDebugDataDraw = false;
	private:

		// The frame's part on the device's thread (Render::DeviceThread), the main one going on with the next frame's
		// systems meanwhile: the uploads, the frame recorded and shown -- the scene as gatherScene took it, the passes as
		// each gathered, the channels as they were staged.
		void renderOnDevice(bool resized, const RenderMatrices& gpuMatrices);
		void renderFrame();
		bool shouldRunPass(size_t passIndex) const;
		// `entry` put at `index` in the list, its pass not made yet.
		void placeEntry(Render::PassEntry entry, size_t index);
		// The rule of PassEntry::on and needs, entry by entry in list order: a pass that is to exist and does not is made
		// and initialised, one that exists and is not to is let go of (letGoOf), a reader seeing its giver as this same
		// walk left it; targetsVersion counts up when anything changed. In the constructor, and every frame before it is
		// recorded, after the frame's jitter (from the same graphics.taa) and the scene's update. `tell`: each pass made
		// or let go said in the log, with the frame (not at construction, whose passes the first frame lists).
		void settlePasses(bool tell = true);
		// Whether the entry at `index` is to exist, the keys given before it being `given`.
		bool wanted(size_t index, const std::vector<std::string>& given) const;
		// The pass at `index` -- `pass`, or one its entry makes -- named and initialised; false when it cannot be made (said
		// once: it is not asked again).
		bool makePass(size_t index, std::unique_ptr<Render::RenderPass> pass = {});
		// The pass at `index` destroyed, told of no scene, the keys it gave emptied.
		void letGoOf(size_t index);
		// The set of the frame's targets has changed: targetsVersion counts up, and what the registry built over them goes.
		void targetsChanged();
		// The scene's part of the frame: what changed of it read on the main thread, the world's read lock held, into what
		// goes up (gatherScene), and that put on the device on the device's thread (uploadScene).
		void gatherScene();
		void uploadScene();
		// Whether the walk of settlePasses would make or let go of any pass now.
		bool passesChange() const;
		// The scene's buffers at least `id` + 1 long: when they are not, made larger with the frame's upload, every live
		// transform going up into them.
		void ensureGpuCapacity(ecss::EntityId id);
		void bindGpuFrame();
		// The ground drawn dense (TerrainPatch) as published in prepare: its lanes into this frame's camera block, its
		// heights at binding 35.
		void updateTerrainPatch();
		// This frame's camera block without the jitter, the screen lane the resolved picture's (cameraMatricesPostUBO).
		void updatePostCamera(const Math::Vec4 (&lanes)[6]);
		// Each entity's words (EntityUser) written since the last frame up, and binding 37 the store's buffer.
		void updateEntityWords();
		void createGpuFrameResources(uint32_t slot);
		void createSceneBuffers(size_t capacity);
		// The transforms and poses of `sortedIds` read for the frame's upload (mUpload). `previousToo` also as last
		// frame's, for an entity that has no last frame: no motion on its first one.
		void stageTransforms(const std::vector<ecss::EntityId>& sortedIds, bool previousToo = false);
		void stageBones(const std::vector<ecss::EntityId>& sortedIds);
		void markGpuDirty(std::vector<ecss::EntityId>& list, ecss::EntityId id);

		std::atomic<int> mWorldReaders{ 0 };
		std::atomic<bool> mWorldMutating{ false };

		RenderData mRenderData;
		GraphicsSettings mGraphics; // as set; mRenderData.graphics is the frame's copy of them
		// The frame the device's thread was given last (renderOnDevice), while it may still be recording it: the next
		// frame's update waits for it before it reads or writes anything the frame reads.
		Tasks::Handle mDeviceFrame;
		int mRenderedFrames = 0; // drives the one-shot per-pass dump
		// It keeps no target alive: they go with the passes holding them, whichever goes first.
		std::unique_ptr<Render::Resources> mResources;
		// The list's enabled entries in its order, and each one's pass while it exists (null while it does not).
		std::vector<std::function<void(RenderData&)>> mFrameInputs;
		std::vector<Render::PassEntry> mPassEntries;
		std::vector<std::unique_ptr<Render::RenderPass>> mRenderPasses;
		std::vector<std::string> mPassNames; // one per entry, same order
		std::vector<const char*> mPassZones; // the same names kept for good, the profiler's (Debug::Profiler::intern)

		Render::BufferHandle cameraMatricesUBO;

		// One per frame the RHI keeps in flight.
		uint32_t mGpuFrames = 1;
		std::vector<Render::BufferHandle> mCameraUbo;
		std::vector<Render::BufferHandle> mCameraUboPost;
		std::vector<Render::DescriptorSetHandle> mFrameSet;
		std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> mFrameSetPatchHeights; // frame set id -> the patch's heights written to it
		std::unordered_map<uint32_t, uint32_t> mFrameSetWords; // frame set id -> the entity words' buffer written to it

		// Scene data lives on the GPU in one buffer each, indexed by entity id. Only entities that changed
		// since the last frame are uploaded, through the backend's queued upload path.
		std::mutex mGpuDirtyMutex;
		std::vector<ecss::EntityId> mGpuDirtyTransforms;
		std::vector<ecss::EntityId> mGpuDirtyBones;
		std::vector<ecss::EntityId> mDirtyAnimations;
		Render::GpuMaterialTable mMaterials;
		Render::GpuScene mScene;
		bool mRefreshTransforms = true;

		Render::BufferHandle transforms;
		// Last frame's matrix per entity: a copy of `transforms` taken at the end of every frame, so an entity
		// that did not move has the same matrix in both and one that did has where it was.
		Render::BufferHandle prevTransforms;
		size_t mGpuCapacity = 0;

		// What the frame puts on the device of the scene, read on the main thread (gatherScene, stageTransforms,
		// stageBones) and taken up on the device's thread (uploadScene).
		struct SceneUpload {
			size_t transformCapacity = 0; // the scene's buffers made anew at this size first; 0: as they are
			size_t boneCapacity = 0;      // the bones' buffers made anew at this size first; 0: as they are
			bool bonesGrown = false;      // every pose to go up again once the frame's ranges are all given
			struct Transforms {
				size_t first = 0;
				std::vector<Math::Mat4> matrices;
				bool previousToo = false;
			};
			std::vector<Transforms> transforms;
			struct Bones {
				size_t offset = 0;                 // in matrices, the bounds first
				std::vector<Math::Mat4> slots;
				std::vector<Math::Mat4> previous;  // last frame's; empty: the same as slots
			};
			std::vector<Bones> bones;
		};
		SceneUpload mUpload;

		// Bone matrices pooled by armature, not reserved per entity id: a skinned entity takes exactly its bones.
		// growBones: the pool at `capacity`, made so with the frame's upload; makeBoneBuffers: the device's thread.
		void growBones(size_t capacity);
		void makeBoneBuffers(size_t capacity);
		void releaseBones(ecss::EntityId entity);
		Render::BufferHandle bones;
		// Written by AnimationComputePass, which copies a bone's matrix here before overwriting it.
		Render::BufferHandle prevBones;
		// The bones each hand-posed skeleton was uploaded with last frame, so the motion vectors of one that is
		// written afresh every frame say where its skin actually came from.
		std::unordered_map<ecss::EntityId, std::vector<Math::Mat4>> mLastBones;
		std::unordered_map<ecss::EntityId, BoneRange> mBoneRanges;
		std::vector<BoneRange> mFreeBoneRanges; // sorted by offset, neighbours merged
		size_t mBonesUsed = 0;
		size_t mBoneCapacity = 0;
		std::vector<ecss::EntityId> mDestroyedBones; // under mGpuDirtyMutex

		Render::DescriptorSetLayoutHandle frameSetLayout;
		Render::DescriptorSetHandle frameSet;

		// Its part on the device (Render::DeviceLife): made by the constructor and again after letGoOfDevice, on the device
		// there is then -- the frame's layout and buffers, the channels an application hands the shaders, the scene's lists,
		// the passes --, everything the world holds going up again with the next frame (mEverythingUp); let go of whole,
		// what it was told of the world kept.
		void makeOnDevice();
		void letGoOfDevice();
		bool mEverythingUp = false;
		// Every transform the world holds, its entities' and the copies placed, taken for the frame's upload.
		void stageAllTransforms();
		// Last: left first as the system goes.
		Render::DeviceLife::Membership mDeviceLife;
	};
}
