#pragma once

// Which of the threads goes first where there are more of them with work than cores to run on. A worker reading a place the
// player has just come to is as good a thread to the system as the one the frame is made on, and while every core had a
// worker the frame stood in line for one: 8 to 14 milliseconds of a frame at whatever it was doing.
namespace SFE::Tasks {
	enum class Rank {
		Frame, // a frame or a step of the world is made on it: the main thread, the device's, the ones that tick
		Worker // the workers (Tasks): what they do beside the frame waits for a core, not the frame for them
	};

	// The calling thread is one of those from now on. Windows puts a frame's before every usual thread; elsewhere a thread
	// may only be put after the others without being allowed more, so there the workers go after.
	void rankAs(Rank rank);

	// Whether the calling thread, as the system has it now, goes before the workers. Never on Linux in a program started at
	// the last rank there is (`nice -n 19`): it leaves the workers none after it.
	bool beforeWorkers();
}
