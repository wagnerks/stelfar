#pragma once

#include <atomic>

namespace SFE::Render {
	// Whether the graphics device is lost: a driver reset takes it away, and from then on nothing drawn reaches the screen
	// while everything else runs on as if nothing had happened. Told by the backend as it sees it, once and for the rest of
	// the run; asked by whoever runs the engine, for it to decide what follows.
	inline std::atomic<bool> gGraphicsLost{ false };
	inline void graphicsLost() { gGraphicsLost.store(true, std::memory_order_relaxed); }
	inline bool isGraphicsLost() { return gGraphicsLost.load(std::memory_order_relaxed); }
}
