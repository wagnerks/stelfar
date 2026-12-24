#ifndef SFE_USER_SCATTER_VERTEX_GLSL
#define SFE_USER_SCATTER_VERTEX_GLSL
// A hook of scatter.vs (Render::Scatter): a vertex of a thing as its pose moves it, into the G-buffer and into the
// shadow maps alike. An application stands in for this file with one of the same name in its content's shaders/. It is
// included at file scope after sfe.glsl, sfe_scatter.glsl and the shared matrices (`matrices`, set 0 binding 5), so a
// body here reads its arguments, those, and its own frame data in the user frame set, set 3, bindings 40-95
// (UserFrameSet.h), which the pipeline compiling this hook lays out and binds.
//
// sfeUserScatterVertex is given the thing's pose (sfeUserScatterPose's), whether its shape is solid (a surface, its
// material single-sided) or cards, where the vertex's card (a blade, a leaf: a piece of the model joined to no other) is
// rooted, metres along x and z from where the thing stands, the same for all of the card; and the vertex: metres from where it stands, scaled and turned; its normal, turned;
// how far aside it is pushed besides the wind (away, metres along x and z); its colour (the pose's look.rgb). After it
// the engine leans it by the wind -- the higher up the further, by its height squared, as much as its kind's sway.
//
// sfeUserScatterTileShare is asked, for a thing of a layer that tiles the ground (Scatter::Layer::tiles), the share of
// its scale it stands at the point `at` of its cell: metres from where it stands along the world's x and z. Its height
// may so go by the place across its cell rather than one for the whole of it, its edge running as the place does.
//
// The engine's own: as it is, all of it as tall.
void sfeUserScatterVertex(SfeScatterPose pose, bool solid, vec2 foot, inout vec3 local, inout vec3 normal, inout vec2 away, inout vec3 colour) {
}
float sfeUserScatterTileShare(SfeScatterPose pose, vec2 at) {
    return 1.0;
}
#endif
