#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace SFE::Render {
	// Room for `needed` things of a buffer that only grows as they are added (a table by object), and a quarter more, no
	// less than `least`: so it is made anew a few times as the world loads, not at each thing added. Doubled instead, as
	// such tables were, one a little over a power of two stood half empty. Of a long one -- a million objects -- a quarter
	// is more than a game ever adds after its load: 64 Ki things then, or a sixteenth where that is more.
	constexpr size_t roomWithSpare(const size_t needed, const size_t least) {
		return (std::max)(needed + (std::min)(needed / 4, (std::max)(needed / 16, size_t{ 64 * 1024 })), least);
	}

	// How large a buffer is held whose need changes from frame to frame: more than is needed, so it is not made anew each
	// time a little more is; made larger at once, or what did not fit would be missing from the picture; and made smaller
	// once it has stood more than half empty for a while -- a load, a turn or a far jump asks for much for a few frames, and
	// what it took was held till the program ended. In whatever the caller counts by: bytes, things.
	class BufferRoom {
	public:
		// How many fits in a row (fit is called once a frame) the need must stay under half the room.
		static constexpr uint32_t kPatience = 300;

		// The room to hold for `needed` this frame, `spare` over a quarter more: the same as before where it does.
		size_t fit(const size_t needed, const size_t spare) {
			if (needed > mRoom || mRoom == 0) {
				hold(needed, spare);
				return mRoom;
			}
			mMost = (std::max)(mMost, needed);
			if (sized(mMost, spare) > mRoom / 2) {
				mMost = 0;
				mUnder = 0;
			}
			else if (++mUnder >= kPatience) {
				hold(mMost, spare);
			}
			return mRoom;
		}

		size_t room() const { return mRoom; }

	private:
		static size_t sized(const size_t needed, const size_t spare) { return needed + needed / 4 + spare; }

		void hold(const size_t needed, const size_t spare) {
			mRoom = sized(needed, spare);
			mMost = 0;
			mUnder = 0;
		}

		size_t mRoom = 0;
		size_t mMost = 0;    // needed since the need last filled half the room
		uint32_t mUnder = 0; // fits since then
	};
}
