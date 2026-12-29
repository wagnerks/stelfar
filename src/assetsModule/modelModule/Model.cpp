#include "Model.h"
#include "MeshLod.h"

#include <array>

#include "MeshUtils.h"
#include "MeshVaoRegistry.h"
#include "PoseBoxes.h"
#include "multithreading/Tasks.h"

namespace AssetsModule {
	Model::Model(SFE::Tree<SFE::MeshObject3D> model, Armature armature, std::vector<Animation> animations, std::shared_ptr<const SFE::VoxelModel> voxels,
		const Upload upload)
		: mArmature(std::move(armature)), mAnimations(std::move(animations)), mMeshTree(std::move(model)), mVoxels(std::move(voxels)) {
		mArmature.poseBoxes = measurePoseBoxes(mMeshTree, mArmature);
		readyMeshes();
		if (upload == Upload::Now) {
			putUp(std::array<Model*, 1>{ this });
		}

		if (!mArmature.bones.empty()) {
			mDefaultBoneMatrices.resize(mArmature.bones.size(), mArmature.transform);

			//std::function<void(Bone*, SFE::Math::Mat4, std::vector<Bone>&)> calculateBoneTransform;
			//calculateBoneTransform = [this, &calculateBoneTransform](Bone* node, SFE::Math::Mat4 parentTransform, std::vector<Bone>& bones) {
			//	parentTransform *= node->transform;
			//	mDefaultBoneMatrices[node->id] = parentTransform;
			//	
			//	for (const auto child : node->childrenBones) {
			//		calculateBoneTransform(&bones[child], parentTransform, bones);
			//	}
			//};
			//
			//calculateBoneTransform(&mArmature.bones[0], {}/*mArmature.transform*/, mArmature.bones);
		}
	}

	std::vector<Model::LOD>* Model::getLODs() {
		if (mLODs.empty()) {
			for (auto& node : mMeshTree) {
				if (node.value.mesh.vertices.empty()) {
					continue;
				}
				if (0/*node.value.mesh.lod*/ >= mLODs.size()) {
					mLODs.resize(/*node.value.mesh.lod +*/ 1);
				}

				mLODs[/*node.value.mesh.lod*/0].meshes.push_back(&node.value);
			}
		}

		return &mLODs;
	}

	void Model::recalculateNormals(bool smooth) {
		for (auto& node : mMeshTree) {
			SFE::MeshUtils::recalculateNormals(&node.value.mesh, smooth);
			node.value.mesh.vertices.pack();
		}
	}

	void Model::putUp(const std::span<Model* const> models) {
		std::vector<SFE::Mesh<SFE::Vertex3D>*> meshes;
		for (auto* model : models) {
			for (auto& node : model->mMeshTree) {
				meshes.push_back(&node.value.mesh);
			}
		}
		SFE::MeshVaoRegistry::instance()->initMeshes(meshes);
	}

	void Model::readyMeshes() {
		std::vector<SFE::Mesh<SFE::Vertex3D>*> meshes;
		for (auto& node : mMeshTree) {
			// Before the upload: the registry puts the whole chain in the index buffer in one go. A mesh that comes with
			// its levels already (the terrain, from its cache) keeps them, and the vertices they index.
			if (node.value.mesh.lodIndices.empty()) {
				SFE::weldMesh(node.value.mesh);
				SFE::markOneSided(node.value.mesh);
				SFE::buildMeshLods(node.value.mesh);
			}
			meshes.push_back(&node.value.mesh);
		}
		// Kept packed from here on (VertexList), before anyone but this can see them.
		SFE::Tasks::forEach(meshes.size(), [&](const size_t i) {
			auto& mesh = *meshes[i];
			mesh.vertices.pack();
			mesh.indices.shrink_to_fit();
			for (auto& level : mesh.lodIndices) {
				level.shrink_to_fit();
			}
		});

		mLODs.clear();
		getLODs();
	}

	const std::vector<SFE::Math::Mat4>& Model::getDefaultBoneMatrices() const {
		return mDefaultBoneMatrices;
	}
}

size_t AssetsModule::Model::keepOwnBones(const Armature& played) {
	// A bone may sit a hair off between two exports of the same rig; this is about bones that were truly moved.
	constexpr float kSameSpot = 1e-4f;
	const auto sits = [](const Bone& bone) {
		// Where the bone sits on its parent is the last column of its rest; Bone::pos is not filled by the loader.
		return SFE::Math::Vec3{ bone.transform[3].x, bone.transform[3].y, bone.transform[3].z };
	};
	// A clip is entitled to move a bone off its parent -- the hips carry the whole body through a run -- so one frame
	// proves nothing. A bone belongs to another rig only when every clip holds it still, and holds it somewhere the
	// model does not: that is a length the clips were built on, not a movement they perform.
	std::vector<char> foreign(played.bones.size(), 1);
	std::vector<char> keyed(played.bones.size(), 0);
	for (const auto& clip : mAnimations) {
		for (size_t i = 0; i < played.bones.size(); ++i) {
			const auto& bone = played.bones[i];
			if (bone.parentBoneIdx >= played.bones.size()) {
				foreign[i] = 0;   // the root's place is the clip's to give: it is how the body is carried about
				continue;
			}
			const auto* keys = clip.getBoneAnimationInfo(bone.name);
			if (!keys || keys->positions.empty()) {
				continue;
			}
			keyed[i] = 1;
			const auto& first = keys->positions.front().position;
			bool still = true;
			for (const auto& key : keys->positions) {
				if (SFE::Math::length(key.position - first) > kSameSpot) {
					still = false;
					break;
				}
			}
			if (!still || SFE::Math::length(first - sits(bone)) <= kSameSpot) {
				foreign[i] = 0;
			}
		}
	}
	std::vector<std::string> wrong;
	for (size_t i = 0; i < played.bones.size(); ++i) {
		if (foreign[i] && keyed[i]) {
			wrong.push_back(played.bones[i].name);
		}
	}
	size_t freed = 0;
	for (auto& clip : mAnimations) {
		freed += clip.forgetBones(wrong);
	}
	return freed;
}
