#pragma once

#include <optional>
#include <array>
#include <cstdint>
#include <random>
#include <vector>

#include "mathModule/Forward.h"
#include "renderModule/GpuShared.h"
#include "rhi/RenderHardwareInterface.h"

// Particles: bursts of small things let go into the scene, moved on the GPU (particles.cs) -- falling, drifting on the
// wind, bouncing off and settling on whatever the picture shows there (its depth and normals), going on through leaves
// and grass -- and drawn by ParticlePass (chips), ParticleLiquidPass and ParticleClearLiquidPass (drops) and
// ParticleSpritePass (motes, sparks); and fields of specks round the camera, nothing of them stored (field), drawn with
// the motes and sparks, lit as they are. Drops that stick are caught by what is given as
// a catcher (a vehicle) where they strike its shape, wherever the camera is, and told back (caught). Nothing of them
// reaches the physics or the network: each machine lets go its own at what it sees happen.
namespace SFE::Render::Particles {
#include "../../bin/shaders/sfe_particle.glsl"
	// What a particle is drawn as.
	// - Chip: a small lit piece (a shred of plastic, a splinter, a drop), drawn into the G-buffer and lit as the scene is;
	//   it settles where it lands and shrinks away at its end.
	// - Mote: a soft puff (dust, steam, smoke) laid over the picture, lit as everything over it is (the key light where
	//   its shadows let it, the sky, the lamps; sfe_speck.glsl), growing as it thins out; round, curled by drifting noise,
	//   or of an outline of the application's (`outline`).
	// - Spark: a glowing speck giving off its own light, streaked along its way.
	// - Drop: a blob of a liquid (water, mud), drawn as the liquid it is part of (ParticleLiquidPass): the drops near
	//   each other run together into one body of it, clear or thick as the liquid is (`density`: what stops the light
	//   into the G-buffer, lit as the scene is; what lets it through over the picture), smooth or in lumps as
	//   far round as it gathers (`reach`), mirroring as a liquid's face does or dull (`rough`); in flight drawn out along
	//   its way as far as it holds together; come to rest, spreading out over what it lies on as thin as it goes
	//   (`settle`), those lying by each other a puddle.
	enum class Look : uint32_t { Chip = 0, Mote = 1, Spark = 2, Drop = 3, Count }; // Count: how many looks there are

	// A handful of particles let go at once (emit).
	struct Burst {
		Look look = Look::Chip;
		uint32_t count = 1;
		Math::Vec3 at{ 0.f, 0.f, 0.f };       // where they start, each within `spread` metres of it
		float spread = 0.f;
		Math::Vec3 velocity{ 0.f, 0.f, 0.f }; // how they go, each off it by up to `scatter` metres a second, any way
		float scatter = 0.f;
		Math::Vec3 colour{ 1.f, 1.f, 1.f };   // a chip's, a drop's or a mote's albedo, linear; a spark's light
		float shade = 0.f;                    // each's colour darker by up to this share of it
		float tint = 0.f;                     // and each channel of it off by up to this share, apart: of many colours
		float opacity = 1.f;                  // how much of what is behind it a mote hides
		float size = 0.02f;                   // metres across, each off it by up to `sizeSpread` of it
		float sizeSpread = 0.3f;
		float grow = 0.f;                     // metres a second a mote grows across
		uint32_t outline = kSfeSpeckRound;    // a mote's (sfe_particle.glsl, kSfeSpeck*)
		float life = 1.f;                     // seconds, each off it by up to `lifeSpread` of it
		float lifeSpread = 0.3f;
		float gravity = 1.f;                  // the share of gravity pulling it down; below nought it rises
		float drag = 0.f;                     // how quickly it takes the wind's speed, a second
		float bounce = 0.3f;                  // what it keeps of its speed into a surface it hits
		float floor = -1e30f;                 // it is gone below this height: a lake's surface for a splash
		float stick = 0.f;                    // a drop's: how much of it sticks to a catcher it strikes, 0 none (water) to 1 (mud)
		float density = 5.f;                  // a drop's: how much of the light through it its liquid stops, of it a metre
		float reach = 2.f;                    // and how far round it gathers with others, of its radius: far, smoothly into one body; just past it, in lumps
		float rough = 0.f;                    // and how rough its face is: 0 a mirror (water), toward 1 dull
		float settle = 0.1f;                  // and how thick it spreads out to lying, of its size: water thin, mud thicker
		// Its colour that of what the picture shows at this point instead, as much darker as `shade` makes it, where it
		// shows it there and not something before it (particles.cs): the ground a wheel threw it up from.
		std::optional<Math::Vec3> colourOf;
	};

	// Any thread: `burst` let go at the next frame. More than a frame takes (kMaxSpawn) wait for the next ones.
	void emit(const Burst& burst);
	// How many were let go since the start, for checks; and how many of one look, which the renderer makes the passes
	// drawing that look by (the drops' liquid from the first drop let go).
	uint64_t emitted();
	uint64_t emitted(Look look);

	// A thing's shape, in its own frame, to catch drops that stick: `cells` (x, y, z) of `cell` metres from `low`, the
	// ones it fills set in `filled`, a bit each, 32 to a word, x fastest, then z, then y (a layer of x and z for each
	// height). A drop striking a filled cell is caught there: gone, and told (caught).
	struct Shape {
		Math::Vec3 low{ 0.f, 0.f, 0.f };
		float cell = 0.05f;
		std::array<uint32_t, 3> cells{};
		std::vector<uint32_t> filled;
	};
	// How many catchers there may be, and the most words of a shape's `filled`.
	constexpr uint32_t kCatchers = 8;
	constexpr uint32_t kShapeWords = 16384;
	// Any thread: catcher `id` (below kCatchers) given `shape`; one with no cells catches nothing.
	void shape(uint32_t id, Shape shape);
	// Any thread: where catcher `id` is now, `toLocal` taking the world into its frame; the next steps catch there.
	void place(uint32_t id, const Math::Mat4& toLocal);
	// A drop caught: by which catcher, where in its frame it struck from (the last of its way out of the shape, so the
	// side of a thin wall it came at is known), how much it was, litres (its ball's volume times how much of it sticks),
	// and its colour (linear).
	struct Caught {
		uint32_t catcher = 0;
		Math::Vec3 at{ 0.f, 0.f, 0.f };
		float litres = 0.f;
		Math::Vec3 colour{ 0.f, 0.f, 0.f };
	};
	// Any thread: what was caught since last asked, some frames late (as the GPU gets to it).
	std::vector<Caught> caught();

	// A field of specks round the camera: `count` of them, each worked out where it is drawn from its number, the time
	// and `words` by the application's sfeUserFieldSpeck (sfe_user_speck.glsl) for its `kind` -- dust in the air, a swarm,
	// rain. Nothing of it is stored or moved: it goes where the camera goes. One with no count draws nothing.
	constexpr uint32_t kFields = kSfeFields;
	constexpr uint32_t kFieldWords = kSfeFieldWords;
	struct Field {
		uint32_t kind = 0;
		uint32_t count = 0;
		std::array<Math::Vec4, kFieldWords> words{};
	};
	// Any thread: field `id` (below kFields) is `field` from the next frame drawn on, until given again.
	void field(uint32_t id, const Field& field);

	// ---- The passes' -----------------------------------------------------------------------------------------------

	// One particle on the GPU: SfeParticle (sfe_particle.glsl).

	// How many live at once at most: the oldest give way to new ones past that.
	constexpr uint32_t kCapacity = 32768;
	// How many a frame lets go at most.
	constexpr uint32_t kMaxSpawn = 512;

	// `burst`'s particles appended to `out`, drawn with `random`.
	void spawn(const Burst& burst, std::mt19937& random, std::vector<SfeParticle>& out);
	// What was let go since last asked, at most kMaxSpawn, taken at `now` (Engine::animationClock: particles only move on
	// screen, and stand still while it is held).
	std::vector<SfeParticle> take(double now);
	// Whether any of what was taken may still live at `now`: nothing to move or draw otherwise.
	bool alive(double now);
	// Whether any drop let go may still be in flight at `now`.
	bool liquid(double now);

	// The fields as given into `out` (SfeField, sfe_particle.glsl), those with no count left out, their specks' instances
	// one after another from `first`; how many fields, and in `specks` how many specks they have in all.
	uint32_t fields(SfeField (&out)[kSfeFields], uint32_t first, uint32_t& specks);
	// Whether there is anything for the passes to show: a particle was ever let go, or a field given has specks. Rain
	// falls and dust hangs in the air where nothing was let go yet.
	bool anyToShow();

	// One catcher on the GPU: SfeCatcher (sfe_particle.glsl).
	// How many caught drops a frame slot holds until they are told back; the oldest give way past that.
	constexpr uint32_t kMaxCaught = 1024;
	// The catchers as placed now into `out` (one with no cells where none is, catcher k's shape at k * kShapeWords),
	// and each one's shape's version (counting up as it is given anew); how many there are, the last given's id + 1.
	uint32_t catchers(std::array<SfeCatcher, kCatchers>& out, std::array<uint64_t, kCatchers>& versions);
	// Catcher `id`'s shape's `filled`, at most kShapeWords.
	std::vector<uint32_t> filledOf(uint32_t id);
	// What the GPU caught, for caught to tell.
	void tell(const std::vector<Caught>& caught);
}
