#pragma once

// The world -- the ECS registry and the systems, as ECSHandler gives them -- closed to what runs while it is: the device's
// thread recording a frame (RenderSystem) and the parts of a pass it records at once (recordParts), when the world may
// already be the next frame's update's. What a pass needs of it is taken on the main thread before (RenderPass::gather).
// A read while it is closed is said once for each place it comes from, with the calls that led there (the error log);
// nothing stops it.
namespace SFE::WorldGuard {
	// Whether the world is closed to what runs now on this thread. A task starts with it open (Tasks), whoever made it.
	extern thread_local bool tClosed;

	// The world read while closed to this thread: `what` says how.
	void reached(const char* what);

	// Closed (or as given) for a scope, as it was after.
	class Scope {
	public:
		explicit Scope(const bool closed = true) : mWas(tClosed) { tClosed = closed; }
		~Scope() { tClosed = mWas; }
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;
	private:
		bool mWas;
	};
}
