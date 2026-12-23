#ifndef SFE_USER_SCATTER_SHOWN_GLSL
#define SFE_USER_SCATTER_SHOWN_GLSL
// A hook of scatter_cull.cs (Render::Scatter): whether a thing placed shows this frame, before it is sorted into the
// lists the eye and the shadows draw -- a flower out only once the land is clean, say, by its own lot. An application
// stands in for this file with one of the same name in its content's shaders/. It is included at file scope after
// sfe.glsl and sfe_scatter.glsl, so a body here reads its argument, the helpers of both (sfeScatterRandom), and its own
// frame data in the user frame set, set 3, bindings 40-71 (UserFrameSet.h), which the pipeline compiling this hook lays
// out and binds.
//
// The engine's own: every one.
bool sfeUserScatterShown(SfeScatterThing thing) {
    return true;
}
#endif
