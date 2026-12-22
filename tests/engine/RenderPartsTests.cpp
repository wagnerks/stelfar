#include <vector>

#include "EngineTestFixture.h"
#include "core/Params.h"
#include "renderModule/RenderParts.h"

// A render pass's draws recorded in parts (Render::recordParts). On the None backend, the one these tests run, lists are
// recorded only in order: every part goes into the frame's list itself, one after another, here. What Vulkan does with
// them -- each a secondary command buffer recorded on a worker, run in the parts' order -- is seen in the game (the
// Geometry and CascadedShadow passes' shots, the same to the tile).
namespace SFE::EngineTests {
	using namespace Render;

	TEST(RenderParts, WhereTheBackendCannotAtOnceEveryPartIsRecordedOnTheListItselfInOrder) {
		const CommandListHandle cmd{ 7 };
		std::vector<uint32_t> order;
		std::vector<uint32_t> lists;
		recordParts(cmd, 5, [&](const uint32_t part, const CommandListHandle list) {
			order.push_back(part);
			lists.push_back(list.id);
		});
		EXPECT_EQ(order, (std::vector<uint32_t>{ 0, 1, 2, 3, 4 }));
		EXPECT_EQ(lists, (std::vector<uint32_t>{ 7, 7, 7, 7, 7 }));
	}

	TEST(RenderParts, ThePartsAreOneForEachGrainUpToTheMostAndOneAtLeast) {
		auto& most = Params::value("Render", "partsMost", 4);
		const int was = most;
		most = 4;
		EXPECT_EQ(partsFor(0, 300), 1u);
		EXPECT_EQ(partsFor(299, 300), 1u);
		EXPECT_EQ(partsFor(600, 300), 2u);
		EXPECT_EQ(partsFor(100000, 300), 4u);
		most = 1;
		EXPECT_EQ(partsFor(100000, 300), 1u) << "one part: all recorded here, as one list";
		most = was;
	}
}
