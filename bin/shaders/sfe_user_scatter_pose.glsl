#ifndef SFE_USER_SCATTER_POSE_GLSL
#define SFE_USER_SCATTER_POSE_GLSL
// A hook of scatter_pose.cs (Render::Scatter): a thing's pose this frame, once for each place it has in the lists the
// eye and the shadows draw -- what of it is its own and the same for each of its vertices. An application stands in for
// this file with one of the same name in its content's shaders/. It is included at file scope after sfe.glsl,
// sfe_scatter.glsl, the shared matrices (`matrices`, set 0 binding 5) and sfe_wind.glsl, so a body here reads its
// arguments, those, and its own frame data in the user frame set, set 3, bindings 40-63 (UserFrameSet.h), which the
// pipeline compiling this hook lays out and binds.
//
// sfeUserScatterPose is given the pose as the engine made it -- standing where it was placed, as big as the thinning
// and the reach leave it, turned, leant by the wind (lean), its colour its shade -- and the thing as it was placed; it
// may move it (rootScale.xyz), shrink it (rootScale.w, 0 gone), tint it (look.rgb), and keep what its vertices want in
// user[0] and user[1] (sfeUserScatterVertex reads them).
//
// The engine's own: as the engine made it.
void sfeUserScatterPose(inout SfeScatterPose pose, SfeScatterThing thing) {
}
#endif
