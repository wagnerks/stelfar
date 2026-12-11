#pragma once

namespace SFE::Render {
	// What GeometryBudget is asked to hold to (Params Geometry/budget*, read by GpuScene).
	struct GeometryBudgetSettings {
		// The GPU's milliseconds the passes drawing the scene's views may take; 0 holds the error as it is set, the fixed
		// mode every comparison is made in.
		float budgetMs = 0.f;
		// The most the error grows to, times its own: the floor of the look.
		float most = 4.f;
		// A share of the budget either way the error holds in, neither grown nor shrunk.
		float deadZone = 0.1f;
		// Octaves a second the error moves at most.
		float rate = 1.f;
	};

	// The scene's screen error grown while the GPU's time over the passes that draw its views stays over a budget, and
	// shrunk back while it stays under it, to its own and no further. It reads the time each frame as it was last
	// measured, smoothed, and moves the error's scale by at most `rate` octaves a second, slower as the time nears the
	// budget (its own lag would carry it past); within the dead zone round the budget it holds. Each octave of growth is
	// judged by what it saved, once the time has settled after it: one that took less than a small share off the time is
	// given back, and the scale held there until the time rises past where it gave up or falls under the budget -- the
	// look is never paid for what buys nothing (a frame held back by something no error moves).
	class GeometryBudget {
	public:
		// One frame: `ms` the time, as last measured, negative where nothing was; `seconds` since the last step.
		void step(float ms, float seconds, const GeometryBudgetSettings& settings);
		// What every error threshold of the scene's views is multiplied by: 1 or more.
		float scale() const;
		// The time as it judges it, smoothed; negative before any.
		float smoothed() const { return mSmoothed; }
		// Whether it gave growth back as buying nothing and holds.
		bool held() const { return mGaveUp; }

		// Seconds the time is smoothed over; the share of the time an octave of growth must save; seconds it waits after an
		// octave for the time to show it (the smoothing's thrice, and the frames a device's timestamps come late) before
		// judging it; the octaves off the budget the time is from where the scale moves at its full rate, and the least
		// share of that rate it moves at nearer.
		static constexpr float kSmoothing = 0.25f;
		static constexpr float kLeastGain = 0.03f;
		static constexpr float kSettle = 0.75f;
		static constexpr float kFullRateOff = 0.5f;
		static constexpr float kLeastRate = 0.1f;

	private:
		float mOctaves = 0.f; // log2 of the scale
		float mSmoothed = -1.f;
		// The growth being judged: the time and the octaves it started from (mFromMs negative: none).
		float mFromMs = -1.f;
		float mFromOctaves = 0.f;
		float mSettling = 0.f; // seconds left before an octave grown is judged
		bool mGaveUp = false;
		float mGaveUpMs = 0.f;
		float mGiveBackTo = 0.f;
	};
}
