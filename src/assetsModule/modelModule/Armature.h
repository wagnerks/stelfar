#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "Bone.h"

namespace AssetsModule {
    struct Armature {
        std::string name;
        SFE::Math::Mat4 transform;

        std::vector<Bone> bones;

        // Every skinned mesh gets a box for the current pose, grown from the posed joints of the bones that move it.
        // Past kMaxPoseBounds meshes the last box covers the rest.
        static constexpr uint32_t kMaxPoseBounds = 32;
        uint32_t poseBoundsCount = 0;
        // By bone id: how far the farthest vertex weighted to the bone lies from it in its bind space (a posed vertex
        // stays within that distance, times the bone's scale, of one of its bones), and a bit per pose box it moves.
        std::vector<float> boneRadius;
        std::vector<uint32_t> boneBoundsMask;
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
