#ifndef SFE_USER_SPECK_GLSL
#define SFE_USER_SPECK_GLSL
// The application's specks: the fields round the camera it gives (Particles::field) and outlines of its own. An
// application stands in for this file with one of the same name in its content's shaders/. It is included at file scope
// in particle_sprite.vs and particle_sprite.fs, after sfe.glsl and sfe_speck.glsl, so a body reads those helpers, the
// vertex shader's `matrices` (SfeRenderMatrices: the camera, the wind, its w the animation clock in seconds, wrapped as
// the wind's), `sprite` (SfeSpriteBlock: the light, the picture's size) and `sceneDepth` (the scene as the G-buffer
// drew it, for where a speck lands), and its own frame data in the user frame set, set 3, bindings 40-95
// (UserFrameSet.h), which the pass lays out and binds.
//
// sfeUserFieldSpeck: speck `index` of `field` (its kind and words as the application gave them), as it is this frame;
// sfeSpeckNone() for one not drawn. Vertex shader only (SFE_SPECK_VERTEX is defined there).
// sfeUserOutline: how much of a speck of an outline from kSfeSpeckUser on there is at `uv` (-1 to 1 each way, x across
// and y along one drawn out), given its shape; 0 to 1. Fragment shader only (SFE_SPECK_FRAGMENT).
//
// The engine's own: no field draws anything, and an outline of the application's is round.
#ifdef SFE_SPECK_VERTEX
SfeSpeck sfeUserFieldSpeck(SfeField field, uint index) {
    return sfeSpeckNone();
}
#endif
#ifdef SFE_SPECK_FRAGMENT
float sfeUserOutline(uint outline, vec2 uv, vec4 shape) {
    return 1.0 - smoothstep(0.25, 1.0, length(uv));
}
#endif
#endif
