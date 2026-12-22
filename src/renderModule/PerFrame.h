#pragma once

#include <cstdint>
#include <vector>

#include "renderModule/Held.h"

namespace SFE::Render {
	// How many frames the device may still be reading at once, one at least, and which of them this one is: what a pass
	// writes for a frame lives once for each, so it is not written over while the device reads it.
	uint32_t frameSlots();
	uint32_t frameSlot();

	// One T for each frame slot.
	template <typename T>
	class PerFrame {
	public:
		// Made anew, one for each: `for (auto& slot : mSlots.make())` fills them.
		PerFrame& make() {
			mAll.clear();
			mAll.resize(frameSlots());
			return *this;
		}
		// This frame's.
		T& now() { return mAll[frameSlot() % mAll.size()]; }
		const T& now() const { return mAll[frameSlot() % mAll.size()]; }

		T& operator[](const size_t slot) { return mAll[slot]; }
		const T& operator[](const size_t slot) const { return mAll[slot]; }
		size_t size() const { return mAll.size(); }
		auto begin() { return mAll.begin(); }
		auto end() { return mAll.end(); }
		auto begin() const { return mAll.begin(); }
		auto end() const { return mAll.end(); }

	private:
		std::vector<T> mAll;
	};

	// A descriptor set of `layout` for each frame slot: `mSets = frameSets(mLayout)`, bound as `mSets.now()`.
	using FrameSets = PerFrame<Held<DescriptorSetHandle>>;
	FrameSets frameSets(DescriptorSetLayoutHandle layout);
}
