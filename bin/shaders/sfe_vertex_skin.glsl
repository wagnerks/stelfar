#ifndef SFE_VERTEX_SKIN_GLSL
#define SFE_VERTEX_SKIN_GLSL
// What a vertex of the registry's meshes hangs on, opened from its word (VertexStreams::Place::hangs): the bones, -1 for
// none, and their weights (aBoneIds, aWeights), or the limb of a plant, where its model names its limbs, 0 for none (aLimb:
// sfeOnLimb, Limbs::attach).
const uint kSfeOnBones = 0x80000000u; // VertexStreams::kOnBones

ivec4 aBoneIds;
vec4 aWeights;
uint aLimb;

#ifndef SFE_RIGID
// The ways vertices hang from bones, 4 words each (VertexStreams::SkinList).
layout(SFE_SET(0, 83), std430) readonly buffer SfeVertexSkins {
    uint sfeVertexSkins[];
};
#endif

void sfeVertexHangs(uint hangs) {
    aBoneIds = ivec4(-1);
    aWeights = vec4(0.0);
    aLimb = hangs;
#ifndef SFE_RIGID
    if ((hangs & kSfeOnBones) != 0u) {
        // Four signed 16-bit bones, then four weights in 65535ths.
        uint k = (hangs & ~kSfeOnBones) * 4u;
        uint b01 = sfeVertexSkins[k];
        uint b23 = sfeVertexSkins[k + 1u];
        aBoneIds = ivec4(int(b01 << 16u) >> 16, int(b01) >> 16, int(b23 << 16u) >> 16, int(b23) >> 16);
        aWeights = vec4(unpackUnorm2x16(sfeVertexSkins[k + 2u]), unpackUnorm2x16(sfeVertexSkins[k + 3u]));
        aLimb = 0u;
    }
#endif
}
#endif
