#pragma once

#include <functional>

// The ground of the world at a point: the scene's heightfields (HeightfieldComponent) where their entities stand -- the
// very triangles drawn there and the physics collides with (AssetsModule::heightfieldHeight) -- and whatever an
// application tells has moved it since (pressed in, dug, heaped: setMoved). What every system asks the ground's height
// of; any thread.
namespace SFE::Ground {
	// The ground's height at world x/z as it was laid: the surface of the first field that lies there, of the first
	// field carried out from its edge where none does; its gradient through `slopeX` and `slopeZ` when asked for.
	// -infinity (slopes 0) where the world has no field.
	float laid(float x, float z, float* slopeX = nullptr, float* slopeZ = nullptr);
	// The ground's height at world x/z as it is: laid, and how far each owner says it has moved there (setMoved). Its
	// gradient the laid ground's.
	float at(float x, float z, float* slopeX = nullptr, float* slopeZ = nullptr);
	// The same, `otherwise` where the world has no field.
	float atOr(float x, float z, float otherwise);

	// How far the ground at world x/z stands off its laid height, metres up (below 0 pressed in), as `owner` has moved it;
	// every owner's added up. Asked from any thread. An empty one drops the owner's; it must be dropped before the
	// owner goes.
	using Moved = std::function<float(float x, float z)>;
	void setMoved(const void* owner, Moved moved);

	// The fields taken anew from the world, on the world's thread: GroundSystem, made with the scene's core, when it is
	// made and as each scene is loaded. forget drops them (the owners' moves stay).
	void take();
	void forget();
}
