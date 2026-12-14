#include "SceneClusters.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "core/Engine.h"
#include "debugModule/Profiler.h"
#include "mathModule/Vector.h"

namespace SFE::Render {
	namespace {
		constexpr uint32_t kLocalSize = 64;
		// The most workgroups the walk is dispatched as, each taking a job at a time: as many as the device keeps busy.
		constexpr uint32_t kMostWalkGroups = 4096;

		RenderHardwareInterface* device() {
			return Engine::instance()->rhi();
		}

		uint32_t frameSlots() {
			return (std::max)(1u, device()->framesInFlight());
		}

		void retire(BufferHandle& buffer) {
			if (buffer) {
				device()->destroyBuffer(buffer);
				buffer = {};
			}
		}

		BufferHandle makeBuffer(const size_t size, const BufferUsage usage, const CpuAccess access, const char* name) {
			BufferDesc desc;
			desc.size = (std::max)(size, size_t{ 16 });
			desc.usage = usage;
			desc.cpuAccess = access;
			desc.debugName = name;
			return device()->createBuffer(desc);
		}

		// Room for `needed`, a power of two no less than `least`.
		uint32_t roomFor(const size_t needed, const uint32_t least) {
			size_t room = (std::max)(least, 16u);
			while (room < needed) {
				room *= 2;
			}
			return static_cast<uint32_t>((std::min)(room, size_t{ UINT32_MAX / 4 }));
		}

		// sfe_clusters.glsl's ClusterParams, std430.
		struct Params {
			uint32_t phase = 0;
			uint32_t entries = 0;
			uint32_t drawCount = 0;
			uint32_t phaseOffset = 0;
			uint32_t region = 0;
			uint32_t jobCapacity = 0;
			uint32_t visibleCapacity = 0;
			uint32_t triangleCapacity = 0;
			uint32_t deferredCapacity = 0;
			uint32_t occlusion = 0;
			uint32_t cones = 0;
			float threshold = 1.f;
			float eye[4]{};
			float nearPlane = 0.1f;
			float texelsPerMetre = 0.f;
			uint32_t lodBias = 0;
			uint32_t walkGroups = 1;
			float coneEye[4]{};
			float occlusionViewProj[16]{};
			uint32_t depthWidth = 0;
			uint32_t depthHeight = 0;
			uint32_t levels = 0;
			float lostThreshold = 1.f;
			uint32_t levelOffsets[16]{};
		};
		static_assert(sizeof(Params) == 240);

		// sfe_clusters.glsl's ClusterCounters.
		struct Counters {
			uint32_t jobs;
			uint32_t visible;
			uint32_t triangles;
			uint32_t deferred;
			uint32_t phaseFirst;
			uint32_t askedJobs;
			uint32_t pad[2];
			uint32_t expandArgs[4];
		};
		static_assert(sizeof(Counters) == 48);
		constexpr size_t kExpandArgs = offsetof(Counters, expandArgs);

		// The pass's set 0, as sfe_clusters.glsl declares it.
		constexpr std::array<uint32_t, 20> kBindings = { 1, 2, 26, 29, 30, 31, 33, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 96 };
		// A job's words (sfe_clusters.glsl's ClusterJobs), and a cluster kept for the second phase's (ClusterDeferred): the
		// copy's bones with the rest.
		constexpr size_t kJobWords = 8;
		constexpr size_t kDeferredWords = 8;

		const PipelineBarrier kComputeToCompute{ PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite,
			AccessMask::ShaderRead | AccessMask::ShaderWrite };
		const PipelineBarrier kComputeToIndirect{ PipelineStage::Compute, PipelineStage::DrawIndirect | PipelineStage::Compute,
			AccessMask::ShaderWrite, AccessMask::IndirectCommandRead | AccessMask::ShaderRead | AccessMask::ShaderWrite };
	}

	struct SceneClustersView {
		BufferHandle counters;
		std::vector<BufferHandle> countsBack;
		std::vector<uint8_t> countsWritten;
		BufferHandle jobs;
		BufferHandle pending;
		BufferHandle deferred;
		BufferHandle drawCounts;
		BufferHandle indices;
		// As large as the view's last frames asked (SceneClusters::prepare), and what each list was made for.
		uint32_t jobCapacity = 256;
		uint32_t visibleCapacity = 4096;
		uint32_t triangleCapacity = 1u << 18;
		uint32_t deferredCapacity = 1024;
		uint32_t jobsMade = 0;
		uint32_t visibleMade = 0;
		uint32_t trianglesMade = 0;
		uint32_t deferredMade = 0;
		uint32_t drawsMade = 0;
		// Per frame slot and phase.
		std::vector<BufferHandle> params;
		std::vector<DescriptorSetHandle> sets;
		std::vector<std::vector<uint32_t>> boundIds;

		void slots(const size_t count) {
			if (params.size() < count * 2) {
				params.resize(count * 2);
				sets.resize(count * 2);
				boundIds.resize(count * 2);
			}
			if (countsBack.size() < count) {
				countsBack.resize(count);
				countsWritten.resize(count, 0);
			}
		}

		~SceneClustersView() {
			// None once the engine has gone: its RHI took them with it.
			auto* rhi = Singleton<Engine>::isAlive() ? Engine::instance()->rhi() : nullptr;
			if (!rhi) {
				return;
			}
			for (const auto buffer : { counters, jobs, pending, deferred, drawCounts, indices }) {
				if (buffer) {
					rhi->destroyBuffer(buffer);
				}
			}
			for (const auto* list : { &countsBack, &params }) {
				for (const auto buffer : *list) {
					if (buffer) {
						rhi->destroyBuffer(buffer);
					}
				}
			}
			for (const auto set : sets) {
				if (set) {
					rhi->freeDescriptorSet(set);
				}
			}
		}
	};

	struct SceneClusters::Step {
		std::shared_ptr<SceneClustersView> state;
		uint32_t frameSlot = 0;
		uint32_t set = 0;      // its set and parameters: the frame slot's, the phase's
		uint32_t entries = 0;
		uint32_t draws = 0;
		uint32_t walkGroups = 1;
		bool last = true;      // the view's last phase this frame: its counters read back after it
	};

	SceneClusters::SceneClusters() = default;

	SceneClusters::~SceneClusters() {
		auto* rhi = Singleton<Engine>::isAlive() ? Engine::instance()->rhi() : nullptr;
		if (!rhi) {
			return;
		}
		for (size_t list = 0; list < kLists; ++list) {
			for (const auto buffer : { mBatchBuffers[list], mDrawBuffers[list] }) {
				if (buffer) {
					rhi->destroyBuffer(buffer);
				}
			}
		}
		if (mEmpty) {
			rhi->destroyBuffer(mEmpty);
		}
		for (const auto pipeline : { mGather, mWalk, mWriteDraws, mExpand }) {
			if (pipeline) {
				rhi->destroyGraphicsPipeline(pipeline);
			}
		}
		if (mLayout) {
			rhi->destroyDescriptorSetLayout(mLayout);
		}
		for (const auto module : mModules) {
			rhi->destroyShaderModule(module);
		}
	}

	void SceneClusters::init() {
		auto* rhi = device();
		DescriptorSetLayoutDesc layout;
		for (const uint32_t binding : kBindings) {
			layout.bindings.push_back({ binding, DescriptorType::StorageBuffer, ShaderStage::Compute });
		}
		mLayout = rhi->createDescriptorSetLayout(layout);
		const auto pipeline = [&](const char* shader) {
			ComputePipelineDesc desc;
			desc.compute = rhi->loadShader(ShaderStage::Compute, shader);
			desc.descriptorSetLayouts = { mLayout };
			if (!desc.compute) {
				return PipelineHandle{};
			}
			mModules.push_back(desc.compute);
			return rhi->createComputePipeline(desc);
		};
		mGather = pipeline("shaders/cluster_gather.cs");
		mWalk = pipeline("shaders/cluster_walk.cs");
		mWriteDraws = pipeline("shaders/cluster_draws.cs");
		mExpand = pipeline("shaders/cluster_expand.cs");
		mEmpty = makeBuffer(16, BufferUsage::Storage, CpuAccess::None, "Scene clusters empty");
	}

	RenderHardwareInterface::PipelineMade SceneClusters::made(const char** notMade) const {
		return device()->pipelinesMade({ { "shaders/cluster_gather.cs", mGather }, { "shaders/cluster_walk.cs", mWalk },
			{ "shaders/cluster_draws.cs", mWriteDraws }, { "shaders/cluster_expand.cs", mExpand } }, notMade);
	}

	void SceneClusters::setTables(const uint32_t list, const std::vector<BatchRecord>& batches, const std::vector<DrawRecord>& draws) {
		if (list >= kLists) {
			return;
		}
		auto* rhi = device();
		const auto send = [&](BufferHandle& buffer, size_t& capacity, const void* data, const size_t count, const size_t stride, const char* name) {
			if (!buffer || count > capacity) {
				retire(buffer);
				capacity = roomFor(count + count / 4, 64);
				buffer = makeBuffer(capacity * stride, BufferUsage::Storage, CpuAccess::None, name);
			}
			if (count > 0) {
				rhi->updateBuffer(buffer, 0, count * stride, data);
			}
		};
		send(mBatchBuffers[list], mBatchCapacity[list], batches.data(), batches.size(), sizeof(BatchRecord), "Scene clusters batches");
		send(mDrawBuffers[list], mDrawCapacity[list], draws.data(), draws.size(), sizeof(DrawRecord), "Scene clusters draws");
		mBatches[list] = static_cast<uint32_t>(batches.size());
		mDrawCount[list] = static_cast<uint32_t>(draws.size());
	}

	uint32_t SceneClusters::prepare(std::shared_ptr<SceneClustersView>& state, const uint32_t frameSlot, const bool firstPhase) {
		if (!state) {
			state = std::make_shared<SceneClustersView>();
		}
		auto& view = *state;
		view.slots((std::max<size_t>)(size_t{ frameSlot } + 1, frameSlots()));
		// The second phase writes the lists the first made (none made yet: made now, as a first).
		if (!firstPhase && view.jobs) {
			return view.visibleMade;
		}
		// What this slot's last frame asked for, and a quarter more.
		if (view.countsWritten[frameSlot] && view.countsBack[frameSlot]) {
			view.countsWritten[frameSlot] = 0;
			if (const auto* counts = static_cast<const Counters*>(device()->mapBuffer(view.countsBack[frameSlot], MapMode::Read))) {
				const auto grow = [](uint32_t& capacity, const uint32_t asked) {
					if (asked > capacity) {
						capacity = roomFor(size_t{ asked } + asked / 4, capacity);
					}
				};
				grow(view.jobCapacity, (std::max)(counts->askedJobs, counts->jobs));
				grow(view.visibleCapacity, counts->visible);
				grow(view.triangleCapacity, counts->triangles);
				grow(view.deferredCapacity, counts->deferred);
				device()->unmapBuffer(view.countsBack[frameSlot]);
			}
		}
		// The lists made as large, between frames: a view's two phases write the same ones.
		const auto room = [](BufferHandle& buffer, uint32_t& made, const uint32_t wanted, const size_t stride, const BufferUsage usage,
			const char* name) {
			if (!buffer || made < wanted) {
				retire(buffer);
				made = wanted;
				buffer = makeBuffer(size_t{ made } * stride, usage, CpuAccess::None, name);
			}
		};
		if (!view.counters) {
			// Made zeros: the jobs counted from none at the first gather (cluster_draws.cs starts them again after each).
			view.counters = makeBuffer(sizeof(Counters), BufferUsage::Storage | BufferUsage::Indirect, CpuAccess::None, "Scene clusters counters");
		}
		room(view.jobs, view.jobsMade, view.jobCapacity, kJobWords * sizeof(uint32_t), BufferUsage::Storage, "Scene clusters jobs");
		room(view.pending, view.visibleMade, view.visibleCapacity, 4 * sizeof(uint32_t), BufferUsage::Storage, "Scene clusters drawn");
		room(view.deferred, view.deferredMade, view.deferredCapacity, kDeferredWords * sizeof(uint32_t), BufferUsage::Storage,
			"Scene clusters deferred");
		room(view.indices, view.trianglesMade, view.triangleCapacity, 3 * sizeof(uint32_t), BufferUsage::Storage | BufferUsage::Index,
			"Scene clusters indices");
		return view.visibleMade;
	}

	void SceneClusters::cull(const CommandListHandle cmd, std::shared_ptr<SceneClustersView>& state, const CullInputs& in) {
		if (made() != RenderHardwareInterface::PipelineMade::Made || !state || in.list >= kLists) {
			return;
		}
		SFE_PROFILE_ZONE("Scene clusters");
		auto* rhi = device();
		auto& view = *state;
		const uint32_t draws = mDrawCount[in.list];
		// Each draw's counts, the same through the frame's phases (a new one starts at none: made zeros).
		if (!view.drawCounts || view.drawsMade < draws) {
			retire(view.drawCounts);
			view.drawsMade = roomFor(draws, 64);
			view.drawCounts = makeBuffer(size_t{ view.drawsMade } * 2 * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::None,
				"Scene clusters draw counts");
		}
		const uint32_t set = in.frameSlot * 2 + (in.phase == 2 ? 1u : 0u);
		view.slots(size_t{ in.frameSlot } + 1);
		if (!view.countsBack[in.frameSlot]) {
			view.countsBack[in.frameSlot] = makeBuffer(sizeof(Counters), BufferUsage::None, CpuAccess::Read, "Scene clusters counters back");
		}
		if (!view.params[set]) {
			view.params[set] = makeBuffer(sizeof(Params), BufferUsage::Storage, CpuAccess::Write, "Scene clusters view");
		}
		const uint32_t walkGroups = std::clamp(view.jobsMade, 1u, kMostWalkGroups);
		Params params;
		params.phase = in.phase;
		params.entries = mBatches[in.list];
		params.drawCount = draws;
		params.phaseOffset = in.phaseOffset;
		params.region = in.region;
		params.jobCapacity = view.jobsMade;
		params.visibleCapacity = view.visibleMade;
		params.triangleCapacity = view.trianglesMade;
		params.deferredCapacity = view.deferredMade;
		params.occlusion = in.occlusion ? 1u : 0u;
		params.cones = static_cast<uint32_t>(in.cones);
		params.threshold = in.threshold;
		params.lostThreshold = in.lostThreshold;
		params.eye[0] = in.eye.x;
		params.eye[1] = in.eye.y;
		params.eye[2] = in.eye.z;
		params.eye[3] = in.pixelsPerUnit;
		params.nearPlane = in.nearPlane;
		params.texelsPerMetre = in.texelsPerMetre;
		params.lodBias = in.lodBias;
		params.walkGroups = walkGroups;
		params.coneEye[0] = in.coneEye.x;
		params.coneEye[1] = in.coneEye.y;
		params.coneEye[2] = in.coneEye.z;
		params.coneEye[3] = in.coneWay ? 1.f : 0.f;
		std::memcpy(params.occlusionViewProj, in.occlusionViewProj, sizeof(params.occlusionViewProj));
		params.depthWidth = in.depthWidth;
		params.depthHeight = in.depthHeight;
		params.levels = in.occlusion ? in.levels : 0u;
		std::copy(in.levelOffsets.begin(), in.levelOffsets.end(), params.levelOffsets);
		rhi->updateBuffer(view.params[set], 0, sizeof(params), &params);

		const auto pool = MeshVaoRegistry::instance()->clusterBuffers();
		const auto or_ = [this](const BufferHandle buffer) { return buffer ? buffer : mEmpty; };
		const std::array<BufferHandle, kBindings.size()> buffers = { in.transforms, or_(in.bones), in.meshes, in.visible, in.commands,
			in.cullView, or_(in.pyramid), pool.clusters, pool.nodes, pool.triangles, view.params[set], view.counters, view.jobs, view.pending,
			view.deferred, view.drawCounts, view.indices, or_(mBatchBuffers[in.list]), or_(mDrawBuffers[in.list]), or_(pool.skins) };
		auto& descriptors = view.sets[set];
		if (!descriptors) {
			descriptors = rhi->allocateDescriptorSet(mLayout);
		}
		std::vector<uint32_t> ids;
		ids.reserve(buffers.size());
		for (const auto buffer : buffers) {
			ids.push_back(buffer.id);
		}
		// Written only when a buffer was replaced: a write to a set that is bound costs a copy.
		if (ids != view.boundIds[set]) {
			view.boundIds[set] = std::move(ids);
			std::vector<WriteDescriptor> writes;
			for (size_t i = 0; i < kBindings.size(); ++i) {
				writes.push_back({ .set = descriptors, .binding = kBindings[i], .buffers{ { buffers[i] } } });
			}
			rhi->updateDescriptorSets(writes);
		}

		Step step;
		step.state = state;
		step.frameSlot = in.frameSlot;
		step.set = set;
		step.entries = mBatches[in.list];
		step.draws = draws;
		step.walkGroups = walkGroups;
		step.last = in.phase != 1;
		if (mBatching) {
			mSteps.push_back(std::move(step));
			return;
		}
		record(cmd, { step });
	}

	void SceneClusters::beginViews() {
		mBatching = true;
	}

	void SceneClusters::endViews(const CommandListHandle cmd) {
		mBatching = false;
		if (!mSteps.empty()) {
			record(cmd, mSteps);
			mSteps.clear();
		}
	}

	void SceneClusters::record(const CommandListHandle cmd, const std::vector<Step>& steps) {
		auto* rhi = device();
		const auto run = [&](const PipelineHandle pipeline, const auto& body) {
			rhi->cmdBindPipeline(cmd, pipeline);
			for (const auto& step : steps) {
				rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &step.state->sets[step.set], 1);
				body(step);
			}
		};
		// Each step for every view, one barrier after it for them all. The first waits for what the cull and the walk wrote.
		rhi->cmdPipelineBarrier(cmd, kComputeToCompute);
		run(mGather, [&](const Step& step) { rhi->cmdDispatch(cmd, (std::max)(step.entries, 1u), 1, 1); });
		rhi->cmdPipelineBarrier(cmd, kComputeToCompute);
		run(mWalk, [&](const Step& step) { rhi->cmdDispatch(cmd, step.walkGroups, 1, 1); });
		rhi->cmdPipelineBarrier(cmd, kComputeToCompute);
		run(mWriteDraws, [&](const Step& step) { rhi->cmdDispatch(cmd, ((std::max)(step.draws, 1u) + kLocalSize - 1) / kLocalSize, 1, 1); });
		rhi->cmdPipelineBarrier(cmd, kComputeToIndirect);
		run(mExpand, [&](const Step& step) { rhi->cmdDispatchIndirect(cmd, step.state->counters, kExpandArgs); });
		// The counters of each view's last phase this frame, for its lists' room when its slot comes round.
		if (std::any_of(steps.begin(), steps.end(), [](const Step& step) { return step.last; })) {
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Transfer, AccessMask::ShaderWrite, AccessMask::TransferRead });
			for (const auto& step : steps) {
				if (step.last) {
					rhi->cmdCopyBuffer(cmd, step.state->counters, step.state->countsBack[step.frameSlot], 0, 0, sizeof(Counters));
					step.state->countsWritten[step.frameSlot] = 1;
				}
			}
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Compute, AccessMask::TransferRead, AccessMask::ShaderWrite });
		}
	}

	BufferHandle SceneClusters::indices(const SceneClustersView* state) {
		return state ? state->indices : BufferHandle{};
	}
}
