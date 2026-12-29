#include "PoseBoxes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>

#include "Armature.h"
#include "mathModule/MatrixOperators.h"

namespace AssetsModule {
	using namespace SFE;

	namespace {
		constexpr float kFar = std::numeric_limits<float>::max();
		constexpr PoseBoxes::Box kNothing{ Math::Vec3(kFar), Math::Vec3(-kFar) };

		void grow(PoseBoxes::Box& box, const Math::Vec3& at, const float room) {
			for (int k = 0; k < 3; ++k) {
				box.lo[k] = (std::min)(box.lo[k], at[k] - room);
				box.hi[k] = (std::max)(box.hi[k], at[k] + room);
			}
		}

		// The joints bones that share a vertex turn about against each other, in the space the meshes rest in: those on the
		// way from each of them up to the bone they all hang from, but not that one's own, which carries them all alike.
		class Joints {
		public:
			explicit Joints(const Armature& armature) : mBones(armature.bones) {
				for (size_t i = 0; i < mBones.size(); ++i) {
					if (mBones[i].id >= mPlace.size()) {
						mPlace.resize(mBones[i].id + 1, mBones.size());
					}
					mPlace[mBones[i].id] = i;
				}
			}

			// By the bones' ids, in order, -1 past the last.
			using Shared = std::array<int, MAX_BONE_INFLUENCE>;
			const std::vector<Math::Vec3>& between(const Shared& ids) {
				const auto [it, added] = mBetween.try_emplace(ids);
				if (!added) {
					return it->second;
				}
				std::vector<std::vector<size_t>> ways; // from each up to its root
				for (const int id : ids) {
					if (id < 0) {
						break;
					}
					auto& way = ways.emplace_back();
					for (size_t at = mPlace[id]; at < mBones.size() && way.size() <= mBones.size(); at = mBones[at].parentBoneIdx) {
						way.push_back(at);
					}
				}
				std::vector<size_t> joints;
				for (const auto& way : ways) {
					for (const size_t at : way) {
						if (std::all_of(ways.begin(), ways.end(), [at](const auto& w) { return std::find(w.begin(), w.end(), at) != w.end(); })) {
							break;
						}
						if (std::find(joints.begin(), joints.end(), at) == joints.end()) {
							joints.push_back(at);
						}
					}
				}
				for (const size_t at : joints) {
					// A node taken in only to hold the others up has no offset: where it rests among the vertices is not said.
					const auto& bone = mBones[at];
					if (std::find(ids.begin(), ids.end(), static_cast<int>(bone.id)) != ids.end() || bone.offset != Math::Mat4(1.f)) {
						it->second.emplace_back(Math::inverse(bone.offset)[3]);
					}
				}
				return it->second;
			}

		private:
			const std::vector<Bone>& mBones;
			std::vector<size_t> mPlace; // by bone id
			std::map<Shared, std::vector<Math::Vec3>> mBetween;
		};

		// By bone id, how many units of the rest space make the least of a unit of the model's: fur stands in the model's.
		std::vector<float> restUnits(const Armature& armature) {
			const auto rest = restPose(armature);
			std::vector<float> units;
			for (size_t i = 0; i < armature.bones.size(); ++i) {
				const auto& bone = armature.bones[i];
				if (bone.id >= units.size()) {
					units.resize(bone.id + 1, 1.f);
				}
				const auto skin = rest.bones[i] * bone.offset;
				const float least = (std::min)({ Math::length(Math::Vec3(skin[0])), Math::length(Math::Vec3(skin[1])), Math::length(Math::Vec3(skin[2])) });
				units[bone.id] = least > 1e-6f ? 1.f / least : 1.f;
			}
			return units;
		}
	}

	std::vector<PoseBoxes::Box> PoseBoxes::posed(const std::vector<Math::Mat4>& bones) const {
		std::vector<Box> boxes(count, kNothing);
		for (const auto& part : parts) {
			if (part.bone != kNoBone && part.bone >= bones.size()) {
				continue;
			}
			const auto m = part.bone == kNoBone ? Math::Mat4(1.f) : bones[part.bone];
			const auto center = Math::Vec3(m * Math::Vec4((part.lo + part.hi) * 0.5f, 1.f));
			const auto extents = (part.hi - part.lo) * 0.5f;
			auto& box = boxes[part.slot];
			for (int k = 0; k < 3; ++k) {
				const float reach = std::abs(m[0][k]) * extents.x + std::abs(m[1][k]) * extents.y + std::abs(m[2][k]) * extents.z;
				box.lo[k] = (std::min)(box.lo[k], center[k] - reach);
				box.hi[k] = (std::max)(box.hi[k], center[k] + reach);
			}
		}
		return boxes;
	}

	std::shared_ptr<const PoseBoxes> measurePoseBoxes(Tree<MeshObject3D>& meshes, const Armature& armature) {
		if (armature.bones.empty()) {
			return nullptr;
		}
		auto made = std::make_shared<PoseBoxes>();
		Joints joints(armature);
		const auto units = restUnits(armature);
		std::vector<PoseBoxes::Box> boxes(units.size() + 1); // by bone id, the last what hangs from none
		for (auto& node : meshes) {
			auto& mesh = node.value.mesh;
			mesh.poseBounds = 0;
			const auto& fur = node.value.material.fur;
			const float stands = fur.length > 0.f ? fur.length * (1.f + std::abs(fur.droop)) : 0.f;
			std::fill(boxes.begin(), boxes.end(), kNothing);
			bool skinned = false;
			for (const auto& v : mesh.vertices.read()) {
				Joints::Shared ids;
				ids.fill(-1);
				int held = 0;
				for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
					if (v.boneIDs[i] >= 0 && static_cast<size_t>(v.boneIDs[i]) < units.size() && v.weights[i] > 0.f) {
						ids[held++] = v.boneIDs[i];
					}
				}
				if (held == 0) {
					grow(boxes.back(), v.position, stands);
					continue;
				}
				skinned = true;
				float room = 0.f;
				if (held > 1) {
					std::sort(ids.begin(), ids.begin() + held);
					for (const auto& joint : joints.between(ids)) {
						room = (std::max)(room, Math::length(v.position - joint));
					}
				}
				for (int i = 0; i < held; ++i) {
					grow(boxes[ids[i]], v.position, room + stands * units[ids[i]]);
				}
			}
			if (!skinned) {
				continue;
			}
			for (size_t bone = 0; bone < boxes.size(); ++bone) {
				if (boxes[bone].lo.x <= boxes[bone].hi.x) {
					made->parts.push_back({ boxes[bone].lo, bone < units.size() ? static_cast<uint32_t>(bone) : PoseBoxes::kNoBone, boxes[bone].hi, made->count });
				}
			}
			mesh.poseBounds = ++made->count;
		}
		return made->count ? made : nullptr;
	}
}
