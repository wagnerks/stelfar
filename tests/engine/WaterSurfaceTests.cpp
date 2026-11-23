#include <gtest/gtest.h>

#include "renderModule/WaterSurface.h"

// The water an application lays (WaterSurface::set): each corner's fetch, the open water the wind runs over to it, comes
// to the water's shaders with it (water.fs raises the surf by it); a corner told none is open water, as all water was
// before it was told, so its shore keeps its surf.
namespace SFE::EngineTests {
	TEST(WaterSurface, ACornerToldNoFetchIsOpenWater) {
		const Render::WaterSurface::Vertex corner{ 1.f, 2.f, 3.f, 0.f, 0.f };
		EXPECT_GE(corner.fetch, 1000.f);
	}

	TEST(WaterSurface, KeepsTheFetchItIsGiven) {
		std::vector<Render::WaterSurface::Vertex> triangles = {
			{ 0.f, 1.f, 0.f, 0.f, 0.f, 18.f }, { 2.f, 1.f, 0.f, 0.f, 0.f, 18.f }, { 0.f, 1.f, 2.f, 0.f, 0.f, 120.f },
		};
		Render::WaterSurface::set(triangles, [](float, float) { return 1.f; });
		ASSERT_EQ(Render::WaterSurface::triangles().size(), 3u);
		EXPECT_FLOAT_EQ(Render::WaterSurface::triangles()[0].fetch, 18.f);
		EXPECT_FLOAT_EQ(Render::WaterSurface::triangles()[2].fetch, 120.f);
		Render::WaterSurface::clear();
	}
}
