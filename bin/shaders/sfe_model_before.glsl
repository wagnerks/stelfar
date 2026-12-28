#ifndef SFE_MODEL_BEFORE_GLSL
#define SFE_MODEL_BEFORE_GLSL
// Where an object stood the frame before (SFE::Render::MovedTransforms): its matrix then, kept of those alone that moved
// since; any other stands where it stood. After sfe_scene.glsl, whose `model` it reads.
layout(SFE_SET(0, 8), std430) readonly buffer SfeMovedBefore {
    mat4 sfeMovedBefore[];
};
// By object: its place in sfeMovedBefore and one, 0 for one that stands.
layout(SFE_SET(0, 70), std430) readonly buffer SfeMovedPlaces {
    uint sfeMovedPlaces[];
};

mat4 sfeModelBefore(uint object) {
    uint place = sfeMovedPlaces[object];
    if (place == 0u) {
        return model[object];
    }
    return sfeMovedBefore[place - 1u];
}
#endif
