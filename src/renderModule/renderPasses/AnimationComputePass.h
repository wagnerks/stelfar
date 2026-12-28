#pragma once

#include <memory>
#include <unordered_map>
#include <vector>

#include "ecss/Types.h"
#include "mathModule/Forward.h"
#include "mathModule/Matrix.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace AssetsModule {
	class Animation;
	struct Armature;
	struct PoseBoxes;
}

namespace SFE::Render::RenderPasses {
#include "../../../bin/shaders/sfe_animation.glsl"

	// Evaluates every animated character's pose in one dispatch. Each character has a record on the GPU that
	// changes only when its animation or armature does; the time comes from Engine::animationClock() in the shader.
	class AnimationComputePass : public RenderPass {
	public:
		void init(SystemsModule::RenderData& renderDataHandle) override;
		// The records of the characters whose animation changed, from their components.
		void gather(SystemsModule::RenderData& renderDataHandle) override;
		void prepare(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;

	private:
		// The shader modules its pipelines are made of, let go of with it.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		struct ClipInfo {
			uint32_t descOffset = 0;
			uint32_t boneCount = 0;
		};

		const ClipInfo* packClip(const AssetsModule::Animation* animation, const AssetsModule::Armature& armature);
		// Where a skeleton's boxes are among mPoseBoxes, put there the first time.
		uint32_t packBoxes(const std::shared_ptr<const AssetsModule::PoseBoxes>& boxes);
		void writeRecord(ecss::EntityId entity);
		void removeRecord(ecss::EntityId entity);
		void markRecord(uint32_t index);
		void upload();

		Held<PipelineHandle> mPipeline;
		Held<DescriptorSetLayoutHandle> mSetLayout;
		Held<DescriptorSetHandle> mSet;

		// Every clip's data, one after another.
		std::unordered_map<const AssetsModule::Animation*, ClipInfo> mClips;
		std::vector<SfeBoneDesc> mDescs;
		std::vector<SfeVec3Key> mPosKeys;
		std::vector<SfeQuatKey> mRotKeys;
		std::vector<SfeVec3Key> mSclKeys;
		std::vector<int> mOrder; // bone indices within the clip, parents first
		bool mClipsDirty = false;
		Held<BufferHandle> mDescBuffer;
		Held<BufferHandle> mPosBuffer;
		Held<BufferHandle> mRotBuffer;
		Held<BufferHandle> mSclBuffer;
		Held<BufferHandle> mOrderBuffer;

		// Every skeleton's meshes' pose boxes, one after another, kept as the clips are.
		std::unordered_map<std::shared_ptr<const AssetsModule::PoseBoxes>, uint32_t> mPoseBoxesAt;
		std::vector<SfePoseBox> mPoseBoxes;
		bool mPoseBoxesDirty = false;
		Held<BufferHandle> mPoseBoxBuffer;

		// Dense: a removed record takes the last one's place.
		std::vector<SfeAnimRecord> mRecords;
		std::vector<ecss::EntityId> mRecordEntities;
		std::unordered_map<ecss::EntityId, uint32_t> mRecordIndex;
		Held<BufferHandle> mRecordBuffer;
		size_t mRecordCapacity = 0;
		uint32_t mDirtyLo = UINT32_MAX;
		uint32_t mDirtyHi = 0;

		// Bone world matrices without the offset, indexed like the bone buffer: children read their parent's here.
		Held<BufferHandle> mWorlds;
		size_t mWorldsRows = 0;
		size_t mWorldsCapacity = 0;

		// The clock value the records' start times are relative to. Moved forward now and then, so the float
		// time the shader gets stays small enough to keep its precision.
		double mEpoch = 0.0;
	};

}
