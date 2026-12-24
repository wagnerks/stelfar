#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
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
	// `size` is the map's texels each way: kSize carries a sky's gradients and what is mirrored of them, a photograph is
	// a blur at it and wants its own (Photograph::size). The reflections' cube is half of it a face; at 1024 the maps take
	// up to 115 MB of the device's memory and a bake about 0.2 s of all the workers.
	constexpr uint32_t kSize = 128;
	void set(Radiance radiance, uint32_t size = kSize);
	// No environment: the background stays black and the ambient light is the studio's (IblBaker).
	void clear();
	// Whether there is one. Any thread.
	bool present();
	// A bake done shown from this frame on, and the next one started if one was given meanwhile: RenderSystem, on the
	// main thread, as it publishes the frame.
	void takeFrame();

	// Octahedral: a direction folded onto the square by its components over the sum of their sizes, the lower half folded
	// out to the corners (sfeEnvironmentUv in sfe_environment.glsl), so straight down is as fine as straight up.
	Math::Vec2 uvOf(const Math::Vec3& dir);
	Math::Vec3 dirOf(const Math::Vec2& uv);

	// One bake: the texels (RGBA32F, size x size), the mean radiance over the upper and the whole sphere (a medium's
	// light from all round), and which set() it was baked from.
	struct Baked {
		std::vector<float> texels;
		uint32_t size = 0;
		Math::Vec3 upperMean;
		Math::Vec3 mean;
		uint64_t version = 0;
		// Bilinear, as the map is read on the GPU.
		Math::Vec3 sample(const Math::Vec3& dir) const;
	};
	// The newest bake, nullptr with none. Any thread: what is handed out is never written again.
	std::shared_ptr<const Baked> baked();

	// A photograph of everything round a point, by longitude and latitude (an .hdr panorama, straight ahead at its
	// middle), as an environment. Its sun is taken out of it: a light of a few texels thousands of times brighter than the
	// rest is a directional light, with shadows and highlights of its own, and in the maps only sparks. What stays there of
	// it is as bright as the rest of the picture lets it be, so it is still seen in the background and in a mirror.
	struct Photograph {
		Radiance radiance;
		uint32_t size = 0;    // for set(): as fine as the photograph
		Math::Vec3 toSun;     // unit length, towards the sun
		Math::Vec3 sun;       // its directional light's colour at an intensity of 1; black where the photograph has none
	};
	// `turn` degrees round the up axis, what is ahead going right. None where the file is not there or is no picture (said
	// in the log).
	std::optional<Photograph> photograph(std::string_view path, float turn = 0.f);

	// Where what the environment holds stands, when it is not as far as the sky: it was seen from `eye`, and is on the walls of
	// the box from `low` to `high` (a room, an alley). What mirrors it inside the box then shows each thing where it stands --
	// a lamp on the wall over a puddle, not beside it -- and from outside as before. The ambient light and the background take
	// no notice of it. None by default; kept over set() and clear(). Main thread, shown from the next frame on.
	struct Room {
		Math::Vec3 eye;
		Math::Vec3 low;
		Math::Vec3 high;
	};
	void setRoom(const std::optional<Room>& room);
	std::optional<Room> room();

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
