#include "MeshStreaming.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

#include <json/value.h>

#include "MeshStreamingPlan.h"
#include "MeshVaoRegistry.h"
#include "core/Params.h"
#include "core/Pending.h"
#include "logsModule/logger.h"
#include "multithreading/Tasks.h"

namespace SFE::MeshStreaming {
	namespace {
		constexpr double kMiB = 1024.0 * 1024.0;

		// The numbers streaming is tuned by (Params group "Geometry"; their values in the application's numbers file).
		struct Tuning {
			bool& stream;
			float& budgetMiB;
			float& frameMiB;
			float& keepSeconds;
			int& measureEvery;
			float& planSeconds;
		};

		Tuning& tuning() {
			static Tuning numbers{
				Params::value("Geometry", "stream", true, { "Models' finer levels of detail held on the device only as the screen "
					"asks, the coarsest always: off, every level of every model (a model put up while it is off is held whole for "
					"good, the rest read in whole)" }),
				Params::value("Geometry", "streamBudgetMiB", 1024.f, { "What the meshes' vertices and indices may take on the "
					"device together, the coarsest levels and the meshes held whole in it: past it the finer levels give way, the "
					"unseen first", 64.f, 16384.f }),
				Params::value("Geometry", "streamFrameMiB", 32.f, { "The most of the meshes' finer levels sent to the device in "
					"a frame (one chain's at least)", 1.f, 512.f }),
				Params::value("Geometry", "streamKeepSeconds", 20.f, { "A mesh's finer levels no longer asked for kept this long "
					"while the budget has room for them", 0.f, 300.f }),
				Params::value("Geometry", "streamMeasureEvery", 4, { "Frames between two measures of what the scene's copies ask "
					"of their meshes' levels", 1.f, 60.f }),
				Params::value("Geometry", "streamPlanSeconds", 0.1f, { "Seconds between two plans of which levels to hold", 0.f, 2.f }),
			};
			return numbers;
		}

		double seconds() {
			static const auto start = std::chrono::steady_clock::now();
			return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		}

		std::mutex gMutex;
		Screen gScreen;
		std::atomic<uint64_t> gFrame{ 0 };
		// The frame (SFE::Pending's) the measure was last asked on, the one whose world the last measure read in was of, and
		// the one the last plan was made by: what the levels asked for take in.
		std::atomic<uint64_t> gLookedOn{ 0 };
		std::atomic<uint64_t> gMeasuredOn{ 0 };
		std::atomic<uint64_t> gPlannedOn{ 0 };
		std::atomic<bool> gPlanning{ false };
		// The last plan's.
		Fit gFit;
		uint64_t gAsked = 0;
		uint64_t gHeld = 0;
		uint64_t gBudget = 0;
		bool gOver = false;
		bool gRootsOver = false;
		bool gToldRoots = false;
		uint64_t gPlans = 0;
		double gPlanMs = 0.0;
		std::atomic<uint64_t> gSent{ 0 };

		void planStep() {
			const auto& numbers = tuning();
			auto* registry = MeshVaoRegistry::instance();
			const auto started = std::chrono::steady_clock::now();
			Screen screen;
			Fit last;
			{
				std::lock_guard lock(gMutex);
				screen = gScreen;
				last = gFit;
			}
			const uint64_t measuredOn = gMeasuredOn.load();
			std::vector<uint32_t> ids;
			const double now = seconds();
			auto chains = registry->streamChains(now, screen, ids);
			const auto status = registry->streamStatus();
			PlanSettings settings;
			settings.keepSeconds = (std::max)(0.f, numbers.keepSeconds);
			settings.screen = screen;
			const auto budget = static_cast<uint64_t>((std::max)(0.f, numbers.budgetMiB) * kMiB);
			// What is held for good counts against the budget first: the finer levels have what it leaves.
			const bool rootsOver = status.fixedBytes > budget;
			settings.budget = rootsOver ? 0 : budget - status.fixedBytes;
			if (!numbers.stream) {
				for (auto& chain : chains) {
					chain.pinned = 0;
				}
				settings.budget = UINT64_MAX;
			}
			const auto made = plan(chains, settings, last, now);
			std::vector<std::pair<uint32_t, uint32_t>> changes;
			changes.reserve(made.changes.size());
			size_t drops = 0;
			for (const auto& change : made.changes) {
				changes.emplace_back(ids[change.chain], change.level);
				drops += change.level > chains[change.chain].held ? 1 : 0;
			}
			registry->streamPlan(std::move(changes), drops);
			const bool tell = rootsOver && !gToldRoots;
			{
				std::lock_guard lock(gMutex);
				gFit = made.fit;
				gAsked = made.asked;
				gHeld = made.held;
				gBudget = settings.budget;
				gOver = made.over;
				gRootsOver = rootsOver;
				gToldRoots = gToldRoots || rootsOver;
				++gPlans;
				gPlanMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
			}
			gPlannedOn.store(measuredOn);
			if (tell) {
				LogsModule::Logger::LOG_WARNING("MeshStreaming: what the meshes hold for good, their coarsest levels and the meshes "
					"held whole (%.0f MiB), is past Geometry/streamBudgetMiB (%.0f MiB): every streamed chain is held at its coarsest, "
					"and the scene has more than its budget holds", static_cast<double>(status.fixedBytes) / kMiB, numbers.budgetMiB);
			}
		}

		void maybePlan() {
			static double last = -1.0;
			const double now = seconds();
			if (last >= 0.0 && now - last < tuning().planSeconds) {
				return;
			}
			if (gPlanning.exchange(true)) {
				return;
			}
			last = now;
			const auto handle = Tasks::run([] {
				planStep();
				gPlanning = false;
			}, Tasks::Priority::Background, "Mesh streaming plan");
			if (!handle.valid()) {
				gPlanning = false;
			}
		}

		// The chains on their way and asked for, told to what waits for the picture (SFE::Pending), by the last plan, whose
		// measure's frame they take in while the frames are measured; with streaming off, or no frame measured (none is
		// drawn), every level asked for is in the count as it is.
		const Pending::Source gPending("meshes", [] { return pending(); }, [] {
			return !tuning().stream || Pending::onDevice(gLookedOn.load()) == Pending::kCurrent ? Pending::kCurrent : gPlannedOn.load();
		});
	}

	bool on() {
		return tuning().stream;
	}

	uint32_t measure(const float lodPixels, const float lodLostPixels) {
		const auto& numbers = tuning();
		const uint64_t frame = ++gFrame;
		gLookedOn.store(Pending::drawn());
		{
			std::lock_guard lock(gMutex);
			gScreen = { (std::max)(lodPixels, 0.01f), (std::max)(lodLostPixels, 0.01f) };
		}
		maybePlan();
		if (!numbers.stream || frame % static_cast<uint64_t>((std::max)(1, numbers.measureEvery)) != 0) {
			return 0;
		}
		const size_t count = MeshVaoRegistry::instance()->meshCount();
		if (count <= 1) {
			// None to measure: what none asks for is known now.
			gMeasuredOn.store(Pending::drawn());
			return 0;
		}
		return static_cast<uint32_t>(count);
	}

	void measured(const uint32_t* words, const uint32_t count, const uint64_t frame) {
		MeshVaoRegistry::instance()->streamNeed(words, count);
		gMeasuredOn.store(frame);
	}

	void unmeasured(const uint64_t frame) {
		gMeasuredOn.store(frame);
	}

	void frame(const uint32_t framesInFlight) {
		const auto bytes = static_cast<uint64_t>((std::max)(1.f, tuning().frameMiB) * kMiB);
		gSent += MeshVaoRegistry::instance()->streamFrame(bytes, framesInFlight);
	}

	Held::Held(std::vector<std::pair<uint32_t, uint32_t>> levels) : mLevels(std::move(levels)) {
		auto* registry = MeshVaoRegistry::instance();
		for (const auto& [id, level] : mLevels) {
			registry->hold(id, level, 1);
		}
	}

	Held::~Held() {
		release();
	}

	Held::Held(Held&& other) noexcept : mLevels(std::move(other.mLevels)) {
		other.mLevels.clear();
	}

	Held& Held::operator=(Held&& other) noexcept {
		if (this != &other) {
			release();
			mLevels = std::move(other.mLevels);
			other.mLevels.clear();
		}
		return *this;
	}

	bool Held::ready() const {
		auto* registry = MeshVaoRegistry::instance();
		for (const auto& [id, level] : mLevels) {
			if (!registry->holds(id, level)) {
				return false;
			}
		}
		return true;
	}

	void Held::release() {
		if (mLevels.empty()) {
			return;
		}
		auto* registry = MeshVaoRegistry::instance();
		for (const auto& [id, level] : mLevels) {
			registry->hold(id, level, -1);
		}
		mLevels.clear();
	}

	size_t pending() {
		return MeshVaoRegistry::instance()->streamPending();
	}

	Json::Value report() {
		const auto status = MeshVaoRegistry::instance()->streamStatus();
		const auto& numbers = tuning();
		Json::Value out;
		const auto mib = [](const uint64_t bytes) { return static_cast<double>(bytes) / kMiB; };
		out["on"] = numbers.stream;
		out["budgetMiB"] = numbers.budgetMiB;
		out["capacityMiB"] = mib(status.capacityBytes);
		out["fixedMiB"] = mib(status.fixedBytes);
		out["streamedMiB"] = mib(status.streamedBytes);
		out["retiredMiB"] = mib(status.retiredBytes);
		out["freeMiB"] = mib(status.freeBytes);
		out["largestFreeMiB"] = mib(status.largestFreeBytes);
		out["freePieces"] = static_cast<Json::UInt64>(status.freePieces);
		out["relaid"] = static_cast<Json::UInt64>(status.relaid);
		out["fixedRoomMiB"] = mib(status.fixedRoomBytes);
		out["pieceRoomMiB"] = mib(status.pieceRoomBytes);
		out["plannedMiB"] = mib(status.plannedBytes);
		out["chains"] = static_cast<Json::UInt64>(status.chains);
		for (uint32_t level = 0; level < kMostLevels; ++level) {
			out["chainsByLevelHeld"].append(static_cast<Json::UInt64>(status.byHeld[level]));
		}
		out["changesLeft"] = static_cast<Json::UInt64>(status.changesLeft);
		out["finerLeft"] = static_cast<Json::UInt64>(status.finerLeft);
		out["sentMiB"] = mib(gSent.load());
		std::lock_guard lock(gMutex);
		Json::Value last;
		last["fitSeen"] = gFit.seen;
		last["fitUnseen"] = gFit.unseen;
		last["askedMiB"] = mib(gAsked);
		last["heldMiB"] = mib(gHeld);
		last["streamedBudgetMiB"] = gBudget == UINT64_MAX ? -1.0 : mib(gBudget);
		last["pinnedOver"] = gOver;
		last["fixedOverBudget"] = gRootsOver;
		last["plans"] = static_cast<Json::UInt64>(gPlans);
		last["ms"] = gPlanMs;
		out["lastPlan"] = last;
		return out;
	}
}
