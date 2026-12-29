#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/modelModule/Armature.h"
#include "assetsModule/modelModule/PoseBoxes.h"
#include "mathModule/MatrixOperators.h"
#include "mathModule/Utils.h"

// Where the parts of a model lie in a pose (PoseBoxes): each part by its own vertices, and nothing of it outside.
namespace SFE::PoseBoxesTests {
	using namespace AssetsModule;

	Bone bone(const uint32_t id, const Math::Vec3& at, const uint32_t parent) {
		Bone b;
		b.id = id;
		b.name = "bone" + std::to_string(id);
		b.parentBoneIdx = parent;
		b.offset = Math::translate(Math::Mat4(1.f), at * -1.f);
		return b;
	}

	constexpr uint32_t kRoot = std::numeric_limits<uint32_t>::max();

	Vertex3D vertex(const Math::Vec3& at, std::initializer_list<std::pair<int, float>> weights) {
		Vertex3D v;
		v.position = at;
		int i = 0;
		for (const auto& [id, weight] : weights) {
			v.boneIDs[i] = id;
			v.weights[i++] = weight;
		}
		return v;
	}

	// More parts than there are bits in a word, one end of a long bone each: every one keeps a box of its own, no larger than
	// the part, however far its bone is.
	TEST(PoseBoxes, EveryPartHasItsOwnBoxAsLargeAsThePart) {
		Armature armature;
		armature.bones = { bone(0, { 0.f, 0.f, 0.f }, kRoot), bone(1, { 5.f, 0.f, 0.f }, 0) };
		Tree<MeshObject3D> root;
		constexpr int kParts = 90;
		for (int i = 0; i < kParts; ++i) {
			MeshObject3D part;
			const Math::Vec3 at{ static_cast<float>(i), 1.f, 0.f };
			part.mesh.vertices.edit() = { vertex(at, { { i % 2, 1.f } }), vertex(at + Math::Vec3(0.1f, 0.2f, 0.3f), { { i % 2, 1.f } }) };
			root.addChild(std::move(part));
		}
		const auto boxes = measurePoseBoxes(root, armature);
		ASSERT_TRUE(boxes);
		ASSERT_EQ(boxes->count, static_cast<uint32_t>(kParts));
		const Math::Vec3 moved{ 0.f, 10.f, 0.f };
		const auto posed = boxes->posed({ Math::Mat4(1.f), Math::translate(Math::Mat4(1.f), moved) });
		ASSERT_EQ(posed.size(), static_cast<size_t>(kParts));
		int seen = 0;
		for (const auto& node : root) {
			if (node.value.mesh.vertices.empty()) {
				EXPECT_EQ(node.value.mesh.poseBounds, 0u);
				continue;
			}
			ASSERT_NE(node.value.mesh.poseBounds, 0u);
			const auto& box = posed[node.value.mesh.poseBounds - 1];
			const auto by = node.value.mesh.vertices.read()[0].boneIDs[0] == 1 ? moved : Math::Vec3(0.f);
			for (int k = 0; k < 3; ++k) {
				EXPECT_NEAR(box.lo[k], node.value.mesh.vertices.read()[0].position[k] + by[k], 1e-4f);
				EXPECT_NEAR(box.hi[k], node.value.mesh.vertices.read()[1].position[k] + by[k], 1e-4f);
			}
			++seen;
		}
		EXPECT_EQ(seen, kParts);
	}

	// A vertex hung from nothing stays, fur stands off its skin, and a model with no skin has no boxes.
	TEST(PoseBoxes, WhatHangsFromNothingStaysAndFurHasRoom) {
		Armature armature;
		armature.bones = { bone(0, { 0.f, 0.f, 0.f }, kRoot) };
		Tree<MeshObject3D> bare;
		bare.value.mesh.vertices.edit() = { vertex({ 1.f, 1.f, 1.f }, {}) };
		EXPECT_FALSE(measurePoseBoxes(bare, armature));

		Tree<MeshObject3D> root;
		root.value.mesh.vertices.edit() = { vertex({ 0.f, 0.f, 0.f }, { { 0, 1.f } }), vertex({ 1.f, 1.f, 1.f }, {}) };
		root.value.material.fur.length = 0.1f;
		root.value.material.fur.droop = 0.f;
		const auto boxes = measurePoseBoxes(root, armature);
		ASSERT_TRUE(boxes);
		const auto posed = boxes->posed({ Math::translate(Math::Mat4(1.f), Math::Vec3(-3.f, 0.f, 0.f)) });
		ASSERT_EQ(posed.size(), 1u);
		EXPECT_NEAR(posed[0].lo.x, -3.1f, 1e-5f);
		EXPECT_NEAR(posed[0].hi.x, 1.1f, 1e-5f);
		EXPECT_NEAR(posed[0].hi.y, 1.1f, 1e-5f);
	}

	// A turn and a move, and the skin's blend of several of them (sfe_skin.glsl), written out.
	struct Q {
		double x = 0, y = 0, z = 0, w = 1;
		Q operator*(const Q& b) const {
			return { w * b.x + b.w * x + y * b.z - z * b.y, w * b.y + b.w * y + z * b.x - x * b.z, w * b.z + b.w * z + x * b.y - y * b.x,
				w * b.w - x * b.x - y * b.y - z * b.z };
		}
		Q conjugate() const { return { -x, -y, -z, w }; }
	};
	struct Rigid {
		Q turn;
		double move[3]{};
		// This after `inner`.
		Rigid operator*(const Rigid& inner) const {
			Rigid r{ turn * inner.turn };
			const auto at = apply(inner.move[0], inner.move[1], inner.move[2]);
			std::copy(at.begin(), at.end(), r.move);
			return r;
		}
		std::array<double, 3> apply(const double x, const double y, const double z) const {
			const Q p = turn * Q{ x, y, z, 0 } * turn.conjugate();
			return { p.x + move[0], p.y + move[1], p.z + move[2] };
		}
		Math::Mat4 matrix() const {
			Math::Mat4 m(1.f);
			const auto o = apply(0, 0, 0);
			for (int c = 0; c < 3; ++c) {
				const auto e = apply(c == 0, c == 1, c == 2);
				for (int k = 0; k < 3; ++k) {
					m[c][k] = static_cast<float>(e[k] - o[k]);
				}
			}
			m[3] = Math::Vec4(static_cast<float>(o[0]), static_cast<float>(o[1]), static_cast<float>(o[2]), 1.f);
			return m;
		}
	};
	std::array<double, 3> skinned(const Vertex3D& v, const std::vector<Rigid>& bones) {
		Q real{ 0, 0, 0, 0 }, dual{ 0, 0, 0, 0 };
		const Q* pivot = nullptr;
		for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
			if (v.boneIDs[i] < 0) {
				continue;
			}
			const auto& b = bones[v.boneIDs[i]];
			pivot = pivot ? pivot : &b.turn;
			const double side = b.turn.x * pivot->x + b.turn.y * pivot->y + b.turn.z * pivot->z + b.turn.w * pivot->w < 0 ? -1 : 1;
			const Q moved = Q{ b.move[0] * 0.5, b.move[1] * 0.5, b.move[2] * 0.5, 0 } * b.turn;
			const double w = side * v.weights[i];
			real = { real.x + b.turn.x * w, real.y + b.turn.y * w, real.z + b.turn.z * w, real.w + b.turn.w * w };
			dual = { dual.x + moved.x * w, dual.y + moved.y * w, dual.z + moved.z * w, dual.w + moved.w * w };
		}
		const double size = std::sqrt(real.x * real.x + real.y * real.y + real.z * real.z + real.w * real.w);
		for (auto* q : { &real, &dual }) {
			*q = { q->x / size, q->y / size, q->z / size, q->w / size };
		}
		const Q move = dual * real.conjugate();
		return Rigid{ real, { 2 * move.x, 2 * move.y, 2 * move.z } }.apply(v.position.x, v.position.y, v.position.z);
	}

	// A limb of four bones bent every way: its skin, blended between up to four of them, never leaves its box -- and the box
	// is not a ball as wide as the limb is long.
	TEST(PoseBoxes, ABentLimbStaysInItsBox) {
		constexpr int kBones = 4;
		Armature armature;
		for (uint32_t i = 0; i < kBones; ++i) {
			armature.bones.push_back(bone(i, { 0.f, 0.4f * static_cast<float>(i), 0.f }, i ? i - 1 : kRoot));
		}
		std::mt19937 random(7);
		const auto draw = [&random](const double from, const double to) { return std::uniform_real_distribution<double>(from, to)(random); };
		Tree<MeshObject3D> root;
		for (int i = 0; i < 4000; ++i) {
			const double up = draw(0, 1.6);
			const double round = draw(0, 6.283);
			auto v = vertex({ static_cast<float>(0.08 * std::cos(round)), static_cast<float>(up), static_cast<float>(0.08 * std::sin(round)) }, {});
			// Shared with the bones within a hand's breadth of it, as a skin is.
			float sum = 0.f;
			int held = 0;
			for (int b = 0; b < kBones; ++b) {
				const double from = 0.4 * b, to = b + 1 < kBones ? from + 0.4 : 2.0;
				const double off = up < from ? from - up : up > to ? up - to : 0.0;
				if (off < 0.15) {
					v.boneIDs[held] = b;
					v.weights[held] = static_cast<float>(1.0 - off / 0.15) * static_cast<float>(draw(0.2, 1.0));
					sum += v.weights[held++];
				}
			}
			for (int k = 0; k < held; ++k) {
				v.weights[k] /= sum;
			}
			root.value.mesh.vertices.edit().push_back(v);
		}
		const auto boxes = measurePoseBoxes(root, armature);
		ASSERT_TRUE(boxes);

		const auto atRest = boxes->posed(std::vector<Math::Mat4>(kBones, Math::Mat4(1.f)));
		EXPECT_LT(atRest[0].hi.x - atRest[0].lo.x, 0.16f + 2.f * 0.2f);
		EXPECT_LT(atRest[0].hi.y - atRest[0].lo.y, 1.6f + 2.f * 0.2f);

		double worst = 0.0;
		for (int pose = 0; pose < 200; ++pose) {
			std::vector<Rigid> bones;
			std::vector<Math::Mat4> matrices;
			for (int b = 0; b < kBones; ++b) {
				// About its joint, up to 150 degrees, round any axis.
				const double angle = draw(-2.6, 2.6) * 0.5, a = draw(0, 6.283), z = draw(-1, 1), r = std::sqrt(1 - z * z);
				const Rigid turn{ { r * std::cos(a) * std::sin(angle), r * std::sin(a) * std::sin(angle), z * std::sin(angle), std::cos(angle) } };
				const Rigid there{ {}, { 0, 0.4 * b, 0 } }, back{ {}, { 0, -0.4 * b, 0 } };
				const Rigid local = there * turn * back;
				bones.push_back(b ? bones.back() * local : local);
				matrices.push_back(bones.back().matrix());
			}
			const auto box = boxes->posed(matrices)[0];
			for (const auto& v : root.value.mesh.vertices.read()) {
				const auto at = skinned(v, bones);
				for (int k = 0; k < 3; ++k) {
					worst = (std::max)({ worst, box.lo[k] - at[k], at[k] - box.hi[k] });
				}
			}
		}
		EXPECT_LT(worst, 1e-4) << "of the skin sticks out of its box";
	}
}
