#pragma once

#include <array>
#include <vector>

namespace SFE::Render::WaterWaves {
	// The waves the wind raises on open water, one and the same for the water drawn (water.vs raises and lowers the surface
	// by them, water.fs lights it by their slope: sfe_waves.glsl) and for what floats on it (an application asks `at` or a
	// Patch). A sum of trains of waves, each of one length running one way: `kBands` lengths from `kLongest` metres down
	// to half a metre or so (what is shorter the water's drawing adds as ripples of its own, too small to move anything
	// that floats), each in `kWays` directions all round. The directions are fixed in the world, so a wind turning never
	// moves a wave that is there: it raises the trains running its way and lets the others fall.
	//
	// How high each is comes of the wind and of the fetch: the metres of open water the wind has run over to a place
	// (WaterSurface::Vertex). Over a short fetch the wind raises short low waves, over a long one longer and higher, as
	// the measurements of fetch-limited seas have it (JONSWAP, Hasselmann et al. 1973): the significant height 0.0016 U
	// sqrt(F / g), the peak period 0.286 (g F / U^2)^(1/3) U / g, both no more than a fully grown sea's. Over the lengths
	// they are shaped as a wind sea is (Pierson-Moskowitz), over the directions as cos^8 of half the angle off the wind.
	inline constexpr int kBands = 10;
	inline constexpr float kLongest = 8.f;  // metres, each band this times kShorter of the one before
	inline constexpr float kShorter = 0.75f;
	inline constexpr int kWays = 12;
	// The fetches the heights are worked out for: kFirstFetch metres, each step twice the one before (to 2.56 km); between
	// them by the fetch's logarithm, under the first falling to nothing at none.
	inline constexpr int kFetchSteps = 10;
	inline constexpr float kFirstFetch = 5.f;
	inline constexpr int kTrains = 96;

	// One train: its wavenumber on x and z (radians a metre: the way it runs times 2 pi over its length), its phase, and its
	// share of its band's height (all the band's trains' shares squared sum to one).
	struct Train {
		float kx = 0.f, kz = 0.f;
		float phase = 0.f;
		float share = 0.f;
	};
	// A band of one length: its wavenumber (radians a metre), its angular frequency (radians a second, deep water's) and
	// which of the trains are its.
	struct Band {
		float k = 0.f;
		float omega = 0.f;
		int first = 0;
		int count = 0;
	};
	struct Field {
		std::array<Band, kBands> bands{};
		std::array<Train, kTrains> trains{};
		// The amplitude of each band at each of the fetches (metres): [step * kBands + band].
		std::array<float, kFetchSteps * kBands> height{};
		int count = 0; // trains in use
	};

	// The waves of a wind blowing along `alongX`, `alongZ` (unit, on the ground) at `speed` metres a second, their heights
	// `gain` times the measured ones.
	Field raised(float alongX, float alongZ, float speed, float gain = 1.f);
	// How high a band is at a fetch of `fetch` metres: its amplitude, metres.
	float amplitude(const Field& field, int band, float fetch);

	// The surface at a place: its height over the still level (metres), its slope on x and z, how the water at it goes
	// (metres a second: the orbit each wave turns it round, forward on a crest and back in a trough), and the mean
	// wavenumber by height (radians a metre): what the waves do dies away under the surface as e^(-k depth).
	struct At {
		float height = 0.f;
		float slopeX = 0.f, slopeZ = 0.f;
		float flowX = 0.f, flowY = 0.f, flowZ = 0.f;
		float wavenumber = 0.f;
	};
	// At x, z, the fetch there `fetch` metres, `seconds` on the waves' clock (`clock`), of the bands no shorter than
	// `shortest` metres.
	At at(const Field& field, float x, float z, float fetch, float seconds, float shortest = 0.f);

	// The surface over a square, sampled on a grid and read between its points: for a hull of thousands of triangles, whose
	// every corner asks the height of the water over it, the sum is worked out a few hundred times instead. Of the bands
	// no shorter than six of its steps (`shortest`), which read between the points to a few millimetres: what is shorter
	// it leaves out, as a hull many times their length does not feel them.
	class Patch {
	public:
		// The square `size` metres a side centred on x, z, a point every `step` metres, the fetch over it all `fetch`.
		void sample(const Field& field, float x, float z, float size, float step, float fetch, float seconds);
		// The shortest wave it reads, metres.
		float shortest() const { return 6.f * mStep; }
		// Between its points (past its edge the edge's); none sampled, still water.
		At at(float x, float z) const;
		bool empty() const { return mSide == 0; }

	private:
		std::vector<At> mPoints;
		float mX0 = 0.f, mZ0 = 0.f, mStep = 1.f;
		int mSide = 0;
		float mWavenumber = 0.f;
	};

	// The scene's waves, raised each frame from its wind (RenderSystem): a wind of `strength` (WindComponent's, 0..1) blowing
	// along `alongX`, `alongZ`, at the wind speed and wave height the Params group Water has. Read from any thread.
	void raise(float alongX, float alongZ, float strength);
	// The waves raised last, as this thread last saw them changed: good until its next call.
	const Field& now();
	// The seconds the waves run on: the engine's animation clock, wrapped as the water's drawing wraps it (SkyParams'
	// sunColor.w).
	float clock();
	// Metres a second of wind for a WindComponent's strength (Params, Water: "wind speed" at 1).
	float windSpeed(float strength);
}
