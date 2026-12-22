#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "mathModule/Forward.h"
#include "rhi/RenderHardwareInterface.h"

// The light that comes from every direction at once (docs/primitives.md, Environment): a radiance over the whole sphere
// of directions, given by the application as a function and baked by the engine into a map every reader of it reads --
// the background where nothing is drawn (EnvironmentPass), the ambient light and the reflections (IblBaker), the light
// the media take from all round (MediaPass). The engine knows nothing of what the function is: a sky, a nebula, a studio.
namespace SFE::Render::Environment {
	// Radiance arriving from `dir` (world space, unit length). Called on the workers, many at once.
	using Radiance = std::function<Math::Vec3(const Math::Vec3& dir)>;

	// The environment from now on, replacing the one before: baked on the workers and shown once baked, the first one at
	// once (there is none to show meanwhile). Given again whenever it would answer otherwise -- an application decides
	// how often that is worth a bake. Main thread.
	void set(Radiance radiance);
	// No environment: the background stays black and the ambient light is the studio's (IblBaker).
	void clear();
	// Whether there is one. Any thread.
	bool present();
	// A bake done shown from this frame on, and the next one started if one was given meanwhile: RenderSystem, on the
	// main thread, as it publishes the frame.
	void takeFrame();

	// Octahedral: a direction folded onto the square by its components over the sum of their sizes, the lower half folded
	// out to the corners (sfeEnvironmentUv in sfe_environment.glsl), so straight down is as fine as straight up.
	constexpr uint32_t kSize = 128;
	Math::Vec2 uvOf(const Math::Vec3& dir);
	Math::Vec3 dirOf(const Math::Vec2& uv);

	// One bake: the texels (RGBA32F, kSize x kSize), the mean radiance over the upper and the whole sphere (a medium's
	// light from all round), and which set() it was baked from.
	struct Baked {
		std::vector<float> texels;
		Math::Vec3 upperMean;
		Math::Vec3 mean;
		uint64_t version = 0;
		// Bilinear, as the map is read on the GPU.
		Math::Vec3 sample(const Math::Vec3& dir) const;
	};
	// The newest bake, nullptr with none. Any thread: what is handed out is never written again.
	std::shared_ptr<const Baked> baked();

	// The newest bake on the device, for the shaders. Render thread; none with no environment.
	struct Map {
		TextureHandle texture;
		SamplerHandle sampler;
		uint64_t version = 0;
		Math::Vec3 upperMean;
		Math::Vec3 mean;
	};
	Map map();
}
