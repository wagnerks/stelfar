#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace SFE::Render::WaterSurface {
	// A surface of varying height, drawn in place of the level square of the scene's WaterComponent: triangles in world
	// space, each corner with the way the water runs there, on x and z, metres a second.
	struct Vertex {
		float x, y, z;
		float flowX, flowZ;
	};
	// `levelAt` is the height of the water over a point of the ground: what the pass under the water asks of the eye.
	void set(std::vector<Vertex> triangles, std::function<float(float x, float z)> levelAt);
	void clear();
	bool has();
	const std::vector<Vertex>& triangles();
	uint64_t version();
	float levelAt(float x, float z);
}
