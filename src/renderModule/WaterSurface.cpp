#include "renderModule/WaterSurface.h"

#include <utility>

namespace SFE::Render::WaterSurface {
	namespace {
		std::vector<Vertex> gTriangles;
		std::function<float(float, float)> gLevelAt;
		uint64_t gVersion = 0;
	}

	void set(std::vector<Vertex> triangles, std::function<float(float, float)> levelAt) {
		gTriangles = std::move(triangles);
		gLevelAt = std::move(levelAt);
		++gVersion;
	}

	void clear() {
		gTriangles.clear();
		gLevelAt = {};
		++gVersion;
	}

	bool has() {
		return !gTriangles.empty();
	}

	const std::vector<Vertex>& triangles() {
		return gTriangles;
	}

	uint64_t version() {
		return gVersion;
	}

	float levelAt(const float x, const float z) {
		return gLevelAt ? gLevelAt(x, z) : 0.f;
	}
}
