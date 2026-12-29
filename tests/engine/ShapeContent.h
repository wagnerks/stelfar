#pragma once

#include <cmath>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "VoxelDraw.h"
#include "assetsModule/modelModule/Material.h"
#include "assetsModule/modelModule/Mesh.h"
#include "assetsModule/modelModule/Vertex.h"
#include "assetsModule/modelModule/VoxelModel.h"

// Models the far forms' tests make and measure: a sheet at a slant, a closed box, a cloud of cut-out leaves, each its
// parts (a mesh and its material), the pictures its materials name and its triangles as they stop light.
namespace SFE::ShapeContent {
	using VoxelDraw::Triangle;

	inline constexpr double kPi = 3.14159265358979;

	struct Rotation {
		double m[3][3]{ { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } }; // out[r] = sum m[r][c] in[c]
		void apply(const double in[3], double out[3]) const {
			for (int r = 0; r < 3; ++r) {
				out[r] = m[r][0] * in[0] + m[r][1] * in[1] + m[r][2] * in[2];
			}
		}
	};

	inline Rotation randomRotation(std::mt19937& rng) {
		std::normal_distribution<double> g(0.0, 1.0);
		double q[4] = { g(rng), g(rng), g(rng), g(rng) };
		const double l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
		for (double& x : q) {
			x /= l;
		}
		const double w = q[0], x = q[1], y = q[2], z = q[3];
		Rotation r;
		r.m[0][0] = 1 - 2 * (y * y + z * z);
		r.m[0][1] = 2 * (x * y - w * z);
		r.m[0][2] = 2 * (x * z + w * y);
		r.m[1][0] = 2 * (x * y + w * z);
		r.m[1][1] = 1 - 2 * (x * x + z * z);
		r.m[1][2] = 2 * (y * z - w * x);
		r.m[2][0] = 2 * (x * z - w * y);
		r.m[2][1] = 2 * (y * z + w * x);
		r.m[2][2] = 1 - 2 * (x * x + y * y);
		return r;
	}

	// A model to make voxels of: its parts (each a mesh and its material), the pictures its materials name, and its
	// triangles as they stop light.
	struct Content {
		struct Part {
			Mesh<Vertex3D> mesh;
			Material material;
		};
		std::vector<std::unique_ptr<Part>> parts;
		std::map<std::string, VoxelPicture> pictures;
		std::string name;

		Part& part() {
			parts.push_back(std::make_unique<Part>());
			return *parts.back();
		}
		std::vector<VoxelPart> voxelParts() const {
			std::vector<VoxelPart> out;
			for (const auto& p : parts) {
				out.push_back({ &p->mesh, &p->material });
			}
			return out;
		}
		VoxelTextures textures() const {
			VoxelTextures t;
			t.read = [this](const std::string& path, VoxelPicture& picture) {
				const auto it = pictures.find(path);
				if (it == pictures.end()) {
					return false;
				}
				picture = it->second;
				return true;
			};
			t.key = [this](const std::string& path) {
				uint64_t h = 1469598103934665603ull;
				const auto it = pictures.find(path);
				if (it != pictures.end()) {
					for (const uint8_t b : it->second.rgba) {
						h = (h ^ b) * 1099511628211ull;
					}
				}
				return h;
			};
			return t;
		}
		std::vector<Triangle> triangles() const {
			std::vector<Triangle> out;
			for (const auto& p : parts) {
				const auto diffuse = p->material.materialTextures.find(DIFFUSE);
				const VoxelPicture* alpha = nullptr;
				if (p->material.alphaCutout && diffuse != p->material.materialTextures.end()) {
					const auto it = pictures.find(diffuse->second.path);
					alpha = it != pictures.end() ? &it->second : nullptr;
				}
				for (size_t i = 0; i + 2 < p->mesh.indices.size(); i += 3) {
					Triangle t;
					for (int c = 0; c < 3; ++c) {
						const auto& v = p->mesh.vertices.read()[p->mesh.indices[i + c]];
						t.p[c][0] = v.position.x;
						t.p[c][1] = v.position.y;
						t.p[c][2] = v.position.z;
						t.uv[c][0] = v.texCoords.x;
						t.uv[c][1] = v.texCoords.y;
					}
					t.alpha = alpha;
					t.cutoff = p->material.alphaCutoff;
					out.push_back(t);
				}
			}
			return out;
		}
	};

	inline Vertex3D vertexAt(const double p[3], const double uv[2], const double n[3]) {
		Vertex3D v;
		v.position = { static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2]) };
		v.texCoords = { static_cast<float>(uv[0]), static_cast<float>(uv[1]) };
		v.normal = { static_cast<float>(n[0]), static_cast<float>(n[1]), static_cast<float>(n[2]) };
		return v;
	}

	// A quad of four corners in order round it, as two triangles, its normal by its winding.
	inline void addQuad(Mesh<Vertex3D>& mesh, const double c[4][3], const double uv[4][2]) {
		const double e1[3] = { c[1][0] - c[0][0], c[1][1] - c[0][1], c[1][2] - c[0][2] };
		const double e2[3] = { c[2][0] - c[0][0], c[2][1] - c[0][1], c[2][2] - c[0][2] };
		double n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
		const double l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		for (double& x : n) {
			x /= l;
		}
		const auto first = static_cast<unsigned>(mesh.vertices.size());
		for (int k = 0; k < 4; ++k) {
			mesh.vertices.edit().push_back(vertexAt(c[k], uv[k], n));
		}
		for (const unsigned i : { 0u, 1u, 2u, 0u, 2u, 3u }) {
			mesh.indices.push_back(first + i);
		}
	}

	// A rectangle `a` by `b` round `centre`, turned by `r`, its texture's square over it once.
	inline void addSheet(Mesh<Vertex3D>& mesh, const double centre[3], const double a, const double b, const Rotation& r) {
		double c[4][3];
		const double local[4][3] = { { -a / 2, -b / 2, 0 }, { a / 2, -b / 2, 0 }, { a / 2, b / 2, 0 }, { -a / 2, b / 2, 0 } };
		for (int k = 0; k < 4; ++k) {
			r.apply(local[k], c[k]);
			for (int x = 0; x < 3; ++x) {
				c[k][x] += centre[x];
			}
		}
		const double uv[4][2] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
		addQuad(mesh, c, uv);
	}

	// A closed box of half sizes `half` round `centre`, turned by `r`, its faces out.
	inline void addBox(Mesh<Vertex3D>& mesh, const double centre[3], const double half[3], const Rotation& r) {
		for (int axis = 0; axis < 3; ++axis) {
			for (const int side : { -1, 1 }) {
				const int b = (axis + 1) % 3;
				const int c = (axis + 2) % 3;
				const int order[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
				double corners[4][3];
				for (int k = 0; k < 4; ++k) {
					double local[3];
					local[axis] = side * half[axis];
					local[b] = order[k][0] * half[b];
					local[c] = order[k][1] * half[c];
					r.apply(local, corners[k]);
					for (int x = 0; x < 3; ++x) {
						corners[k][x] += centre[x];
					}
				}
				// Faced out: b x c is +axis, so a face on the low side runs the other way round.
				if (side < 0) {
					std::swap(corners[1], corners[3]);
				}
				const double uv[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
				addQuad(mesh, corners, uv);
			}
		}
	}

	// A closed sphere of `segments` round and half that from pole to pole, its faces out, sharing its vertices.
	inline void addSphere(Mesh<Vertex3D>& mesh, const double centre[3], const double radius, const int segments) {
		const int rings = segments / 2;
		const auto first = static_cast<unsigned>(mesh.vertices.size());
		for (int j = 0; j <= rings; ++j) {
			const double theta = kPi * j / rings;
			for (int i = 0; i <= segments; ++i) {
				const double phi = 2.0 * kPi * i / segments;
				const double n[3] = { std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi) };
				const double p[3] = { centre[0] + radius * n[0], centre[1] + radius * n[1], centre[2] + radius * n[2] };
				const double uv[2] = { static_cast<double>(i) / segments, static_cast<double>(j) / rings };
				mesh.vertices.edit().push_back(vertexAt(p, uv, n));
			}
		}
		const auto at = [&](const int j, const int i) { return first + static_cast<unsigned>(j * (segments + 1) + i); };
		const auto add = [&](unsigned a, unsigned b, unsigned c) {
			const auto& pa = mesh.vertices.read()[a].position;
			const auto& pb = mesh.vertices.read()[b].position;
			const auto& pc = mesh.vertices.read()[c].position;
			const double e1[3] = { pb.x - pa.x, pb.y - pa.y, pb.z - pa.z };
			const double e2[3] = { pc.x - pa.x, pc.y - pa.y, pc.z - pa.z };
			const double n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
			if (n[0] * n[0] + n[1] * n[1] + n[2] * n[2] < 1e-20) {
				return; // at a pole: two corners at one place
			}
			const double out[3] = { (pa.x + pb.x + pc.x) / 3 - centre[0], (pa.y + pb.y + pc.y) / 3 - centre[1], (pa.z + pb.z + pc.z) / 3 - centre[2] };
			if (n[0] * out[0] + n[1] * out[1] + n[2] * out[2] < 0.0) {
				std::swap(b, c);
			}
			mesh.indices.insert(mesh.indices.end(), { a, b, c });
		};
		for (int j = 0; j < rings; ++j) {
			for (int i = 0; i < segments; ++i) {
				add(at(j, i), at(j + 1, i), at(j + 1, i + 1));
				add(at(j, i), at(j + 1, i + 1), at(j, i + 1));
			}
		}
	}

	// A leaf's picture: a disc of red standing on green cut away, `size` texels a side.
	inline VoxelPicture leafPicture(const int size) {
		VoxelPicture p;
		p.width = size;
		p.height = size;
		p.rgba.resize(static_cast<size_t>(size) * size * 4);
		for (int y = 0; y < size; ++y) {
			for (int x = 0; x < size; ++x) {
				const double dx = (x + 0.5) / size - 0.5;
				const double dy = (y + 0.5) / size - 0.5;
				const bool in = dx * dx + dy * dy < 0.45 * 0.45;
				uint8_t* t = &p.rgba[(static_cast<size_t>(y) * size + x) * 4];
				t[0] = in ? 200 : 30;
				t[1] = in ? 40 : 200;
				t[2] = in ? 30 : 40;
				t[3] = in ? 255 : 0;
			}
		}
		return p;
	}

	// A sheet at a slant, open, seen from both sides.
	inline std::unique_ptr<Content> sheetContent() {
		auto c = std::make_unique<Content>();
		c->name = "a sheet at a slant";
		std::mt19937 rng(5);
		auto& part = c->part();
		const double centre[3] = { 0.13, 0.27, -0.08 };
		addSheet(part.mesh, centre, 1.0, 1.4, randomRotation(rng));
		return c;
	}

	// A closed box turned every way.
	inline std::unique_ptr<Content> boxContent() {
		auto c = std::make_unique<Content>();
		c->name = "a closed box";
		std::mt19937 rng(7);
		auto& part = c->part();
		part.mesh.oneSided = true;
		const double centre[3] = { -0.2, 0.4, 0.1 };
		const double half[3] = { 0.6, 0.35, 0.45 };
		addBox(part.mesh, centre, half, randomRotation(rng));
		return c;
	}

	// A crown of cut-out leaves, every way, in a ball.
	inline std::unique_ptr<Content> leavesContent(const int count = 160) {
		auto c = std::make_unique<Content>();
		c->name = "a cloud of cut-out leaves";
		c->pictures["leaf"] = leafPicture(64);
		std::mt19937 rng(11);
		std::uniform_real_distribution<double> unit(-1.0, 1.0);
		auto& part = c->part();
		part.material.alphaCutout = true;
		part.material.alphaCutoff = 0.5f;
		part.material.materialTextures[DIFFUSE].path = "leaf";
		for (int i = 0; i < count; ++i) {
			double p[3];
			do {
				for (double& x : p) {
					x = unit(rng);
				}
			} while (p[0] * p[0] + p[1] * p[1] + p[2] * p[2] > 1.0);
			const double centre[3] = { p[0] * 0.8, 1.0 + p[1] * 0.8, p[2] * 0.8 };
			addSheet(part.mesh, centre, 0.22, 0.22, randomRotation(rng));
		}
		return c;
	}
}
