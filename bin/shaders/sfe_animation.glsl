#ifndef SFE_ANIMATION_GLSL
#define SFE_ANIMATION_GLSL
#include "sfe_shared.glsl"
// What the bones' pass (animateBones.cs, AnimationComputePass) reads: each clip's bones and keys, each animated
// character's record, and the clock it is pushed.
// Shared with C++: renderModule/renderPasses/AnimationComputePass.h is its home (renderModule/GpuShared.h).

// A record's flags.
const uint kSfeAnimPlaying = 1u;
const uint kSfeAnimLoop = 2u;
const uint kSfeAnimBlending = 4u;

struct SfeBoneDesc {
    mat4 offset;
    mat4 restLocal;
    int parent SFE_INIT(-1); // within the clip
    int posOff;
    int posCnt;
    int rotOff;
    int rotCnt;
    int sclOff;
    int sclCnt;
    int boneId;
    // Ticks between a channel's keys when every gap is the same, else 0.
    float posStep;
    float rotStep;
    float sclStep;
    float pad0;
};

struct SfeVec3Key {
    vec3 value;
    float time;
};

struct SfeQuatKey {
    vec4 q SFE_INIT(vec4(0.f, 0.f, 0.f, 1.f));
    float time;
    float pad0;
    float pad1;
    float pad2;
};

// What of a skinned mesh a bone carries, in the space the mesh rests in (AssetsModule::PoseBoxes::Part): a mesh's one after
// another.
struct SfePoseBox {
    vec3 lo;
    uint bone; // kSfeNoPoseBone: hung from none, it stays where it rests
    vec3 hi;
    uint slot; // the mesh: its box is the matrix `slot + 1` before the bones
};
const uint kSfeNoPoseBone = 0xFFFFFFFFu;

// Written only when the character's animation or armature changes.
struct SfeAnimRecord {
    mat4 armatureTransform;
    uint boneOffset; // the entity's first matrix in OutBones, and its first row in Worlds
    uint descOffset; // the clip's first entry in BoneDescs and Order
    uint boneCount;
    uint flags;      // kSfeAnimPlaying, kSfeAnimLoop
    float start;     // seconds on the clock at which the clip was at tick 0
    float ticksPerSecond;
    float duration;
    float stoppedTime; // the tick shown while not playing
    // The clip being faded out of, over the same armature; fromFlags has kSfeAnimBlending while there is one.
    uint fromDescOffset;
    uint fromFlags;
    float fromStart;
    float fromTicksPerSecond;
    float fromDuration;
    float fromStoppedTime;
    float blendStart;
    float blendDuration;
    // Its meshes' pose boxes, one after another in PoseBoxes.
    uint boxOffset;
    uint boxCount;
    uint pad0;
    uint pad1;
    // A turn laid over the clip in the model's space (AnimationComponent::mLook), made in part by each of up to four
    // bones about its own joint; -1 for no bone.
    vec4 look SFE_INIT(vec4(0.f, 0.f, 0.f, 1.f));
    ivec4 lookBone SFE_INIT(ivec4(-1));
    vec4 lookShare;
    // And AnimationComponent::mTwist the same way, laid on before the look.
    vec4 twist SFE_INIT(vec4(0.f, 0.f, 0.f, 1.f));
    ivec4 twistBone SFE_INIT(ivec4(-1));
    vec4 twistShare;
};

// What the pass is pushed: the clock, and the records there are.
struct SfeAnimClock {
    float now;  // seconds, on the same epoch as the records' start
    uint count;
    uint pad0;
    uint pad1;
};

#endif
