#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace SFE::Tasks { class Handle; }

// Where a load on the main thread has got to, told as it goes: a window that loads shows it (Render::LoadBar), an
// application may show it its own way or ask it (now). How far is told by the last load of the same name: each stage on
// the main thread that ended in both is at the share of that load it ended at, and from the last one ended the time goes
// on as it went then -- towards the next one's share, and no further than it however long this load takes: a load that
// is slower than the last stands at a stage's end rather than running ahead of what is done. A load of a name never timed
// (none before, or its file gone) has no share, only its stage and its time. The stages are LoadTrace's.
namespace SFE::LoadProgress {
	struct State {
		double share = -1.0;   // 0 to 1, no more than kMost before it ends; below 0, not known
		std::string stage;     // the innermost stage the main thread is in; empty between two
		double seconds = 0.0;  // since the load began
	};
	// The most a load shows before it has ended: what is left of the last one may still be to do.
	constexpr double kMost = 0.99;

	// A stage's end on the main thread: its name and how many of that name ended before it there ("models#3"), and
	// when, seconds since its load began.
	struct Mark {
		std::string key;
		double at = 0.0;
	};

	// The share done, the rule above apart from the clock and the file: `ended`, this load's marks so far in order,
	// `elapsed` its seconds; `before` the last load's marks and `total` its seconds.
	double shareOf(const std::vector<Mark>& before, double total, const std::vector<Mark>& ended, double elapsed);

	// A load of `what` (a scene's path) begins now: the last one of the name read back from load_marks.json beside the
	// executable. Main thread.
	void begin(std::string_view what);
	// How far the load has got; a State of no share and no stage when none is going. Any thread.
	State now();
	// Whether one is going. Any thread.
	bool on();
	// Told now() on the main thread each time the load tells (tell) while set; an empty function, none. What is told
	// runs where the load stands: it keeps to what is its own.
	void onProgress(std::function<void(const State&)> told);

	// The window's events taken and where the load has got to told (tell), on the main thread, no oftener than every
	// kAliveEvery: a load is many seconds on that thread, and a window whose events wait that long Windows calls hung. As
	// each stage begins and ends (LoadTrace::Step), and through a long wait (wait). None where there is no window (the
	// None backend, a test).
	constexpr int kAliveEveryMs = 100;
	void keepAlive();
	// `task` waited for as Tasks::Handle::wait does, on the main thread with the window kept answering meanwhile
	// (keepAlive) and what is queued for that thread run (Tasks::pump): a load that waits seconds on a worker -- a scene
	// laid out ahead -- in one wait. On another thread, Handle::wait.
	void wait(const Tasks::Handle& task);

	// LoadTrace's, on the main thread while a load is going: a stage begun and ended; what the load has got to told
	// (keepAlive); and the load of `what` ended, its marks written for the next of the name and nothing told till the next
	// begins.
	void stageBegan(const std::string& name);
	void stageEnded(const std::string& name);
	void tell();
	void end(std::string_view what);
}
