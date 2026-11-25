#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace SFE::Render::WaterSurface {
	// A surface of varying height, drawn in place of the level square of the scene's WaterComponent: triangles in world
	// space, each corner with the way the water runs there, on x and z, metres a second, and its fetch: metres of open
	// water the wind runs over to there -- how wide the water it is part of is, a pond's few metres or a lake's hundreds.
	// The waves the wind raises grow with it, and with them the surf on the shore (water.fs); none told, open water.
	struct Vertex {
		float x, y, z;
		float flowX, flowZ;
		float fetch = 1e4f;
	};
	// `levelAt` is the height of the water over a point of the ground: what the pass under the water asks of the eye;
	// `fetchAt` its fetch there (none told, open water), for the waves over the eye.
	void set(std::vector<Vertex> triangles, std::function<float(float x, float z)> levelAt, std::function<float(float x, float z)> fetchAt = {});
	void clear();
	bool has();
	const std::vector<Vertex>& triangles();
	uint64_t version();
	float levelAt(float x, float z);
	float fetchAt(float x, float z);
}
