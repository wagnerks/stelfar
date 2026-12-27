#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "mathModule/Forward.h"
#include "renderModule/BufferRoom.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// Where each object stood the frame before, for its motion vectors (sfe_model_before.glsl): kept of those alone that
	// move this frame, a place each, and a word an object says which (0: it stands where it stood). It was a second matrix
	// for every object the scene holds, the whole table copied over each frame -- a million that never move, for the few
	// hundred that do.
	//
	// The objects' matrices themselves (`transforms`, by object, the renderer's) are written here too: an object's new one
	// takes its place only once the one it was drawn with has been copied out.
	class MovedTransforms {
	public:
		// Matrices for objects one after another from `first`.
		struct Staged {
			size_t first = 0;
			std::vector<Math::Mat4> matrices;
			bool previousToo = false; // they stood nowhere before: no motion
		};

		// What a frame's staged matrices come to: tried apart from the device.
		struct Plan {
			struct Slots {
				size_t first = 0;
				std::vector<uint32_t> words;
			};
			std::vector<Staged> straight;     // written over what was there, in this order
			std::vector<uint32_t> movers;     // the objects that moved, in order: each its place, and the word one more
			std::vector<Math::Mat4> matrices; // where each of them is now
			std::vector<Slots> slots;         // the words that are not what they were
		};
		// `before` the movers of the frame before, whose words are set. An object staged more than once takes the last;
		// one staged `previousToo` in any of them does not move this frame.
		static Plan plan(std::vector<Staged> staged, std::span<const uint32_t> before);

		// For `objects` of them, none moving. The device's thread, as all below.
		void make(RenderHardwareInterface& rhi, size_t objects);
		void letGo(RenderHardwareInterface& rhi);
		// The frame's matrices up, before its list is begun; and, first in the list, those that move put in their places.
		void upload(RenderHardwareInterface& rhi, BufferHandle transforms, std::vector<Staged> staged);
		void record(RenderHardwareInterface& rhi, CommandListHandle cmd, BufferHandle transforms);

		// The matrices of those that move as they were, and the word of each object. Made anew by make and upload.
		BufferHandle before() const { return mBefore; }
		BufferHandle slots() const { return mSlots; }
		size_t moving() const { return mMovers.size(); }

	private:
		BufferHandle mSlots{};
		BufferHandle mBefore{};
		BufferHandle mNow{};
		BufferRoom mRoom;
		size_t mMade = 0;
		std::vector<uint32_t> mMovers;
		std::vector<Math::Mat4> mWaiting; // the movers' matrices till the list that puts them in their places is recorded
	};
}
