#pragma once

#include "multithreading/Tasks.h"

// The thread the graphics device is used from: the frame's draws recorded, submitted and shown there, the device's
// objects made, filled and let go of there. From Engine::start on it is a thread of its own (Tasks::Thread::Render), so
// the main thread's frame -- the window, the input, the world's systems -- and the render's are apart; before that (the
// load) and after the engine stops, the main thread is it. Whatever the device's thread is, the device is used from it
// alone: from anywhere else, through run or post -- or make, for what the RHI makes, fills and lets go of on any thread.
namespace SFE::Render::DeviceThread {
	// Starts the thread; `bind` runs on it before anything else (OpenGL: the window's context made current there).
	void start(Tasks::Work bind);
	// Everything queued for it run, `unbind` last on it, and the thread let go of: the calling thread, the main one, is
	// the device's again.
	void stop(Tasks::Work unbind);
	// Whether the thread runs.
	bool running();
	// Whether the calling thread is the device's now: the render thread while it runs, the main thread otherwise.
	bool here();
	// `work` done on the device's thread, waited for: right here when this is it. Meanwhile the calling thread runs what is
	// queued for it and High tasks (Tasks::Handle::wait), so the device's work may wait on it in turn.
	void run(Tasks::Work work, const char* label = "Device work");
	// `work` that only makes, fills or lets go of the device's objects -- no frame, no list, no state of the device's
	// thread's own -- right here where the RHI takes those calls from any thread (RenderHardwareInterface::anyThread):
	// nothing waits for the device's thread then. Elsewhere as run.
	void make(Tasks::Work work, const char* label = "Device objects");
	// `work` queued for the device's thread, not waited for: run between its frames, in the order queued. Right here, at
	// once, when this is the device's thread; not valid() then.
	Tasks::Handle post(Tasks::Work work, const char* label = "Device work");
}
