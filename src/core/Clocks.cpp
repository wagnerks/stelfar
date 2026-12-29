#include "Clocks.h"

#include <algorithm>
#include <atomic>
#include <vector>

#include "core/Engine.h"
#include "core/WorldGuard.h"
#include "core/WorldState.h"
#include "core/WorldStop.h"
#include "multithreading/Tasks.h"

namespace SFE::Clocks {
	namespace {
		std::atomic<double> gStepped{ -1.0 };
		// In real time, the moment of the simulation's clock this frame shows (drawn; none before the first frame): on
		// by each frame's even step (the engine's, the mean of the last few: frames reach the CPU in bursts though the
		// screen shows them evenly), drawn kTrack of the way to the simulation's clock every frame so it never runs off,
		// never further from it than kStray, never back. Read off the simulation's clock as each frame came, what was drawn
		// between the steps physics stamped with it was drawn a few milliseconds early or late against the even frames:
		// running, the body went on 65 mm one frame and 87 the next, each frame 20 ms, a judder.
		std::atomic<double> gDrawn{ -1.0 };
		constexpr double kTrack = 0.2;
		// Less than the moments drawn are behind the simulation's clock (kShownDelay, 2.25 steps of 60 a second) less
		// the step or so the newest is behind it, so the moment drawn is always between two steps.
		constexpr double kStray = 0.012;
		// Where the animation clock would be without holds: it goes on underneath one.
		double gRunning = 0.0;
		std::atomic<bool> gHeld{ false };
		std::atomic<double> gHeldAt{ 0.0 };
		std::atomic<bool> gRestartDue{ false };
		std::atomic<bool> gRestarting{ false };
		std::atomic<float> gStep{ 0.f };

		// The stop of the world (WorldStop.h): asked, and what stands this frame; on the frames' own clock when it came on,
		// and all the time it has stood so far, which the simulation's clock leaves out.
		std::atomic<bool> gStopAsked{ false };
		std::atomic<bool> gStopped{ false };
		std::atomic<double> gStoppedAt{ 0.0 };
		std::atomic<double> gStoppedFor{ 0.0 };
		std::vector<const ecss::System*> gKeepRunning;

		// The clocks as the frame being recorded reads them (publishFrame).
		struct Frame {
			double simulation = 0.0;
			double drawn = 0.0;
			bool stepped = false;
			bool held = false;
			float step = 0.f;
			bool still = false;
			bool restarting = false;
			bool taken = false;
		} gFrame;

		// A world gone while it was stopped: the next is not, and what the stop has taken is taken off the clock as at its
		// end. The clocks go on: a hold is the run's own (a capture's, a shot's), not the world's.
		const WorldState kOfTheWorld = WorldState::by([] {
			gKeepRunning.clear();
			gStopAsked.store(false);
			if (gStopped.exchange(false)) {
				const double stepped = gStepped.load();
				gStoppedFor.store(gStoppedFor.load() + (stepped >= 0.0 ? stepped : Engine::clockSeconds()) - gStoppedAt.load());
			}
			gDrawn.store(-1.0);
			gFrame = {};
		});

		bool fromFrame() {
			return WorldGuard::tClosed && gFrame.taken;
		}
	}

	double simulation() {
		if (fromFrame()) {
			return gFrame.simulation;
		}
		const double stepped = gStepped.load(std::memory_order_relaxed);
		const double now = gStopped.load(std::memory_order_relaxed) ? gStoppedAt.load(std::memory_order_relaxed)
			: stepped >= 0.0 ? stepped : Engine::clockSeconds();
		return now - gStoppedFor.load(std::memory_order_relaxed);
	}

	double drawn() {
		if (fromFrame()) {
			return gFrame.drawn;
		}
		const double at = gDrawn.load(std::memory_order_relaxed);
		return stepped() || at < 0.0 ? simulation() : at;
	}

	bool stepped() {
		if (fromFrame()) {
			return gFrame.stepped;
		}
		return gStepped.load(std::memory_order_relaxed) >= 0.0;
	}

	Budget::Budget(double ms)
		: mUntil(stepped() ? std::chrono::steady_clock::time_point::max()
			: std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(ms))) {
	}

	bool Budget::left() const {
		return mUntil == std::chrono::steady_clock::time_point::max() || std::chrono::steady_clock::now() < mUntil;
	}

	void serve() {
		if (Engine::isMainThread()) {
			Tasks::pump();
		}
	}

	void hold(double seconds) {
		gHeldAt.store(seconds);
		gHeld.store(true);
		gRestartDue.store(true);
	}

	void release() {
		gHeld.store(false);
	}

	bool held() {
		return fromFrame() ? gFrame.held : gHeld.load();
	}

	float step() {
		return fromFrame() ? gFrame.step : gStep.load(std::memory_order_relaxed);
	}

	bool stillPicture() {
		return fromFrame() ? gFrame.still : held() || Engine::instance()->capturingFrame();
	}

	bool restarting() {
		return fromFrame() ? gFrame.restarting : gRestarting.load(std::memory_order_relaxed);
	}

	void publishFrame() {
		Frame frame;
		frame.simulation = simulation();
		frame.drawn = drawn();
		frame.stepped = stepped();
		frame.held = held();
		frame.step = step();
		frame.still = stillPicture();
		frame.restarting = restarting();
		frame.taken = true;
		gFrame = frame;
	}

	// The moment a frame shows in real time, `was` the last one's (negative: none yet), the simulation's clock at `at`,
	// `advance` the frame's even step. Of numbers alone, for the tests to go through frames of any unevenness.
	double drawnNext(double was, double at, double advance) {
		double next = was < 0.0 ? at : was + advance;
		next += (at - next) * kTrack;
		return (std::max)(was, std::clamp(next, at - kStray, at + kStray));
	}

	double beginFrame(double steppedTime, double advance) {
		const bool stop = gStopAsked.load();
		if (stop != gStopped.load()) {
			const double now = steppedTime >= 0.0 ? steppedTime : Engine::clockSeconds();
			if (stop) {
				gStoppedAt.store(now);
			}
			else {
				gStoppedFor.store(gStoppedFor.load() + now - gStoppedAt.load());
			}
			gStopped.store(stop);
		}
		gStepped.store(steppedTime, std::memory_order_relaxed);
		if (steppedTime < 0.0) {
			// Standing still with the world while it is stopped (the simulation's clock does).
			const double at = simulation();
			const double was = gDrawn.load(std::memory_order_relaxed);
			gDrawn.store(drawnNext(was, at, stop ? at - was : advance), std::memory_order_relaxed);
		}
		gRestarting = gRestartDue.exchange(false);
		if (!stop) {
			gRunning += advance;
		}
		const bool still = held();
		gStep = still || stop ? 0.f : static_cast<float>(advance);
		return still ? gHeldAt.load() : gRunning;
	}

	void askWorldStop(const bool stopped) {
		gStopAsked.store(stopped);
	}

	bool worldStopped() {
		return gStopped.load(std::memory_order_relaxed);
	}

	std::vector<const ecss::System*>& worldStopExceptions() {
		return gKeepRunning;
	}
}

namespace SFE::WorldStop {
	void ask(const bool stopped) {
		Clocks::askWorldStop(stopped);
	}

	bool stopped() {
		return Clocks::worldStopped();
	}

	void keepRunning(const ecss::System* system) {
		if (!keepsRunning(system)) {
			Clocks::worldStopExceptions().push_back(system);
		}
	}

	bool keepsRunning(const ecss::System* system) {
		const auto& kept = Clocks::worldStopExceptions();
		return std::find(kept.begin(), kept.end(), system) != kept.end();
	}
}
