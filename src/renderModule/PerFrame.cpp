#include "renderModule/PerFrame.h"

#include <algorithm>

#include "core/Engine.h"

namespace SFE::Render {
	uint32_t frameSlots() {
		return (std::max)(1u, Engine::instance()->rhi()->framesInFlight());
	}

	uint32_t frameSlot() {
		return Engine::instance()->rhi()->frameInFlight() % frameSlots();
	}

	FrameSets frameSets(const DescriptorSetLayoutHandle layout) {
		FrameSets sets;
		for (auto& set : sets.make()) {
			set = own(Engine::instance()->rhi()->allocateDescriptorSet(layout));
		}
		return sets;
	}
}
