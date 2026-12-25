#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "ecss/Types.h"
#include "mathModule/Forward.h"

// The ground of the world at a point: the scene's heightfields (HeightfieldComponent) where their entities stand -- the
// very triangles drawn there and the physics collides with (AssetsModule::heightfieldHeight) -- and whatever an
// application tells has moved it since (pressed in, dug, heaped: setMoved). What every system asks the ground's height
// of; any thread. The land itself may be laid anew where an application says (relay): a pit opened, a mound carted away.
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

	// A field's land laid anew: `width` x `depth` of its samples from (x, z), what the heights were and are now.
	struct Relaid {
		ecss::EntityId entity = ecss::INVALID_ID;
		int x = 0;
		int z = 0;
		int width = 0;
		int depth = 0;
		int samples = 0; // the field's, a side, `step` metres apart from `corner`, the world place of the first (its heights over corner.y)
		float step = 0.f;
		Math::Vec3 corner{};
		std::shared_ptr<const std::vector<float>> was; // all the field's, row by row along z
		std::shared_ptr<const std::vector<float>> now;

		// The world's square whose ground it may have moved, a cell round the samples (`margin` metres more): from its least
		// corner to its greatest, x and z.
		Math::Vec4 square(float margin = 0.f) const;
		bool over(float worldX, float worldZ, float margin = 0.f) const;
		// Whether finer ground laid over the `cells` across from cell (cellX, cellZ), and the ring of cells round them
		// (TerrainCollider::fine), stands on any of the samples given anew.
		bool under(int cellX, int cellZ, int cells) const;
		// How much higher the land is now at a world x/z than it was.
		float raised(float worldX, float worldZ) const;
	};
	// The land of `entity`'s field (its HeightfieldComponent) laid anew: `heights`, `width` x `depth` of its samples from
	// (x, z), row by row along z, in its own space. The one way to change land that stands: what it is asked for here, what is
	// drawn of it (AssetsModule::heightfieldRelaid), what bodies stand on and what grows on it all go by the new heights from
	// their next frame or step, and whoever listens is told. As often as an application likes, a land settling bit by bit; each
	// costs a copy of the field's heights, and the pieces of its mesh it touches worked out anew. Its shifts, diagonals and
	// finer cells (HeightfieldComponent) stay as they were: not to be relaid where it has them. The bodies' ground holds it
	// only so far below the field's lowest and above its highest (PhysicsSystem, kSpareGround). Lasts as long as the
	// component does: nothing of it is kept on disk. The world's thread. False, nothing changed, for no such field or a
	// square not within it.
	bool relay(ecss::EntityId entity, int x, int z, int width, int depth, const std::vector<float>& heights);
	// `listener` told of every land laid anew from now on, on the world's thread, once the ground above answers by it. An empty
	// one drops the owner's; it must be dropped before the owner goes.
	void onRelaid(const void* owner, std::function<void(const Relaid&)> listener);

	// The fields taken anew from the world, on the world's thread: GroundSystem, made with the scene's core, when it is
	// made and as each scene is loaded. forget drops them (the owners' moves stay).
	void take();
	void forget();
}
