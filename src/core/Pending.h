#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace SFE::Pending {
	// What the engine and a game still have to load or make for the picture as its views want it now: textures' levels on
	// their way, impostors to make, far cells to build, the sky to bake again, scattered things to place, a game's own.
	// Each part that does such work over frames, in the background or a share a frame, tells how much of it is left by a
	// Source, and frame() asks them all once a frame. A part may learn what is asked of it only frames on -- from what the
	// device's thread recorded and read back later, from a plan made every so often -- so each also tells the frame its
	// count takes in. Once every count takes in the frame a check changed something on (moved the camera, set the hour),
	// and none has any left, what is drawn is what that change asks for: loadedSince(). A check times or takes its picture
	// then, rather than after a pause long enough for the slowest place (the bridge's `pending`, the shots command).
	//
	// What is left is what the world as it stands still asks for. A world that changes asks again: a sun going along its
	// path has the sky baked again and again, so a check holds what it does not look at (the hour, the weather).
	//
	//     Pending::Source mPending{ "far cells", [this] { return mLeft; }, [this] { return mLeftTakesIn; } };

	// How many of a part's things are not yet as the views want them; 0 when none. Asked on the main thread at the start
	// of a frame, before any system runs: what the main thread writes is read plainly, what another thread writes must be
	// an atomic. Cheap: it is asked every frame.
	using Count = std::function<size_t()>;

	// The frame (as now() numbers them) a part's count takes in: what a change made on it or before asks of the part is in
	// the count. Asked as Count is, right before it: a part on another thread writes its count, then the frame. A part
	// counting as it goes on the main thread needs none: asked at the start of a frame, its count takes in the frame
	// before, as kCurrent says. One that learns frames later tells the frame of what it learnt from (onDevice for what the
	// device's thread looks at), or kCurrent when nothing it would learn from is on its way.
	using TakesIn = std::function<uint64_t()>;
	constexpr uint64_t kCurrent = ~uint64_t{ 0 };

	// A part's word, asked while this lives: a member of the part, or a static of a part that is one for the whole run.
	class Source {
	public:
		Source() = default;
		Source(std::string name, Count count, TakesIn takesIn = {});
		~Source();
		Source(Source&& other) noexcept;
		Source& operator=(Source&& other) noexcept;
		Source(const Source&) = delete;
		Source& operator=(const Source&) = delete;

	private:
		uint64_t mId = 0;
	};

	// Main thread, at the start of each frame: every part asked, and the frames in a row with none left counted.
	void frame();
	// The frame the main thread makes, numbered by frame() from 1 (0 before the first). Any thread.
	uint64_t now();

	// The renderer, on the device's thread: the main thread's frame whose world it records from here, and that it is done
	// recording it.
	void recording(uint64_t frame);
	void recorded(uint64_t frame);
	// The frame whose world the device's thread records now: what it records to read back later is stamped with it.
	uint64_t drawn();
	// What a part the device's thread looks at in every frame it records (a pass's prepare) takes in, `looked` the frame it
	// last looked on (0: never): that frame, or kCurrent when it did not look on the last one recorded -- it is not drawn,
	// and what it counted holds.
	uint64_t onDevice(uint64_t looked);
	// The same, `recorded` the last frame the device's thread was done recording.
	uint64_t onDevice(uint64_t looked, uint64_t recorded);

	struct Part {
		std::string name;
		size_t left = 0;
		uint64_t takesIn = 0; // the frame its count takes in, the least of its sources'
	};
	struct State {
		uint64_t frame = 0;      // frames asked since the start
		uint64_t quiet = 0;      // of them, how many in a row to the last no part had any left
		uint64_t takesIn = 0;    // the frame every part's count takes in, the least of theirs
		std::vector<Part> parts; // as last asked, by name, the sources of one name summed
	};
	State state();
	// Whether all a change made on frame `changed` (now() then) asks for is there: every count takes it in, none left.
	bool loadedSince(uint64_t changed);
	// The state as JSON, {"frame", "quiet", "takesIn", "left": {name: count}, "behind": {name: frames}}, a part behind
	// when its count does not take in the frame before (the bridge's `pending`).
	std::string json();
}
