#include "Armature.h"

#include "mathModule/MatrixOperators.h"

namespace AssetsModule {
    size_t findBone(const std::vector<Bone>& bones, const std::string_view name) {
        for (size_t i = 0; i < bones.size(); ++i) {
            if (bones[i].name == name) {
                return i;
            }
        }
        return bones.size();
    }

    int boneNamed(const std::vector<Bone>& bones, const std::string_view name) {
        const size_t bone = findBone(bones, name);
        return bone < bones.size() ? static_cast<int>(bone) : -1;
    }

    RestPose restPose(const Armature& armature) {
        const auto& bones = armature.bones;
        const size_t count = bones.size();
        RestPose rest;
        rest.bones.assign(count, SFE::Math::Mat4{ 1.f });
        rest.order.reserve(count);
        std::vector<bool> done(count, false);
        for (bool more = true; more;) {
            more = false;
            for (size_t i = 0; i < count; ++i) {
                const size_t parent = bones[i].parentBoneIdx;
                if (done[i] || (parent < count && !done[parent])) {
                    continue;
                }
                rest.bones[i] = (parent < count ? rest.bones[parent] : armature.transform) * bones[i].transform;
                rest.order.push_back(i);
                done[i] = true;
                more = true;
            }
        }
        return rest;
    }
}
