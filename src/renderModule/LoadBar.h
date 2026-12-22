#pragma once

// A bar across the window while a load goes on the main thread, before the renderer draws its first frame: the load is
// many seconds, and a window that shows nothing all that time looks hung. Filled as far as the load has got
// (LoadProgress); a load whose share is not known (one of a name never timed) has a block going to and fro instead, so it
// is seen to go on. Drawn as the load tells where it is (LoadProgress::tell, at most every 100 ms), by the device the
// load uses on the main thread: its picture is a small texture the device puts on the window (setPresentBlitSource), a
// frame with nothing else in it -- no pass, no shader of its own, the same on every backend.
namespace SFE::Render::LoadBar {
	// From here the window shows the bar each time the load tells: once the device is made, where the window is shown
	// (Engine::presentToScreen). Main thread.
	void start();
	// No more of it, and what it had on the device let go of, the device idle: before the device goes to its own thread
	// and the renderer puts its own picture on the window (Engine::start). Main thread.
	void stop();
}
