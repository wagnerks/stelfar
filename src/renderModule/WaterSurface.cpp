#include "renderModule/WaterSurface.h"

#include <utility>

namespace SFE::Render::WaterSurface {
	namespace {
		std::vector<Vertex> gTriangles;
		std::function<float(float, float)> gLevelAt;
		std::function<float(float, float)> gFetchAt;
		uint64_t gVersion = 0;
	}

	void set(std::vector<Vertex> triangles, std::function<float(float, float)> levelAt, std::function<float(float, float)> fetchAt) {
		gTriangles = std::move(triangles);
		gLevelAt = std::move(levelAt);
		gFetchAt = std::move(fetchAt);
		++gVersion;
	}

	void clear() {
		gTriangles.clear();
		gLevelAt = {};
		gFetchAt = {};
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

	float fetchAt(const float x, const float z) {
		return gFetchAt ? gFetchAt(x, z) : Vertex{}.fetch;
	}
}
