#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
#include "mathModule/Quaternion.h"
#include "mathModule/Utils.h"
#include "renderModule/ClusterLodRule.h"
#include "renderModule/SceneAggregates.h"
#include "renderModule/SceneCullRule.h"

// The cells of the scene's tree each with an aggregate of everything under it (SceneAggregates): a view's walk draws every
// copy it takes once -- by itself, or as part of the one cell over it it stops at --, stopping at the first cell whose
// aggregate shows within the threshold and never at one under a cell that does; a change makes the cells over it stale at
// once, the walk going past them to what is there now, until they are made again on the workers, and a making overtaken by
// a change is thrown away; a cell says why it does not stand in; an aggregate stops the light its copies' triangles stop,
// and a wall of copies at a slant across its voxels stays whole; the same copies make the same aggregates whatever came
// before.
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
		void make(const VoxelModelOptions& options) {
			voxels = std::make_shared<VoxelModel>(buildVoxelModel(voxelParts(), textures(), options));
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
		const float pixels = Render::ClusterLodRule::sfeClusterPixels(a->error, depthOf(view, record.lo, record.hi), view.pixelsPerUnit, view.perspective ? 1u : 0u, view.nearPlane);
		return Render::SceneCullRule::sfeSceneStandsIn(pixels, view.threshold, a->kinds, view.cull.mask);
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
		EXPECT_GT(aggregates.build(), 0u);
		EXPECT_EQ(aggregates.stale(), 0u);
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
		aggregates.build();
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
				const auto begun = std::chrono::steady_clock::now();
				while (aggregates.stale() > 0 && std::chrono::steady_clock::now() - begun < std::chrono::seconds(10)) {
					aggregates.start();
					aggregates.collect();
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
			}
			else {
				// Changed again while being made: what was being made is not put in, and the cell is made again.
				aggregates.start();
				const size_t building = aggregates.building();
				EXPECT_GT(building, 0u);
				w.copies[moved].transform = placed(Math::Vec3(w.copies[moved].transform[3]) + Math::Vec3{ 1.f, 0.f, 0.f }, 10.f, 0.f, 1.f);
				tell(aggregates, { moved }, w.copies);
				aggregates.build();
			}
			EXPECT_EQ(aggregates.stale(), 0u) << "round " << round;
			EXPECT_TRUE(aggregates.validate(&why)) << why;
		}
		// Taken out, the cells over it made again; cleared, nothing left.
		aggregates.remove(std::vector<uint32_t>{ 0u, 1u, 2u });
		aggregates.build();
		std::string why;
		EXPECT_TRUE(aggregates.validate(&why)) << why;
		aggregates.clear();
		EXPECT_EQ(aggregates.bytes(), 0u);
		EXPECT_EQ(aggregates.stale(), 0u);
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
		aggregates.build();
		const auto missing = [&](const uint32_t object) { return aggregates.aggregateOf(tree.nodeOf(object))->missing; };
		EXPECT_EQ(missing(1), CellAggregate::Missing::Reach);
		EXPECT_EQ(missing(2), CellAggregate::Missing::Voxels);
		const uint32_t root = tree.roots().front();
		EXPECT_EQ(aggregates.aggregateOf(root)->missing, CellAggregate::Missing::Below);
		EXPECT_EQ(aggregates.aggregateOf(root)->copies, 3u);
		aggregates.remove(std::vector<uint32_t>{ 1u, 2u });
		aggregates.build();
		for (uint32_t n = tree.nodeOf(0); n != SceneTree::kNone; n = tree.parentOf(n)) {
			ASSERT_TRUE(aggregates.aggregateOf(n));
			EXPECT_TRUE(aggregates.aggregateOf(n)->stands());
		}
		std::string why;
		EXPECT_TRUE(aggregates.validate(&why)) << why;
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
		aggregates.build();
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
			aggregates.build();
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
				aggregates->build();
				aggregates->remove(std::vector<uint32_t>(first.begin(), first.begin() + first.size() / 3));
				aggregates->build();
			}
			for (size_t from = 0; from < order.size(); from += 97) {
				const std::vector<uint32_t> batch(order.begin() + from, order.begin() + (std::min)(order.size(), from + 97));
				tell(*aggregates, batch, w.copies);
				if (roundabout) {
					aggregates->start();
					aggregates->collect();
				}
			}
			aggregates->build();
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
	// each model's voxels made as the loader makes them, the copies, their reach dropped, put into a tree with aggregates at
	// several sizes of voxels; what the aggregates cost to make and hold, and what cameras among the copies draw at several
	// thresholds -- cells, copies by themselves, voxels -- against the copies the tree alone takes.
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

		// Each model's voxels as the loader makes them.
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
			std::vector<VoxelPart> parts;
			VoxelModelOptions options;
			for (const auto* part : model->getLODs()->front().meshes) {
				lo = { (std::min)(lo.x, part->aabb.center.x - part->aabb.extents.x), (std::min)(lo.y, part->aabb.center.y - part->aabb.extents.y),
					(std::min)(lo.z, part->aabb.center.z - part->aabb.extents.z) };
				hi = { (std::max)(hi.x, part->aabb.center.x + part->aabb.extents.x), (std::max)(hi.y, part->aabb.center.y + part->aabb.extents.y),
					(std::max)(hi.z, part->aabb.center.z + part->aabb.extents.z) };
				parts.push_back({ &part->mesh, &part->material });
				const auto& mesh = part->mesh;
				const size_t indices = mesh.clusters && *mesh.clusters ? static_cast<size_t>(mesh.clusters->stats.rootTriangles) * 3
					: !mesh.lodIndices.empty() ? mesh.lodIndices.back().size() : mesh.indices.size();
				options.triangles += static_cast<uint32_t>(indices / 3);
			}
			if (lo.x <= hi.x) {
				boxes[m] = { (lo + hi) * 0.5f, (hi - lo) * 0.5f };
			}
			if (model->getArmature().bones.empty()) {
				auto made = std::make_shared<VoxelModel>(voxelModelOf(parts, VoxelTextures::files(), options));
				if (*made) {
					voxelBytes += made->bricks.size() * sizeof(VoxelBrick) + made->voxels.size() * sizeof(Voxel);
					voxelCount += made->voxels.size();
					voxels[m] = std::move(made);
				}
			}
		}
		const double voxelSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - voxelStart).count();
		size_t withVoxels = 0;
		for (const auto& v : voxels) {
			withVoxels += v ? 1 : 0;
		}
		std::printf("%u models, %zu with voxels: %zu voxels, %.1f MB, %.1f s (read from the cache where they were made before)\n", modelCount, withVoxels, voxelCount,
			voxelBytes / 1048576.0, voxelSeconds);
		{
			// How fine each model's voxels go, against its size: no aggregate errs by less than the voxels it is made of.
			std::vector<float> finest;
			std::vector<float> share;
			std::vector<float> levels;
			for (uint32_t m = 0; m < modelCount; ++m) {
				if (voxels[m] && !voxels[m]->levels.empty()) {
					const float size = 2.f * (std::max)({ boxes[m].second.x, boxes[m].second.y, boxes[m].second.z });
					finest.push_back(voxels[m]->levels.front().edge);
					share.push_back(size > 0.f ? voxels[m]->levels.front().edge / size : 0.f);
					levels.push_back(static_cast<float>(voxels[m]->levels.size()));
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

		std::mt19937 rng(99);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		std::vector<std::pair<Math::Vec3, Math::Vec3>> cameras;
		for (int i = 0; i < 24; ++i) {
			const Math::Vec3& foot = feet[std::uniform_int_distribution<size_t>(0, feet.size() - 1)(rng)];
			const float yaw = unit(rng) * 2.f * kPi;
			const float pitch = (unit(rng) * 15.f - 10.f) * kPi / 180.f;
			cameras.push_back({ foot + Math::Vec3{ 1.5f, 1.7f, 1.5f }, Math::Vec3{ std::cos(pitch) * std::sin(yaw), std::sin(pitch), -std::cos(pitch) * std::cos(yaw) } });
		}

		for (const uint32_t across : { 32u, 64u, 128u }) {
			SceneTree tree(SceneTreeOptions{ 32.f, 10 });
			SceneAggregates aggregates(tree, SceneAggregateOptions{ across, 4 });
			const auto start = std::chrono::steady_clock::now();
			aggregates.set(ids, items, sources);
			const size_t made = aggregates.build();
			const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			std::string why;
			EXPECT_TRUE(aggregates.validate(&why)) << why;
			size_t standing = 0;
			size_t aggregateVoxels = 0;
			double cpuMs = 0.0;
			double slowest = 0.0;
			std::map<uint32_t, std::pair<size_t, size_t>> byLevel; // cells, voxels
			for (uint32_t n = 0; n < tree.nodes().size(); ++n) {
				if (const auto* a = aggregates.aggregateOf(n)) {
					standing += a->stands() ? 1 : 0;
					aggregateVoxels += a->voxels.size();
					cpuMs += a->buildMs;
					slowest = (std::max)(slowest, static_cast<double>(a->buildMs));
					auto& level = byLevel[tree.nodes()[n].level];
					++level.first;
					level.second += a->voxels.size();
				}
			}
			std::string levels;
			for (const auto& [level, counts] : byLevel) {
				levels += " " + std::to_string(level) + ":" + std::to_string(counts.first) + "/" + std::to_string(counts.second);
			}
			std::printf("voxels %u a cell across: %zu aggregates made in %.1f s (%.1f s of work, the slowest %.0f ms), %zu stand in; %zu voxels, %.1f MB; cells/voxels by level%s\n",
				across, made, seconds, cpuMs / 1000.0, slowest, standing, aggregateVoxels, aggregates.bytes() / 1048576.0, levels.c_str());
			for (const float threshold : { 1.f, 2.f, 4.f }) {
				double cells = 0.0;
				double alone = 0.0;
				double drawnVoxels = 0.0;
				double plain = 0.0;
				double byTriangles = 0.0;
				double walkMs = 0.0;
				for (const auto& [eye, forward] : cameras) {
					const auto view = cameraView(eye, forward, 60.f, 1440.f, threshold);
					std::vector<uint32_t> copies;
					std::vector<uint32_t> drawnCells;
					const auto walkStart = std::chrono::steady_clock::now();
					aggregates.walk(view, copies, drawnCells);
					walkMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - walkStart).count();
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
				}
				const double n = static_cast<double>(cameras.size());
				std::printf("  threshold %.0f px: a camera draws %.0f cells (%.0f voxels) and %.0f copies by themselves (%.0f by their triangles), against %.0f copies with no aggregates; walk %.2f ms\n",
					threshold, cells / n, drawnVoxels / n, alone / n, byTriangles / n, plain / n, walkMs / n);
			}
		}
	}
}
