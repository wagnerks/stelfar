#pragma once

namespace ecss {
	class System;
}

namespace SFE::WorldStop {
	// A stop for the simulated world, an application's pause. Asked on the main thread at any moment of a frame, it comes
	// on or goes off as the next frame begins, so a whole frame goes one way. While it stands:
	//   - the simulation's clock and the animation clock stand still and go on from there, nothing lost or caught up
	//     (Clocks::simulation, Clocks::step, Engine::animationClock);
	//   - the tick systems are not ticked, and the systems on the main thread do not run, but those that keepRunning;
	//   - what is heard stands still too (AudioSystem), and goes on from where it was.
	// The frame goes on: what is drawn is drawn, the wall clock and the frame's own step run as ever.
	void ask(bool stopped);
	// Whether it stands this frame. Any thread.
	bool stopped();

	// `system`, on the main thread, runs while the world stands: what is not of the world, as the frame's drawing, the
	// sound's device, the network and whatever puts up the pause itself. Main thread, once it is made. Modules::schedule
	// says so of the engine's own; an application's own stop with the world unless it says so.
	void keepRunning(const ecss::System* system);
	bool keepsRunning(const ecss::System* system);
}
