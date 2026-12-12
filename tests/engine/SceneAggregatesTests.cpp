#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "VoxelDraw.h"
#include "assetsModule/modelModule/BoundingVolume.h"
#include "assetsModule/modelModule/ClusterMesh.h"
#include "assetsModule/modelModule/Material.h"
#include "assetsModule/modelModule/Mesh.h"
#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "assetsModule/modelModule/Vertex.h"
#include "assetsModule/modelModule/VoxelModel.h"
#include "core/Params.h"
#include "mathModule/Quaternion.h"
#include "mathModule/Utils.h"
#include "renderModule/ClusterLodRule.h"
#include "renderModule/SceneAggregates.h"
#include "renderModule/SceneCullRule.h"

// The cells of the scene's tree each with an aggregate of everything under it (SceneAggregates): a view's walk draws every
// copy it takes once -- by itself, or as part of the one cell over it it stops at --, stopping at the first cell whose
// aggregate shows within the threshold and never at one under a cell that does; a view has made just the cells it stops
// at, and draws what it would with every cell made; past the budget what was drawn longest ago is let go of, and made
// again only where a view comes back to it; a change makes the cells over it stale at once, the walk going past them to
// what is there now, until they are made again on the workers, and a making overtaken by a change is thrown away; a cell
// says why it does not stand in, and takes its copies finer than a copy by itself is drawn; an aggregate stops the light
// its copies' triangles stop, and a wall of copies at a slant across its voxels stays whole; the same copies make the same
// aggregates whatever came before.
namespace SFE::SceneAggregatesTests {
	using Render::CellAggregate;
	using Render::SceneAggregateOptions;
	using Render::SceneAggregates;
	using Render::SceneTree;
	using Render::SceneTreeOptions;
	using Item = SceneTree::Item;
	using Source = SceneAggregates::Source;
	using VoxelDraw::Triangle;

	constexpr float kPi = 3.14159265f;

	// A model: its parts, the pictures they name, its voxels.
	struct Shape {
		struct Part {
			Mesh<Vertex3D> mesh;
			Material material;
		};
		std::vector<std::unique_ptr<Part>> parts;
		std::map<std::string, VoxelPicture> pictures;
		std::shared_ptr<const VoxelModel> voxels;
		float lo[3]{};
		float hi[3]{};
		std::atomic<int> finerMade{ 0 }; // how many times its voxels were made finer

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
			t.key = [](const std::string& path) { return static_cast<uint64_t>(std::hash<std::string>{}(path)); };
			return t;
		}
		// Its voxels as a model loading makes them: finer when asked (VoxelModel::finer), from the same parts, unless `finer`
		// is false.
		void make(const VoxelModelOptions& options, const bool finer = true) {
			auto made = std::make_shared<VoxelModel>(buildVoxelModel(voxelParts(), textures(), options));
			if (finer) {
				made->finer = [this, options](const float finest) {
					++finerMade;
					VoxelModelOptions asked = options;
					asked.finest = finest;
					return std::make_shared<const VoxelModel>(buildVoxelModel(voxelParts(), textures(), asked));
				};
			}
			voxels = made;
			std::memcpy(lo, voxels->lo, sizeof(lo));
			std::memcpy(hi, voxels->hi, sizeof(hi));
		}
		// Its triangles as `transform` puts them in the world.
		void triangles(const Math::Mat4& transform, std::vector<Triangle>& out) const {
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
						const Math::Vec4 w = transform * Math::Vec4(v.position, 1.f);
						t.p[c][0] = w.x;
						t.p[c][1] = w.y;
						t.p[c][2] = w.z;
						t.uv[c][0] = v.texCoords.x;
						t.uv[c][1] = v.texCoords.y;
					}
					t.alpha = alpha;
					t.cutoff = p->material.alphaCutoff;
					out.push_back(t);
				}
			}
		}
	};

	Vertex3D vertexAt(const float x, const float y, const float z, const float u, const float v, const Math::Vec3& n) {
		Vertex3D out;
		out.position = { x, y, z };
		out.texCoords = { u, v };
		out.normal = n;
		return out;
	}

	// A quad from four corners in order round it.
	void addQuad(Mesh<Vertex3D>& mesh, const Math::Vec3 c[4]) {
		const Math::Vec3 n = Math::normalize(Math::cross(c[1] - c[0], c[2] - c[0]));
		const auto first = static_cast<unsigned>(mesh.vertices.size());
		const float uv[4][2] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
		for (int k = 0; k < 4; ++k) {
			mesh.vertices.push_back(vertexAt(c[k].x, c[k].y, c[k].z, uv[k][0], uv[k][1], n));
		}
		for (const unsigned i : { 0u, 1u, 2u, 0u, 2u, 3u }) {
			mesh.indices.push_back(first + i);
		}
	}

	// A wall: an open sheet `width` along x and `height` up, standing on 0 round x = 0, z = 0.
	std::unique_ptr<Shape> wallShape(const float width, const float height) {
		auto s = std::make_unique<Shape>();
		s->parts.push_back(std::make_unique<Shape::Part>());
		const Math::Vec3 c[4] = { { -width / 2, 0.f, 0.f }, { width / 2, 0.f, 0.f }, { width / 2, height, 0.f }, { -width / 2, height, 0.f } };
		addQuad(s->parts[0]->mesh, c);
		return s;
	}

	// A closed block, `half` its half sizes, standing on 0.
	std::unique_ptr<Shape> blockShape(const Math::Vec3& half) {
		auto s = std::make_unique<Shape>();
		s->parts.push_back(std::make_unique<Shape::Part>());
		auto& mesh = s->parts[0]->mesh;
		mesh.oneSided = true;
		for (int axis = 0; axis < 3; ++axis) {
			for (const float side : { -1.f, 1.f }) {
				const int b = (axis + 1) % 3;
				const int c = (axis + 2) % 3;
				const float order[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
				Math::Vec3 corners[4];
				for (int k = 0; k < 4; ++k) {
					Math::Vec3 p{ 0.f };
					p[axis] = side * half[axis];
					p[b] = order[k][0] * half[b];
					p[c] = order[k][1] * half[c];
					p.y += half.y;
					corners[k] = p;
				}
				if (side < 0.f) {
					std::swap(corners[1], corners[3]);
				}
				addQuad(mesh, corners);
			}
		}
		return s;
	}

	// A small tree's crown of cut-out leaves on nothing, round 1.5 above its foot.
	std::unique_ptr<Shape> crownShape(const int leaves, const uint32_t seed) {
		auto s = std::make_unique<Shape>();
		VoxelPicture leaf;
		leaf.width = 32;
		leaf.height = 32;
		leaf.rgba.resize(32 * 32 * 4);
		for (int y = 0; y < 32; ++y) {
			for (int x = 0; x < 32; ++x) {
				const float dx = (x + 0.5f) / 32.f - 0.5f;
				const float dy = (y + 0.5f) / 32.f - 0.5f;
				uint8_t* t = &leaf.rgba[(static_cast<size_t>(y) * 32 + x) * 4];
				t[0] = 60;
				t[1] = 140;
				t[2] = 50;
				t[3] = dx * dx + dy * dy < 0.2f ? 255 : 0;
			}
		}
		s->pictures["leaf"] = leaf;
		s->parts.push_back(std::make_unique<Shape::Part>());
		auto& part = *s->parts[0];
		part.material.alphaCutout = true;
		part.material.alphaCutoff = 0.5f;
		part.material.materialTextures[DIFFUSE].path = "leaf";
		std::mt19937 rng(seed);
		std::uniform_real_distribution<float> unit(-1.f, 1.f);
		for (int i = 0; i < leaves; ++i) {
			Math::Vec3 p;
			do {
				p = { unit(rng), unit(rng), unit(rng) };
			} while (Math::dot(p, p) > 1.f);
			const Math::Vec3 centre = Math::Vec3{ 0.f, 1.5f, 0.f } + p;
			const Math::Vec3 a = Math::normalize(Math::Vec3{ unit(rng), unit(rng), unit(rng) }) * 0.15f;
			Math::Vec3 b = Math::cross(a, Math::normalize(Math::Vec3{ unit(rng), unit(rng), unit(rng) }));
			b = Math::normalize(b) * 0.15f;
			const Math::Vec3 c[4] = { centre - a - b, centre + a - b, centre + a + b, centre - a + b };
			addQuad(part.mesh, c);
		}
		return s;
	}

	VoxelModelOptions fineOptions() {
		VoxelModelOptions o;
		o.triangles = 100000000;
		o.mostVoxels = 40000;
		return o;
	}

	Math::Mat4 placed(const Math::Vec3& at, const float yaw, const float pitch, const float scale) {
		return Math::translate(Math::Mat4{ 1.f }, at) * Math::Quaternion<float>::fromEulerDegrees({ pitch, yaw, 0.f }).toMat4()
			* Math::scale(Math::Mat4{ 1.f }, Math::Vec3{ scale });
	}

	Item itemOf(const Shape& shape, const Math::Mat4& transform, const float reach = 0.f, const uint32_t mask = 3u) {
		Math::Vec3 lo{ 3.0e38f };
		Math::Vec3 hi{ -3.0e38f };
		for (int corner = 0; corner < 8; ++corner) {
			const Math::Vec4 p = transform * Math::Vec4{ corner & 1 ? shape.hi[0] : shape.lo[0], corner & 2 ? shape.hi[1] : shape.lo[1], corner & 4 ? shape.hi[2] : shape.lo[2], 1.f };
			lo = { (std::min)(lo.x, p.x), (std::min)(lo.y, p.y), (std::min)(lo.z, p.z) };
			hi = { (std::max)(hi.x, p.x), (std::max)(hi.y, p.y), (std::max)(hi.z, p.z) };
		}
		Item item;
		item.lo = lo;
		item.hi = hi;
		item.origin = Math::Vec2{ transform[3].x, transform[3].z };
		item.reach = reach;
		item.mask = mask;
		return item;
	}

	// A copy as a test keeps it.
	struct Copy {
		const Shape* shape = nullptr;
		Math::Mat4 transform{ 1.f };
		float reach = 0.f;
		uint32_t mask = 3u;
	};

	void tell(SceneAggregates& aggregates, const std::vector<uint32_t>& objects, const std::vector<Copy>& copies) {
		std::vector<Item> items;
		std::vector<Source> sources;
		for (const uint32_t o : objects) {
			const Copy& c = copies[o];
			items.push_back(itemOf(*c.shape, c.transform, c.reach, c.mask));
			sources.push_back({ c.shape->voxels, c.transform });
		}
		aggregates.set(objects, items, sources);
	}

	// Every cell made, as a load does before it shows.
	size_t makeAll(SceneAggregates& aggregates) {
		aggregates.wantAll();
		return aggregates.build();
	}

	// A right-handed camera at `eye` looking along `forward`.
	Math::Mat4 lookAlong(const Math::Vec3& eye, const Math::Vec3& forward) {
		const Math::Vec3 f = Math::normalize(forward);
		const Math::Vec3 up = std::fabs(f.y) > 0.99f ? Math::Vec3{ 1.f, 0.f, 0.f } : Math::Vec3{ 0.f, 1.f, 0.f };
		const Math::Vec3 r = Math::normalize(Math::cross(f, up));
		const Math::Vec3 u = Math::cross(r, f);
		Math::Mat4 view{ 1.f };
		view[0] = Math::Vec4{ r.x, u.x, -f.x, 0.f };
		view[1] = Math::Vec4{ r.y, u.y, -f.y, 0.f };
		view[2] = Math::Vec4{ r.z, u.z, -f.z, 0.f };
		view[3] = Math::Vec4{ -Math::dot(r, eye), -Math::dot(u, eye), Math::dot(f, eye), 1.f };
		return view;
	}

	// A camera's view as the walk takes it: `height` pixels high over a vertical field of `fovDegrees`.
	SceneAggregates::View cameraView(const Math::Vec3& eye, const Math::Vec3& forward, const float fovDegrees, const float height, const float threshold) {
		const float aspect = 16.f / 9.f;
		const auto frustum = FrustumModule::createFrustum(Math::perspectiveRH_NO(fovDegrees * kPi / 180.f, aspect, 0.1f, 6000.f) * lookAlong(eye, forward));
		SceneAggregates::View view;
		view.cull = SceneTree::View::of(frustum);
		view.cull.from = Math::Vec2{ eye.x, eye.z };
		view.cull.mask = 1u;
		view.eye = eye;
		view.forward = Math::normalize(forward);
		view.pixelsPerUnit = height * 0.5f / std::tan(fovDegrees * kPi / 360.f);
		view.perspective = true;
		view.nearPlane = 0.1f;
		view.threshold = threshold;
		return view;
	}

	float depthOf(const SceneAggregates::View& view, const float lo[3], const float hi[3]) {
		using namespace Render::SceneCullRule;
		return sfeSceneNearestDepth(sfeSceneMid(lo[0], hi[0]), sfeSceneMid(lo[1], hi[1]), sfeSceneMid(lo[2], hi[2]), sfeSceneHalf(lo[0], hi[0]),
			sfeSceneHalf(lo[1], hi[1]), sfeSceneHalf(lo[2], hi[2]), view.eye.x, view.eye.y, view.eye.z, view.forward.x, view.forward.y, view.forward.z);
	}

	// Whether a cell's aggregate stands in for `view`: current, standing, shown within the threshold, of every kind it wants.
	bool standsIn(const SceneAggregates& aggregates, const SceneAggregates::View& view, const uint32_t node) {
		const CellAggregate* a = aggregates.aggregateOf(node);
		if (!a || !a->stands()) {
			return false;
		}
		const auto& record = aggregates.tree().nodes()[node];
		const float depth = depthOf(view, record.lo, record.hi);
		const auto pixelsOf = [&](const float error) {
			return Render::ClusterLodRule::sfeClusterPixels(error, depth, view.pixelsPerUnit, view.perspective ? 1u : 0u, view.nearPlane);
		};
		return Render::SceneCullRule::sfeSceneStandsIn(pixelsOf(a->error), view.threshold, a->kinds, view.cull.mask, pixelsOf(record.largest),
			view.copyPixels);
	}

	// Every object under a cell.
	void under(const SceneTree& tree, const uint32_t node, std::vector<uint32_t>& out) {
		const auto& record = tree.nodes()[node];
		for (uint32_t slot = record.firstItem; slot < record.firstItem + record.itemCount; ++slot) {
			out.push_back(tree.items()[slot].object);
		}
		for (const uint32_t child : record.children) {
			if (child != SceneTree::kNone) {
				under(tree, child, out);
			}
		}
	}

	// What a view's walk draws holds together: every copy the tree's own walk takes drawn once, by itself or under one cell
	// drawn; each drawn alone taken by the tree's walk; every cell drawn walked into and standing in, none of the cells over
	// it or over a copy drawn alone standing in.
	void drawsEachOnce(const SceneAggregates& aggregates, const SceneAggregates::View& view, const std::string& what) {
		std::vector<uint32_t> copies;
		std::vector<uint32_t> cells;
		aggregates.walk(view, copies, cells);
		const SceneTree& tree = aggregates.tree();
		std::vector<uint32_t> taken;
		tree.walk(view.cull, taken);
		std::map<uint32_t, int> drawn;
		for (const uint32_t c : copies) {
			++drawn[c];
		}
		for (const uint32_t cell : cells) {
			EXPECT_TRUE(standsIn(aggregates, view, cell)) << what << ": a cell drawn that does not stand in";
			std::vector<uint32_t> objects;
			under(tree, cell, objects);
			for (const uint32_t o : objects) {
				++drawn[o];
			}
			for (uint32_t over = tree.parentOf(cell); over != SceneTree::kNone; over = tree.parentOf(over)) {
				EXPECT_FALSE(standsIn(aggregates, view, over) && SceneTree::cellTaken(view.cull, tree.nodes()[over])) << what << ": a cell drawn under one that stands in";
			}
		}
		for (const auto& [object, times] : drawn) {
			EXPECT_EQ(times, 1) << what << ": object " << object << " drawn " << times << " times";
		}
		for (const uint32_t o : taken) {
			EXPECT_TRUE(drawn.contains(o)) << what << ": object " << o << " taken by the tree and not drawn";
		}
		std::set<uint32_t> takenSet(taken.begin(), taken.end());
		for (const uint32_t o : copies) {
			EXPECT_TRUE(takenSet.contains(o)) << what << ": object " << o << " drawn alone and not taken by the tree";
			for (uint32_t over = tree.nodeOf(o); over != SceneTree::kNone; over = tree.parentOf(over)) {
				EXPECT_FALSE(standsIn(aggregates, view, over)) << what << ": object " << o << " drawn alone under a cell that stands in";
			}
		}
	}

	struct World {
		std::vector<std::unique_ptr<Shape>> shapes;
		std::vector<Copy> copies;
	};

	// Walls, blocks and crowns about a few clumps, some near only, some into one kind alone.
	World randomWorld(const uint32_t count, const uint32_t seed) {
		World w;
		w.shapes.push_back(wallShape(4.f, 2.5f));
		w.shapes.push_back(blockShape({ 1.5f, 1.f, 2.f }));
		w.shapes.push_back(crownShape(60, 3));
		for (auto& s : w.shapes) {
			VoxelModelOptions o;
			o.triangles = 2000;
			s->make(o);
		}
		std::mt19937 rng(seed);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		std::vector<Math::Vec3> clumps;
		for (int i = 0; i < 6; ++i) {
			clumps.push_back({ (unit(rng) - 0.5f) * 1500.f, unit(rng) * 30.f, (unit(rng) - 0.5f) * 1500.f });
		}
		for (uint32_t i = 0; i < count; ++i) {
			Copy c;
			c.shape = w.shapes[i % w.shapes.size()].get();
			std::normal_distribution<float> spread(0.f, 60.f);
			const auto& at = clumps[i % clumps.size()];
			c.transform = placed(at + Math::Vec3{ spread(rng), spread(rng) * 0.05f, spread(rng) }, unit(rng) * 360.f, (unit(rng) - 0.5f) * 20.f, 0.6f + unit(rng) * 3.f);
			c.reach = unit(rng) < 0.03f ? 150.f : 0.f;
			c.mask = unit(rng) < 0.05f ? 1u : 3u;
			w.copies.push_back(c);
		}
		return w;
	}

	std::vector<SceneAggregates::View> randomViews(std::mt19937& rng, const World& w, const int count) {
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		std::vector<SceneAggregates::View> views;
		for (int i = 0; i < count; ++i) {
			const auto& c = w.copies[std::uniform_int_distribution<size_t>(0, w.copies.size() - 1)(rng)];
			const Math::Vec3 eye = Math::Vec3(c.transform[3]) + Math::Vec3{ (unit(rng) - 0.5f) * 300.f, 2.f + unit(rng) * 200.f, (unit(rng) - 0.5f) * 300.f };
			const float yaw = unit(rng) * 2.f * kPi;
			const float pitch = (unit(rng) - 0.7f) * 1.2f;
			const Math::Vec3 forward{ std::cos(pitch) * std::sin(yaw), std::sin(pitch), -std::cos(pitch) * std::cos(yaw) };
			views.push_back(cameraView(eye, forward, 30.f + unit(rng) * 60.f, 1080.f, 0.5f + unit(rng) * 4.f));
		}
		return views;
	}

	TEST(SceneAggregates, TheWalkDrawsEveryCopyOnceAndStopsAtTheFirstCellThatStandsIn) {
		World w = randomWorld(3000, 21);
		SceneTree tree(SceneTreeOptions{ 8.f, 9 });
		SceneAggregates aggregates(tree, SceneAggregateOptions{ 16, 4 });
		std::vector<uint32_t> all(w.copies.size());
		std::iota(all.begin(), all.end(), 0u);
		tell(aggregates, all, w.copies);
		EXPECT_GT(makeAll(aggregates), 0u);
		EXPECT_EQ(aggregates.waiting(), 0u);
		std::string why;
		EXPECT_TRUE(aggregates.validate(&why)) << why;
		EXPECT_TRUE(tree.validate(&why)) << why;
		std::mt19937 rng(5);
		size_t cellsDrawn = 0;
		size_t copiesDrawn = 0;
		for (const auto& view : randomViews(rng, w, 40)) {
			drawsEachOnce(aggregates, view, "a view");
			std::vector<uint32_t> copies;
			std::vector<uint32_t> cells;
			aggregates.walk(view, copies, cells);
			cellsDrawn += cells.size();
			copiesDrawn += copies.size();
		}
		EXPECT_GT(cellsDrawn, 0u) << "no cell ever stood in";
		EXPECT_GT(copiesDrawn, 0u);
		std::printf("40 views drew %zu cells and %zu copies by themselves; %zu cells, %.1f MB of aggregates\n", cellsDrawn, copiesDrawn, tree.nodes().size(),
			aggregates.bytes() / 1048576.0);
	}

	// A cell's aggregate stands in for its copies only while the largest of them shows no larger than the view's copyPixels
	// (sfeSceneStandsIn): every cell drawn has its largest copy within them, each copy drawn once still; with none allowed
	// no cell is drawn at all, every copy by itself.
	TEST(SceneAggregates, ACellStandsInOnlyForCopiesNoLargerThanTheViewAllows) {
		World w = randomWorld(3000, 21);
		SceneTree tree(SceneTreeOptions{ 8.f, 9 });
		SceneAggregates aggregates(tree, SceneAggregateOptions{ 16, 4 });
		std::vector<uint32_t> all(w.copies.size());
		std::iota(all.begin(), all.end(), 0u);
		tell(aggregates, all, w.copies);
		EXPECT_GT(makeAll(aggregates), 0u);
		std::mt19937 rng(5);
		size_t unlimited = 0;
		size_t limited = 0;
		size_t none = 0;
		for (auto view : randomViews(rng, w, 30)) {
			std::vector<uint32_t> copies;
			std::vector<uint32_t> cells;
			aggregates.walk(view, copies, cells);
			unlimited += cells.size();
			view.copyPixels = 4.f;
			drawsEachOnce(aggregates, view, "copies of 4 pixels at most");
			copies.clear();
			cells.clear();
			aggregates.walk(view, copies, cells);
			limited += cells.size();
			for (const uint32_t cell : cells) {
				const auto& record = tree.nodes()[cell];
				const float largest = Render::ClusterLodRule::sfeClusterPixels(record.largest, depthOf(view, record.lo, record.hi), view.pixelsPerUnit,
					view.perspective ? 1u : 0u, view.nearPlane);
				EXPECT_LE(largest, view.copyPixels) << "cell " << cell << " drawn for a copy larger than the view allows";
			}
			view.copyPixels = 0.f;
			drawsEachOnce(aggregates, view, "no copy allowed");
			copies.clear();
			cells.clear();
			aggregates.walk(view, copies, cells);
			none += cells.size();
		}
		EXPECT_GT(unlimited, 0u);
		EXPECT_EQ(none, 0u);
		std::printf("30 views drew %zu cells with no limit on their copies, %zu with copies of 4 pixels at most, %zu with none\n", unlimited, limited,
			none);
	}

	// A view's walk until it wants nothing more, each round's wanted told of and made: the cells it then draws, each as the
	// copies under it (sorted), and the copies it draws by themselves (sorted); `made` counts the cells made.
	struct Settled {
		std::set<std::vector<uint32_t>> cells;
		std::vector<uint32_t> nodes;
		std::vector<uint32_t> copies;
		size_t made = 0;
		int rounds = 0;
	};
	Settled settle(SceneAggregates& aggregates, const SceneAggregates::View& view, const std::string& what) {
		Settled out;
		for (;; ++out.rounds) {
			std::vector<uint32_t> copies;
			std::vector<uint32_t> cells;
			std::vector<SceneAggregates::Wanted> wanted;
			aggregates.walk(view, copies, cells, &wanted);
			// Only the first cell on each way down is wanted, and none that is made as it is now.
			std::set<uint32_t> wantedSet;
			for (const auto& w : wanted) {
				EXPECT_FALSE(aggregates.current(w.node)) << what << ": cell " << w.node << " wanted and made";
				EXPECT_TRUE(wantedSet.insert(w.node).second) << what << ": cell " << w.node << " wanted twice";
			}
			for (const uint32_t node : wantedSet) {
				for (uint32_t over = aggregates.tree().parentOf(node); over != SceneTree::kNone; over = aggregates.tree().parentOf(over)) {
					EXPECT_FALSE(wantedSet.contains(over)) << what << ": cell " << node << " wanted under a cell wanted";
				}
			}
			drawsEachOnce(aggregates, view, what);
			aggregates.frame(cells, wanted);
			std::string why;
			EXPECT_TRUE(aggregates.validate(&why)) << what << ": " << why;
			if (wanted.empty() || out.rounds >= 40) {
				EXPECT_TRUE(wanted.empty()) << what << ": still wanting after " << out.rounds << " rounds";
				const SceneTree& tree = aggregates.tree();
				for (const uint32_t cell : cells) {
					std::vector<uint32_t> objects;
					under(tree, cell, objects);
					std::sort(objects.begin(), objects.end());
					out.cells.insert(objects);
				}
				out.nodes = cells;
				std::sort(copies.begin(), copies.end());
				out.copies = copies;
				return out;
			}
			out.made += aggregates.build();
		}
	}

	// A view's walk wants made only the cells it would have stopped at had they their aggregates -- the first on each way
	// down --, and once those are made, and in turn the cells under any that turned out too coarse, it draws just what it
	// draws with every cell made: an aggregate errs by no less than its voxels, as the walk takes a cell not yet made to.
	TEST(SceneAggregates, AViewHasMadeJustTheCellsItStopsAt) {
		World w = randomWorld(3000, 21);
		std::vector<uint32_t> all(w.copies.size());
		std::iota(all.begin(), all.end(), 0u);
		SceneTree everyTree(SceneTreeOptions{ 8.f, 9 });
		SceneAggregates every(everyTree, SceneAggregateOptions{ 16, 4, 0 });
		tell(every, all, w.copies);
		makeAll(every);
		SceneTree askedTree(SceneTreeOptions{ 8.f, 9 });
		SceneAggregates asked(askedTree, SceneAggregateOptions{ 16, 4, 0 });
		tell(asked, all, w.copies);
		std::mt19937 rng(5);
		size_t made = 0;
		size_t drawnCells = 0;
		for (const auto& view : randomViews(rng, w, 30)) {
			const Settled got = settle(asked, view, "a view asking");
			std::vector<uint32_t> copies;
			std::vector<uint32_t> cells;
			every.walk(view, copies, cells);
			std::set<std::vector<uint32_t>> expected;
			for (const uint32_t cell : cells) {
				std::vector<uint32_t> objects;
				under(everyTree, cell, objects);
				std::sort(objects.begin(), objects.end());
				expected.insert(objects);
			}
			std::sort(copies.begin(), copies.end());
			EXPECT_EQ(got.cells, expected) << "the cells drawn: " << got.cells.size() << " against " << expected.size() << " with every cell made";
			EXPECT_EQ(got.copies, copies) << "the copies drawn by themselves: " << got.copies.size() << " against " << copies.size();
			made += got.made;
			drawnCells += got.cells.size();
		}
		size_t cellCount = 0;
		for (const auto& record : askedTree.nodes()) {
			cellCount += record.level != SceneTree::kNone ? 1 : 0;
		}
		EXPECT_GT(drawnCells, 0u);
		EXPECT_LT(made, cellCount) << "every cell made";
		std::printf("30 views had %zu of %zu cells made, drawing %zu; %.1f MB held against %.1f MB of every cell\n", made, cellCount, drawnCells, asked.bytes() / 1048576.0,
			every.bytes() / 1048576.0);
	}

	// Past the budget the aggregates drawn longest ago are let go of, never what the last frame drew: a view looking
	// elsewhere keeps only its own cells. Back again, it wants made again just the cells it drew before and lost -- what
	// each erred by is kept, so none it found too coarse is made again --, and draws the same.
	TEST(SceneAggregates, TheBudgetLetsGoOfWhatWasDrawnLongestAgo) {
		World w = randomWorld(3000, 21);
		std::vector<uint32_t> all(w.copies.size());
		std::iota(all.begin(), all.end(), 0u);
		SceneTree tree(SceneTreeOptions{ 8.f, 9 });
		SceneAggregates aggregates(tree, SceneAggregateOptions{ 16, 4, 1 });
		tell(aggregates, all, w.copies);
		// Above two clumps far apart (copies 0 and 3 lie about clumps 0 and 3), looking down.
		const auto above = [&](const uint32_t copy) {
			return cameraView(Math::Vec3(w.copies[copy].transform[3]) + Math::Vec3{ 0.f, 300.f, 0.f }, { 0.f, -1.f, 0.f }, 60.f, 1080.f, 4.f);
		};
		const Settled a = settle(aggregates, above(0), "above the first clump");
		const Settled b = settle(aggregates, above(3), "above the other clump");
		ASSERT_FALSE(a.cells.empty());
		ASSERT_FALSE(b.cells.empty());
		std::set<uint32_t> held;
		for (uint32_t n = 0; n < tree.nodes().size(); ++n) {
			if (aggregates.aggregateOf(n)) {
				held.insert(n);
			}
		}
		EXPECT_EQ(held, std::set<uint32_t>(b.nodes.begin(), b.nodes.end())) << "held besides what the last frame drew";
		std::set<uint32_t> lost;
		for (const uint32_t n : a.nodes) {
			if (!held.contains(n)) {
				lost.insert(n);
			}
		}
		EXPECT_FALSE(lost.empty());
		std::vector<uint32_t> copies;
		std::vector<uint32_t> cells;
		std::vector<SceneAggregates::Wanted> wanted;
		aggregates.walk(above(0), copies, cells, &wanted);
		std::set<uint32_t> wantedSet;
		for (const auto& want : wanted) {
			wantedSet.insert(want.node);
		}
		EXPECT_EQ(wantedSet, lost) << "back again, wanted besides what it lost";
		const Settled again = settle(aggregates, above(0), "back above the first clump");
		EXPECT_EQ(again.cells, a.cells);
		EXPECT_EQ(again.copies, a.copies);
		EXPECT_EQ(again.made, lost.size());
		std::printf("a view drew %zu cells, the other %zu; back again %zu made anew\n", a.cells.size(), b.cells.size(), again.made);
	}

	// A copy changed makes its cell and every cell over it stale at once, the rest current; the walk goes past the stale ones;
	// made on the workers they are current again; one changed while it was being made is made again, its first making
	// thrown away.
	TEST(SceneAggregates, AChangeMakesTheCellsOverItStaleUntilMadeAgain) {
		World w = randomWorld(600, 33);
		SceneTree tree(SceneTreeOptions{ 8.f, 9 });
		SceneAggregates aggregates(tree, SceneAggregateOptions{ 16, 4 });
		std::vector<uint32_t> all(w.copies.size());
		std::iota(all.begin(), all.end(), 0u);
		tell(aggregates, all, w.copies);
		makeAll(aggregates);
		std::mt19937 rng(9);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		for (int round = 0; round < 6; ++round) {
			const uint32_t moved = std::uniform_int_distribution<uint32_t>(0, static_cast<uint32_t>(w.copies.size()) - 1)(rng);
			// The cells it was in, taken before the change: one left empty is let go of, and its parent with it.
			std::set<uint32_t> over;
			for (uint32_t n = tree.nodeOf(moved); n != SceneTree::kNone; n = tree.parentOf(n)) {
				over.insert(n);
			}
			w.copies[moved].transform = placed(Math::Vec3(w.copies[moved].transform[3]) + Math::Vec3{ (unit(rng) - 0.5f) * 40.f, 0.f, (unit(rng) - 0.5f) * 40.f },
				unit(rng) * 360.f, 0.f, 1.f);
			tell(aggregates, { moved }, w.copies);
			for (uint32_t n = tree.nodeOf(moved); n != SceneTree::kNone; n = tree.parentOf(n)) {
				over.insert(n);
			}
			for (uint32_t n = 0; n < tree.nodes().size(); ++n) {
				if (tree.nodes()[n].level == SceneTree::kNone) {
					continue;
				}
				EXPECT_EQ(aggregates.current(n), !over.contains(n)) << "round " << round << ", cell " << n;
			}
			std::string why;
			EXPECT_TRUE(aggregates.validate(&why)) << why;
			for (const auto& view : randomViews(rng, w, 6)) {
				drawsEachOnce(aggregates, view, "a view with stale cells");
			}
			if (round % 2 == 0) {
				// Made on the workers, a frame at a time: a frame starts what is ready and puts in what is made, waiting on
				// nothing. Ten seconds is past what the workers take by far.
				aggregates.wantAll();
				const auto begun = std::chrono::steady_clock::now();
				while (aggregates.waiting() > 0 && std::chrono::steady_clock::now() - begun < std::chrono::seconds(10)) {
					aggregates.start();
					aggregates.collect();
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
			}
			else {
				// Changed again while being made: what was being made is not put in, and the cell is made again.
				aggregates.wantAll();
				aggregates.start();
				const size_t building = aggregates.building();
				EXPECT_GT(building, 0u);
				w.copies[moved].transform = placed(Math::Vec3(w.copies[moved].transform[3]) + Math::Vec3{ 1.f, 0.f, 0.f }, 10.f, 0.f, 1.f);
				tell(aggregates, { moved }, w.copies);
				makeAll(aggregates);
			}
			EXPECT_EQ(aggregates.waiting(), 0u) << "round " << round;
			EXPECT_TRUE(aggregates.validate(&why)) << why;
		}
		// Taken out, the cells over it made again; cleared, nothing left.
		aggregates.remove(std::vector<uint32_t>{ 0u, 1u, 2u });
		makeAll(aggregates);
		std::string why;
		EXPECT_TRUE(aggregates.validate(&why)) << why;
		aggregates.clear();
		EXPECT_EQ(aggregates.bytes(), 0u);
		EXPECT_EQ(aggregates.waiting(), 0u);
	}

	// What a copy elsewhere (the GPU's, SceneCopies) keeps of the cells: every cell made or let go of told once, ascending, as
	// knownOf has it then; one held (heldOf) outlives its being let go of here, and clear() is told as such, every cell after.
	TEST(SceneAggregates, WhatChangedIsToldOnceAndAHeldAggregateOutlivesItsCell) {
		World w = randomWorld(400, 41);
		SceneTree tree(SceneTreeOptions{ 8.f, 9 });
		SceneAggregates aggregates(tree, SceneAggregateOptions{ 16, 4 });
		std::vector<uint32_t> all(w.copies.size());
		std::iota(all.begin(), all.end(), 0u);
		tell(aggregates, all, w.copies);
		aggregates.takeChanged();
		makeAll(aggregates);
		const auto changed = aggregates.takeChanged();
		ASSERT_FALSE(changed.empty());
		EXPECT_TRUE(std::is_sorted(changed.begin(), changed.end()));
		EXPECT_EQ(std::adjacent_find(changed.begin(), changed.end()), changed.end()) << "a cell told twice";
		EXPECT_TRUE(aggregates.takeChanged().empty()) << "told again with nothing changed";
		uint32_t kept = SceneTree::kNone;
		for (const uint32_t n : changed) {
			const auto known = aggregates.knownOf(n);
			EXPECT_TRUE(known.known) << "cell " << n;
			const auto held = aggregates.heldOf(n);
			ASSERT_EQ(held.get(), aggregates.aggregateOf(n)) << "cell " << n;
			EXPECT_EQ(known.stands, held && held->stands()) << "cell " << n;
			if (held && held->stands() && kept == SceneTree::kNone) {
				kept = n;
			}
		}
		ASSERT_NE(kept, SceneTree::kNone);
		const auto held = aggregates.heldOf(kept);
		const size_t voxels = held->voxels.size();
		// A copy under it moved: the cell stale, its own aggregate let go of, and told.
		uint32_t under = SceneTree::kNone;
		for (uint32_t object = 0; object < w.copies.size() && under == SceneTree::kNone; ++object) {
			for (uint32_t n = tree.nodeOf(object); n != SceneTree::kNone; n = tree.parentOf(n)) {
				if (n == kept) {
					under = object;
					break;
				}
			}
		}
		ASSERT_NE(under, SceneTree::kNone);
		w.copies[under].transform = placed(Math::Vec3(w.copies[under].transform[3]) + Math::Vec3{ 0.5f, 0.f, 0.f }, 20.f, 0.f, 1.f);
		tell(aggregates, { under }, w.copies);
		EXPECT_EQ(aggregates.heldOf(kept), nullptr);
		const auto after = aggregates.takeChanged();
		EXPECT_TRUE(std::binary_search(after.begin(), after.end(), kept));
		EXPECT_EQ(held->voxels.size(), voxels) << "what was held changed under its holder";
		EXPECT_FALSE(aggregates.clearedSinceTaken());
		aggregates.clear();
		EXPECT_TRUE(aggregates.clearedSinceTaken());
		aggregates.takeChanged();
		EXPECT_FALSE(aggregates.clearedSinceTaken());
	}

	// A cell does not stand in for a copy drawn only within a reach, nor for one with no voxels, and the cells over it do
	// not either; with them gone it does.
	TEST(SceneAggregates, ACellThatCannotStandInSaysWhy) {
		auto wall = wallShape(3.f, 2.f);
		wall->make(fineOptions());
		Shape none;
		std::memcpy(none.lo, wall->lo, sizeof(none.lo));
		std::memcpy(none.hi, wall->hi, sizeof(none.hi));
		std::vector<Copy> copies(3);
		copies[0] = { wall.get(), placed({ 0.f, 0.f, 0.f }, 0.f, 0.f, 1.f), 0.f, 3u };
		copies[1] = { wall.get(), placed({ 1.f, 0.f, 1.f }, 30.f, 0.f, 1.f), 60.f, 3u };
		copies[2] = { &none, placed({ 40.f, 0.f, 3.f }, 0.f, 0.f, 1.f), 0.f, 3u };
		SceneTree tree(SceneTreeOptions{ 8.f, 6 });
		SceneAggregates aggregates(tree);
		tell(aggregates, { 0u, 1u, 2u }, copies);
		makeAll(aggregates);
		const auto missing = [&](const uint32_t object) { return aggregates.aggregateOf(tree.nodeOf(object))->missing; };
		EXPECT_EQ(missing(1), CellAggregate::Missing::Reach);
		EXPECT_EQ(missing(2), CellAggregate::Missing::Voxels);
		const uint32_t root = tree.roots().front();
		EXPECT_EQ(aggregates.aggregateOf(root)->missing, CellAggregate::Missing::Below);
		EXPECT_EQ(aggregates.aggregateOf(root)->copies, 3u);
		aggregates.remove(std::vector<uint32_t>{ 1u, 2u });
		makeAll(aggregates);
		for (uint32_t n = tree.nodeOf(0); n != SceneTree::kNone; n = tree.parentOf(n)) {
			ASSERT_TRUE(aggregates.aggregateOf(n));
			EXPECT_TRUE(aggregates.aggregateOf(n)->stands());
		}
		std::string why;
		EXPECT_TRUE(aggregates.validate(&why)) << why;
	}

	// A model's levels finer than a copy may cost by itself are the cells': a fine cell takes its copies at half its voxel
	// from them -- made so as the model loads, or made finer when the scene asks --, erring by no more than its own voxels,
	// while a copy by itself is never drawn finer than its own finest (VoxelModel::alone), however near. A model that cannot
	// be made finer leaves the cell erring by its copies' coarser voxels.
	TEST(SceneAggregates, ACellTakesItsCopiesFinerThanACopyByItself) {
		const SceneTreeOptions treeOptions{ 8.f, 4 };
		const SceneAggregateOptions options{ 16, 4 };
		const float cellVoxel = treeOptions.cell / static_cast<float>(options.voxels);
		enum class Made { AsItLoads, WhenAsked, NoFiner };
		for (const Made made : { Made::AsItLoads, Made::WhenAsked, Made::NoFiner }) {
			const bool finer = made != Made::NoFiner;
			auto crown = crownShape(80, 7);
			VoxelModelOptions modelOptions;
			modelOptions.finest = made == Made::AsItLoads ? Render::modelVoxelsForCells(treeOptions, options) : 0.f;
			crown->make(modelOptions, finer);
			const VoxelModel& model = *crown->voxels;
			ASSERT_GT(model.levels[model.alone].edge, cellVoxel) << "a copy by itself already as fine as the cells";
			EXPECT_EQ(model.alone > 0, made == Made::AsItLoads);
			std::vector<Copy> copies;
			for (int i = 0; i < 4; ++i) {
				copies.push_back({ crown.get(), placed({ 1.f + 1.5f * i, 0.f, 2.f + 0.5f * i }, 40.f * i, 0.f, 1.f), 0.f, 3u });
			}
			SceneTree tree(treeOptions);
			SceneAggregates aggregates(tree, options);
			tell(aggregates, { 0u, 1u, 2u, 3u }, copies);
			makeAll(aggregates);
			const uint32_t cell = tree.nodeOf(0);
			ASSERT_EQ(tree.nodes()[cell].level, 0u);
			const CellAggregate* a = aggregates.aggregateOf(cell);
			ASSERT_TRUE(a && a->stands());
			EXPECT_FLOAT_EQ(a->edge, cellVoxel);
			EXPECT_EQ(crown->finerMade.load(), made == Made::WhenAsked ? 1 : 0) << "made finer when its levels already held its copies, or more than once";
			// A cell errs by its voxels, or by what the level it takes of its copies' errs by where that is more.
			const auto taken = aggregates.cellVoxelsOf(crown->voxels);
			ASSERT_TRUE(taken && *taken);
			const VoxelLevel& takenLevel = taken->levels[taken->levelFor(a->edge * 0.5f, 1.f)];
			EXPECT_NEAR(a->error, (std::max)(a->edge, takenLevel.error), 1e-5f * a->error) << "a cell errs by other than its voxels or its copies'";
			if (finer) {
				EXPECT_EQ(takenLevel.error, takenLevel.edge) << "a level only the cells take measured";
				EXPECT_EQ(a->error, a->edge) << "a fine cell errs by more than its voxels";
			}
			else {
				EXPECT_NEAR(a->error, (std::max)(a->edge, model.levels[0].error), 1e-5f * model.levels[0].error) << "with none finer, a cell errs by its copies' finest";
			}
			for (const float distance : { 0.5f, 2.f, 8.f, 30.f, 120.f, 500.f, 2000.f }) {
				const auto view = cameraView(Math::Vec3(copies[0].transform[3]) + Math::Vec3{ 0.f, 1.5f, distance }, { 0.f, 0.f, -1.f }, 60.f, 1080.f, 1.f);
				EXPECT_GE(aggregates.levelOf(view, 0), model.alone) << "a copy by itself drawn finer than its own at " << distance;
			}
			std::string why;
			EXPECT_TRUE(aggregates.validate(&why)) << why;
			const char* names[] = { "made fine as it loads", "made finer when asked", "none finer" };
			std::printf("%s: a copy by itself from voxels of %.3f, the cells take them of %.3f, the cell's aggregate errs by %.3f (its voxels %.3f)\n",
				names[static_cast<int>(made)], model.levels[model.alone].edge, aggregates.cellVoxelsOf(crown->voxels)->levels.front().edge, a->error, a->edge);
		}
	}

	// A copy stretched past what its model's levels hold has the model made finer for the cells, once for all its copies
	// and again only when one is stretched further still, the cells over them made again with it: the cell over it errs by
	// its own voxels. One that cannot be made finer leaves the cell erring by its voxels stretched. The models no copy is of
	// any longer are let go of.
	TEST(SceneAggregates, StretchedCopiesHaveTheirModelMadeFinerForTheCells) {
		const SceneTreeOptions treeOptions{ 8.f, 4 };
		const SceneAggregateOptions options{ 16, 4 };
		const float floor = Render::modelVoxelsForCells(treeOptions, options);
		for (const bool finer : { true, false }) {
			// A sheet of 1 m, made as a model loads: down to half the finest cell's voxel in its own units.
			auto sheet = wallShape(1.f, 1.f);
			VoxelModelOptions modelOptions;
			modelOptions.finest = floor;
			sheet->make(modelOptions, finer);
			ASSERT_LE(sheet->voxels->levels.front().edge, floor);
			SceneTree tree(treeOptions);
			SceneAggregates aggregates(tree, options);
			std::vector<Copy> copies;
			std::string why;
			float most = 0.f; // the largest stretch in the cell
			std::vector<float> stretches;
			const auto add = [&](const float stretch, const int asked) {
				most = (std::max)(most, stretch);
				stretches.push_back(stretch);
				const auto object = static_cast<uint32_t>(copies.size());
				copies.push_back({ sheet.get(), placed({ 1.f + static_cast<float>(object), 0.5f, 3.f }, 0.f, 0.f, stretch), 0.f, 3u });
				tell(aggregates, { object }, copies);
				makeAll(aggregates);
				EXPECT_EQ(aggregates.modelsBuilding(), 0u);
				EXPECT_TRUE(aggregates.validate(&why)) << why;
				const std::string what = "a copy stretched " + std::to_string(stretch) + (finer ? "" : ", none finer");
				EXPECT_EQ(sheet->finerMade.load(), finer ? asked : 0) << what << ": made finer so many times";
				const CellAggregate* a = aggregates.aggregateOf(tree.nodeOf(object));
				ASSERT_TRUE(a && a->stands()) << what;
				const float cellsTake = aggregates.cellVoxelsOf(sheet->voxels)->levels.front().edge;
				ASSERT_EQ(tree.nodeOf(object), tree.nodeOf(0)) << "the copies in one cell";
				// The cell errs by its voxels, or by what the level each copy is taken at errs by, stretched, where that is more.
				const auto taken = aggregates.cellVoxelsOf(sheet->voxels);
				float copiesErr = 0.f;
				for (const float s : stretches) {
					copiesErr = (std::max)(copiesErr, taken->levels[taken->levelFor(a->edge * 0.5f, s)].error * s);
				}
				EXPECT_NEAR(a->error, (std::max)(a->edge, copiesErr), 1e-5f) << what << ": the cell errs by other than its voxels or its copies'";
				if (finer || sheet->voxels->levels.front().edge * most <= floor) {
					EXPECT_LE(cellsTake * most, floor * 1.0001f) << what;
				}
				else {
					EXPECT_GE(a->error, sheet->voxels->levels.front().edge * most * 0.9999f) << what << ": the cell errs by less than its copies' voxels stretched";
				}
				std::printf("%s: the cells take voxels of %.4f, the cell errs by %.3f (its voxels %.3f)\n", what.c_str(), cellsTake, a->error, a->edge);
			};
			add(1.f, 0);
			add(3.f, 1);
			add(2.5f, 1);
			add(6.f, 2);
			std::vector<uint32_t> all(copies.size());
			std::iota(all.begin(), all.end(), 0u);
			aggregates.remove(all);
			makeAll(aggregates);
			EXPECT_EQ(aggregates.cellVoxelsOf(sheet->voxels), sheet->voxels) << "a model no copy is of kept made finer";
			EXPECT_TRUE(aggregates.validate(&why)) << why;
		}
	}

	// An aggregate's voxels, drawn by the rule, against its copies' triangles from all round, held to what a model's levels
	// are (VoxelModelTests' stopsAsTriangles): what they stop parts from what the triangles stop by no more than a share of
	// it, a band a quarter of a voxel's edge wide along the outline of each copy's box, and what the kept normals turn each
	// surface by as seen from there.
	void aggregateStopsAsTriangles(const SceneAggregates& aggregates, const uint32_t node, const std::vector<Copy>& copies, const double share, const std::string& what) {
		const CellAggregate* a = aggregates.aggregateOf(node);
		ASSERT_TRUE(a && a->stands()) << what;
		std::vector<uint32_t> objects;
		under(aggregates.tree(), node, objects);
		std::vector<Triangle> triangles;
		for (const uint32_t o : objects) {
			copies[o].shape->triangles(copies[o].transform, triangles);
		}
		const auto field = VoxelDraw::fieldOf(a->bricks, 0, static_cast<uint32_t>(a->bricks.size()), a->voxels, a->origin, a->edge, a->dims);
		const auto& record = aggregates.tree().nodes()[node];
		const double lo[3] = { record.lo[0], record.lo[1], record.lo[2] };
		const double hi[3] = { record.hi[0], record.hi[1], record.hi[2] };
		const double extent = (std::max)({ hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2] });
		double worst = 0.0;
		double mean = 0.0;
		const auto directions = VoxelDraw::directions(10);
		for (const auto& d : directions) {
			const auto b = VoxelDraw::bundleOf(lo, hi, d.data(), (std::min)(extent / 140.0, a->edge / 3.0));
			const double truth = VoxelDraw::stopped(b, [&](const double o[3], const double dir[3]) { return VoxelDraw::throughTriangles(triangles, o, dir); });
			const double drawn = VoxelDraw::stopped(b, [&](const double o[3], const double dir[3]) { return VoxelDraw::through(field, o, dir); });
			// Each copy's box seen along d: how wide and high it is across the bundle.
			double band = 0.0;
			for (const uint32_t o : objects) {
				const Item item = itemOf(*copies[o].shape, copies[o].transform);
				double range[2][2] = { { 1e300, -1e300 }, { 1e300, -1e300 } };
				for (int corner = 0; corner < 8; ++corner) {
					const double p[3] = { corner & 1 ? item.hi.x : item.lo.x, corner & 2 ? item.hi.y : item.lo.y, corner & 4 ? item.hi.z : item.lo.z };
					const double across[2] = { p[0] * b.u[0] + p[1] * b.u[1] + p[2] * b.u[2], p[0] * b.v[0] + p[1] * b.v[1] + p[2] * b.v[2] };
					for (int k = 0; k < 2; ++k) {
						range[k][0] = (std::min)(range[k][0], across[k]);
						range[k][1] = (std::max)(range[k][1], across[k]);
					}
				}
				band += 0.25 * a->edge * 2.0 * ((range[0][1] - range[0][0]) + (range[1][1] - range[1][0]));
			}
			const double allowed = share * truth + band + VoxelDraw::turnedBy(triangles, b.d);
			EXPECT_LE(std::fabs(drawn - truth), allowed) << what << ", from (" << d[0] << ", " << d[1] << ", " << d[2] << "): " << drawn << " stopped, the triangles " << truth;
			worst = (std::max)(worst, std::fabs(drawn - truth) / truth);
			mean += std::fabs(drawn - truth) / truth / directions.size();
		}
		std::printf("%s: %u copies, %zu voxels of %.3f, stopped light off by %.1f%% on average, %.1f%% at most\n", what.c_str(), a->copies, a->voxels.size(), a->edge,
			100.0 * mean, 100.0 * worst);
	}

	TEST(SceneAggregates, AnAggregateStopsTheLightItsCopiesStop) {
		World w;
		w.shapes.push_back(wallShape(3.f, 2.f));
		w.shapes.push_back(blockShape({ 1.f, 0.7f, 1.3f }));
		w.shapes.push_back(crownShape(80, 7));
		for (auto& s : w.shapes) {
			s->make(fineOptions());
		}
		std::mt19937 rng(41);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		for (uint32_t i = 0; i < 36; ++i) {
			Copy c;
			c.shape = w.shapes[i % 3].get();
			c.transform = placed({ unit(rng) * 28.f, unit(rng) * 2.f, unit(rng) * 28.f }, unit(rng) * 360.f, (unit(rng) - 0.5f) * 40.f, 0.7f + unit(rng) * 0.8f);
			w.copies.push_back(c);
		}
		SceneTree tree(SceneTreeOptions{ 8.f, 4 });
		SceneAggregates aggregates(tree, SceneAggregateOptions{ 32, 4 });
		std::vector<uint32_t> all(w.copies.size());
		std::iota(all.begin(), all.end(), 0u);
		tell(aggregates, all, w.copies);
		makeAll(aggregates);
		// The coarsest cells, and a cell a level under them.
		for (const uint32_t root : tree.roots()) {
			aggregateStopsAsTriangles(aggregates, root, w.copies, 0.06, "a cell of " + std::to_string(tree.nodes()[root].level));
			for (const uint32_t child : tree.nodes()[root].children) {
				if (child != SceneTree::kNone) {
					aggregateStopsAsTriangles(aggregates, child, w.copies, 0.06, "a cell of " + std::to_string(tree.nodes()[child].level));
					break;
				}
			}
		}
	}

	// A long wall of sheets set end to end at a slant across the voxels, and a row of blocks at a slant: drawn as their
	// cell's aggregate, no pixel over the middle of either lets light through. A pixel as small as the aggregate is ever
	// drawn at -- it stands in only once its voxels show within the threshold, a few pixels, so a quarter of a voxel --,
	// what it lets through the mean of rays spread over it: where two voxels' kept planes part by a step of theirs the seam
	// is a hair wide, far under a pixel. Where two blocks meet, the ends they put against each other are hidden in the wall
	// but not in their voxels, which hold them with the faces that are seen: a voxel there leans or is drawn as a box, and a
	// pixel there lets a little through, no more than a sixth.
	TEST(SceneAggregates, AWallOfCopiesAtASlantHasNoHoles) {
		const float height = 8.f;
		auto wall = wallShape(2.f, height);
		wall->make(fineOptions());
		auto block = blockShape({ 1.f, height * 0.5f, 0.3f });
		block->make(fineOptions());
		for (const Shape* shape : { static_cast<const Shape*>(wall.get()), static_cast<const Shape*>(block.get()) }) {
			const bool blocks = shape == block.get();
			const std::string what = blocks ? "blocks" : "sheets";
			const float yaw = 23.f;
			const Math::Vec3 along{ std::cos(yaw * kPi / 180.f), 0.f, -std::sin(yaw * kPi / 180.f) };
			std::vector<Copy> copies;
			for (int i = 0; i < 14; ++i) {
				copies.push_back({ shape, placed(Math::Vec3{ 3.f, 0.3f, 20.f } + along * (2.f * i), yaw, 0.f, 1.f), 0.f, 3u });
			}
			SceneTree tree(SceneTreeOptions{ 8.f, 4 });
			SceneAggregates aggregates(tree, SceneAggregateOptions{ 64, 4 });
			std::vector<uint32_t> all(copies.size());
			std::iota(all.begin(), all.end(), 0u);
			tell(aggregates, all, copies);
			makeAll(aggregates);
			for (const uint32_t root : tree.roots()) {
				const CellAggregate* a = aggregates.aggregateOf(root);
				ASSERT_TRUE(a && a->stands());
				if (a->copies < copies.size()) {
					continue;
				}
				const auto field = VoxelDraw::fieldOf(a->bricks, 0, static_cast<uint32_t>(a->bricks.size()), a->voxels, a->origin, a->edge, a->dims);
				const Math::Vec3 normal{ std::sin(yaw * kPi / 180.f), 0.f, std::cos(yaw * kPi / 180.f) };
				const float pixel = a->edge * 0.25f;
				std::mt19937 rng(17);
				std::uniform_real_distribution<float> unit(0.f, 1.f);
				for (const float turn : { 0.f, 35.f, -50.f }) {
					const float t = turn * kPi / 180.f;
					const Math::Vec3 dir = normal * std::cos(t) + along * std::sin(t);
					const double d[3] = { dir.x, dir.y, dir.z };
					size_t pixels = 0;
					size_t through = 0;
					double worst[2]{}; // away from where two meet, and there
					float worstAt[2]{};
					// Pixels over the middle of the wall, two voxels in from its ends, top and foot: six by six rays each, one in
					// each sixth of it by sixth, anywhere in it.
					for (float x = -1.f + 2.f * a->edge; x + pixel <= 27.f - 2.f * a->edge; x += pixel) {
						const float fromJoint = std::fabs(std::remainder(x + 0.5f * pixel - 1.f, 2.f));
						const int near = blocks && fromJoint < a->edge ? 1 : 0;
						for (int j = 0; j < 20; ++j) {
							const float y = 0.3f + 2.f * a->edge + (height - 4.f * a->edge - pixel) * (static_cast<float>(j) + 0.5f) / 20.f;
							double let = 0.0;
							for (int r = 0; r < 36; ++r) {
								const Math::Vec3 on = Math::Vec3{ 3.f, y + pixel * (static_cast<float>(r / 6) + unit(rng)) / 6.f, 20.f }
									+ along * (x + pixel * (static_cast<float>(r % 6) + unit(rng)) / 6.f);
								const Math::Vec3 from = on - dir * 30.f;
								const double o[3] = { from.x, from.y, from.z };
								let += VoxelDraw::through(field, o, d) / 36.0;
							}
							++pixels;
							through += let > (near ? 1.0 / 6.0 : 0.05) ? 1 : 0;
							if (let > worst[near]) {
								worst[near] = let;
								worstAt[near] = x;
							}
						}
					}
					EXPECT_GT(pixels, 1000u);
					EXPECT_EQ(through, 0u) << what << " turned " << turn << " from square on: " << through << " of " << pixels << " pixels let light through, the most "
						<< worst[0] << " at " << worstAt[0] << " along" << (blocks ? ", where two meet " + std::to_string(worst[1]) : std::string());
					std::printf("%s turned %.0f: %zu of %zu pixels through, the most %.3f%s\n", what.c_str(), turn, through, pixels, worst[0],
						blocks ? (", where two meet " + std::to_string(worst[1])).c_str() : "");
				}
			}
		}
	}

	// The same copies make the same aggregates however they came: put in at once, or in another order with moves and
	// removals between.
	TEST(SceneAggregates, TheSameCopiesMakeTheSameAggregates) {
		World w = randomWorld(800, 77);
		const auto made = [&](const bool roundabout) {
			auto tree = std::make_unique<SceneTree>(SceneTreeOptions{ 8.f, 9 });
			auto aggregates = std::make_unique<SceneAggregates>(*tree, SceneAggregateOptions{ 16, 4 });
			std::vector<uint32_t> order(w.copies.size());
			std::iota(order.begin(), order.end(), 0u);
			if (roundabout) {
				std::mt19937 rng(3);
				std::shuffle(order.begin(), order.end(), rng);
				std::vector<Copy> elsewhere = w.copies;
				for (auto& c : elsewhere) {
					c.transform = placed(Math::Vec3(c.transform[3]) + Math::Vec3{ 300.f, 0.f, -200.f }, 0.f, 0.f, 1.f);
				}
				const std::vector<uint32_t> first(order.begin(), order.begin() + order.size() / 2);
				tell(*aggregates, first, elsewhere);
				makeAll(*aggregates);
				aggregates->remove(std::vector<uint32_t>(first.begin(), first.begin() + first.size() / 3));
				makeAll(*aggregates);
			}
			for (size_t from = 0; from < order.size(); from += 97) {
				const std::vector<uint32_t> batch(order.begin() + from, order.begin() + (std::min)(order.size(), from + 97));
				tell(*aggregates, batch, w.copies);
				if (roundabout) {
					aggregates->wantAll();
					aggregates->start();
					aggregates->collect();
				}
			}
			makeAll(*aggregates);
			// Each cell's aggregate by the cell: its level and the copies under it.
			std::map<std::pair<uint32_t, std::vector<uint32_t>>, std::shared_ptr<CellAggregate>> byCell;
			for (uint32_t n = 0; n < tree->nodes().size(); ++n) {
				if (tree->nodes()[n].level != SceneTree::kNone) {
					const auto* a = aggregates->aggregateOf(n);
					EXPECT_TRUE(a);
					std::vector<uint32_t> objects;
					under(*tree, n, objects);
					std::sort(objects.begin(), objects.end());
					const bool fresh = byCell.emplace(std::make_pair(tree->nodes()[n].level, objects), a ? std::make_shared<CellAggregate>(*a) : nullptr).second;
					EXPECT_TRUE(fresh) << "two cells of level " << tree->nodes()[n].level << " over the same " << objects.size() << " copies";
				}
			}
			return byCell;
		};
		const auto a = made(false);
		const auto b = made(true);
		EXPECT_EQ(a.size(), b.size());
		for (const auto& [key, x] : a) {
			const auto found = b.find(key);
			ASSERT_TRUE(found != b.end()) << "a cell of level " << key.first << " over " << key.second.size() << " copies made one way, not the other";
			const auto& y = found->second;
			ASSERT_TRUE(x && y);
			const std::string cell = "the cell of level " + std::to_string(key.first) + " over " + std::to_string(key.second.size()) + " copies";
			EXPECT_EQ(x->missing, y->missing) << cell;
			EXPECT_EQ(x->copies, y->copies) << cell;
			EXPECT_EQ(x->error, y->error) << cell;
			EXPECT_EQ(std::memcmp(x->origin, y->origin, sizeof(x->origin)), 0) << cell;
			ASSERT_EQ(x->voxels.size(), y->voxels.size()) << cell;
			ASSERT_EQ(x->bricks.size(), y->bricks.size()) << cell;
			EXPECT_EQ(std::memcmp(x->voxels.data(), y->voxels.data(), x->voxels.size() * sizeof(Voxel)), 0) << cell;
			EXPECT_EQ(std::memcmp(x->bricks.data(), y->bricks.data(), x->bricks.size() * sizeof(VoxelBrick)), 0) << cell;
			EXPECT_EQ(x->sources, y->sources) << cell;
		}
	}

	// Not a check alone but a measure, run only when asked: SFE_SCENE_COPIES, a file of copies of models (as SceneTreeReport):
	// each model's voxels made as the loader makes them, the copies, their reach dropped, put into a tree whose cells are made
	// as cameras among the copies want them, one camera after another within the budget, at several thresholds; what the
	// cells cost to make and hold, and what the cameras draw -- cells, copies by themselves, voxels -- against the copies the
	// tree alone takes.
	TEST(SceneAggregatesReport, Copies) {
		std::string file;
#ifdef _WIN32
		char* value = nullptr;
		size_t length = 0;
		if (_dupenv_s(&value, &length, "SFE_SCENE_COPIES") == 0 && value) {
			file = value;
			std::free(value);
		}
#else
		if (const char* value = std::getenv("SFE_SCENE_COPIES")) {
			file = value;
		}
#endif
		if (file.empty()) {
			GTEST_SKIP() << "SFE_SCENE_COPIES names no file of copies";
		}
		std::ifstream in(file, std::ios::binary);
		ASSERT_TRUE(in) << file;
		const auto readU32 = [&in]() {
			uint32_t v = 0;
			in.read(reinterpret_cast<char*>(&v), sizeof(v));
			return v;
		};
		char magic[4];
		in.read(magic, 4);
		ASSERT_EQ(std::string(magic, 4), "SFEC");
		ASSERT_EQ(readU32(), 1u);
		const uint32_t modelCount = readU32();
		std::vector<std::string> paths(modelCount);
		for (auto& path : paths) {
			path.resize(readU32());
			in.read(path.data(), static_cast<std::streamsize>(path.size()));
		}
		const uint32_t copyCount = readU32();
		struct FileCopy {
			uint32_t model;
			float x, y, z, pitch, yaw, sx, sy, sz, reach;
		};
		static_assert(sizeof(FileCopy) == 40);
		std::vector<FileCopy> fileCopies(copyCount);
		in.read(reinterpret_cast<char*>(fileCopies.data()), static_cast<std::streamsize>(fileCopies.size() * sizeof(FileCopy)));
		ASSERT_TRUE(in) << "a short file";

		// Each model's voxels as the loader gives them (Params Geometry/voxels): for the cells down to half the finest cell's
		// voxel in its own units, and finer when the cells ask for copies stretched past that.
		const SceneTreeOptions treeOptions{ 32.f, 10 };
		const SceneAggregateOptions cellOptions;
		// The loader's own number: registered with its initial (true), or it is another number of the same name.
		bool& voxelsWanted = Params::value("Geometry", "voxels", true);
		const bool voxelsWere = voxelsWanted;
		voxelsWanted = true;
		const auto voxelStart = std::chrono::steady_clock::now();
		std::vector<std::shared_ptr<const VoxelModel>> voxels(modelCount);
		std::vector<std::pair<Math::Vec3, Math::Vec3>> boxes(modelCount, { Math::Vec3{ 0.f }, Math::Vec3{ 0.f } });
		size_t voxelBytes = 0;
		size_t voxelCount = 0;
		for (uint32_t m = 0; m < modelCount; ++m) {
			auto* model = AssetsModule::ModelLoader::instance()->load(paths[m]);
			if (!model || model->getLODs()->empty()) {
				continue;
			}
			Math::Vec3 lo{ 3.0e38f };
			Math::Vec3 hi{ -3.0e38f };
			for (const auto* part : model->getLODs()->front().meshes) {
				lo = { (std::min)(lo.x, part->aabb.center.x - part->aabb.extents.x), (std::min)(lo.y, part->aabb.center.y - part->aabb.extents.y),
					(std::min)(lo.z, part->aabb.center.z - part->aabb.extents.z) };
				hi = { (std::max)(hi.x, part->aabb.center.x + part->aabb.extents.x), (std::max)(hi.y, part->aabb.center.y + part->aabb.extents.y),
					(std::max)(hi.z, part->aabb.center.z + part->aabb.extents.z) };
			}
			if (lo.x <= hi.x) {
				boxes[m] = { (lo + hi) * 0.5f, (hi - lo) * 0.5f };
			}
			if (const auto& made = model->voxels()) {
				voxelBytes += made->bricks.size() * sizeof(VoxelBrick) + made->voxels.size() * sizeof(Voxel);
				voxelCount += made->voxels.size();
				voxels[m] = made;
			}
		}
		voxelsWanted = voxelsWere;
		const double voxelSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - voxelStart).count();
		size_t withVoxels = 0;
		for (const auto& v : voxels) {
			withVoxels += v ? 1 : 0;
		}
		std::printf("%u models, %zu with voxels: %zu voxels, %.1f MB, %.1f s (read from the cache where they were made before)\n", modelCount, withVoxels, voxelCount,
			voxelBytes / 1048576.0, voxelSeconds);
		{
			// How fine each model's voxels go, against its size: no aggregate errs by less than the voxels it is made of; and
			// how fine a copy by itself goes, and what the cells' levels below it hold.
			std::vector<float> finest;
			std::vector<float> share;
			std::vector<float> levels;
			std::vector<float> ownFinest;
			std::vector<float> cellsOnly;
			size_t cellsBytes = 0;
			for (uint32_t m = 0; m < modelCount; ++m) {
				if (voxels[m] && !voxels[m]->levels.empty()) {
					const VoxelModel& v = *voxels[m];
					const float size = 2.f * (std::max)({ boxes[m].second.x, boxes[m].second.y, boxes[m].second.z });
					finest.push_back(v.levels.front().edge);
					share.push_back(size > 0.f ? v.levels.front().edge / size : 0.f);
					levels.push_back(static_cast<float>(v.levels.size()));
					ownFinest.push_back(v.levels[v.alone].edge);
					cellsOnly.push_back(static_cast<float>(v.alone));
					for (uint32_t l = 0; l < v.alone; ++l) {
						cellsBytes += v.levels[l].voxelCount * sizeof(Voxel) + v.levels[l].brickCount * sizeof(VoxelBrick);
					}
				}
			}
			const auto spread = [](std::vector<float> v) {
				std::sort(v.begin(), v.end());
				char text[96];
				std::snprintf(text, sizeof(text), "%.3g, %.3g, %.3g", v.empty() ? 0.f : v.front(), v.empty() ? 0.f : v[v.size() / 2], v.empty() ? 0.f : v.back());
				return std::string(text);
			};
			std::printf("the finest voxels (least, median, most): an edge of %s m, %s of the model's size; %s levels\n", spread(finest).c_str(), spread(share).c_str(),
				spread(levels).c_str());
			std::printf("a copy by itself down to voxels of %s m; %s levels the cells' only, %.1f MB of them\n", spread(ownFinest).c_str(), spread(cellsOnly).c_str(),
				cellsBytes / 1048576.0);
		}

		// The copies with their shapes, drawn at any distance: what a copy's reach holds back past it is what the far
		// representation draws.
		std::vector<uint32_t> ids;
		std::vector<Item> items;
		std::vector<Source> sources;
		std::vector<Math::Vec3> feet;
		size_t near = 0;
		for (uint32_t i = 0; i < copyCount; ++i) {
			const FileCopy& c = fileCopies[i];
			near += c.reach > 0.f ? 1 : 0;
			const Math::Mat4 frame = Math::translate(Math::Mat4{ 1.f }, Math::Vec3{ c.x, c.y, c.z })
				* Math::Quaternion<float>::fromEulerDegrees({ c.pitch, c.yaw, 0.f }).toMat4() * Math::scale(Math::Mat4{ 1.f }, Math::Vec3{ c.sx, c.sy, c.sz });
			const auto& [centre, half] = boxes[c.model < modelCount ? c.model : 0];
			const Math::Vec3 middle = Math::Vec3(frame * Math::Vec4(centre, 1.f));
			const auto absolute = [](const Math::Vec3& v) { return Math::Vec3{ std::fabs(v.x), std::fabs(v.y), std::fabs(v.z) }; };
			const Math::Vec3 extent = absolute(Math::Vec3(frame[0])) * half.x + absolute(Math::Vec3(frame[1])) * half.y + absolute(Math::Vec3(frame[2])) * half.z;
			Item item;
			item.lo = middle - extent;
			item.hi = middle + extent;
			item.origin = Math::Vec2{ c.x, c.z };
			item.mask = 3u;
			ids.push_back(static_cast<uint32_t>(ids.size()));
			items.push_back(item);
			sources.push_back({ voxels[c.model < modelCount ? c.model : 0], frame });
			feet.push_back({ c.x, c.y, c.z });
		}
		std::printf("%zu copies, drawn at any distance (%zu of them within a reach in the file)\n", ids.size(), near);
		ASSERT_FALSE(feet.empty());

		// What a cell of `level` errs by, as its aggregate is made (the coarsest voxels it takes of a copy under it, or its
		// own), and the model whose copy sets it.
		const auto stretchOf = [](const Math::Mat4& m) {
			float stretch = 0.f;
			for (int i = 0; i < 3; ++i) {
				stretch = (std::max)(stretch, std::sqrt(m[i][0] * m[i][0] + m[i][1] * m[i][1] + m[i][2] * m[i][2]));
			}
			return stretch;
		};
		const auto voxelOf = [&](const uint32_t level) { return std::ldexp(treeOptions.cell, static_cast<int>(level)) / static_cast<float>(cellOptions.voxels); };
		// What a copy makes a cell err by, of the voxels the cell takes of its model (`aggregates`' made finer, or as loaded).
		const auto copyError = [&](const SceneAggregates* aggregates, const uint32_t copy, const float cellVoxel) {
			const auto v = aggregates ? aggregates->cellVoxelsOf(sources[copy].voxels) : sources[copy].voxels;
			const float stretch = stretchOf(sources[copy].transform);
			return v && !v->levels.empty() ? v->levels[v->levelFor(cellVoxel * 0.5f, stretch)].error * stretch : 0.f;
		};
		{
			// Copies whose voxels as loaded, stretched, go no finer than a cell of the finest level takes: such a cell errs by
			// more than its own voxels unless their model is made finer. The models most of them are of.
			std::map<uint32_t, size_t> coarse;
			size_t coarseCopies = 0;
			for (uint32_t i = 0; i < copyCount; ++i) {
				if (copyError(nullptr, i, voxelOf(0)) > voxelOf(0) * 1.0001f) {
					++coarse[fileCopies[i].model];
					++coarseCopies;
				}
			}
			std::vector<std::pair<size_t, uint32_t>> worst;
			for (const auto& [model, count] : coarse) {
				worst.push_back({ count, model });
			}
			std::sort(worst.rbegin(), worst.rend());
			std::printf("%zu copies (%.1f%%) of %zu models err by more than a finest cell's voxels (%.3f m):\n", coarseCopies, 100.0 * coarseCopies / copyCount, coarse.size(), voxelOf(0));
			for (size_t k = 0; k < (std::min)(worst.size(), size_t{ 8 }); ++k) {
				const uint32_t m = worst[k].second;
				const VoxelModel& v = *voxels[m];
				const float size = 2.f * (std::max)({ boxes[m].second.x, boxes[m].second.y, boxes[m].second.z });
				std::printf("  %-44s %7zu copies, %6.1f m, the finest voxels %.3f m (%u of them), %zu levels, %u the cells' only\n",
					std::filesystem::path(paths[m]).filename().string().substr(0, 44).c_str(), worst[k].first, size, v.levels.front().edge, v.levels.front().voxelCount,
					v.levels.size(), v.alone);
			}
		}
		std::map<uint32_t, std::pair<float, uint32_t>> cellErrors; // node -> what it errs by, the model setting it
		const auto cellError = [&](const SceneAggregates& aggregates, const SceneTree& tree, const uint32_t node) {
			const auto found = cellErrors.find(node);
			if (found != cellErrors.end()) {
				return found->second;
			}
			const float cellVoxel = voxelOf(tree.nodes()[node].level);
			std::pair<float, uint32_t> worst{ cellVoxel, ~0u };
			std::vector<uint32_t> objects;
			under(tree, node, objects);
			for (const uint32_t o : objects) {
				const float e = copyError(&aggregates, o, cellVoxel);
				if (e > worst.first) {
					worst = { e, fileCopies[o].model };
				}
			}
			cellErrors.emplace(node, worst);
			return worst;
		};

		std::mt19937 rng(99);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		std::vector<std::pair<Math::Vec3, Math::Vec3>> cameras;
		for (int i = 0; i < 24; ++i) {
			const Math::Vec3& foot = feet[std::uniform_int_distribution<size_t>(0, feet.size() - 1)(rng)];
			const float yaw = unit(rng) * 2.f * kPi;
			const float pitch = (unit(rng) * 15.f - 10.f) * kPi / 180.f;
			cameras.push_back({ foot + Math::Vec3{ 1.5f, 1.7f, 1.5f }, Math::Vec3{ std::cos(pitch) * std::sin(yaw), std::sin(pitch), -std::cos(pitch) * std::cos(yaw) } });
		}

		// On demand, as a game would have them made: each camera's walk tells what it wants, made on the workers, until it
		// wants nothing more; the cameras one after another, what is held kept within the budget.
		for (const float threshold : { 1.f, 2.f, 4.f }) {
			SceneTree tree(treeOptions);
			SceneAggregates aggregates(tree, cellOptions);
			aggregates.set(ids, items, sources);
			size_t made = 0;
			size_t rounds = 0;
			size_t mostHeld = 0;
			double settleSeconds = 0.0;
			double slowestSettle = 0.0;
			double cells = 0.0;
			double alone = 0.0;
			double drawnVoxels = 0.0;
			double plain = 0.0;
			double byTriangles = 0.0;
			double walkMs = 0.0;
			std::map<uint32_t, size_t> madeByLevel;
			cellErrors.clear();
			// Why each copy drawn by itself is: the cell it lies in is too near even for its own voxels, or it errs by more
			// than them -- by how much, and the models setting it.
			double tooNear = 0.0;
			double byRatio[4]{}; // up to 1.5, 2, 4 times its voxels, more
			std::map<uint32_t, double> settingModels;
			for (const auto& [eye, forward] : cameras) {
				const auto view = cameraView(eye, forward, 60.f, 1440.f, threshold);
				std::vector<uint32_t> copies;
				std::vector<uint32_t> drawnCells;
				const auto settleStart = std::chrono::steady_clock::now();
				for (;;) {
					copies.clear();
					drawnCells.clear();
					std::vector<SceneAggregates::Wanted> wanted;
					const auto walkStart = std::chrono::steady_clock::now();
					aggregates.walk(view, copies, drawnCells, &wanted);
					const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - walkStart).count();
					aggregates.frame(drawnCells, wanted);
					if (wanted.empty()) {
						walkMs += ms;
						break;
					}
					for (const auto& w : wanted) {
						++madeByLevel[tree.nodes()[w.node].level];
					}
					made += aggregates.build();
					mostHeld = (std::max)(mostHeld, aggregates.bytes());
					++rounds;
				}
				const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - settleStart).count();
				settleSeconds += seconds;
				slowestSettle = (std::max)(slowestSettle, seconds);
				std::vector<uint32_t> taken;
				tree.walk(view.cull, taken);
				cells += static_cast<double>(drawnCells.size());
				alone += static_cast<double>(copies.size());
				for (const uint32_t c : copies) {
					const auto& v = sources[c].voxels;
					byTriangles += !v || aggregates.levelOf(view, c) >= v->levels.size() ? 1.0 : 0.0;
				}
				plain += static_cast<double>(taken.size());
				for (const uint32_t c : drawnCells) {
					drawnVoxels += static_cast<double>(aggregates.aggregateOf(c)->voxels.size());
				}
				for (const uint32_t c : copies) {
					const uint32_t node = tree.nodeOf(c);
					const auto& record = tree.nodes()[node];
					const float depth = depthOf(view, record.lo, record.hi);
					const auto pixelsOf = [&](const float error) {
						return Render::ClusterLodRule::sfeClusterPixels(error, depth, view.pixelsPerUnit, view.perspective ? 1u : 0u, view.nearPlane);
					};
					if (pixelsOf(voxelOf(record.level)) > threshold) {
						tooNear += 1.0;
						continue;
					}
					const auto [error, model] = cellError(aggregates, tree, node);
					const float ratio = error / voxelOf(record.level);
					byRatio[ratio <= 1.5f ? 0 : ratio <= 2.f ? 1 : ratio <= 4.f ? 2 : 3] += 1.0;
					if (model != ~0u) {
						settingModels[model] += 1.0;
					}
				}
			}
			std::string why;
			EXPECT_TRUE(aggregates.validate(&why)) << why;
			{
				// The models made finer for their copies' stretch, and what their voxels hold.
				size_t finer = 0;
				size_t finerBytes = 0;
				std::vector<std::pair<size_t, uint32_t>> largest;
				for (uint32_t m = 0; m < modelCount; ++m) {
					const auto cells = aggregates.cellVoxelsOf(voxels[m]);
					if (cells && cells != voxels[m]) {
						++finer;
						const size_t bytes = cells->bricks.size() * sizeof(VoxelBrick) + cells->voxels.size() * sizeof(Voxel);
						finerBytes += bytes;
						largest.push_back({ bytes, m });
					}
				}
				std::sort(largest.rbegin(), largest.rend());
				std::string most;
				for (size_t k = 0; k < (std::min)(largest.size(), size_t{ 4 }); ++k) {
					const uint32_t m = largest[k].second;
					char text[160];
					std::snprintf(text, sizeof(text), "%s%s %.1f MB down to %.4f", k ? "; " : "", std::filesystem::path(paths[m]).filename().string().c_str(),
						largest[k].first / 1048576.0, aggregates.cellVoxelsOf(voxels[m])->levels.front().edge);
					most += text;
				}
				std::printf("  %zu models made finer for their copies' stretch, %.1f MB (the largest: %s)\n", finer, finerBytes / 1048576.0, most.c_str());
			}
			std::string levels;
			for (const auto& [level, count] : madeByLevel) {
				levels += " " + std::to_string(level) + ":" + std::to_string(count);
			}
			const double n = static_cast<double>(cameras.size());
			std::printf("threshold %.0f px, %u voxels a cell across: %zu cells made for %zu cameras (by level%s) in %.1f s, %.1f rounds and %.1f s a camera, the slowest %.1f s; "
				"held at most %.1f MB, %.1f MB at the end\n",
				threshold, cellOptions.voxels, made, cameras.size(), levels.c_str(), settleSeconds, rounds / n, settleSeconds / n, slowestSettle, mostHeld / 1048576.0,
				aggregates.bytes() / 1048576.0);
			std::printf("  a camera draws %.0f cells (%.0f voxels) and %.0f copies by themselves (%.0f by their triangles), against %.0f copies with no aggregates; walk %.2f ms\n",
				cells / n, drawnVoxels / n, alone / n, byTriangles / n, plain / n, walkMs / n);
			std::printf("  of the copies by themselves a camera: %.0f in cells too near even for their own voxels; in cells erring by up to 1.5, 2, 4 times their voxels and more: %.0f, %.0f, %.0f, %.0f\n",
				tooNear / n, byRatio[0] / n, byRatio[1] / n, byRatio[2] / n, byRatio[3] / n);
			std::vector<std::pair<double, uint32_t>> setting;
			for (const auto& [model, count] : settingModels) {
				setting.push_back({ count, model });
			}
			std::sort(setting.rbegin(), setting.rend());
			for (size_t k = 0; k < (std::min)(setting.size(), size_t{ 6 }); ++k) {
				const uint32_t m = setting[k].second;
				std::printf("    %-44s sets the error over %.0f of them a camera (its finest voxels %.3f m)\n", std::filesystem::path(paths[m]).filename().string().substr(0, 44).c_str(),
					setting[k].first / n, voxels[m]->levels.front().edge);
			}
		}
	}
}
