#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "Mesh.h"
#include "containersModule/Tree.h"
#include "mathModule/Forward.h"

namespace AssetsModule {
	struct Armature;

	// The boxes a model's skinned meshes have in a pose, each its own: what of a mesh a bone carries lies in a box of the
	// mesh's rest space, and the mesh in a pose lies in those boxes moved as their bones move it. A part that hangs from one
	// bone has its box to the millimetre however far that bone reaches; where bones meet, a vertex they share is given the
	// room its way round their joint takes (it goes by an arc: sfe_skin.glsl blends turns), and fur the length it stands off.
	struct PoseBoxes {
		// A vertex hung from no bone stays where it rests, in any pose.
		static constexpr uint32_t kNoBone = UINT32_MAX;
		struct Part {
			SFE::Math::Vec3 lo;
			uint32_t bone = kNoBone;
			SFE::Math::Vec3 hi;
			uint32_t slot = 0; // the skinned mesh: Mesh::poseBounds less one
		};
		struct Box {
			SFE::Math::Vec3 lo;
			SFE::Math::Vec3 hi;
		};

		// How many skinned meshes there are.
		uint32_t count = 0;
		// By slot, and every slot has one.
		std::vector<Part> parts;

		// The boxes in the pose `bones` (each bone's place times its offset, by bone id), by slot. A bone past them moves
		// nothing.
		std::vector<Box> posed(const std::vector<SFE::Math::Mat4>& bones) const;
	};

	// The boxes of `meshes` hung from `armature`, each skinned mesh given its slot (Mesh::poseBounds). Null where none is skinned.
	std::shared_ptr<const PoseBoxes> measurePoseBoxes(SFE::Tree<SFE::MeshObject3D>& meshes, const Armature& armature);
}
