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
#include "debugModule/Profiler.h"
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
			int& frameChanges;
			float& keepSeconds;
			int& measureEvery;
			float& planSeconds;
			float& pressureMost;
		};

		Tuning& tuning() {
			static Tuning numbers{
				Params::value("Geometry", "stream", true, { "Models' finer levels of detail held on the device only as the screen "
					"asks, the coarsest always: off, every level of every model (a model put up while it is off is held whole for "
					"good, the rest read in whole)" }),
				Params::value("Geometry", "streamBudgetMiB", 1024.f, { "What the meshes' vertices and indices may take on the "
					"device together, the coarsest levels and the meshes held whole in it: past it the finer levels give way, the "
					"unseen first, then the coarsest levels of the models no copy asks for (drawn by their far forms)", 16.f, 16384.f }),
				Params::value("Geometry", "streamFrameMiB", 32.f, { "The most of the meshes' levels on their way to the device at "
					"once, made ready by the workers (one chain's at least)", 1.f, 512.f }),
				Params::value("Geometry", "streamFrameChanges", 256, { "The most meshes whose levels are changed or tried a frame, "
					"on the render thread: where a view is left or another comes thousands are asked at once, the rest wait for "
					"the next frames in the plan's order", 16.f, 65536.f }),
				Params::value("Geometry", "streamKeepSeconds", 20.f, { "A mesh's finer levels no longer asked for kept this long "
					"while the budget has room for them", 0.f, 300.f }),
				Params::value("Geometry", "streamMeasureEvery", 4, { "Frames between two measures of what the scene's copies ask "
					"of their meshes' levels", 1.f, 60.f }),
				Params::value("Geometry", "streamPlanSeconds", 0.1f, { "Seconds between two plans of which levels to hold", 0.f, 2.f }),
				Params::value("Geometry", "streamPressureMost", 16.f, { "How much more of the scene's error its far forms may show "
					"at the most while what its copies ask of the meshes at the least is past streamBudgetMiB: raised measure by "
					"measure while it is, so more copies are drawn by their impostors and voxels and ask for no level; 1 never",
					1.f, 256.f }),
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
		uint64_t gRoots = 0;
		size_t gBare = 0;
		uint64_t gBudget = 0;
		bool gOver = false;
		uint64_t gPlans = 0;
		double gPlanMs = 0.0;
		// How much more of its error the scene's far forms may show (pressure), and the frame (SFE::Pending's) the measure
		// was last asked on when it last changed: it changes again once a measure taken with it is planned by.
		std::atomic<float> gPressure{ 1.f };
		uint64_t gPressureOn = 0;

		void planStep() {
			SFE_PROFILE_ZONE("Mesh streaming plan");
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
			uint64_t budget = static_cast<uint64_t>((std::max)(0.f, numbers.budgetMiB) * kMiB);
			// The buffers keep an eighth of what they hold free, for the pieces moved and those let go of that frames in flight
			// still read: what they hold gets eight ninths of the budget, and the meshes held whole count against it first.
			const uint64_t held = budget / 9 * 8;
			settings.budget = status.wholeBytes > held ? 0 : held - status.wholeBytes;
			if (!numbers.stream) {
				for (auto& chain : chains) {
					chain.pinned = 0;
				}
				settings.budget = UINT64_MAX;
				budget = UINT64_MAX;
			}
			const auto made = plan(chains, settings, last, now);
			std::vector<std::pair<uint32_t, uint32_t>> changes;
			changes.reserve(made.changes.size());
			size_t drops = 0;
			for (const auto& change : made.changes) {
				changes.emplace_back(ids[change.chain], change.level);
				drops += change.level > chains[change.chain].held ? 1 : 0;
			}
			registry->streamPlan(std::move(changes), drops, budget);
			bool tell = false;
			{
				std::lock_guard lock(gMutex);
				// Told once each time it comes past the budget.
				tell = made.over && !gOver;
				gFit = made.fit;
				gAsked = made.asked;
				gHeld = made.held;
				gRoots = made.roots;
				gBare = made.bare;
				gBudget = settings.budget;
				gOver = made.over;
				++gPlans;
				gPlanMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
			}
			gPlannedOn.store(measuredOn);
			// Even what is asked at the least past the budget: the scene draws more of its copies by their far forms, which ask
			// for no level, till it fits; once it fits well inside, back toward as the threshold says.
			{
				std::lock_guard lock(gMutex);
				const float most = numbers.stream ? numbers.pressureMost : 1.f;
				const float was = gPressure.load();
				const float pressure = measuredOn > gPressureOn ? pressureAfter(was, made, settings, most) : (std::min)(was, (std::max)(1.f, most));
				if (pressure != was) {
					gPressureOn = gLookedOn.load();
				}
				gPressure.store(pressure);
			}
			if (tell) {
				LogsModule::Logger::LOG_WARNING("MeshStreaming: what the scene's copies ask for at the least -- the coarsest levels of "
					"the models they draw by their triangles, %.0f MiB with what draws a model by itself, and the meshes held whole, "
					"%.0f MiB -- is past eight ninths of Geometry/streamBudgetMiB (%.0f MiB; the rest kept free for the pieces moved): "
					"all of it held all the same, every finer level and every "
					"model no copy asks for let go of, and the scene draws more of its copies by their far forms till it fits "
					"(up to Geometry/streamPressureMost)", static_cast<double>(made.least) / kMiB, static_cast<double>(status.wholeBytes) / kMiB,
					numbers.budgetMiB);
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

	float pressure() {
		return gPressure.load();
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
		MeshVaoRegistry::instance()->streamFrame(bytes, framesInFlight, static_cast<size_t>((std::max)(1, tuning().frameChanges)));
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
		out["plannedMiB"] = mib(status.plannedBytes);
		out["wholeMiB"] = mib(status.wholeBytes);
		out["rootsMiB"] = mib(status.rootBytes);
		out["streamedMiB"] = mib(status.streamedBytes);
		out["retiredMiB"] = mib(status.retiredBytes);
		out["freeMiB"] = mib(status.freeBytes);
		out["largestFreeMiB"] = mib(status.largestFreeBytes);
		out["freePieces"] = static_cast<Json::UInt64>(status.freePieces);
		out["chains"] = static_cast<Json::UInt64>(status.chains);
		out["bare"] = static_cast<Json::UInt64>(status.bare);
		for (uint32_t level = 0; level < kMostLevels; ++level) {
			out["chainsByLevelHeld"].append(static_cast<Json::UInt64>(status.byHeld[level]));
		}
		out["changesLeft"] = static_cast<Json::UInt64>(status.changesLeft);
		out["finerLeft"] = static_cast<Json::UInt64>(status.finerLeft);
		out["onTheirWay"] = static_cast<Json::UInt64>(status.onTheirWay);
		out["sentMiB"] = mib(status.sentBytes);
		out["movedMiB"] = mib(status.movedBytes);
		out["resized"] = static_cast<Json::UInt64>(status.resized);
		out["clearings"] = static_cast<Json::UInt64>(status.clearings);
		std::lock_guard lock(gMutex);
		Json::Value last;
		last["fitSeen"] = gFit.seen;
		last["fitUnseen"] = gFit.unseen;
		last["askedMiB"] = mib(gAsked);
		last["heldMiB"] = mib(gHeld);
		last["rootsMiB"] = mib(gRoots);
		last["bare"] = static_cast<Json::UInt64>(gBare);
		last["chainsBudgetMiB"] = gBudget == UINT64_MAX ? -1.0 : mib(gBudget);
		last["over"] = gOver;
		last["pressure"] = gPressure.load();
		last["plans"] = static_cast<Json::UInt64>(gPlans);
		last["ms"] = gPlanMs;
		out["lastPlan"] = last;
		return out;
	}
}
