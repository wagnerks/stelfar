#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "VoxelDraw.h"
#include "assetsModule/modelModule/ClusterMesh.h"
#include "assetsModule/modelModule/Material.h"
#include "assetsModule/modelModule/Mesh.h"
#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "assetsModule/modelModule/Vertex.h"
#include "assetsModule/modelModule/VoxelModel.h"
#include "core/FileSystem.h"
#include "core/Params.h"
#include "renderModule/VoxelRule.h"
#include "rhi/SpirvCompiler.h"

// A model's voxels (VoxelModel) stand for its triangles: at every level and from every direction, drawn as the GPU draws them
// (sfe_voxel.glsl), they stop the light its triangles stop -- a sheet at a slant, a closed body, a cloud of cut-out leaves --
// within what the level's voxels err by. Their colour is the colour of what stops the light, cut-out texels none of it; a
// sheet's normal is its own and a closed body's points out, a cloud's spread; the levels halve and cost no more than the
// triangles; the same parts make the same bytes; the cache gives back what it was given and nothing it was not; the rule's
// text is GLSL as well as C++.
namespace SFE::VoxelModelTests {
	using VoxelDraw::Triangle;
	using namespace Render::VoxelRule;

	constexpr double kPi = 3.14159265358979;

	struct Rotation {
		double m[3][3]{ { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } }; // out[r] = sum m[r][c] in[c]
		void apply(const double in[3], double out[3]) const {
			for (int r = 0; r < 3; ++r) {
				out[r] = m[r][0] * in[0] + m[r][1] * in[1] + m[r][2] * in[2];
			}
		}
	};

	Rotation randomRotation(std::mt19937& rng) {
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
						const auto& v = p->mesh.vertices[p->mesh.indices[i + c]];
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

	Vertex3D vertexAt(const double p[3], const double uv[2], const double n[3]) {
		Vertex3D v;
		v.position = { static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2]) };
		v.texCoords = { static_cast<float>(uv[0]), static_cast<float>(uv[1]) };
		v.normal = { static_cast<float>(n[0]), static_cast<float>(n[1]), static_cast<float>(n[2]) };
		return v;
	}

	// A quad of four corners in order round it, as two triangles, its normal by its winding.
	void addQuad(Mesh<Vertex3D>& mesh, const double c[4][3], const double uv[4][2]) {
		const double e1[3] = { c[1][0] - c[0][0], c[1][1] - c[0][1], c[1][2] - c[0][2] };
		const double e2[3] = { c[2][0] - c[0][0], c[2][1] - c[0][1], c[2][2] - c[0][2] };
		double n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
		const double l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		for (double& x : n) {
			x /= l;
		}
		const auto first = static_cast<unsigned>(mesh.vertices.size());
		for (int k = 0; k < 4; ++k) {
			mesh.vertices.push_back(vertexAt(c[k], uv[k], n));
		}
		for (const unsigned i : { 0u, 1u, 2u, 0u, 2u, 3u }) {
			mesh.indices.push_back(first + i);
		}
	}

	// A rectangle `a` by `b` round `centre`, turned by `r`, its texture's square over it once.
	void addSheet(Mesh<Vertex3D>& mesh, const double centre[3], const double a, const double b, const Rotation& r) {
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
	void addBox(Mesh<Vertex3D>& mesh, const double centre[3], const double half[3], const Rotation& r) {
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
	void addSphere(Mesh<Vertex3D>& mesh, const double centre[3], const double radius, const int segments) {
		const int rings = segments / 2;
		const auto first = static_cast<unsigned>(mesh.vertices.size());
		for (int j = 0; j <= rings; ++j) {
			const double theta = kPi * j / rings;
			for (int i = 0; i <= segments; ++i) {
				const double phi = 2.0 * kPi * i / segments;
				const double n[3] = { std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi) };
				const double p[3] = { centre[0] + radius * n[0], centre[1] + radius * n[1], centre[2] + radius * n[2] };
				const double uv[2] = { static_cast<double>(i) / segments, static_cast<double>(j) / rings };
				mesh.vertices.push_back(vertexAt(p, uv, n));
			}
		}
		const auto at = [&](const int j, const int i) { return first + static_cast<unsigned>(j * (segments + 1) + i); };
		const auto add = [&](unsigned a, unsigned b, unsigned c) {
			const auto& pa = mesh.vertices[a].position;
			const auto& pb = mesh.vertices[b].position;
			const auto& pc = mesh.vertices[c].position;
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
	VoxelPicture leafPicture(const int size) {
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
	std::unique_ptr<Content> sheetContent() {
		auto c = std::make_unique<Content>();
		c->name = "a sheet at a slant";
		std::mt19937 rng(5);
		auto& part = c->part();
		const double centre[3] = { 0.13, 0.27, -0.08 };
		addSheet(part.mesh, centre, 1.0, 1.4, randomRotation(rng));
		return c;
	}

	// A closed box turned every way.
	std::unique_ptr<Content> boxContent() {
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
	std::unique_ptr<Content> leavesContent(const int count = 160) {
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

	VoxelModelOptions unlimited() {
		VoxelModelOptions o;
		o.triangles = 100000000;
		return o;
	}

	// The voxels of every level, drawn by the rule, against the triangles from all round. What they stop parts from what
	// the triangles stop by no more than a share of it, a band a quarter of a voxel's edge wide along the outline of the
	// content's box (what a level promises: its outline within its edge, shown where its edge is a pixel or less), and
	// what its normals, kept in two bytes, turn each surface by as seen from there (a surface seen edge-on).
	void stopsAsTriangles(const Content& content, const double share) {
		const auto parts = content.voxelParts();
		const VoxelModel model = buildVoxelModel(parts, content.textures(), unlimited());
		ASSERT_TRUE(model) << content.name;
		std::string why;
		ASSERT_TRUE(validateVoxelModel(model, &why)) << content.name << ": " << why;
		const auto triangles = content.triangles();
		const double lo[3] = { model.lo[0], model.lo[1], model.lo[2] };
		const double hi[3] = { model.hi[0], model.hi[1], model.hi[2] };
		const double extent = (std::max)({ hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2] });
		const auto directions = VoxelDraw::directions(14);
		std::vector<double> truth;
		std::vector<double> turned; // what the kept normals may turn the surfaces' outline by, from each direction
		std::vector<VoxelDraw::Bundle> bundles;
		for (const auto& d : directions) {
			bundles.push_back(VoxelDraw::bundleOf(lo, hi, d.data(), extent / 160.0));
			truth.push_back(VoxelDraw::stopped(bundles.back(), [&](const double o[3], const double dir[3]) { return VoxelDraw::throughTriangles(triangles, o, dir); }));
			turned.push_back(VoxelDraw::turnedBy(triangles, bundles.back().d));
		}
		std::printf("%s: %u triangles, %zu levels, %.1f ms\n", content.name.c_str(), model.stats.triangles, model.levels.size(), model.stats.buildMs);
		for (uint32_t level = 0; level < model.levels.size(); ++level) {
			const auto field = VoxelDraw::fieldOf(model, level);
			const double edge = model.levels[level].edge;
			double worst = 0.0;
			double mean = 0.0;
			for (size_t i = 0; i < directions.size(); ++i) {
				const auto& b = bundles[i];
				const double drawn = VoxelDraw::stopped(b, [&](const double o[3], const double dir[3]) { return VoxelDraw::through(field, o, dir); });
				const double allowed = share * truth[i] + 0.25 * edge * 2.0 * (b.width() + b.height()) + turned[i];
				EXPECT_LE(std::fabs(drawn - truth[i]), allowed) << content.name << ", level " << level << " (" << model.levels[level].voxelCount
					<< " voxels of " << edge << "), from (" << directions[i][0] << ", " << directions[i][1] << ", " << directions[i][2] << "): "
					<< drawn << " stopped, the triangles " << truth[i];
				worst = (std::max)(worst, std::fabs(drawn - truth[i]) / truth[i]);
				mean += std::fabs(drawn - truth[i]) / truth[i] / directions.size();
			}
			std::printf("  level %u: %6u voxels of %.4f, stopped light off by %.1f%% on average, %.1f%% at most\n", level, model.levels[level].voxelCount, edge,
				100.0 * mean, 100.0 * worst);
		}
	}

	TEST(VoxelModel, ASheetAtASlantStopsWhatItsTrianglesStop) {
		stopsAsTriangles(*sheetContent(), 0.03);
	}

	TEST(VoxelModel, AClosedBodyStopsWhatItsTrianglesStop) {
		stopsAsTriangles(*boxContent(), 0.03);
	}

	TEST(VoxelModel, ACloudOfCutOutLeavesStopsWhatItsTrianglesStop) {
		stopsAsTriangles(*leavesContent(), 0.06);
	}

	// A voxel's colour is that of what stops the light in it: a leaf's texels cut away give it none of theirs, and a sheet
	// half one colour and half another keeps each half its own.
	TEST(VoxelModel, TheColourIsOfWhatStopsTheLight) {
		const auto leaves = leavesContent(40);
		const VoxelModel model = buildVoxelModel(leaves->voxelParts(), leaves->textures(), unlimited());
		ASSERT_TRUE(model);
		for (const Voxel& v : model.voxels) {
			EXPECT_NEAR(v.albedo[0], 200, 6);
			EXPECT_NEAR(v.albedo[1], 40, 6);
			EXPECT_NEAR(v.albedo[2], 30, 6);
		}

		Content halves;
		VoxelPicture two;
		two.width = 64;
		two.height = 64;
		two.rgba.resize(64 * 64 * 4);
		for (int y = 0; y < 64; ++y) {
			for (int x = 0; x < 64; ++x) {
				uint8_t* t = &two.rgba[(static_cast<size_t>(y) * 64 + x) * 4];
				t[0] = x < 32 ? 220 : 20;
				t[1] = 60;
				t[2] = x < 32 ? 20 : 220;
				t[3] = 255;
			}
		}
		halves.pictures["two"] = two;
		auto& part = halves.part();
		part.material.materialTextures[DIFFUSE].path = "two";
		const Rotation flat;
		const double centre[3] = { 0.0, 0.0, 0.0 };
		addSheet(part.mesh, centre, 2.0, 1.0, flat);
		const VoxelModel sheet = buildVoxelModel(halves.voxelParts(), halves.textures(), unlimited());
		ASSERT_TRUE(sheet);
		const auto& finest = sheet.levels[0];
		size_t judged = 0;
		for (uint32_t b = finest.firstBrick; b < finest.firstBrick + finest.brickCount; ++b) {
			const VoxelBrick& brick = sheet.bricks[b];
			uint32_t index = brick.firstVoxel;
			for (uint32_t bit = 0; bit < 64; ++bit) {
				if (!(brick.occupied[bit >> 5] & (1u << (bit & 31u)))) {
					continue;
				}
				const Voxel& v = sheet.voxels[index++];
				int32_t i = 0, j = 0, k = 0;
				voxelPlace(brick, bit, i, j, k);
				const double x = finest.origin[0] + (i + 0.5) * finest.edge;
				// Where the halves meet, and the sheet's ends, where its picture, repeating, runs on into the other end's
				// within a texel and a half (as the GPU samples it).
				const double texel = 2.0 / 64.0;
				if (std::fabs(x) < finest.edge * 1.5 + texel * 1.5 || std::fabs(x) > 1.0 - finest.edge * 1.5 - texel * 1.5) {
					continue;
				}
				++judged;
				EXPECT_NEAR(v.albedo[0], x < 0.0 ? 220 : 20, 6) << "at x " << x;
				EXPECT_NEAR(v.albedo[2], x < 0.0 ? 20 : 220, 6) << "at x " << x;
			}
		}
		EXPECT_GT(judged, 16u);
	}

	// A closed body's voxels on its surface face out; a sheet seen from both sides keeps its own normal as an axis, its
	// normals agreeing, and is drawn as a sheet; a crown's coarsest voxels spread every way and are drawn as boxes.
	TEST(VoxelModel, NormalsAreTheSurfacesOwn) {
		Content ball;
		auto& part = ball.part();
		part.mesh.oneSided = true;
		const double centre[3] = { 0.1, 0.2, 0.3 };
		addSphere(part.mesh, centre, 1.0, 48);
		const VoxelModel sphere = buildVoxelModel(ball.voxelParts(), ball.textures(), unlimited());
		ASSERT_TRUE(sphere);
		EXPECT_EQ(sphere.stats.closedParts, 1u);
		const auto& finest = sphere.levels[0];
		size_t surface = 0;
		for (uint32_t b = finest.firstBrick; b < finest.firstBrick + finest.brickCount; ++b) {
			const VoxelBrick& brick = sphere.bricks[b];
			uint32_t index = brick.firstVoxel;
			for (uint32_t bit = 0; bit < 64; ++bit) {
				if (!(brick.occupied[bit >> 5] & (1u << (bit & 31u)))) {
					continue;
				}
				const Voxel& v = sphere.voxels[index++];
				if ((v.spread & 127u) == 0) {
					continue; // the body's inside, with no surface of its own
				}
				int32_t i = 0, j = 0, k = 0;
				voxelPlace(brick, bit, i, j, k);
				const double p[3] = { finest.origin[0] + (i + 0.5) * finest.edge - centre[0], finest.origin[1] + (j + 0.5) * finest.edge - centre[1],
					finest.origin[2] + (k + 0.5) * finest.edge - centre[2] };
				const double r = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
				float n[3];
				voxelNormal(v, n[0], n[1], n[2]);
				EXPECT_GT((n[0] * p[0] + n[1] * p[1] + n[2] * p[2]) / r, 0.9) << "a voxel " << r << " from the middle";
				EXPECT_EQ(v.spread & 128u, 0u);
				++surface;
			}
		}
		EXPECT_GT(surface, 100u);

		Content sheet;
		auto& flat = sheet.part();
		std::mt19937 rng(3);
		const Rotation turn = randomRotation(rng);
		const double origin[3] = { 0.0, 0.0, 0.0 };
		addSheet(flat.mesh, origin, 1.5, 1.5, turn);
		const double z[3] = { 0.0, 0.0, 1.0 };
		double own[3];
		turn.apply(z, own);
		const VoxelModel plane = buildVoxelModel(sheet.voxelParts(), sheet.textures(), unlimited());
		ASSERT_TRUE(plane);
		// Each voxel the sheet runs well through is drawn as a sheet; one it only clips, whose few rays a side say little
		// of its slant, may be drawn as a box.
		size_t sheets = 0;
		size_t through = 0;
		const auto& level = plane.levels[0];
		for (uint32_t i = level.firstVoxel; i < level.firstVoxel + level.voxelCount; ++i) {
			const Voxel& v = plane.voxels[i];
			float n[3];
			voxelNormal(v, n[0], n[1], n[2]);
			EXPECT_GT(std::fabs(n[0] * own[0] + n[1] * own[1] + n[2] * own[2]), 0.99);
			EXPECT_NE(v.spread & 128u, 0u);
			EXPECT_GE(v.spread & 127u, 120u);
			const float c[3] = { v.cover[0] / 255.f, v.cover[1] / 255.f, v.cover[2] / 255.f };
			const bool sheet = sfeVoxelIsSheet(c[0], c[1], c[2], n[0], n[1], n[2], (v.spread & 127u) / 127.f);
			sheets += sheet ? 1 : 0;
			if (sfeVoxelSheetStops(c[0], c[1], c[2], n[0], n[1], n[2]) >= 0.3f) {
				++through;
				EXPECT_TRUE(sheet) << "covers " << c[0] << ", " << c[1] << ", " << c[2] << ", normal " << n[0] << ", " << n[1] << ", " << n[2];
			}
		}
		EXPECT_GT(through, level.voxelCount / 2);
		EXPECT_GT(sheets, level.voxelCount * 8 / 10);
		std::printf("a sheet's finest level: %u voxels, %zu drawn as sheets, %zu run well through\n", level.voxelCount, sheets, through);

		const auto leaves = leavesContent();
		const VoxelModel crown = buildVoxelModel(leaves->voxelParts(), leaves->textures(), unlimited());
		ASSERT_TRUE(crown);
		const auto& top = crown.levels.back();
		for (uint32_t i = top.firstVoxel; i < top.firstVoxel + top.voxelCount; ++i) {
			const Voxel& v = crown.voxels[i];
			float n[3];
			voxelNormal(v, n[0], n[1], n[2]);
			EXPECT_LT(v.spread & 127u, 64u);
			EXPECT_FALSE(sfeVoxelIsSheet(v.cover[0] / 255.f, v.cover[1] / 255.f, v.cover[2] / 255.f, n[0], n[1], n[2], (v.spread & 127u) / 127.f));
		}
	}

	// From about the model's size down, each level half the edge of the one over it, holding together; each but the first
	// costs no more than the triangles do, and none holds more than the most voxels.
	TEST(VoxelModel, LevelsHalveWithinWhatTheyMayCost) {
		const auto leaves = leavesContent();
		for (const uint32_t triangles : { 0u, 2000u, 20000u, 100000000u }) {
			VoxelModelOptions options;
			options.triangles = triangles;
			options.mostVoxels = 20000;
			const VoxelModel model = buildVoxelModel(leaves->voxelParts(), leaves->textures(), options);
			ASSERT_TRUE(model);
			std::string why;
			EXPECT_TRUE(validateVoxelModel(model, &why)) << why;
			const double budget = triangles ? triangles : model.stats.triangles;
			const auto& top = model.levels.back();
			const float extent = (std::max)({ model.hi[0] - model.lo[0], model.hi[1] - model.lo[1], model.hi[2] - model.lo[2] });
			EXPECT_FLOAT_EQ(top.edge, extent);
			for (size_t l = 0; l < model.levels.size(); ++l) {
				if (l + 1 < model.levels.size()) {
					EXPECT_FLOAT_EQ(model.levels[l + 1].edge, model.levels[l].edge * 2.f);
					EXPECT_LE(model.levels[l].voxelCount * options.voxelCost, budget) << "level " << l;
					EXPECT_LE(model.levels[l].voxelCount, options.mostVoxels) << "level " << l;
				}
			}
			std::printf("budget %u: %zu levels, the finest %u voxels of %.4f\n", triangles, model.levels.size(), model.levels[0].voxelCount, model.levels[0].edge);
		}
		VoxelModelOptions few;
		few.triangles = 1;
		const VoxelModel one = buildVoxelModel(leaves->voxelParts(), leaves->textures(), few);
		ASSERT_EQ(one.levels.size(), 1u) << "the model's own size is always made";
	}

	// Asked for finer voxels for the scene's cells, the levels go on past what a copy by itself may cost, down to the first
	// no larger than asked: those a copy is drawn at by itself are the very ones made when none finer is asked for, and each
	// finer one -- the cells' only -- costs more than the triangles, holds no more than the most voxels and halves the edge.
	TEST(VoxelModel, LevelsPastWhatACopyMayCostAreTheCellsOnly) {
		const auto leaves = leavesContent();
		VoxelModelOptions plain;
		plain.triangles = 2000;
		plain.mostVoxels = 200000;
		const VoxelModel own = buildVoxelModel(leaves->voxelParts(), leaves->textures(), plain);
		ASSERT_TRUE(own);
		EXPECT_EQ(own.alone, 0u);
		for (const float share : { 0.5f, 0.25f, 0.125f }) {
			VoxelModelOptions options = plain;
			options.finest = own.levels[0].edge * share;
			const VoxelModel model = buildVoxelModel(leaves->voxelParts(), leaves->textures(), options);
			ASSERT_TRUE(model);
			std::string why;
			EXPECT_TRUE(validateVoxelModel(model, &why)) << why;
			ASSERT_EQ(model.levels.size() - model.alone, own.levels.size()) << "finest " << options.finest;
			for (size_t l = 0; l < own.levels.size(); ++l) {
				const VoxelLevel& a = own.levels[l];
				const VoxelLevel& b = model.levels[model.alone + l];
				EXPECT_FLOAT_EQ(a.edge, b.edge);
				ASSERT_EQ(a.voxelCount, b.voxelCount) << "level " << l;
				EXPECT_EQ(std::memcmp(&own.voxels[a.firstVoxel], &model.voxels[b.firstVoxel], a.voxelCount * sizeof(Voxel)), 0) << "level " << l;
			}
			EXPECT_LE(model.levels[0].edge, options.finest);
			EXPECT_GT(model.levels[1].edge, options.finest) << "a level finer than asked for";
			for (uint32_t l = 0; l < model.alone; ++l) {
				EXPECT_FLOAT_EQ(model.levels[l + 1].edge, model.levels[l].edge * 2.f);
				EXPECT_GT(static_cast<double>(model.levels[l].voxelCount) * options.voxelCost, options.triangles) << "level " << l;
				EXPECT_LE(model.levels[l].voxelCount, options.mostVoxels) << "level " << l;
			}
			std::printf("finest %.4f: %u levels for the cells only, the finest %u voxels; a copy by itself from %.4f\n", options.finest, model.alone,
				model.levels[0].voxelCount, model.levels[model.alone].edge);
		}
		// The most voxels hold even against the finest asked for.
		VoxelModelOptions tight = plain;
		tight.mostVoxels = own.levels[0].voxelCount * 3;
		tight.finest = own.levels[0].edge / 64.f;
		const VoxelModel held = buildVoxelModel(leaves->voxelParts(), leaves->textures(), tight);
		for (const auto& level : held.levels) {
			EXPECT_LE(level.voxelCount, tight.mostVoxels);
		}
		EXPECT_GT(held.levels[0].edge, tight.finest);
	}

	// Each level a copy is drawn at by itself is measured against its triangles: it errs by no less than its edge nor a
	// finer level, by about its edge where its voxels draw what the triangles do (a closed box, a sheet), and a level moved
	// off its place by a few of its voxels is measured to stray by about as far.
	TEST(VoxelModel, EachLevelIsMeasuredAgainstItsTriangles) {
		for (const auto& content : { boxContent(), sheetContent(), leavesContent() }) {
			const VoxelModel model = buildVoxelModel(content->voxelParts(), content->textures(), unlimited());
			ASSERT_TRUE(model) << content->name;
			std::string why;
			EXPECT_TRUE(validateVoxelModel(model, &why)) << content->name << ": " << why;
			std::printf("%s, measured in %.1f of %.1f ms:", content->name.c_str(), model.stats.measureMs, model.stats.buildMs);
			for (uint32_t l = 0; l < model.levels.size(); ++l) {
				const VoxelLevel& level = model.levels[l];
				EXPECT_GE(level.error, level.edge) << content->name << ", level " << l;
				if (l > 0) {
					EXPECT_GE(level.error, model.levels[l - 1].error) << content->name << ", level " << l;
				}
				if (content->name != "a cloud of cut-out leaves") {
					EXPECT_LE(level.error, 2.f * level.edge) << content->name << ", level " << l << " of " << level.edge;
				}
				std::printf(" %.3f by %.3f", level.edge, level.error);
			}
			std::printf("\n");
		}
		const auto box = boxContent();
		const VoxelModel model = buildVoxelModel(box->voxelParts(), box->textures(), unlimited());
		ASSERT_GT(model.levels.size(), 3u);
		const uint32_t l = static_cast<uint32_t>(model.levels.size()) / 2;
		const float edge = model.levels[l].edge;
		const float own = measureVoxelLevel(model, l, box->voxelParts(), box->textures());
		EXPECT_LE(own, 2.f * edge);
		for (const float moved : { 1.5f, 3.f }) {
			VoxelModel off = model;
			off.levels[l].origin[1] += moved * edge;
			const float strays = measureVoxelLevel(off, l, box->voxelParts(), box->textures());
			EXPECT_GE(strays, 0.5f * moved * edge) << "moved by " << moved << " voxels of " << edge;
			EXPECT_LE(strays, 1.5f * moved * edge + own) << "moved by " << moved << " voxels of " << edge;
			std::printf("level %u of %.3f, its own %.3f, moved by %.1f of its voxels: measured %.3f\n", l, edge, own, moved, strays);
		}
	}

	bool sameBytes(const VoxelModel& a, const VoxelModel& b) {
		if (a.levels.size() != b.levels.size() || a.bricks.size() != b.bricks.size() || a.voxels.size() != b.voxels.size() || a.alone != b.alone) {
			return false;
		}
		return std::memcmp(a.levels.data(), b.levels.data(), a.levels.size() * sizeof(VoxelLevel)) == 0
			&& std::memcmp(a.bricks.data(), b.bricks.data(), a.bricks.size() * sizeof(VoxelBrick)) == 0
			&& std::memcmp(a.voxels.data(), b.voxels.data(), a.voxels.size() * sizeof(Voxel)) == 0
			&& std::memcmp(a.lo, b.lo, sizeof(a.lo)) == 0 && std::memcmp(a.hi, b.hi, sizeof(a.hi)) == 0;
	}

	TEST(VoxelModel, TheSamePartsMakeTheSameBytes) {
		for (const auto& content : { leavesContent(), boxContent(), sheetContent() }) {
			const VoxelModel a = buildVoxelModel(content->voxelParts(), content->textures(), unlimited());
			const VoxelModel b = buildVoxelModel(content->voxelParts(), content->textures(), unlimited());
			EXPECT_TRUE(sameBytes(a, b)) << content->name;
		}
	}

	// The key changes with anything the making reads; what is written reads back the same; a file of another key, of
	// another version, cut short or with a byte changed reads as nothing.
	TEST(VoxelModelCache, WhatIsKeptComesBackAndNothingElse) {
		auto leaves = leavesContent(30);
		const auto key = voxelModelKey(leaves->voxelParts(), leaves->textures(), unlimited());
		EXPECT_EQ(key, voxelModelKey(leaves->voxelParts(), leaves->textures(), unlimited()));
		{
			auto options = unlimited();
			options.samples = 3;
			EXPECT_NE(key, voxelModelKey(leaves->voxelParts(), leaves->textures(), options));
			options = unlimited();
			options.finest = 0.01f;
			EXPECT_NE(key, voxelModelKey(leaves->voxelParts(), leaves->textures(), options));
		}
		leaves->parts[0]->material.alphaCutoff = 0.4f;
		EXPECT_NE(key, voxelModelKey(leaves->voxelParts(), leaves->textures(), unlimited()));
		leaves->parts[0]->material.alphaCutoff = 0.5f;
		leaves->parts[0]->mesh.vertices[3].position.y += 0.01f;
		EXPECT_NE(key, voxelModelKey(leaves->voxelParts(), leaves->textures(), unlimited()));
		leaves->parts[0]->mesh.vertices[3].position.y -= 0.01f;
		EXPECT_EQ(key, voxelModelKey(leaves->voxelParts(), leaves->textures(), unlimited()));
		leaves->pictures["leaf"].rgba[4 * 2000 + 3] ^= 0xFF;
		EXPECT_NE(key, voxelModelKey(leaves->voxelParts(), leaves->textures(), unlimited()));
		leaves->pictures["leaf"].rgba[4 * 2000 + 3] ^= 0xFF;
		{
			// The share two pictures may differ by, which the levels' errors are measured with: its own number, registered
			// with its initial.
			float& share = Params::value("Geometry", "measureShare", 0.25f);
			const float was = share;
			share = was * 0.5f;
			EXPECT_NE(key, voxelModelKey(leaves->voxelParts(), leaves->textures(), unlimited()));
			share = was;
			EXPECT_EQ(key, voxelModelKey(leaves->voxelParts(), leaves->textures(), unlimited()));
		}

		const VoxelModel made = buildVoxelModel(leaves->voxelParts(), leaves->textures(), unlimited());
		const auto file = (std::filesystem::temp_directory_path() / "sfe_voxel_model_test.bin").string();
		ASSERT_TRUE(writeVoxelModel(file, key, made));
		VoxelModel read;
		ASSERT_TRUE(readVoxelModel(file, key, read));
		EXPECT_TRUE(sameBytes(made, read));
		EXPECT_FALSE(readVoxelModel(file, key + 1, read));

		std::string bytes;
		{
			std::ifstream in(file, std::ios::binary);
			bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		}
		const auto rewrite = [&](const std::string& with) {
			std::ofstream out(file, std::ios::binary | std::ios::trunc);
			out.write(with.data(), static_cast<std::streamsize>(with.size()));
		};
		rewrite(bytes.substr(0, bytes.size() / 2));
		EXPECT_FALSE(readVoxelModel(file, key, read));
		for (const size_t at : { size_t{ 0 }, size_t{ 6 }, bytes.size() / 3, bytes.size() - 1 }) {
			std::string changed = bytes;
			changed[at] = static_cast<char>(changed[at] ^ 0x5A);
			rewrite(changed);
			EXPECT_FALSE(readVoxelModel(file, key, read)) << "a byte changed at " << at;
		}
		std::filesystem::remove(file);
	}

	// The piece of a plane inside a box: a face's square, a diagonal's rectangle, the hexagon through the middle, and any
	// other as many points of it as fall inside.
	TEST(VoxelRule, ASheetsPieceIsThePlaneInsideTheBox) {
		EXPECT_NEAR(sfeVoxelSheetArea(0.f, 1.f, 0.f, 0.f), 1.f, 1e-6f);
		EXPECT_NEAR(sfeVoxelSheetArea(0.f, 0.f, -1.f, 0.49f), 1.f, 1e-6f);
		EXPECT_NEAR(sfeVoxelSheetArea(1.f, 0.f, 0.f, 0.51f), 0.f, 1e-6f);
		const float r2 = std::sqrt(0.5f);
		EXPECT_NEAR(sfeVoxelSheetArea(r2, r2, 0.f, 0.f), std::sqrt(2.f), 1e-5f);
		const float r3 = std::sqrt(1.f / 3.f);
		EXPECT_NEAR(sfeVoxelSheetArea(r3, -r3, r3, 0.f), 3.f * std::sqrt(3.f) / 4.f, 1e-5f);
		std::mt19937 rng(17);
		std::uniform_real_distribution<float> unit(-1.f, 1.f);
		for (int i = 0; i < 40; ++i) {
			float n[3] = { unit(rng), unit(rng), unit(rng) };
			const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
			for (float& x : n) {
				x /= l;
			}
			const float offset = unit(rng) * 0.85f;
			// Points over the plane's square of side 2 round its foot, counted where they fall inside the box.
			double t1[3];
			const double helper[3] = { std::fabs(n[0]) < 0.9 ? 1.0 : 0.0, std::fabs(n[0]) < 0.9 ? 0.0 : 1.0, 0.0 };
			t1[0] = n[1] * helper[2] - n[2] * helper[1];
			t1[1] = n[2] * helper[0] - n[0] * helper[2];
			t1[2] = n[0] * helper[1] - n[1] * helper[0];
			const double tl = std::sqrt(t1[0] * t1[0] + t1[1] * t1[1] + t1[2] * t1[2]);
			for (double& x : t1) {
				x /= tl;
			}
			const double t2[3] = { n[1] * t1[2] - n[2] * t1[1], n[2] * t1[0] - n[0] * t1[2], n[0] * t1[1] - n[1] * t1[0] };
			const int steps = 600;
			size_t inside = 0;
			for (int a = 0; a < steps; ++a) {
				for (int b = 0; b < steps; ++b) {
					const double s = -1.0 + 2.0 * (a + 0.5) / steps;
					const double t = -1.0 + 2.0 * (b + 0.5) / steps;
					bool in = true;
					for (int k = 0; k < 3 && in; ++k) {
						in = std::fabs(n[k] * offset + t1[k] * s + t2[k] * t) <= 0.5;
					}
					inside += in ? 1 : 0;
				}
			}
			const double counted = 4.0 * inside / (static_cast<double>(steps) * steps);
			EXPECT_NEAR(sfeVoxelSheetArea(n[0], n[1], n[2], offset), counted, 0.01) << "normal " << n[0] << ", " << n[1] << ", " << n[2] << ", offset " << offset;
		}
	}

	// A box seen along an axis stops its cover there; a full one stops everything from every way; a thin one as thick
	// every way -- a few leaves turned every way -- stops as much light from every way, its outline wider aslant and as
	// much the less opaque (a thick one stops more aslant, its outline wider: a medium as dense would). A sheet is one whose normals agree and that stops light along its normal. A level shows where
	// its error does within the threshold.
	TEST(VoxelRule, TheRuleSaysWhatItSays) {
		EXPECT_NEAR(sfeVoxelOpacity(0.3f, 0.6f, 0.9f, 0.f, -2.f, 0.f), 0.6f, 1e-6f);
		EXPECT_NEAR(sfeVoxelOpacity(0.3f, 0.6f, 0.9f, 0.f, 0.f, 0.5f), 0.9f, 1e-6f);
		EXPECT_GT(sfeVoxelOpacity(1.f, 1.f, 1.f, 0.3f, -0.5f, 0.9f), 0.9999f);
		EXPECT_FLOAT_EQ(sfeVoxelOpacity(1.f, 1.f, 1.f, 0.f, 0.f, 0.f), 0.f);
		std::mt19937 rng(23);
		std::uniform_real_distribution<float> unit(-1.f, 1.f);
		for (const float c : { 0.02f, 0.2f }) {
			for (int i = 0; i < 20; ++i) {
				float d[3] = { unit(rng), unit(rng), unit(rng) };
				const float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
				const float outline = (std::fabs(d[0]) + std::fabs(d[1]) + std::fabs(d[2])) / l;
				EXPECT_NEAR(sfeVoxelOpacity(c, c, c, d[0], d[1], d[2]) * outline, c, c * 0.12f) << "cover " << c;
			}
		}
		const float r2 = std::sqrt(0.5f);
		EXPECT_TRUE(sfeVoxelIsSheet(r2, r2, 0.f, r2, r2, 0.f, 1.f));
		EXPECT_TRUE(sfeVoxelIsSheet(1.f, 0.3f, 0.3f, 1.f, 0.f, 0.f, 0.9f));
		EXPECT_FALSE(sfeVoxelIsSheet(0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 1.f));
		EXPECT_FALSE(sfeVoxelIsSheet(r2, r2, 0.f, r2, r2, 0.f, 0.5f));
		EXPECT_NEAR(sfeVoxelSheetAlpha(r2 * 0.5f, r2 * 0.5f, 0.f, r2, r2, 0.f, 0.f), 0.5f / std::sqrt(2.f), 1e-5f);
		EXPECT_EQ(sfeVoxelPlaneOffset(128u), 0.f);
		EXPECT_NEAR(sfeVoxelPlaneOffset(255u), kSfeVoxelHalfDiagonal, 1e-6f);
		// A sheet's piece reaches past the box as far as its kept plane may stray inside it: the normal's step over the
		// box's diagonal and half the offset's.
		EXPECT_GE(kSfeVoxelSheetReach, VoxelDraw::normalStep() * std::sqrt(3.0) + 0.5 * kSfeVoxelHalfDiagonal / 127.0);
		EXPECT_LE(kSfeVoxelSheetReach, VoxelDraw::normalStep() * std::sqrt(3.0) + 0.5 * kSfeVoxelHalfDiagonal / 127.0 + 0.002);
		EXPECT_TRUE(sfeVoxelSheetHolds(0.5f + kSfeVoxelSheetReach, 0.f, -0.5f));
		EXPECT_FALSE(sfeVoxelSheetHolds(0.f, -0.5f - kSfeVoxelSheetReach - 1e-4f, 0.f));

		EXPECT_TRUE(sfeVoxelShows(0.3f, 1.f));
		EXPECT_TRUE(sfeVoxelShows(1.f, 1.f));
		EXPECT_FALSE(sfeVoxelShows(1.01f, 1.f));
	}

	// The rule's text compiles as a compute shader, as the GPU will take it.
	TEST(VoxelRule, TheTextIsGlslToo) {
		std::string rule;
		ASSERT_TRUE(FileSystem::readFile("shaders/sfe_voxel.glsl", rule));
		const std::string source = "#version 450\nlayout(local_size_x = 1) in;\n" + rule + R"(
layout(set = 0, binding = 0, std430) buffer Out { float values[]; };
void main() {
    values[0] = sfeVoxelOpacity(values[1], values[2], values[3], values[4], values[5], values[6]);
    values[7] = sfeVoxelShows(values[8], values[9]) ? 1.0 : 0.0;
    values[11] = sfeVoxelSheetArea(values[12], values[13], values[14], values[15]);
    values[16] = sfeVoxelIsSheet(values[1], values[2], values[3], values[12], values[13], values[14], values[17]) ? 1.0 : 0.0;
    values[18] = sfeVoxelSheetAlpha(values[1], values[2], values[3], values[12], values[13], values[14], sfeVoxelPlaneOffset(uint(values[19])));
    values[20] = sfeVoxelSheetHolds(values[21], values[22], values[23]) ? 1.0 : 0.0;
}
)";
		EXPECT_FALSE(Render::compileSpirv(Render::ShaderStage::Compute, "voxel_rule_test", source, std::filesystem::path{}).empty());
	}

	// The loader gives a model its voxels when told to, none to one with an armature, and keeps them in the cache. Each
	// read from its file anew (reload), whatever another test loaded it with before.
	TEST(VoxelModel, TheLoaderGivesAModelItsVoxelsWhenAsked) {
		// The loader's own number: registered with its initial (true), or it is another number of the same name.
		bool& wanted = Params::value("Geometry", "voxels", true);
		const bool was = wanted;
		wanted = false;
		auto* plain = AssetsModule::ModelLoader::instance()->reload("../tests/data/models/gas-tank/Gas Tank.dae");
		wanted = true;
		auto* voxelled = AssetsModule::ModelLoader::instance()->reload("../tests/data/models/gas-tank/Gas Tank.obj");
		wanted = was;
		ASSERT_TRUE(plain && voxelled);
		EXPECT_FALSE(plain->voxels());
		ASSERT_TRUE(voxelled->voxels());
		std::string why;
		const VoxelModel& made = *voxelled->voxels();
		EXPECT_TRUE(validateVoxelModel(made, &why)) << why;
		EXPECT_GT(made.levels.size(), 1u);
		// Finer for the scene's cells when asked, from the same parts: the levels a copy is drawn at by itself the same.
		ASSERT_TRUE(made.finer);
		const float finest = made.levels.front().edge * 0.5f;
		const auto finer = made.finer(finest);
		ASSERT_TRUE(finer && *finer);
		EXPECT_TRUE(validateVoxelModel(*finer, &why)) << why;
		EXPECT_LT(finer->levels.front().edge, made.levels.front().edge);
		ASSERT_EQ(finer->levels.size() - finer->alone, made.levels.size() - made.alone);
		for (size_t l = 0; l + made.alone < made.levels.size(); ++l) {
			EXPECT_EQ(finer->levels[finer->alone + l].voxelCount, made.levels[made.alone + l].voxelCount) << "level " << l << " a copy is drawn at by itself";
		}
		std::printf("the loader's voxels down to %.4f, made finer when asked for %.4f down to %.4f\n", made.levels.front().edge, finest, finer->levels.front().edge);
	}

	// Not a check but a measure, run only when asked: SFE_VOXEL_MODELS, model files or folders of them separated by ';',
	// each made into voxels as the loader makes them (its triangles at their coarsest the budget); a line a model.
	TEST(VoxelModelReport, Models) {
		std::string all;
#ifdef _WIN32
		char* list = nullptr;
		size_t length = 0;
		if (_dupenv_s(&list, &length, "SFE_VOXEL_MODELS") == 0 && list) {
			all = list;
			std::free(list);
		}
#else
		const char* list = std::getenv("SFE_VOXEL_MODELS");
		all = list ? list : "";
#endif
		if (all.empty()) {
			GTEST_SKIP() << "SFE_VOXEL_MODELS names no models";
		}
		std::vector<std::filesystem::path> files;
		for (size_t from = 0; from <= all.size();) {
			const size_t to = (std::min)(all.find(';', from), all.size());
			const std::filesystem::path path = all.substr(from, to - from);
			from = to + 1;
			if (path.empty()) {
				continue;
			}
			if (std::filesystem::is_directory(path)) {
				for (const auto& entry : std::filesystem::recursive_directory_iterator(path)) {
					const auto ext = entry.path().extension().string();
					if (ext == ".gltf" || ext == ".glb" || ext == ".fbx") {
						files.push_back(entry.path());
					}
				}
			}
			else {
				files.push_back(path);
			}
		}
		std::sort(files.begin(), files.end());
		std::printf("%-48s %8s %7s %6s %9s %10s %8s %8s %8s %7s\n", "model", "tris", "budget", "levels", "finest", "voxels", "KB", "ms", "measure", "alone");
		double ms = 0.0;
		size_t bytes = 0;
		size_t made = 0;
		for (const auto& file : files) {
			auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
			if (!model || model->getLODs()->empty()) {
				std::printf("%-48s did not read\n", file.filename().string().c_str());
				continue;
			}
			std::vector<VoxelPart> parts;
			VoxelModelOptions options;
			for (auto* part : model->getLODs()->front().meshes) {
				parts.push_back({ &part->mesh, &part->material });
				const auto& mesh = part->mesh;
				const size_t indices = mesh.clusters && *mesh.clusters ? static_cast<size_t>(mesh.clusters->stats.rootTriangles) * 3
					: !mesh.lodIndices.empty() ? mesh.lodIndices.back().size() : mesh.indices.size();
				options.triangles += static_cast<uint32_t>(indices / 3);
			}
			const VoxelModel voxels = buildVoxelModel(parts, VoxelTextures::files(), options);
			std::string why;
			EXPECT_TRUE(validateVoxelModel(voxels, &why)) << file.string() << ": " << why;
			const size_t size = voxels.bricks.size() * sizeof(VoxelBrick) + voxels.voxels.size() * sizeof(Voxel) + voxels.levels.size() * sizeof(VoxelLevel);
			// The level a copy is drawn at by itself first: its error over its edge.
			const float alone = voxels.alone < voxels.levels.size() ? voxels.levels[voxels.alone].error / voxels.levels[voxels.alone].edge : 0.f;
			std::printf("%-48s %8u %7u %6zu %9.4f %10zu %8.1f %8.1f %8.1f %7.2f%s\n", file.filename().string().substr(0, 48).c_str(), voxels.stats.triangles, options.triangles,
				voxels.levels.size(), voxels.levels.empty() ? 0.f : voxels.levels[0].edge, voxels.voxels.size(), size / 1024.0, voxels.stats.buildMs, voxels.stats.measureMs, alone,
				voxels.stats.missingPictures ? (" (" + std::to_string(voxels.stats.missingPictures) + " pictures not read)").c_str() : "");
			ms += voxels.stats.buildMs;
			bytes += size;
			++made;
		}
		std::printf("%zu models: %.1f s, %.1f MB\n", made, ms / 1000.0, bytes / 1048576.0);
	}
}
