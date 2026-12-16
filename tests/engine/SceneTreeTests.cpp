#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/modelModule/BoundingVolume.h"
#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "core/FileSystem.h"
#include "mathModule/Quaternion.h"
#include "mathModule/Utils.h"
#include "renderModule/SceneCullRule.h"
#include "renderModule/SceneTree.h"
#include "rhi/SpirvCompiler.h"

namespace SFE::SceneTreeTests {
	using Render::SceneTree;
	using Render::SceneTreeOptions;
	using Item = SceneTree::Item;
	using View = SceneTree::View;

	constexpr float kPi = 3.14159265f;

	Math::Vec3 least(const Math::Vec3& a, const Math::Vec3& b) {
		return { (std::min)(a.x, b.x), (std::min)(a.y, b.y), (std::min)(a.z, b.z) };
	}
	Math::Vec3 most(const Math::Vec3& a, const Math::Vec3& b) {
		return { (std::max)(a.x, b.x), (std::max)(a.y, b.y), (std::max)(a.z, b.z) };
	}
	Math::Vec3 absolute(const Math::Vec3& a) {
		return { std::fabs(a.x), std::fabs(a.y), std::fabs(a.z) };
	}

	// The copies a test has told the tree of, by id, to try every one against a view.
	using Told = std::vector<std::optional<Item>>;

	Item boxAt(const Math::Vec3& centre, const Math::Vec3& half, const float reach, const uint32_t mask) {
		Item item;
		item.lo = centre - half;
		item.hi = centre + half;
		item.origin = Math::Vec2{ centre.x, centre.z };
		item.reach = reach;
		item.mask = mask;
		return item;
	}

	// Of every size from a pebble to a hillside, most in clumps as a forest's or a dump's, some scattered, some far out; some
	// drawn at any distance, some only near; into one to three of four kinds, a few into none.
	Item randomItem(std::mt19937& rng, const std::vector<Math::Vec3>& clumps) {
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		const float edge = 0.05f * std::pow(6000.f, unit(rng)); // 5 cm .. 300 m
		const Math::Vec3 half{ edge * (0.2f + unit(rng)) * 0.5f, edge * (0.2f + unit(rng)) * 0.5f, edge * (0.2f + unit(rng)) * 0.5f };
		Math::Vec3 centre;
		const float where = unit(rng);
		if (where < 0.7f) {
			std::normal_distribution<float> spread(0.f, 40.f);
			const auto& c = clumps[std::uniform_int_distribution<size_t>(0, clumps.size() - 1)(rng)];
			centre = c + Math::Vec3{ spread(rng), spread(rng) * 0.2f, spread(rng) };
		}
		else if (where < 0.97f) {
			centre = Math::Vec3{ (unit(rng) - 0.5f) * 6000.f, (unit(rng) - 0.3f) * 300.f, (unit(rng) - 0.5f) * 6000.f };
		}
		else {
			centre = Math::Vec3{ (unit(rng) - 0.5f) * 2.0e6f, (unit(rng) - 0.5f) * 2.0e4f, (unit(rng) - 0.5f) * 2.0e6f };
		}
		const float reach = unit(rng) < 0.5f ? 0.f : 5.f + unit(rng) * 500.f;
		uint32_t mask = 0;
		if (unit(rng) > 0.03f) {
			while (mask == 0) {
				mask = std::uniform_int_distribution<uint32_t>(0, 15)(rng);
			}
		}
		Item item = boxAt(centre, half, reach, mask);
		// The origin off the box's centre, as a model's foot is.
		item.origin = Math::Vec2{ centre.x + (unit(rng) - 0.5f) * half.x, centre.z + (unit(rng) - 0.5f) * half.z };
		return item;
	}

	std::vector<Math::Vec3> randomClumps(std::mt19937& rng) {
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		std::vector<Math::Vec3> clumps;
		for (int i = 0; i < 24; ++i) {
			clumps.push_back({ (unit(rng) - 0.5f) * 5000.f, unit(rng) * 200.f, (unit(rng) - 0.5f) * 5000.f });
		}
		return clumps;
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

	View perspectiveView(const Math::Vec3& eye, const Math::Vec3& forward, const float fovDegrees, const float aspect, const float nearPlane, const float farPlane) {
		const auto frustum = FrustumModule::createFrustum(Math::perspectiveRH_NO(fovDegrees * kPi / 180.f, aspect, nearPlane, farPlane) * lookAlong(eye, forward));
		View view = View::of(frustum);
		view.from = Math::Vec2{ eye.x, eye.z };
		return view;
	}

	// A shadow cascade's: a box `half` across round `centre`, deep along the light, its texels as a map of `resolution`.
	View cascadeView(const Math::Vec3& centre, const Math::Vec3& light, const float half, const float resolution, const Math::Vec3& camera) {
		const Math::Vec3 eye = centre - Math::normalize(light) * 1000.f;
		const auto frustum = FrustumModule::createFrustum(Math::orthoRH_NO(-half, half, -half, half, 0.f, 2000.f) * lookAlong(eye, light));
		View view = View::of(frustum);
		view.from = Math::Vec2{ camera.x, camera.z };
		view.texelsPerMetre = resolution / (2.f * half);
		view.minTexels = 1.f;
		return view;
	}

	View randomView(std::mt19937& rng, const std::vector<Math::Vec3>& clumps) {
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		const auto& c = clumps[std::uniform_int_distribution<size_t>(0, clumps.size() - 1)(rng)];
		const Math::Vec3 eye = c + Math::Vec3{ (unit(rng) - 0.5f) * 600.f, 2.f + unit(rng) * 80.f, (unit(rng) - 0.5f) * 600.f };
		const Math::Vec3 forward{ unit(rng) - 0.5f, (unit(rng) - 0.7f) * 0.6f, unit(rng) - 0.5f };
		View view;
		const float kind = unit(rng);
		if (kind < 0.5f) {
			const float fov = 30.f + unit(rng) * 70.f;
			view = perspectiveView(eye, forward, fov, 1.78f, 0.05f + unit(rng), 50.f + unit(rng) * 5000.f);
			// A camera's least pixels, half of them: none, or up to a speck of 16.
			if (unit(rng) < 0.5f) {
				view.eye = eye;
				view.pixelsPerUnit = 1080.f / (2.f * std::tan(fov * 0.5f * kPi / 180.f));
				view.leastPixels = unit(rng) * 16.f;
			}
		}
		else if (kind < 0.8f) {
			view = cascadeView(eye + forward * 50.f, Math::Vec3{ 0.3f, -0.8f, 0.4f + unit(rng) }, 5.f + unit(rng) * 500.f, 2048.f, eye);
			view.minTexels = unit(rng) < 0.5f ? 1.f : 3.f;
		}
		else {
			view.spheres = true;
			view.shapeCount = 1 + std::uniform_int_distribution<uint32_t>(0, 15)(rng);
			for (uint32_t i = 0; i < view.shapeCount; ++i) {
				const Math::Vec3 at = eye + Math::Vec3{ (unit(rng) - 0.5f) * 400.f, (unit(rng) - 0.5f) * 40.f, (unit(rng) - 0.5f) * 400.f };
				view.shapes[i] = Math::Vec4{ at.x, at.y, at.z, 1.f + unit(rng) * 200.f };
			}
			view.from = Math::Vec2{ eye.x, eye.z };
		}
		view.mask = std::uniform_int_distribution<uint32_t>(1, 15)(rng);
		return view;
	}

	std::vector<uint32_t> walked(const SceneTree& tree, const View& view, SceneTree::WalkStats* stats = nullptr) {
		std::vector<uint32_t> objects;
		tree.walk(view, objects, stats);
		std::sort(objects.begin(), objects.end());
		return objects;
	}

	std::vector<uint32_t> everyOneTried(const Told& told, const View& view) {
		std::vector<uint32_t> objects;
		for (uint32_t id = 0; id < told.size(); ++id) {
			if (told[id] && SceneTree::takes(view, *told[id])) {
				objects.push_back(id);
			}
		}
		return objects;
	}

	// The walk takes what trying every copy takes, each once; `what` names the case.
	bool walksAsTried(const SceneTree& tree, const Told& told, const View& view, const std::string& what) {
		const auto walk = walked(tree, view);
		if (std::adjacent_find(walk.begin(), walk.end()) != walk.end()) {
			ADD_FAILURE() << what << ": the walk took a copy twice";
			return false;
		}
		const auto tried = everyOneTried(told, view);
		if (walk != tried) {
			std::vector<uint32_t> missed;
			std::set_difference(tried.begin(), tried.end(), walk.begin(), walk.end(), std::back_inserter(missed));
			std::vector<uint32_t> extra;
			std::set_difference(walk.begin(), walk.end(), tried.begin(), tried.end(), std::back_inserter(extra));
			ADD_FAILURE() << what << ": the walk took " << walk.size() << ", trying every copy " << tried.size() << "; missed " << missed.size()
				<< (missed.empty() ? "" : " (first " + std::to_string(missed.front()) + ")") << ", more " << extra.size();
			return false;
		}
		return true;
	}

	void setAll(SceneTree& tree, Told& told, const std::vector<uint32_t>& ids, const std::vector<Item>& items) {
		tree.set(ids, items);
		for (size_t i = 0; i < ids.size(); ++i) {
			if (told.size() <= ids[i]) {
				told.resize(ids[i] + 1);
			}
			told[ids[i]] = items[i];
		}
	}

	void expectValid(const SceneTree& tree, const std::string& what) {
		std::string why;
		EXPECT_TRUE(tree.validate(&why)) << what << ": " << why;
	}

	TEST(SceneTree, AnEmptyTreeTakesNothing) {
		SceneTree tree;
		std::vector<uint32_t> objects;
		tree.walk(perspectiveView({ 0.f, 2.f, 0.f }, { 0.f, 0.f, -1.f }, 60.f, 1.f, 0.1f, 1000.f), objects);
		EXPECT_TRUE(objects.empty());
		EXPECT_TRUE(tree.roots().empty());
		expectValid(tree, "empty");
		tree.remove(std::vector<uint32_t>{ 3, 7 });
		expectValid(tree, "nothing taken out");
	}

	// From every kind of view -- a camera's, a shadow cascade's, a light's spheres -- with any kinds, reach and least size,
	// the walk takes exactly what trying every copy takes, in a tree of fine cells and in one of the usual ones.
	TEST(SceneTree, TheWalkTakesWhatTryingEveryCopyTakes) {
		for (const auto& options : { SceneTreeOptions{}, SceneTreeOptions{ 4.f, 14 }, SceneTreeOptions{ 100.f, 3 }, SceneTreeOptions{ 16.f, 1 } }) {
			for (const uint32_t seed : { 1u, 2u, 3u }) {
				std::mt19937 rng(seed);
				const auto clumps = randomClumps(rng);
				SceneTree tree(options);
				Told told;
				std::vector<uint32_t> ids(6000);
				std::iota(ids.begin(), ids.end(), 0u);
				std::vector<Item> items;
				for (size_t i = 0; i < ids.size(); ++i) {
					items.push_back(randomItem(rng, clumps));
				}
				setAll(tree, told, ids, items);
				const std::string name = "cell " + std::to_string(options.cell) + ", " + std::to_string(options.levels) + " levels, seed " + std::to_string(seed);
				expectValid(tree, name);
				for (int v = 0; v < 300; ++v) {
					if (!walksAsTried(tree, told, randomView(rng, clumps), name + ", view " + std::to_string(v))) {
						return;
					}
				}
			}
		}
	}

	// Batch after batch of copies put in, moved a little and far, grown and shrunk, given other kinds and reaches, told of
	// twice in one batch, taken out and put back: after each the tree holds together and every cell its exact aggregate,
	// and the walk takes what trying every copy takes. All taken out, nothing is left.
	TEST(SceneTree, BatchesOfChangesKeepItWhole) {
		std::mt19937 rng(7);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		const auto clumps = randomClumps(rng);
		SceneTree tree(SceneTreeOptions{ 16.f, 10 });
		Told told;
		{
			std::vector<uint32_t> ids(3000);
			std::iota(ids.begin(), ids.end(), 0u);
			std::vector<Item> items;
			for (size_t i = 0; i < ids.size(); ++i) {
				items.push_back(randomItem(rng, clumps));
			}
			setAll(tree, told, ids, items);
		}
		const auto liveIds = [&told]() {
			std::vector<uint32_t> ids;
			for (uint32_t id = 0; id < told.size(); ++id) {
				if (told[id]) {
					ids.push_back(id);
				}
			}
			return ids;
		};
		for (int round = 0; round < 150; ++round) {
			auto live = liveIds();
			std::shuffle(live.begin(), live.end(), rng);
			std::vector<uint32_t> ids;
			std::vector<Item> items;
			const size_t changed = std::uniform_int_distribution<size_t>(1, 400)(rng);
			for (size_t k = 0; k < changed && k < live.size(); ++k) {
				Item item = *told[live[k]];
				const float what = unit(rng);
				if (what < 0.4f) {
					// A little, as a body rolling: mostly inside its cell.
					const Math::Vec3 by{ (unit(rng) - 0.5f) * 2.f, (unit(rng) - 0.5f) * 0.5f, (unit(rng) - 0.5f) * 2.f };
					item.lo = item.lo + by;
					item.hi = item.hi + by;
					item.origin = Math::Vec2{ item.origin.x + by.x, item.origin.y + by.z };
				}
				else if (what < 0.55f) {
					item = randomItem(rng, clumps);
				}
				else if (what < 0.7f) {
					const float s = 0.1f * std::pow(100.f, unit(rng));
					const Math::Vec3 c = (item.lo + item.hi) * 0.5f;
					const Math::Vec3 h = (item.hi - item.lo) * (0.5f * s);
					item.lo = c - h;
					item.hi = c + h;
				}
				else if (what < 0.8f) {
					item.mask = std::uniform_int_distribution<uint32_t>(0, 15)(rng);
				}
				else if (what < 0.9f) {
					item.reach = unit(rng) < 0.3f ? 0.f : unit(rng) * 300.f;
				}
				else {
					// Told of twice: the first word is overruled by a second, later in the batch.
					ids.push_back(live[k]);
					items.push_back(randomItem(rng, clumps));
				}
				ids.push_back(live[k]);
				items.push_back(item);
			}
			// New ones, some under ids taken out before.
			const size_t added = std::uniform_int_distribution<size_t>(0, 200)(rng);
			for (size_t k = 0; k < added; ++k) {
				const uint32_t id = unit(rng) < 0.5f ? static_cast<uint32_t>(told.size() + k) : std::uniform_int_distribution<uint32_t>(0, static_cast<uint32_t>(told.size()))(rng);
				ids.push_back(id);
				items.push_back(randomItem(rng, clumps));
			}
			setAll(tree, told, ids, items);
			expectValid(tree, "round " + std::to_string(round) + " after the changes");
			live = liveIds();
			std::shuffle(live.begin(), live.end(), rng);
			const size_t removed = std::uniform_int_distribution<size_t>(0, 300)(rng);
			std::vector<uint32_t> out(live.begin(), live.begin() + static_cast<std::ptrdiff_t>((std::min)(removed, live.size())));
			out.push_back(static_cast<uint32_t>(told.size() + 5)); // never told of
			tree.remove(out);
			for (const uint32_t id : out) {
				if (id < told.size()) {
					told[id].reset();
				}
			}
			expectValid(tree, "round " + std::to_string(round) + " after taking out");
			ASSERT_EQ(tree.size(), liveIds().size());
			if (round % 10 == 9) {
				for (int v = 0; v < 30; ++v) {
					if (!walksAsTried(tree, told, randomView(rng, clumps), "round " + std::to_string(round) + ", view " + std::to_string(v))) {
						return;
					}
				}
			}
		}
		tree.remove(liveIds());
		expectValid(tree, "all taken out");
		EXPECT_EQ(tree.size(), 0u);
		EXPECT_TRUE(tree.roots().empty());
		for (const auto& node : tree.nodes()) {
			EXPECT_EQ(node.level, SceneTree::kNone);
		}
		for (const auto& item : tree.items()) {
			EXPECT_EQ(item.object, SceneTree::kNone);
		}
	}

	// A copy moving inside its cell changes its own slot and the cells above it that held it at their edge, nothing else.
	TEST(SceneTree, AMoveInsideItsCellTouchesItsSlotAndTheCellsAboveAlone) {
		std::mt19937 rng(11);
		const auto clumps = randomClumps(rng);
		SceneTree tree(SceneTreeOptions{ 32.f, 10 });
		Told told;
		std::vector<uint32_t> ids(2000);
		std::iota(ids.begin(), ids.end(), 0u);
		std::vector<Item> items;
		for (size_t i = 0; i < ids.size(); ++i) {
			items.push_back(randomItem(rng, clumps));
		}
		// One small copy well inside a cell.
		items[17] = boxAt({ 40.f, 5.f, 40.f }, { 0.3f, 0.3f, 0.3f }, 0.f, 1u);
		setAll(tree, told, ids, items);
		tree.takeDirty();
		const uint32_t node = tree.nodeOf(17);
		uint32_t slot = SceneTree::kNone;
		for (uint32_t s = 0; s < tree.items().size(); ++s) {
			slot = tree.items()[s].object == 17 ? s : slot;
		}
		ASSERT_NE(slot, SceneTree::kNone);
		const std::vector<uint32_t> one{ 17 };
		const std::vector<Item> moved{ boxAt({ 41.f, 5.2f, 39.5f }, { 0.3f, 0.3f, 0.3f }, 0.f, 1u) };
		tree.set(one, moved);
		EXPECT_EQ(tree.nodeOf(17), node);
		const auto dirty = tree.takeDirty();
		ASSERT_EQ(dirty.items.size(), 1u);
		EXPECT_EQ(dirty.items[0], std::make_pair(slot, slot + 1));
		EXPECT_FALSE(dirty.roots);
		// Every cell told of is on the way from its cell to the root.
		std::vector<uint32_t> above;
		for (uint32_t n = node; n != SceneTree::kNone;) {
			above.push_back(n);
			uint32_t parent = SceneTree::kNone;
			for (uint32_t p = 0; p < tree.nodes().size(); ++p) {
				for (const uint32_t c : tree.nodes()[p].children) {
					parent = c == n ? p : parent;
				}
			}
			n = parent;
		}
		for (const auto& [first, last] : dirty.nodes) {
			for (uint32_t n = first; n < last; ++n) {
				EXPECT_NE(std::find(above.begin(), above.end(), n), above.end()) << "cell " << n << " is not above the copy";
			}
		}
		told[17] = moved[0];
		expectValid(tree, "moved inside its cell");
	}

	// What the GPU holds, kept by the changed ranges alone, is what the tree holds after every batch: new slots and cells
	// included.
	TEST(SceneTree, TheChangedRangesKeepACopyOfItWhole) {
		std::mt19937 rng(5);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		const auto clumps = randomClumps(rng);
		SceneTree tree(SceneTreeOptions{ 8.f, 12 });
		std::vector<SceneTree::NodeRecord> nodes;
		std::vector<SceneTree::ItemRecord> items;
		std::vector<uint32_t> roots;
		const auto upload = [&]() {
			const auto dirty = tree.takeDirty();
			// A buffer grown is made again: what it held before is kept, the rest is garbage until written.
			SceneTree::NodeRecord garbageNode;
			std::memset(&garbageNode, 0xAB, sizeof(garbageNode));
			SceneTree::ItemRecord garbageItem;
			std::memset(&garbageItem, 0xCD, sizeof(garbageItem));
			nodes.resize(tree.nodes().size(), garbageNode);
			items.resize(tree.items().size(), garbageItem);
			for (const auto& [first, last] : dirty.nodes) {
				std::copy(tree.nodes().begin() + first, tree.nodes().begin() + last, nodes.begin() + first);
			}
			for (const auto& [first, last] : dirty.items) {
				std::copy(tree.items().begin() + first, tree.items().begin() + last, items.begin() + first);
			}
			if (dirty.roots) {
				roots = tree.roots();
			}
			return std::memcmp(nodes.data(), tree.nodes().data(), nodes.size() * sizeof(nodes[0])) == 0
				&& std::memcmp(items.data(), tree.items().data(), items.size() * sizeof(items[0])) == 0 && roots == tree.roots();
		};
		uint32_t next = 0;
		std::vector<uint32_t> live;
		for (int round = 0; round < 80; ++round) {
			std::vector<uint32_t> ids;
			std::vector<Item> batch;
			for (int k = 0; k < 300; ++k) {
				if (!live.empty() && unit(rng) < 0.6f) {
					ids.push_back(live[std::uniform_int_distribution<size_t>(0, live.size() - 1)(rng)]);
				}
				else {
					ids.push_back(next);
					live.push_back(next++);
				}
				batch.push_back(randomItem(rng, clumps));
			}
			tree.set(ids, batch);
			ASSERT_TRUE(upload()) << "round " << round << " after the changes";
			std::shuffle(live.begin(), live.end(), rng);
			const size_t out = std::uniform_int_distribution<size_t>(0, 250)(rng);
			std::vector<uint32_t> gone(live.end() - static_cast<std::ptrdiff_t>((std::min)(out, live.size())), live.end());
			live.resize(live.size() - gone.size());
			tree.remove(gone);
			ASSERT_TRUE(upload()) << "round " << round << " after taking out";
		}
	}

	// The same batches make the same tree, byte for byte: what the GPU is given does not hang on the threads.
	TEST(SceneTree, TheSameChangesMakeTheSameTree) {
		const auto build = []() {
			std::mt19937 rng(21);
			const auto clumps = randomClumps(rng);
			SceneTree tree;
			uint32_t next = 0;
			for (int round = 0; round < 6; ++round) {
				std::vector<uint32_t> ids;
				std::vector<Item> items;
				for (int k = 0; k < 20000; ++k) {
					ids.push_back(round > 0 && k % 3 == 0 ? static_cast<uint32_t>(k) : next++);
					items.push_back(randomItem(rng, clumps));
				}
				tree.set(ids, items);
				std::vector<uint32_t> gone;
				for (uint32_t id = static_cast<uint32_t>(round); id < next; id += 7) {
					gone.push_back(id);
				}
				tree.remove(gone);
			}
			return tree;
		};
		const SceneTree a = build();
		const SceneTree b = build();
		ASSERT_EQ(a.nodes().size(), b.nodes().size());
		ASSERT_EQ(a.items().size(), b.items().size());
		EXPECT_EQ(std::memcmp(a.nodes().data(), b.nodes().data(), a.nodes().size() * sizeof(SceneTree::NodeRecord)), 0);
		EXPECT_EQ(std::memcmp(a.items().data(), b.items().data(), a.items().size() * sizeof(SceneTree::ItemRecord)), 0);
		EXPECT_EQ(a.roots(), b.roots());
	}

	// The cell a copy lies in, by the rule SceneTree says it keeps: its level's and its centre's.
	std::array<double, 4> cellOf(const Item& item, const SceneTreeOptions& options) {
		const float edge = (std::max)({ item.hi.x - item.lo.x, item.hi.y - item.lo.y, item.hi.z - item.lo.z });
		uint32_t level = 0;
		float size = options.cell;
		while (size < edge && level + 1 < options.levels) {
			size *= 2.f;
			++level;
		}
		return { static_cast<double>(level), std::floor(static_cast<double>((item.lo.x + item.hi.x) * 0.5f) / size),
			std::floor(static_cast<double>((item.lo.y + item.hi.y) * 0.5f) / size), std::floor(static_cast<double>((item.lo.z + item.hi.z) * 0.5f) / size) };
	}

	// Thousands of copies moved inside their cells at once -- changed side by side, a cell to a thread -- make the tree the
	// same moves made in small batches, one after another, make: byte for byte, and whole.
	TEST(SceneTree, ManyMovesAtOnceAreTheSameAsFewAtATime) {
		std::mt19937 rng(31);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		const auto clumps = randomClumps(rng);
		std::vector<uint32_t> ids(30000);
		std::iota(ids.begin(), ids.end(), 0u);
		std::vector<Item> items;
		for (size_t i = 0; i < ids.size(); ++i) {
			items.push_back(randomItem(rng, clumps));
		}
		SceneTree once;
		SceneTree inSteps;
		once.set(ids, items);
		inSteps.set(ids, items);
		Told told(ids.size());
		for (size_t i = 0; i < ids.size(); ++i) {
			told[i] = items[i];
		}
		for (int frame = 0; frame < 5; ++frame) {
			std::vector<uint32_t> movers;
			std::vector<Item> moved;
			for (uint32_t id = static_cast<uint32_t>(frame); id < ids.size(); id += 2) {
				Item item = *told[id];
				const Math::Vec3 by{ (unit(rng) - 0.5f) * 0.6f, (unit(rng) - 0.5f) * 0.1f, (unit(rng) - 0.5f) * 0.6f };
				item.lo = item.lo + by;
				item.hi = item.hi + by;
				item.origin = Math::Vec2{ item.origin.x + by.x, item.origin.y + by.z };
				if (cellOf(item, SceneTreeOptions{}) != cellOf(*told[id], SceneTreeOptions{})) {
					continue; // one leaving its cell would be laid in by another order
				}
				movers.push_back(id);
				moved.push_back(item);
				told[id] = item;
			}
			once.set(movers, moved);
			for (size_t first = 0; first < movers.size(); first += 500) {
				const size_t last = (std::min)(first + 500, movers.size());
				inSteps.set(std::span(movers).subspan(first, last - first), std::span(moved).subspan(first, last - first));
			}
			expectValid(once, "frame " + std::to_string(frame) + " at once");
			ASSERT_EQ(once.nodes().size(), inSteps.nodes().size());
			ASSERT_EQ(once.items().size(), inSteps.items().size());
			EXPECT_EQ(std::memcmp(once.nodes().data(), inSteps.nodes().data(), once.nodes().size() * sizeof(SceneTree::NodeRecord)), 0) << "frame " << frame;
			EXPECT_EQ(std::memcmp(once.items().data(), inSteps.items().data(), once.items().size() * sizeof(SceneTree::ItemRecord)), 0) << "frame " << frame;
		}
		std::mt19937 views(32);
		for (int v = 0; v < 40; ++v) {
			walksAsTried(once, told, randomView(views, clumps), "moved at once, view " + std::to_string(v));
		}
	}

	// A copy lies in the level whose cells are no smaller than its longest edge, the top one for anything larger, and in the
	// cell holding its centre.
	TEST(SceneTree, ACopyLiesInTheCellOfItsSize) {
		SceneTree tree(SceneTreeOptions{ 4.f, 6 });
		const std::vector<uint32_t> ids{ 0, 1, 2, 3, 4, 5, 6 };
		const std::vector<Item> items{
			boxAt({ 1.f, 1.f, 1.f }, { 0.5f, 0.5f, 0.5f }, 0.f, 1u),       // 1 m: level 0
			boxAt({ 2.f, 2.f, 2.f }, { 2.f, 0.1f, 0.1f }, 0.f, 1u),        // 4 m: level 0
			boxAt({ 2.f, 2.f, 2.f }, { 2.01f, 0.1f, 0.1f }, 0.f, 1u),      // 4.02 m: level 1
			boxAt({ 0.f, 0.f, 0.f }, { 0.1f, 50.f, 0.1f }, 0.f, 1u),       // 100 m: level 5 (128 m)
			boxAt({ 0.f, 0.f, 0.f }, { 1.0e6f, 1.f, 1.f }, 0.f, 1u),       // larger than the top: the top
			boxAt({ 3.9f, 1.f, 1.f }, { 0.05f, 0.05f, 0.05f }, 0.f, 1u),   // the first's cell
			boxAt({ -0.1f, 1.f, 1.f }, { 0.05f, 0.05f, 0.05f }, 0.f, 1u),  // across x = 0: the cell beside it
		};
		tree.set(ids, items);
		const auto levelOf = [&tree](const uint32_t id) { return tree.nodes()[tree.nodeOf(id)].level; };
		EXPECT_EQ(levelOf(0), 0u);
		EXPECT_EQ(levelOf(1), 0u);
		EXPECT_EQ(levelOf(2), 1u);
		EXPECT_EQ(levelOf(3), 5u);
		EXPECT_EQ(levelOf(4), 5u);
		EXPECT_EQ(tree.nodeOf(5), tree.nodeOf(0));
		EXPECT_NE(tree.nodeOf(6), tree.nodeOf(0));
		expectValid(tree, "sizes");
	}

	// A box past the world or with no numbers at all is seen from everywhere, as far as reach and kinds let it.
	TEST(SceneTree, ABoxPastTheWorldIsSeenFromEverywhere) {
		SceneTree tree;
		Told told;
		const float inf = std::numeric_limits<float>::infinity();
		const float nan = std::numeric_limits<float>::quiet_NaN();
		Item wide;
		wide.lo = Math::Vec3{ -inf, -inf, -inf };
		wide.hi = Math::Vec3{ inf, inf, inf };
		Item unknown;
		unknown.lo = Math::Vec3{ nan, 0.f, nan };
		unknown.hi = Math::Vec3{ nan, nan, 1.f };
		unknown.reach = nan;
		Item inverted = boxAt({ 10.f, 0.f, 10.f }, { 1.f, 1.f, 1.f }, 0.f, 1u);
		std::swap(inverted.lo, inverted.hi);
		setAll(tree, told, { 0, 1, 2 }, { wide, unknown, inverted });
		expectValid(tree, "past the world");
		for (const auto& eye : { Math::Vec3{ 0.f, 2.f, 0.f }, Math::Vec3{ 1.0e5f, 2.f, -3.0e5f } }) {
			const auto view = perspectiveView(eye, { 0.3f, -0.1f, -1.f }, 60.f, 1.f, 0.1f, 500.f);
			const auto walk = walked(tree, view);
			EXPECT_TRUE(std::binary_search(walk.begin(), walk.end(), 0u));
			EXPECT_TRUE(std::binary_search(walk.begin(), walk.end(), 1u));
			walksAsTried(tree, told, view, "past the world");
		}
	}

	// Runs left behind are taken again: copies coming and going for long do not make the slots grow on.
	TEST(SceneTree, RunsLeftBehindAreTakenAgain) {
		std::mt19937 rng(3);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		SceneTree tree(SceneTreeOptions{ 32.f, 8 });
		const auto randomSmall = [&]() {
			// A few hundred cells, each with a changing crowd.
			const Math::Vec3 c{ std::floor(unit(rng) * 20.f) * 32.f + 16.f + (unit(rng) - 0.5f) * 20.f, 1.f, std::floor(unit(rng) * 20.f) * 32.f + 16.f };
			return boxAt(c, { 0.5f, 0.5f, 0.5f }, 0.f, 1u);
		};
		std::vector<uint32_t> live(4000);
		std::iota(live.begin(), live.end(), 0u);
		{
			std::vector<Item> items;
			for (size_t i = 0; i < live.size(); ++i) {
				items.push_back(randomSmall());
			}
			tree.set(live, items);
		}
		uint32_t next = static_cast<uint32_t>(live.size());
		size_t slotsAtFifty = 0;
		for (int round = 0; round < 300; ++round) {
			std::shuffle(live.begin(), live.end(), rng);
			const size_t churn = 50 + std::uniform_int_distribution<size_t>(0, 400)(rng);
			std::vector<uint32_t> gone(live.end() - static_cast<std::ptrdiff_t>(churn), live.end());
			live.resize(live.size() - churn);
			tree.remove(gone);
			std::vector<uint32_t> ids;
			std::vector<Item> items;
			for (size_t k = 0; k < churn; ++k) {
				ids.push_back(next++);
				items.push_back(randomSmall());
			}
			tree.set(ids, items);
			live.insert(live.end(), ids.begin(), ids.end());
			if (round == 50) {
				slotsAtFifty = tree.items().size();
			}
		}
		expectValid(tree, "after the churn");
		std::printf("4000 copies in 400 cells, 300 rounds of 50-450 taken out and put in: %zu slots at round 50, %zu at the end\n", slotsAtFifty,
			tree.items().size());
		EXPECT_LE(tree.items().size(), slotsAtFifty + slotsAtFifty / 4);
		EXPECT_LE(tree.items().size(), 6 * tree.size());
	}

	TEST(SceneCullRule, TheRuleSaysWhatItSays) {
		using namespace Render::SceneCullRule;
		// A unit box at the origin against the plane x >= 2 (normal +x, w -2): outside; against x >= 0.5: not.
		EXPECT_TRUE(sfeSceneOutsidePlane(0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 1.f, 0.f, 0.f, -2.f));
		EXPECT_FALSE(sfeSceneOutsidePlane(0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 1.f, 0.f, 0.f, -0.5f));
		EXPECT_TRUE(sfeSceneTouchesSphere(0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 3.f, 0.f, 0.f, 2.f));
		EXPECT_FALSE(sfeSceneTouchesSphere(0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 3.f, 3.f, 0.f, 2.f));
		// A sphere of radius 1 at the origin against the same planes: outside x >= 1.5, not x >= 0.5; it touches a sphere 3 away
		// of radius 2 as a point does one of radius 3, and not one of radius 1.5.
		EXPECT_TRUE(sfeSceneSphereOutsidePlane(0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, -1.5f));
		EXPECT_FALSE(sfeSceneSphereOutsidePlane(0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, -0.5f));
		EXPECT_TRUE(sfeSceneTouchesSphere(0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 3.f, 0.f, 0.f, 2.f + 1.f));
		EXPECT_FALSE(sfeSceneTouchesSphere(0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 3.f, 0.f, 0.f, 1.5f + 1.f));
		EXPECT_TRUE(sfeSceneInReach(0.f, 0.f, 0.f, 1.0e9f, 0.f));
		EXPECT_TRUE(sfeSceneInReach(0.f, 0.f, 5.f, 3.f, 4.f));
		EXPECT_FALSE(sfeSceneInReach(0.f, 0.f, 5.f, 3.f, 4.1f));
		EXPECT_TRUE(sfeSceneLargeEnough(0.001f, 0.f, 1.f));
		EXPECT_FALSE(sfeSceneLargeEnough(0.1f, 4.f, 1.f));
		EXPECT_TRUE(sfeSceneLargeEnough(0.25f, 4.f, 1.f));
		EXPECT_FALSE(sfeSceneWanted(2u, 5u));
		// A unit box at the origin: 0 from inside it, 3 from (4, 0, 0), 5 from (4, 5, 0).
		EXPECT_FLOAT_EQ(sfeSceneBoxDistance(0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 0.5f, -0.5f, 0.f), 0.f);
		EXPECT_FLOAT_EQ(sfeSceneBoxDistance(0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 4.f, 0.f, 0.f), 3.f);
		EXPECT_FLOAT_EQ(sfeSceneBoxDistance(0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 4.f, 5.f, 0.f), 5.f);
		// 0.5 across at 1000 pixels a unit: 5 pixels 100 away, 0.5 pixels 1000 away; under 2 is left out; none asked takes it.
		EXPECT_TRUE(sfeSceneSeenAcross(0.25f, 100.f, 1000.f, 2.f));
		EXPECT_FALSE(sfeSceneSeenAcross(0.25f, 1000.f, 1000.f, 2.f));
		EXPECT_TRUE(sfeSceneSeenAcross(0.25f, 1000.f, 1000.f, 0.f));
		EXPECT_TRUE(sfeSceneSeenAcross(0.25f, 0.f, 1000.f, 2.f));
	}

	// A pebble is drawn near the camera and left out far off, where it is a speck; a tree as far is drawn, and the walk goes
	// into the cell that holds them both for it.
	TEST(SceneTree, ASpeckIsLeftOutTheTreeBesideItIsNot) {
		SceneTree tree;
		const auto item = [](const Math::Vec3& at, const float half) {
			Item i;
			for (int a = 0; a < 3; ++a) {
				i.lo[a] = at[a] - half;
				i.hi[a] = at[a] + half;
			}
			i.mask = 1u;
			return i;
		};
		tree.set(std::vector<uint32_t>{ 0, 1, 2 }, std::vector<Item>{ item({ 0.f, 0.f, -20.f }, 0.1f), item({ 0.f, 0.f, -2000.f }, 0.1f), item({ 2.f, 0.f, -2000.f }, 10.f) });
		View view = perspectiveView({ 0.f, 0.f, 0.f }, { 0.f, 0.f, -1.f }, 60.f, 1.78f, 0.1f, 5000.f);
		view.mask = 1u;
		view.eye = Math::Vec3{ 0.f };
		view.pixelsPerUnit = 1080.f / (2.f * std::tan(30.f * kPi / 180.f));
		view.leastPixels = 2.f;
		EXPECT_EQ(walked(tree, view), (std::vector<uint32_t>{ 0, 2 }));
		view.leastPixels = 0.f;
		EXPECT_EQ(walked(tree, view), (std::vector<uint32_t>{ 0, 1, 2 }));
	}

	// The rule's text compiles as a compute shader, as the GPU's walk and every other cull (sfe_view_cull.glsl) take it.
	TEST(SceneCullRule, TheTextIsGlslToo) {
		std::string rule;
		ASSERT_TRUE(FileSystem::readFile("shaders/sfe_scene_cull.glsl", rule));
		const std::string source = "#version 450\nlayout(local_size_x = 1) in;\n" + rule + R"(
layout(set = 0, binding = 0, std430) buffer Out { float values[]; };
void main() {
    float cx = sfeSceneMid(values[1], values[2]);
    float ex = sfeSceneHalf(values[1], values[2]);
    values[0] = sfeSceneOutsidePlane(cx, cx, cx, ex, ex, ex, values[3], values[4], values[5], values[6]) ? 1.0 : 0.0;
    values[7] = sfeSceneTouchesSphere(cx, cx, cx, ex, ex, ex, values[8], values[9], values[10], values[11]) ? 1.0 : 0.0;
    values[12] = sfeSceneInReach(values[13], values[14], values[15], values[16], values[17]) ? 1.0 : 0.0;
    values[18] = sfeSceneCellInReach(values[19], values[20], values[21], values[22], values[23], values[24]) ? 1.0 : 0.0;
    values[25] = sfeSceneLargeEnough(sfeSceneRadius(ex, ex, ex), values[26], values[27]) ? 1.0 : 0.0;
    values[28] = sfeSceneWanted(uint(values[29]), uint(values[30])) ? kSfeSceneAnywhere : 0.0;
    values[31] = sfeSceneSeenAcross(values[32], sfeSceneBoxDistance(cx, cx, cx, ex, ex, ex, values[33], values[34], values[35]), values[36], values[37]) ? 1.0 : 0.0;
    values[38] = sfeSceneSphereOutsidePlane(cx, cx, cx, ex, values[3], values[4], values[5], values[6]) ? 1.0 : 0.0;
}
)";
		EXPECT_FALSE(Render::compileSpirv(Render::ShaderStage::Compute, "scene_cull_test", source, std::filesystem::path{}).empty());
	}

	// Not a check alone but a measure, run only when asked: SFE_SCENE_COPIES, a file of copies of models (scripts/scene_copies.py
	// in the game writes one from a scene's placements: "SFEC", version 1, the models' paths, then each copy's model, position,
	// pitch and yaw in degrees, scale and reach). Each model's box read by the loader; the copies put into trees of three cell
	// sizes; walked from cameras standing among them and their shadow cascades, each walk checked against trying every copy;
	// then moved and churned. A line a measure.
	TEST(SceneTreeReport, Copies) {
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
		struct Copy {
			uint32_t model;
			float x, y, z, pitch, yaw, sx, sy, sz, reach;
		};
		static_assert(sizeof(Copy) == 40);
		std::vector<Copy> copies(copyCount);
		in.read(reinterpret_cast<char*>(copies.data()), static_cast<std::streamsize>(copies.size() * sizeof(Copy)));
		ASSERT_TRUE(in) << "a short file";

		const auto loadStart = std::chrono::steady_clock::now();
		std::vector<std::pair<Math::Vec3, Math::Vec3>> boxes(modelCount, { Math::Vec3{ 0.f }, Math::Vec3{ 0.f } }); // centre, half
		size_t loaded = 0;
		for (uint32_t m = 0; m < modelCount; ++m) {
			auto* model = AssetsModule::ModelLoader::instance()->load(paths[m]);
			if (!model || model->getLODs()->empty()) {
				continue;
			}
			Math::Vec3 lo{ 3.0e38f };
			Math::Vec3 hi{ -3.0e38f };
			for (const auto* mesh : model->getLODs()->front().meshes) {
				lo = least(lo, mesh->aabb.center - mesh->aabb.extents);
				hi = most(hi, mesh->aabb.center + mesh->aabb.extents);
			}
			if (lo.x <= hi.x) {
				boxes[m] = { (lo + hi) * 0.5f, (hi - lo) * 0.5f };
				++loaded;
			}
		}
		const double loadSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - loadStart).count();

		// Every copy's box in the world, as the scene's would be: its model's box turned and scaled.
		Told told(copyCount);
		std::vector<uint32_t> ids(copyCount);
		std::iota(ids.begin(), ids.end(), 0u);
		std::vector<Item> items(copyCount);
		Math::Vec3 worldLo{ 3.0e38f };
		Math::Vec3 worldHi{ -3.0e38f };
		for (uint32_t i = 0; i < copyCount; ++i) {
			const Copy& c = copies[i];
			const Math::Mat4 frame = Math::translate(Math::Mat4{ 1.f }, Math::Vec3{ c.x, c.y, c.z })
				* Math::Quaternion<float>::fromEulerDegrees({ c.pitch, c.yaw, 0.f }).toMat4() * Math::scale(Math::Mat4{ 1.f }, Math::Vec3{ c.sx, c.sy, c.sz });
			const auto& [centre, half] = boxes[c.model < modelCount ? c.model : 0];
			const Math::Vec3 middle = Math::Vec3(frame * Math::Vec4(centre, 1.f));
			const Math::Vec3 extent = absolute(Math::Vec3(frame[0])) * half.x + absolute(Math::Vec3(frame[1])) * half.y + absolute(Math::Vec3(frame[2])) * half.z;
			Item item;
			item.lo = middle - extent;
			item.hi = middle + extent;
			item.origin = Math::Vec2{ c.x, c.z };
			item.reach = c.reach;
			item.mask = 3u; // drawn and casting
			items[i] = item;
			told[i] = item;
			worldLo = least(worldLo, item.lo);
			worldHi = most(worldHi, item.hi);
		}
		std::printf("%u copies of %u models (%zu read, %.1f s), the world %.0f x %.0f x %.0f m\n", copyCount, modelCount, loaded, loadSeconds,
			worldHi.x - worldLo.x, worldHi.y - worldLo.y, worldHi.z - worldLo.z);

		// Cameras standing among the copies at eye height, looking about; each with four shadow cascades.
		std::mt19937 rng(99);
		std::uniform_real_distribution<float> unit(0.f, 1.f);
		struct Camera {
			Math::Vec3 eye;
			Math::Vec3 forward;
		};
		std::vector<Camera> cameras;
		for (int i = 0; i < 48; ++i) {
			const Copy& c = copies[std::uniform_int_distribution<uint32_t>(0, copyCount - 1)(rng)];
			const float yaw = unit(rng) * 2.f * kPi;
			const float pitch = (unit(rng) * 15.f - 10.f) * kPi / 180.f;
			cameras.push_back({ Math::Vec3{ c.x + 1.5f, c.y + 1.7f, c.z + 1.5f },
				Math::Vec3{ std::cos(pitch) * std::sin(yaw), std::sin(pitch), -std::cos(pitch) * std::cos(yaw) } });
		}
		const Math::Vec3 sun{ 0.35f, -0.8f, 0.3f };
		const float cascadeHalves[4] = { 12.f, 40.f, 130.f, 420.f };

		const auto measure = [&](const SceneTree& tree, const std::string& name, const bool check) {
			for (int kind = 0; kind < 5; ++kind) {
				SceneTree::WalkStats sum;
				double seconds = 0.0;
				size_t checked = 0;
				for (size_t i = 0; i < cameras.size(); ++i) {
					const auto& cam = cameras[i];
					View view = kind == 0 ? perspectiveView(cam.eye, cam.forward, 60.f, 16.f / 9.f, 0.1f, 4000.f)
						: cascadeView(cam.eye + Math::normalize(Math::Vec3{ cam.forward.x, 0.f, cam.forward.z }) * cascadeHalves[kind - 1], sun,
							cascadeHalves[kind - 1], 2048.f, cam.eye);
					view.mask = kind == 0 ? 1u : 2u;
					SceneTree::WalkStats stats;
					std::vector<uint32_t> objects;
					const auto start = std::chrono::steady_clock::now();
					tree.walk(view, objects, &stats);
					seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
					sum.nodes += stats.nodes;
					sum.nodesTaken += stats.nodesTaken;
					sum.items += stats.items;
					sum.itemsTaken += stats.itemsTaken;
					if (check && i % 6 == 0) {
						++checked;
						walksAsTried(tree, told, view, name + (kind == 0 ? " camera " : " cascade " + std::to_string(kind) + " of camera ") + std::to_string(i));
					}
				}
				const double n = static_cast<double>(cameras.size());
				std::printf("  %-9s cells tried %8.0f, walked into %7.0f; copies tried %8.0f, taken %7.0f (%.2f%% of all); %.3f ms a walk%s\n",
					kind == 0 ? "camera" : ("cascade " + std::to_string(kind)).c_str(), sum.nodes / n, sum.nodesTaken / n, sum.items / n, sum.itemsTaken / n,
					100.0 * sum.itemsTaken / n / copyCount, 1000.0 * seconds / n, checked ? (", " + std::to_string(checked) + " checked").c_str() : "");
			}
		};
		const auto shape = [&](const SceneTree& tree, const double buildSeconds) {
			std::vector<size_t> cells(tree.options().levels, 0);
			std::vector<size_t> held(tree.options().levels, 0);
			std::vector<uint32_t> counts;
			for (const auto& node : tree.nodes()) {
				if (node.level != SceneTree::kNone) {
					++cells[node.level];
					held[node.level] += node.itemCount;
					if (node.itemCount) {
						counts.push_back(node.itemCount);
					}
				}
			}
			std::sort(counts.begin(), counts.end());
			std::string levels;
			for (uint32_t l = 0; l < tree.options().levels; ++l) {
				if (cells[l]) {
					levels += " " + std::to_string(l) + ":" + std::to_string(cells[l]) + "/" + std::to_string(held[l]);
				}
			}
			const size_t bytes = tree.nodes().size() * sizeof(SceneTree::NodeRecord) + tree.items().size() * sizeof(SceneTree::ItemRecord);
			std::printf("  made in %.0f ms; %zu roots; cells/copies by level%s; copies a cell median %u, 95%% %u, most %u; %zu slots for %zu (%.2fx), %.1f MB\n",
				1000.0 * buildSeconds, tree.roots().size(), levels.c_str(), counts.empty() ? 0u : counts[counts.size() / 2],
				counts.empty() ? 0u : counts[counts.size() * 95 / 100], counts.empty() ? 0u : counts.back(), tree.items().size(), tree.size(),
				static_cast<double>(tree.items().size()) / static_cast<double>((std::max)(tree.size(), size_t{ 1 })), bytes / 1048576.0);
		};

		for (const float cell : { 16.f, 32.f, 64.f }) {
			SceneTree tree(SceneTreeOptions{ cell, 10 });
			const auto start = std::chrono::steady_clock::now();
			tree.set(ids, items);
			const double buildSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			std::printf("cells of %.0f m, the copies' reaches:\n", cell);
			shape(tree, buildSeconds);
			measure(tree, "cells of " + std::to_string(static_cast<int>(cell)) + " m", cell == 32.f);
			std::string why;
			EXPECT_TRUE(tree.validate(&why)) << why;
			if (cell != 32.f) {
				continue;
			}
			// Moving: a share of the copies shifted a little each frame, as bodies rolling.
			for (const double share : { 0.001, 0.01, 0.1 }) {
				const size_t moving = static_cast<size_t>(share * copyCount);
				double most = 0.0;
				double sum = 0.0;
				std::vector<uint32_t> movers(moving);
				for (auto& m : movers) {
					m = std::uniform_int_distribution<uint32_t>(0, copyCount - 1)(rng);
				}
				std::sort(movers.begin(), movers.end());
				movers.erase(std::unique(movers.begin(), movers.end()), movers.end());
				std::vector<Item> moved(movers.size());
				for (int frame = 0; frame < 20; ++frame) {
					for (size_t k = 0; k < movers.size(); ++k) {
						Item item = *told[movers[k]];
						const Math::Vec3 by{ (unit(rng) - 0.5f) * 0.6f, 0.f, (unit(rng) - 0.5f) * 0.6f };
						item.lo = item.lo + by;
						item.hi = item.hi + by;
						item.origin = Math::Vec2{ item.origin.x + by.x, item.origin.y + by.z };
						moved[k] = item;
						told[movers[k]] = item;
					}
					const auto t0 = std::chrono::steady_clock::now();
					tree.set(movers, moved);
					const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
					sum += s;
					most = (std::max)(most, s);
					tree.takeDirty();
				}
				std::printf("  %zu copies moving 0-30 cm a frame: %.3f ms a frame, the most %.3f\n", movers.size(), 1000.0 * sum / 20.0, 1000.0 * most);
			}
			// Churned: a tenth taken out and put back.
			std::vector<uint32_t> tenth;
			for (uint32_t i = 0; i < copyCount; i += 10) {
				tenth.push_back(i);
			}
			std::vector<Item> back;
			for (const uint32_t i : tenth) {
				back.push_back(*told[i]);
			}
			auto t0 = std::chrono::steady_clock::now();
			tree.remove(tenth);
			const double removeSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
			t0 = std::chrono::steady_clock::now();
			tree.set(tenth, back);
			const double putSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
			std::printf("  a tenth (%zu) taken out in %.1f ms, put back in %.1f ms\n", tenth.size(), 1000.0 * removeSeconds, 1000.0 * putSeconds);
			EXPECT_TRUE(tree.validate(&why)) << why;
			measure(tree, "after moving and churning", true);

			// The same copies drawn at any distance: what a walk costs once nothing is held back by reach.
			std::vector<Item> anyDistance = items;
			for (auto& item : anyDistance) {
				item.reach = 0.f;
			}
			SceneTree unbounded(SceneTreeOptions{ cell, 10 });
			unbounded.set(ids, anyDistance);
			std::printf("cells of %.0f m, every copy at any distance:\n", cell);
			for (uint32_t i = 0; i < copyCount; ++i) {
				told[i] = anyDistance[i];
			}
			measure(unbounded, "at any distance", true);
			for (uint32_t i = 0; i < copyCount; ++i) {
				told[i] = items[i];
			}
		}
	}
}
