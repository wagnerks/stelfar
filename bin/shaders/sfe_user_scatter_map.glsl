#ifndef SFE_USER_SCATTER_MAP_GLSL
#define SFE_USER_SCATTER_MAP_GLSL
// A hook of scatter_map.fs (Render::Scatter): a map of the whole field the scatter grows on, baked once as it is taken
// and read back, four numbers 0..1 a point. The grow hook reads it (sfeScatterMap), and a layer grows only on the chunks
// where one of the channels it names (Layer::grows) is above 0 somewhere. An application stands in for this file with
// one of the same name in its content's shaders/. It is included at file scope after sfe.glsl and sfe_scatter.glsl, so a
// body here reads the field (sfeScatterGround) and the helpers of both; and its own frame data in the user frame set,
// set 3, bindings 40-95 (UserFrameSet.h), which the pipeline compiling this hook lays out and binds.
//
// sfeUserScatterMap is given a point of the field, x/z from its middle, metres.
//
// The engine's own: every channel 1 everywhere.
vec4 sfeUserScatterMap(vec2 local) {
    return vec4(1.0);
}
#endif
