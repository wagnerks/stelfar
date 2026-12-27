#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Bone.h"

namespace AssetsModule {
    struct PoseBoxes;

    struct Armature {
        std::string name;
        SFE::Math::Mat4 transform;

        std::vector<Bone> bones;

        // Where each of its model's skinned meshes lies in a pose, measured as the model is made and shared by every copy of
        // the skeleton. Null where nothing is skinned.
        std::shared_ptr<const PoseBoxes> poseBoxes;
    };

    // The bone called `name`: its place among `bones`, bones.size() where there is none.
    size_t findBone(const std::vector<Bone>& bones, std::string_view name);
    // The same, -1 where there is none.
    int boneNamed(const std::vector<Bone>& bones, std::string_view name);

    // The skeleton as it was bound: each bone in the model's space, by its place among the bones, and their order, parents
    // first (the bones are in no promised one). A bone under none of the others is left out of the order.
    struct RestPose {
        std::vector<SFE::Math::Mat4> bones;
        std::vector<size_t> order;
    };
    RestPose restPose(const Armature& armature);
}
